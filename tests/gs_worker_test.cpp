#include "native/gs_worker.h"
#include <array>
#include <cassert>
#include <chrono>
#include <stdexcept>

int main() {
    using namespace std::chrono_literals;
    std::array<unsigned, 4> counts{};
    {
        GradiusGsWorker worker;
        std::promise<void> release, started;
        auto gate = release.get_future();
        worker.push([&] {
            started.set_value();
            gate.wait();
        });
        started.get_future().wait();
        // Fill the byte limit behind a stalled consumer, then contend for space.
        worker.push([] {}, 8 * 1024 * 1024);
        std::array<std::future<void>, 4> writers;
        for (unsigned i = 0; i < writers.size(); ++i) {
            writers[i] = std::async(std::launch::async, [&, i] {
                for (unsigned n = 0; n < 10000; ++n) {
                    worker.push([&, i, n] {
                        assert(counts[i] == n);
                        ++counts[i];
                    }, 1u << (i * 6));
                }
            });
        }
        for (auto &writer : writers)
            assert(writer.wait_for(1ms) == std::future_status::timeout);
        release.set_value();
        for (auto &writer : writers) writer.get();
        worker.sync([] {});
        for (auto n : counts) assert(n == 10000);
        for (unsigned n = 0; n < 256; ++n) {
            const auto result = worker.sync([n] { return n; });
            assert(result == n);
        }
        worker.push([&] { ++counts[0]; });
    }
    assert(counts[0] == 10001);
    GradiusGsWorker worker;
    worker.push([] { throw std::runtime_error("worker error"); });
    try {
        worker.sync([] {});
        worker.sync([] {});
        assert(false);
    } catch (const std::runtime_error &) {}
}
