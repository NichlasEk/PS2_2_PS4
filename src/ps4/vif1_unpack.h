#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <smmintrin.h>

// VIF1 masked mode-0 V2-32 and V3-32 with contiguous destination cycles.
// The caller has validated the complete source payload. V3 reads exactly 12 bytes.
template <unsigned Components>
static inline void unpackMasked32(uint8_t *ram, uint32_t address, const uint8_t *source,
                                  uint32_t count, uint32_t wl, uint32_t mask,
                                  const uint32_t (&row)[4], const uint32_t (&col)[4]) {
    static_assert(Components == 2 || Components == 3);
    struct Masks { __m128i fromData, fromRam, constant; };
    Masks masks[4];
    for (unsigned cycle = 0; cycle < std::min({count, wl, 4u}); ++cycle) {
        uint32_t data[4], keep[4], value[4];
        for (unsigned lane = 0; lane < 4; ++lane) {
            unsigned select = (mask >> (8u * cycle + 2u * lane)) & 3u;
            data[lane] = -(select == 0 && lane < Components);
            keep[lane] = -(select == 3 || (select == 0 && lane >= Components));
            value[lane] = select == 1 ? row[lane] : select == 2 ? col[cycle] : 0u;
        }
        std::memcpy(&masks[cycle].fromData, data, 16);
        std::memcpy(&masks[cycle].fromRam, keep, 16);
        std::memcpy(&masks[cycle].constant, value, 16);
    }

    uint32_t cycle = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const Masks &m = masks[std::min(cycle, 3u)];
        __m128i input = _mm_loadl_epi64(reinterpret_cast<const __m128i *>(source));
        if constexpr (Components == 3) {
            int32_t z;
            std::memcpy(&z, source + 8, 4);
            input = _mm_insert_epi32(input, z, 2);
        }
        auto *dest = reinterpret_cast<__m128i *>(ram + ((address + i) & 1023u) * 16u);
        __m128i old = _mm_loadu_si128(dest);
        __m128i result = _mm_or_si128(_mm_and_si128(old, m.fromRam), m.constant);
        _mm_storeu_si128(dest, _mm_or_si128(result, _mm_and_si128(input, m.fromData)));
        source += Components * 4;
        if (++cycle == wl) cycle = 0;
    }
}
