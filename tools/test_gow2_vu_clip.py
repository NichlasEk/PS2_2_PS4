"""Compare generated CLIP and FCSET to the scalar implementation without a disc."""
from pathlib import Path
import subprocess
import tempfile

from vu1_recomp import CLIP_LAMBDAS, emit_program_lambda


def main():
    original = emit_program_lambda([], fused=False)
    scalar = original[original.index('auto execClipInline ='):original.index('auto stallXgkick =')]
    code = r"""
#include <algorithm>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <random>
#include <smmintrin.h>

struct Masks {
    unsigned bits = 0;
    unsigned flagSlot(uint64_t c) { bits |= 1u << (c & 3); return c & 3; }
};

int main() {
    std::mt19937 rng(400);
    constexpr uint32_t edges[] = {0, 1, 0x7fffff, 0x800000, 0x3f800000,
                                  0x7f7fffff, 0x7f800000, 0x7fc00000, 0x7fffffff};
    uint32_t reference = 0, m_workingClip = 0;
    struct Slot { uint32_t clip; bool writesClip; } m_flagPipeline[4]{};
    Masks masks;
    uint64_t nextEvent;
    auto queueClip = [&](uint32_t flags) { reference = ((reference << 6) | flags) & 0xffffffu; };
""" + scalar + CLIP_LAMBDAS + r"""
    for (unsigned i = 0; i < 500000; i++) {
        const uint64_t clock = (1ull << 34) + i;
        nextEvent = clock + (i % 9);
        const auto expected = std::min(nextEvent, clock + 4);
        masks.bits = 0;
        for (auto &slot : m_flagPipeline) slot = {};
        if (i % 13 == 0) {
            reference = rng() & 0xffffff;
            writeClip(reference, clock);
        } else {
            auto value = [&]() {
                uint32_t bits = i & 1 ? rng() : edges[rng() % 9] | (rng() & 0x80000000u);
                return std::bit_cast<float>(bits);
            };
            float v[] = {value(), value(), value(), value()};
            float w = i % 3 ? value() : v[3];
            execClipInline(v, w);
            issueClip(v, w, clock);
        }
        const unsigned s = clock & 3;
        if (nextEvent != expected || masks.bits != (1u << s) || reference != m_workingClip ||
            !m_flagPipeline[s].writesClip || m_flagPipeline[s].clip != reference) {
            std::fprintf(stderr, "CLIP mismatch at %u\n", i);
            return 1;
        }
    }
    std::puts("500000 CLIP/FCSET results and deadlines matched");
}
"""
    with tempfile.TemporaryDirectory() as tmp:
        binary = Path(tmp) / 'clip'
        subprocess.run(['clang++', '-std=c++20', '-O3', '-march=native',
                        '-x', 'c++', '-', '-o', binary], input=code, text=True, check=True)
        subprocess.run([binary], check=True)


if __name__ == '__main__':
    main()
