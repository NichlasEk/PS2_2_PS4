#pragma once

#include <cstdint>
#include <functional>
#include <vector>
#include <utility>

namespace GradiusGraphics {
using Buffer = std::vector<uint8_t>;
using Command = std::function<void(Buffer &)>;

// The EE produces all jobs. The graphics thread may call back into the same
// memory helpers while consuming a job, so wait() is a no-op on that thread.
void start();
bool active();
bool hasPending();
bool onWorker();
bool isolatedVu();
void noteGifPacket(bool nativePacked = false);
uint64_t completedGifBatches();
bool canQueueVu();
void submit(Command command, Buffer buffer = {}, bool isolated = false);
void wait();
void finish();
Buffer takeBuffer();

inline void runAndWait(Command command) {
    submit(std::move(command));
    wait();
}
}
