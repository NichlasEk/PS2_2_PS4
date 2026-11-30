#include "vif1_worker.h"

#include <array>
#include <atomic>
#include <condition_variable>
#include <exception>
#include <memory>
#include <mutex>
#include <thread>

namespace GradiusGraphics {
namespace {
thread_local bool consuming = false;
thread_local bool isolatedContext = false;
thread_local bool emittedGif = false;
std::atomic<uint64_t> gifBatches{0};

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
            try {
                isolatedContext = job.isolated;
                if (!skip) job.command(job.buffer);
            } catch (...) {
                error = std::current_exception();
            }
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

// Only the EE creates, waits on or destroys this queue. Thread creation
// precedes the first submitted command, and shutdown joins the thread.
std::unique_ptr<Queue> queue;
bool pending = false;
}

void start() { queue = std::make_unique<Queue>(); }
bool hasPending() { return !consuming && pending; }
bool active() { return consuming || bool(queue); }
bool onWorker() { return consuming; }
bool isolatedVu() { return isolatedContext; }
void noteGifPacket(bool nativePacked) {
    if (consuming) emittedGif = true;
    else if (nativePacked) gifBatches.fetch_add(1, std::memory_order_release);
}
uint64_t completedGifBatches() { return gifBatches.load(std::memory_order_acquire); }
void submit(Command command, Buffer buffer, bool isolated) {
    queue->push({std::move(command), std::move(buffer), isolated});
    pending = true;
}
void wait() {
    if (!consuming && pending) {
        queue->drain();
        pending = false;
    }
}
void finish() {
    if (!queue) return;
    try {
        wait();
    } catch (...) {
        pending = false;
        queue.reset();
        throw;
    }
    queue.reset();
}
Buffer takeBuffer() { return queue ? queue->take() : Buffer{}; }
}
