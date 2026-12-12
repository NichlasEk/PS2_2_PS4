#pragma once
#include <cstdint>
#include <cstring>

// The EE builds a contiguous list of CNT payloads and an END tag in SPR.
// Validate the entire list before publishing any pose data to main memory.
template<class Copy>
bool gow2_spr_chain(const uint8_t *spr, uint32_t start, uint32_t ramSize, Copy copy,
                    uint32_t &next, uint32_t &madr, uint32_t &tagBits) {
    constexpr uint32_t size = 16384;
    if (!spr || start >= size || (start & 15)) return false;
    for (unsigned pass = 0; pass < 2; ++pass) {
        uint32_t pos = start;
        for (;;) {
            if (pos == size) return false;
            uint64_t tag;
            std::memcpy(&tag, spr + pos, sizeof(tag));
            pos += 16;
            const unsigned id = (tag >> 28) & 7;
            const uint32_t bytes = (tag & 65535) * 16;
            const uint32_t dest = tag >> 32;
            if ((id != 1 && id != 7) || bytes > size - pos ||
                (bytes && ((dest & 15) || dest >= ramSize || bytes > ramSize - dest)))
                return false;
            if (pass && bytes) copy(dest, spr + pos, bytes);
            pos += bytes;
            if (id == 7) {
                if (pass) {
                    next = pos & (size - 1);
                    madr = dest + bytes;
                    tagBits = uint32_t(tag) & 0xffff0000u;
                }
                break;
            }
        }
    }
    return true;
}
