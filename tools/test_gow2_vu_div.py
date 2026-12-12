"""Compare the fused scalar path against the Linux interpreter after a build."""
from pathlib import Path
import subprocess
import tempfile

from vu1_recomp import DIV_LAMBDA, normalized_immediate


def main():
    directory = Path('build/gow2/linux/vu_recomp')
    core = (directory / 'vu_core.cpp').read_text()
    lower = (directory / 'ps2_vu1_lower.cpp').read_text()
    normalize = core[core.index('float VU1Interpreter::normalizeOperand'):
                     core.index('uint32_t VU1Interpreter::microAddressMask')]
    queue = core[core.index('void VU1Interpreter::queueQ'):]
    queue = queue[:queue.index('\n}') + 2]
    div = lower[lower.index('case 0x38: // DIV'):lower.index('case 0x39: // SQRT')]
    edges = [0, 1, 0x007fffff, 0x00800000, 0x3f800000, 0x7f7fffff,
             0x7f800000, 0x7fc00000, 0x7fffffff]
    edges += [v | 0x80000000 for v in edges]
    source = r"""
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <random>
#include <xmmintrin.h>
struct Test {
    struct Result {
        bool valid;
        uint64_t readyCycle;
        float value;
        uint32_t statusDi;
    } m_fdiv;
    struct { float vf[2][4]; } m_state{};
    uint64_t m_cycle;
""" + (normalize + queue).replace('VU1Interpreter::', '') + r"""
    void reference(uint32_t instr) {
        const unsigned vfS = 0, vfT = 1;
        switch (0x38) {
""" + div + r"""
        }
    }
    bool check(uint32_t n, uint32_t d, unsigned i) {
        m_cycle = (1ull << 34) + i;
        m_state.vf[0][0] = std::bit_cast<float>(n);
        m_state.vf[1][0] = std::bit_cast<float>(d);
        reference(0);
        const auto expected = m_fdiv;
        m_fdiv = {};
        uint64_t nextEvent = m_cycle + i % 16;
        const auto deadline = std::min(nextEvent, expected.readyCycle);
""" + DIV_LAMBDA + r"""
        issueDiv(m_state.vf[0][0], m_state.vf[1][0], m_cycle);
        return m_fdiv.valid && m_fdiv.readyCycle == expected.readyCycle &&
               m_fdiv.statusDi == expected.statusDi && nextEvent == deadline &&
               std::bit_cast<uint32_t>(m_fdiv.value) == std::bit_cast<uint32_t>(expected.value);
    }
};
int main(){
    Test t{};
    std::mt19937 rng(123);
    const uint32_t edges[] = {""" + ','.join(map(hex, edges)) + r"""};
    const uint32_t expected[] = {""" + ','.join(hex(normalized_immediate(n)) for n in edges) + r"""};
    unsigned i = 0;
    for (unsigned mode : {0u, 0x8040u}) {
        _mm_setcsr((_mm_getcsr() & ~0x8040u) | mode);
        for (unsigned j = 0; j < std::size(edges); ++j) {
            if (std::bit_cast<uint32_t>(t.normalizeOperand(std::bit_cast<float>(edges[j]))) != expected[j])
                return 1;
            for (auto d : edges)
                if (!t.check(edges[j], d, i++)) return 2;
        }
        for (unsigned k = 0; k < 500000; ++k)
            if (!t.check(rng(), rng(), i++)) return 3;
    }
    std::printf("%u DIV results and deadlines matched\n", i);
}
"""
    with tempfile.TemporaryDirectory() as tmp:
        binary = Path(tmp) / 'div'
        subprocess.run(['clang++', '-std=c++20', '-O3', '-march=native',
                        '-ffp-contract=off', '-x', 'c++', '-', '-o', binary],
                       input=source, text=True, check=True)
        subprocess.run([binary], check=True)


if __name__ == '__main__':
    main()
