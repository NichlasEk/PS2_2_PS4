"""Compare the generated Linux event path to full pipeline retirement."""
from pathlib import Path
import subprocess
import tempfile

from vu1_recomp import deadline_lambda


def main():
    root = Path('build/gow2/linux/vu_recomp')
    core = (root / 'vu_core.cpp').read_text()
    shared = (root / 'vu1_recomp_shared.h').read_text().removeprefix('#pragma once')
    header = (root / 'runtime/ps2_vu1.h').read_text().replace('private:', 'public:')
    start = core.index('__attribute__((always_inline)) void VU1Interpreter::commitReadyPipelines')
    end = core.index('void VU1Interpreter::progressXgkick()', start)
    fast = core[core.index('uint64_t VU1Interpreter::retireEvents'):]
    assert 'auto uncommon' in fast
    source = ('#include <algorithm>\n#include <cstdio>\n#include <random>\n' +
              shared.replace('#include "runtime/ps2_vu1.h"', header) +
              core[start:end] + fast + r"""
VU1Interpreter::VU1Interpreter(Unit u) : m_unit(u), m_state{} {}
// Check when the transfer is advanced. Packet bytes are covered by replay.
void VU1Interpreter::progressXgkick() { ++m_xgkick.cycleCredit; }
int main() {
    using VU = VU1Interpreter;
    static_assert(std::is_trivially_copyable_v<VU>);
    static VU ref, fast;
    std::mt19937 rng(789);
""" + '\n'.join(deadline_lambda(efu_deadlines=True)) + r"""
    for (unsigned i = 0; i < 100000; ++i) {
        Vu1PipelineMasks m{};
        const uint64_t now = ref.m_cycle = (1ull << 34) + i;
        for (auto &slot : m.due) slot = rng() & 7;
        unsigned s = now & 3;
        m.due[s] = (i >> 2) & 7;
        auto &f = ref.m_flagPipeline[s];
        f.mac = rng(); f.status = rng(); f.clip = rng(); f.extraSticky = rng() & 15;
        f.writesMac = rng() & 1; f.writesStatus = rng() & 1;
        f.writesSticky = rng() & 1; f.writesClip = rng() & 1;
        for (auto &pending : m.pendingVf) pending = rng();
        for (auto &write : ref.m_vfWritePipeline) {
            write.reg = rng() % 32;
            for (float &v : write.value) v = float(rng());
        }
        m.vi = i & 32 ? rng() & 255 : 0;
        for (auto &write : ref.m_viWritePipeline) {
            write.reg = rng() % 16;
            write.readyCycle = now + (rng() & 1);
            write.value = rng();
        }
        ref.m_xgkick.active = i & 64;
        ref.m_fdiv.valid = i & 128;
        ref.m_fdiv.readyCycle = now + (rng() & 1);
        ref.m_fdiv.value = float(i);
        m.efu = i & 256 ? rng() & 3 : 0;
        for (auto &e : ref.m_efu) {
            e.readyCycle = now + (rng() % 5);
            e.value = float(rng());
        }
        Vu1PipelineMasks candidate = m;
        std::memcpy(&fast, &ref, sizeof(ref));
        ref.commitReadyPipelines(m);
        if (ref.m_xgkick.active) ref.progressXgkick();
        const auto expected = nextDeadline(&ref, m, now);
        const auto actual = fast.retireEvents(candidate);
        if (actual != expected || std::memcmp(&ref, &fast, sizeof(ref)) ||
            candidate.pendingVf != m.pendingVf || candidate.due != m.due ||
            candidate.efu != m.efu || candidate.vi != m.vi) {
            std::fprintf(stderr, "Mismatch at case %u\n", i);
            return 1;
        }
    }
    std::puts("100000 pipeline states and deadlines matched");
}
""")
    with tempfile.TemporaryDirectory() as tmp:
        binary = Path(tmp) / 'retire'
        subprocess.run(['clang++', '-std=c++20', '-O3', '-march=native',
                        '-x', 'c++', '-', '-o', binary], input=source, text=True, check=True)
        subprocess.run([binary], check=True)


if __name__ == '__main__':
    main()
