#pragma once
#include <cstdint>
#include <cstdio>
#include <cstdlib>

// The trace owns VU1 code/data and consumes PATH1 packets in submission order.
void replay_packet(const uint8_t *data, uint32_t bytes);
enum class GifPathId { Path1 };
class GS {
public:
    void processGIFPacket(const uint8_t *p, uint32_t n) { replay_packet(p, n); }
};
class PS2Memory {
public:
    uint8_t *code = nullptr;
    uint64_t generation = 0;
    uint8_t *getVU1Code() const { return code; }
    uint8_t *getVU0Code() const { return nullptr; }
    uint64_t getVU1CodeGeneration() const { return generation; }
    uint64_t getVU0CodeGeneration() const { return 0; }
    void submitGifPacket(GifPathId, const uint8_t *p, uint32_t n) { replay_packet(p, n); }
};
#define RUNTIME_ERROR(message) do { std::fprintf(stderr, "Reserved VU instruction in replay\n"); std::abort(); } while (0)
