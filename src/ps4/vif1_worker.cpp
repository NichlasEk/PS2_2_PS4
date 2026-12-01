#include "vif1_worker.h"

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <exception>
#include <memory>
#include <mutex>
#include <thread>
#ifdef __ORBIS__
#include <orbis/libkernel.h>
static inline void pinCurrentThreadToCore(unsigned core) {
    using SetAffFn = int32_t (*)(OrbisPthread, uint64_t);
    reinterpret_cast<SetAffFn>(scePthreadSetaffinity)(scePthreadSelf(), 1ull << core);
}
#else
static inline void pinCurrentThreadToCore(unsigned) {}
#endif

namespace GradiusGraphics {
namespace {
thread_local bool consuming = false;
thread_local bool consumingGs = false;
thread_local bool isolatedContext = false;
thread_local bool emittedGif = false;
std::atomic<uint64_t> gifBatches{0};
std::atomic<uint64_t> vifBusyUs{0};
std::atomic<uint64_t> gsBusyUs{0};
std::atomic<uint64_t> eeWaitUs{0};
GsPacketFn g_packetHandler;

static inline uint64_t nowUs() {
#ifdef __ORBIS__
    return sceKernelGetProcessTime();
#else
    return 0u;
#endif
}

// Batched GS frontend queue: Core 2 packs up to 64 GIF packets (~32 KiB) into a
// single contiguous buffer before acquiring GsQueue::mutex and waking Core 3,
// cutting mutex locks and kernel condition_variable wakes by ~50-100x per frame.
struct GsBatchJob {
    bool isBatch = false;
    uint32_t packetCount = 0;
    std::vector<uint8_t> bytes;
    GsCallback callback;
};

class GsQueue {
    static constexpr unsigned capacity = 32;
    static constexpr size_t kBatchFlushBytes = 65536;
    static constexpr uint32_t kBatchFlushPackets = 128;

    std::array<GsBatchJob, capacity> slots;
    std::mutex mutex;
    std::condition_variable ready, completed;
    uint64_t submitted = 0, claimed = 0;
    std::atomic<uint64_t> retired{0};
    std::exception_ptr failure;
    bool stopping = false;
    std::thread worker;

    // Producer-owned staging batch (only accessed by Core 2, or Core 1 when Core 2 is drained)
    std::vector<uint8_t> stagingBytes;
    uint32_t stagingPackets = 0;

    void run() {
        pinCurrentThreadToCore(3u);
        consumingGs = true;
        for (;;) {
            unsigned idx = 0;
            bool skip = false;
            {
                std::unique_lock lock(mutex);
                ready.wait(lock, [&] { return claimed != submitted || stopping; });
                if (claimed == submitted) return;
                idx = static_cast<unsigned>(claimed++ % capacity);
                skip = bool(failure);
            }
            GsBatchJob &job = slots[idx];
            std::exception_ptr error;
            const uint64_t t0 = nowUs();
            try {
                if (!skip) {
                    if (job.isBatch) {
                        const uint8_t *p = job.bytes.data();
                        const uint8_t *end = p + job.bytes.size();
                        uint32_t count = 0;
                        while (p + 4 <= end) {
                            uint32_t sz = 0;
                            std::memcpy(&sz, p, 4);
                            p += 4;
                            if (p + sz > end) break;
                            g_packetHandler(p, sz);
                            p += sz;
                            ++count;
                        }
                        if (count)
                            gifBatches.fetch_add(count, std::memory_order_release);
                    } else if (job.callback) {
                        job.callback();
                    }
                }
            } catch (...) {
                error = std::current_exception();
            }
            gsBusyUs.fetch_add(nowUs() - t0, std::memory_order_relaxed);
            job.callback = nullptr;
            {
                std::lock_guard lock(mutex);
                if (error && !failure) failure = error;
                retired.store(claimed, std::memory_order_release);
            }
            completed.notify_all();
        }
    }

public:
    GsQueue() {
        stagingBytes.reserve(kBatchFlushBytes + 8192);
        for (auto &s : slots) s.bytes.reserve(kBatchFlushBytes + 8192);
        worker = std::thread([this] { run(); });
    }
    ~GsQueue() {
        flushStaging();
        {
            std::lock_guard lock(mutex);
            stopping = true;
        }
        ready.notify_one();
        worker.join();
    }
    void appendPacket(const uint8_t *data, uint32_t size) {
        const size_t off = stagingBytes.size();
        stagingBytes.resize(off + 4u + size);
        std::memcpy(stagingBytes.data() + off, &size, 4u);
        if (size) std::memcpy(stagingBytes.data() + off + 4u, data, size);
        ++stagingPackets;
        if (stagingPackets >= kBatchFlushPackets || stagingBytes.size() >= kBatchFlushBytes) {
            flushStaging();
        }
    }
    void flushStaging() {
        if (stagingPackets == 0) return;
        {
            std::unique_lock lock(mutex);
            completed.wait(lock, [&] { return submitted - retired.load(std::memory_order_acquire) < capacity; });
            if (failure) std::rethrow_exception(failure);
            GsBatchJob &job = slots[submitted++ % capacity];
            job.isBatch = true;
            job.packetCount = stagingPackets;
            job.bytes.clear();
            job.bytes.swap(stagingBytes);
        }
        stagingPackets = 0;
        ready.notify_one();
    }
    void pushCallback(GsCallback cb) {
        flushStaging();
        {
            std::unique_lock lock(mutex);
            completed.wait(lock, [&] { return submitted - retired.load(std::memory_order_acquire) < capacity; });
            if (failure) std::rethrow_exception(failure);
            GsBatchJob &job = slots[submitted++ % capacity];
            job.isBatch = false;
            job.packetCount = 0;
            job.callback = std::move(cb);
        }
        ready.notify_one();
    }
    bool hasPendingWork() const {
        return stagingPackets != 0 || retired.load(std::memory_order_acquire) != submitted;
    }
    void drain() {
        flushStaging();
        std::unique_lock lock(mutex);
        completed.wait(lock, [&] { return retired.load(std::memory_order_acquire) == submitted; });
        if (failure) std::rethrow_exception(failure);
    }
};

struct Job {
    Command command;
    Buffer buffer;
    bool isolated = false;
};

class Queue {
    static constexpr unsigned capacity = 16;
    std::array<Job, capacity> slots;
    std::vector<Buffer> returned;
    std::mutex mutex;
    std::condition_variable ready, completed;
    uint64_t submitted = 0, claimed = 0; // guarded by mutex
    std::atomic<uint64_t> retired{0};
    std::exception_ptr failure;
    bool stopping = false;
    std::thread worker;

    void run() {
        pinCurrentThreadToCore(2u);
        consuming = true;
        for (;;) {
            Job job;
            bool skip;
            {
                std::unique_lock lock(mutex);
                ready.wait(lock, [&]{ return claimed != submitted || stopping; });
                if (claimed == submitted) return;
                job = std::move(slots[claimed++ % capacity]);
                skip = bool(failure);
            }
            std::exception_ptr error;
            const uint64_t t0 = nowUs();
            try {
                isolatedContext = job.isolated;
                if (!skip) job.command(job.buffer);
                flushGsPackets();
            } catch (...) {
                error = std::current_exception();
            }
            vifBusyUs.fetch_add(nowUs() - t0, std::memory_order_relaxed);
            isolatedContext = false;
            if (emittedGif) {
                gifBatches.fetch_add(1, std::memory_order_release);
                emittedGif = false;
            }
            {
                std::lock_guard lock(mutex);
                if (error && !failure) failure = error;
                if (job.buffer.capacity() && returned.size() < capacity) {
                    job.buffer.clear();
                    returned.push_back(std::move(job.buffer));
                }
                retired.store(claimed, std::memory_order_release);
            }
            completed.notify_one();
        }
    }

public:
    Queue() {
        returned.reserve(capacity);
        worker = std::thread([this]{ run(); });
    }
    ~Queue() {
        {
            std::lock_guard lock(mutex);
            stopping = true;
        }
        ready.notify_one();
        worker.join();
    }
    void push(Job job) {
        {
            std::unique_lock lock(mutex);
            completed.wait(lock, [&]{ return submitted - retired.load() < capacity; });
            if (failure) std::rethrow_exception(failure);
            slots[submitted++ % capacity] = std::move(job);
        }
        ready.notify_one();
    }
    void drain() {
        std::unique_lock lock(mutex);
        completed.wait(lock, [&]{ return retired.load() == submitted; });
        if (failure) std::rethrow_exception(failure);
    }
    Buffer take() {
        std::lock_guard lock(mutex);
        if (returned.empty()) return {};
        Buffer buffer = std::move(returned.back());
        returned.pop_back();
        return buffer;
    }
};

// Only the EE creates, waits on or destroys these queues. Thread creation
// precedes the first submitted command, and shutdown joins both threads in order.
std::unique_ptr<GsQueue> gsQueue;
std::unique_ptr<Queue> queue;
bool pending = false;
}

void start() {
    gsQueue = std::make_unique<GsQueue>();
    queue = std::make_unique<Queue>();
}
bool hasPending() { return !consuming && !consumingGs && pending; }
bool active() { return consuming || consumingGs || bool(queue); }
bool gsActive() { return !consumingGs && bool(gsQueue) && bool(g_packetHandler); }
bool onWorker() { return consuming; }
bool onGsWorker() { return consumingGs; }
bool isolatedVu() { return isolatedContext; }
void noteGifPacket(bool nativePacked) {
    if (consuming) emittedGif = true;
    else if (nativePacked) gifBatches.fetch_add(1, std::memory_order_release);
}
uint64_t completedGifBatches() { return gifBatches.load(std::memory_order_acquire); }
void takePerfUs(uint64_t &vifUs, uint64_t &gsUs, uint64_t &waitUs) {
    vifUs = vifBusyUs.exchange(0, std::memory_order_relaxed);
    gsUs = gsBusyUs.exchange(0, std::memory_order_relaxed);
    waitUs = eeWaitUs.exchange(0, std::memory_order_relaxed);
}
void setGsPacketHandler(GsPacketFn fn) {
    g_packetHandler = std::move(fn);
}
void submit(Command command, Buffer buffer, bool isolated) {
    queue->push({std::move(command), std::move(buffer), isolated});
    pending = true;
}
void submitGsPacket(const uint8_t *data, uint32_t size) {
    gsQueue->appendPacket(data, size);
    // Core 2 flushes its staging batch at the end of each job; if Core 1 (EE)
    // submits directly after draining Core 2, flush immediately so small menu
    // and HUD packets are never left sitting in stagingBytes.
    if (!consuming) {
        gsQueue->flushStaging();
    }
}
void flushGsPackets() {
    if (!consumingGs && gsQueue) {
        gsQueue->flushStaging();
    }
}
void submitGs(GsCallback cb) {
    gsQueue->pushCallback(std::move(cb));
}
void waitGs() {
    if (!consumingGs && gsQueue) {
        gsQueue->drain();
    }
}
void wait() {
    if (consuming || consumingGs) return;
    if (pending || (gsQueue && gsQueue->hasPendingWork())) {
        const uint64_t t0 = nowUs();
        if (pending && queue) queue->drain();
        if (gsQueue) gsQueue->drain();
        eeWaitUs.fetch_add(nowUs() - t0, std::memory_order_relaxed);
        pending = false;
    }
}
void finish() {
    if (!queue && !gsQueue) return;
    try {
        wait();
    } catch (...) {
        pending = false;
        queue.reset();
        gsQueue.reset();
        throw;
    }
    queue.reset();
    gsQueue.reset();
}
Buffer takeBuffer() { return queue ? queue->take() : Buffer{}; }
}
