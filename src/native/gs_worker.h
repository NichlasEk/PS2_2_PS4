#pragma once
#include <condition_variable>
#include <deque>
#include <exception>
#include <functional>
#include <future>
#include <mutex>
#include <memory>
#include <type_traits>
#include <thread>

// Keep Vulkan queue submission and command buffers on one host thread.
// Backpressure bounds the copied GIF payloads when the guest outruns the GPU.
class GradiusGsWorker {
    struct Job {
        std::function<void()> call;
        size_t bytes;
    };
    std::mutex mutex;
    std::condition_variable changed;
    std::deque<Job> jobs;
    size_t buffered = 0;
    bool stopping = false;
    std::exception_ptr failure;
    std::thread thread;
    void run() {
        for (;;) {
            std::unique_lock lock(mutex);
            changed.wait(lock, [&] { return stopping || !jobs.empty(); });
            if (jobs.empty())
                return;
            auto job = std::move(jobs.front());
            jobs.pop_front();
            buffered -= job.bytes;
            lock.unlock();
            changed.notify_all();
            try {
                job.call();
            } catch (...) {
                std::lock_guard guard(mutex);
                if (!failure)
                    failure = std::current_exception();
            }
        }
    }

  public:
    GradiusGsWorker() : thread([this] { run(); }) {}
    ~GradiusGsWorker() {
        {
            std::lock_guard lock(mutex);
            stopping = true;
        }
        changed.notify_all();
        thread.join();
    }
    void push(std::function<void()> call, size_t bytes = 0) {
        std::unique_lock lock(mutex);
        changed.wait(lock, [&] {
            return jobs.empty() || (jobs.size() < 2048 && buffered + bytes <= 8 * 1024 * 1024);
        });
        if (failure)
            std::rethrow_exception(failure);
        buffered += bytes;
        jobs.push_back({std::move(call), bytes});
        lock.unlock();
        changed.notify_all();
    }
    template <class F> auto sync(F call) {
        auto task = std::make_shared<std::packaged_task<std::invoke_result_t<F>()>>(std::move(call));
        auto result = task->get_future();
        push([task] { (*task)(); });
        return result.get();
    }
};
