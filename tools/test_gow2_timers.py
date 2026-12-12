"""Differential test of the Linux timer loop against the runtime source."""
import subprocess
import tempfile
from pathlib import Path

from gow2_opt_runtime import optimize_ps2_memory


def between(text, first, last):
    start = text.index(first)
    return text[start:text.index(last, start)]


def loop(code, name, first):
    body = between(code[code.index("uint32_t PS2Memory::advanceEeTimers"):],
                   first, "    return interruptMask;")
    return "unsigned " + name + "(Timers &m_eeTimers, uint64_t eeCycles) {\n" + body + "    return interruptMask;\n}\n"


def main():
    root = Path(__file__).resolve().parents[1]
    src = root / "build/game-ps4/gen/GradiusPs2Memory.cpp"
    header = (root / "external/PS2Recomp/ps2xRuntime/include/runtime/ps2_memory.h").read_text()
    original = src.read_text()
    with tempfile.TemporaryDirectory() as tmp:
        optimized = Path(tmp) / "optimized.cpp"
        optimize_ps2_memory(src, optimized)
        code = """#include <array>
#include <cstdint>
#include <cstdio>
#include <random>
#define GOW2_WAYLAND
""" + between(header, "    struct EeTimer\n", "    std::array<EeTimer, 4>") + """
using Timers = std::array<EeTimer, 4>;
""" + between(original, "    constexpr uint32_t kEeTimerModeClksMask", "    inline bool decodeEeTimerRegister") + between(
            original, "    constexpr uint64_t ticksUntilMatch", "    struct DmaTagView")
        code += loop(original, "reference", "    uint32_t interruptMask = 0u;")
        code += loop(optimized.read_text(), "candidate", "    uint32_t interruptMask = 0u;")
        code += r"""
int main() {
    std::mt19937_64 random(446);
    Timers a{}, b{};
    for (unsigned i = 0; i < 1000000; ++i) {
        if (i % 16 == 0) {
            for (auto &t : a) {
                t.mode = random() & 4095;
                t.count = random() & 65535;
                t.compare = random() & 65535;
                t.clockRemainder = random() % kEeClockHz;
            }
            if (i & 16) {
                a[0].mode = 0x82;
                a[1].mode = 0x83;
                a[2].mode = a[3].mode = 0;
                a[0].count = 65535;
                a[0].clockRemainder = kEeClockHz - 8 * kEeTimerClockHz[2] - ((i >> 5) & 1);
            }
            b = a;
        }
        const uint64_t cycles = (i % 8 != 7) ? 8 : 1 + (random() % (2 * kEeClockHz));
        if (reference(a, cycles) != candidate(b, cycles)) return 1;
        for (int j = 0; j < 4; ++j) {
            if (a[j].mode != b[j].mode || a[j].count != b[j].count ||
                a[j].clockRemainder != b[j].clockRemainder) {
                std::fprintf(stderr, "Mismatch at step %u timer %d\n", i, j);
                return 1;
            }
        }
    }
    puts("1000000 timer steps matched");
}
"""
        exe = Path(tmp) / "test"
        subprocess.run(["c++", "-std=c++20", "-O3", "-x", "c++", "-", "-o", exe],
                       input=code, text=True, check=True)
        subprocess.run([exe], check=True)


if __name__ == "__main__":
    main()
