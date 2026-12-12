"""Compare generated MAC and status flags without a disc or any captured data."""
import subprocess
import tempfile
from pathlib import Path

from vu1_recomp import emit_program_lambda


def flags(name, fused):
    code = emit_program_lambda([], fused=fused)
    start = code.index("{", code.index("auto updateFlagsSse =")) + 1
    end = code.index("if (directFlag)", start)
    return (f"unsigned {name}(__m128 v, uint8_t dest) {{\n" + code[start:end]
            + "return mac | (status << 16);\n}\n")


def main():
    source = """
#include <smmintrin.h>
#include <cstdint>
#include <cstring>
#include <random>
#include <cstdio>
""" + flags("scalar", False) + flags("parallel", True) + r"""
int main() {
    std::mt19937 gen(123);
    const uint32_t edge[] = {
        0, 0x80000000, 1, 0x80000001, 0x7fffff, 0x807fffff,
        0x00800000, 0x80800000, 0x7f800000, 0xff800000, 0x7fc00000, 0xffffffff
    };
    _mm_setcsr(_mm_getcsr() | 0x8040u);
    for (int i = 0; i < 100000; ++i) {
        uint32_t x[4];
        for (auto &b : x) b = (i % 2) ? gen() : edge[gen() % 12];
        __m128 v;
        std::memcpy(&v, x, sizeof(v));
        for (int m = 0; m < 16; ++m) {
            if (scalar(v, m) != parallel(v, m)) {
                std::fprintf(stderr, "Mismatch at vector %d mask %d\n", i, m);
                return 1;
            }
        }
    }
    puts("1600000 flag comparisons matched");
}
"""
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "flags"
        subprocess.run(["clang++", "-O2", "-msse4.1", "-x", "c++", "-", "-o", exe],
                       input=source, text=True, check=True)
        subprocess.run([exe], check=True)


if __name__ == "__main__":
    main()
