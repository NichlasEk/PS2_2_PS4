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
static inline uint64_t nowUs() {
#ifdef __ORBIS__
    return sceKernelGetProcessTime();
#else
    return 0u;
#endif
}

struct GsJob {
    bool isPacket = false;
    uint32_t size = 0;
    std::vector<uint8_t> bytes;
    GsPacketFn packetFn;
    GsCallback callback;
};

class GsQueue {
    static constexpr unsigned capacity = 128;
    std::array<GsJob, capacity> slots;
    std::mutex mutex;
    std::condition_variable ready, completed;
    uint64_t submitted = 0, claimed = 0;
    std::atomic<uint64_t> retired{0};
    std::exception_ptr failure;
    bool stopping = false;
    std::thread worker;

    void run() {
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
            GsJob &job = slots[idx];
            std::exception_ptr error;
            const uint64_t t0 = nowUs();
            try {
                if (!skip) {
                    if (job.isPacket) {
                        job.packetFn(job.bytes.data(), job.size);
                        gifBatches.fetch_add(1, std::memory_order_release);
                    } else if (job.callback) {
                        job.callback();
                    }
                }
            } catch (...) {
                error = std::current_exception();
            }
            gsBusyUs.fetch_add(nowUs() - t0, std::memory_order_relaxed);
            job.packetFn = nullptr;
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
        for (auto &s : slots) s.bytes.reserve(8192);
        worker = std::thread([this] { run(); });
    }
    ~GsQueue() {
        {
            std::lock_guard lock(mutex);
            stopping = true;
        }
        ready.notify_one();
        worker.join();
    }
    void pushPacket(const uint8_t *data, uint32_t size, GsPacketFn fn) {
        {
            std::unique_lock lock(mutex);
            completed.wait(lock, [&] { return submitted - retired.load(std::memory_order_acquire) < capacity; });
            if (failure) std::rethrow_exception(failure);
            GsJob &job = slots[submitted++ % capacity];
            job.isPacket = true;
            job.size = size;
            if (job.bytes.size() < size) job.bytes.resize(size);
            if (size) std::memcpy(job.bytes.data(), data, size);
            job.packetFn = std::move(fn);
        }
        ready.notify_one();
    }
    void pushCallback(GsCallback cb) {
        {
            std::unique_lock lock(mutex);
            completed.wait(lock, [&] { return submitted - retired.load(std::memory_order_acquire) < capacity; });
            if (failure) std::rethrow_exception(failure);
            GsJob &job = slots[submitted++ % capacity];
            job.isPacket = false;
            job.size = 0;
            job.callback = std::move(cb);
        }
        ready.notify_one();
    }
    void drain() {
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
bool gsActive() { return !consumingGs && bool(gsQueue); }
bool onWorker() { return consuming; }
bool onGsWorker() { return consumingGs; }
bool isolatedVu() { return isolatedContext; }
void noteGifPacket(bool nativePacked) {
    if (consuming) emittedGif = true;
    else if (nativePacked) gifBatches.fetch_add(1, std::memory_order_release);
}
uint64_t completedGifBatches() { return gifBatches.load(std::memory_order_acquire); }
void takePerfUs(uint64_t &vifUs, uint64_t &gsUs) {
    vifUs = vifBusyUs.exchange(0, std::memory_order_relaxed);
    gsUs = gsBusyUs.exchange(0, std::memory_order_relaxed);
}
void submit(Command command, Buffer buffer, bool isolated) {
    queue->push({std::move(command), std::move(buffer), isolated});
    pending = true;
}
void submitGsPacket(const uint8_t *data, uint32_t size, GsPacketFn fn) {
    gsQueue->pushPacket(data, size, std::move(fn));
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
    if (pending) {
        queue->drain();
        if (gsQueue) gsQueue->drain();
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
