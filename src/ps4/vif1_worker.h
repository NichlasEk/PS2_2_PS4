#pragma once

#include <cstdint>
#include <functional>
#include <vector>
#include <utility>

namespace GradiusGraphics {
using Buffer = std::vector<uint8_t>;
using Command = std::function<void(Buffer &)>;
using GsPacketFn = std::function<void(const uint8_t *, uint32_t)>;
using GsCallback = std::function<void()>;

// Pipeline across PS4 Jaguar cores (strict FIFO order, zero data races):
//   Core 1 (EE)          -> submit()        -> Core 2 (VIF1/VU1 worker)
//   Core 2 (VIF1/VU1)    -> submitGsPacket() -> Core 3 (GS frontend worker, batched!)
//   Core 3 (GS frontend) -> Submit()        -> Core 4 (GS raster bin/flush worker)
//   Core 0 (Game:Main)   -> Present()       -> Scanout & VSync flip
void start();
bool active();
bool gsActive();
bool hasPending();
bool onWorker();
bool onGsWorker();
bool isolatedVu();
void noteGifPacket(bool nativePacked = false);
uint64_t completedGifBatches();
void takePerfUs(uint64_t &vifUs, uint64_t &gsUs, uint64_t &eeWaitUs);
bool canQueueVu();
void setGsPacketHandler(GsPacketFn fn);
void submit(Command command, Buffer buffer = {}, bool isolated = false);
void submitGsPacket(const uint8_t *data, uint32_t size);
void flushGsPackets();
void submitGs(GsCallback cb);
void waitGs();
void wait();
void finish();
Buffer takeBuffer();

inline void runAndWait(Command command) {
    submit(std::move(command));
    wait();
}
}
