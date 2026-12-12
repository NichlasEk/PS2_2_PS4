#pragma once
#ifndef __ORBIS__
#include "native/parallel_gs.h"
#endif
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>

// Vulkan consumes the raw GIF stream. A packet containing only packed
// vertex attributes need not also produce CPU batches for its empty Submit.
// Preserve the frontend path for transfers, A+D writes and unknown tags.
static bool gow2_prepare_packet(const uint8_t *&data, uint32_t size) {
#ifdef __ORBIS__
    constexpr bool guard = true;
    // Both entry points hold the single GS instance's state lock.
    static std::vector<uint8_t> filtered;
#else
    // Channel 8 supplies the missing transforms on Linux. Keep valid large triangles.
    constexpr bool guard = false;
    static thread_local std::vector<uint8_t> filtered;
#endif
    bool changed = false, vertices_only = true;
    uint32_t pos = 0;
    while (size - pos >= 16) {
        uint64_t tag, regs;
        std::memcpy(&tag, data + pos, 8);
        std::memcpy(&regs, data + pos + 8, 8);
        pos += 16;
        const unsigned loops = tag & 0x7fff, fmt = (tag >> 58) & 3;
        const unsigned n = (tag >> 60) ? unsigned(tag >> 60) : 16;
        const unsigned bytes = fmt == 1 ? ((loops * n * 8 + 15) & ~15u)
                                        : loops * (fmt ? 1 : n) * 16;
        if (bytes > size - pos) {
            vertices_only = false;
            break;
        }
        const bool strip = !fmt && (tag & (1ull << 46)) && ((tag >> 47) & 7) == 4;
        const bool four = n == 4 && (regs & 0xffff) == 0x51f2;
        vertices_only &= strip && (four || (n == 3 && (regs & 0xfff) == 0x512));
        // Rhodes workaround for stretched ST/NOP/RGBAQ/XYZ2 strips.
        // Set ADC on a discontinuity, keeping the vertex in the strip.
        // This heuristic can suppress legitimate large triangles too.
        if (guard && strip && four) {
            int x[3]{}, y[3]{};
            for (unsigned j = 0; j < loops; ++j) {
                unsigned p = pos + j * 64 + 48;
                uint64_t xy;
                std::memcpy(&xy, data + p, 8);
                x[j % 3] = xy & 65535;
                y[j % 3] = (xy >> 32) & 65535;
                if (j < 2 || (data[p + 13] & 128)) continue;
                constexpr int span = 128 * 16;
                if (std::max({x[0],x[1],x[2]}) - std::min({x[0],x[1],x[2]}) <= span &&
                    std::max({y[0],y[1],y[2]}) - std::min({y[0],y[1],y[2]}) <= span) continue;
                if (!changed) {
                    filtered.assign(data, data + size);
                    changed = true;
                }
                filtered[p + 13] |= 128;
            }
        }
        pos += bytes;
    }
    if (changed) data = filtered.data();
    return vertices_only && pos == size;
}

#ifndef __ORBIS__
static bool gow2_vulkan_packet(GradiusGifBackend &gpu, const uint8_t *data, uint32_t size) {
    const bool vertices = gow2_prepare_packet(data, size);
    gpu.packet(data, size);
    return vertices;
}
#endif
