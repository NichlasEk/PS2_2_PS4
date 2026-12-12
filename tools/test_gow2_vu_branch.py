"""Check the fused VI branch backup against the generated Linux interpreter."""
from pathlib import Path
import subprocess
import tempfile

from vu1_recomp import BRANCH_VI_LAMBDAS


def main():
    core = Path('build/gow2/linux/vu_recomp/vu_core.cpp').read_text()
    start = core.index('int32_t VU1Interpreter::readBranchVi')
    end = core.index('void VU1Interpreter::applyDest', start)
    reference = core[start:end].replace('VU1Interpreter::', '')
    source = r"""
#include <cstdint>
#include <cstdio>
struct State {
    struct { int32_t vi[16]{}; } m_state;
    bool m_viBranchBackupValid;
    uint8_t m_viBranchBackupReg;
    int32_t m_viBranchBackupValue;
""" + reference + r"""
    bool check(unsigned wr, const State &expected) {
        auto *vi = m_state.vi;
""" + BRANCH_VI_LAMBDAS + r"""
        recordViWriteForBranch(wr, vi[wr]);
        if (m_viBranchBackupValid != expected.m_viBranchBackupValid ||
            m_viBranchBackupReg != expected.m_viBranchBackupReg ||
            m_viBranchBackupValue != expected.m_viBranchBackupValue) return false;
        vi[wr] = 123456;
        for (unsigned rd = 0; rd < 16; ++rd)
            if (readBranchVi(rd) != expected.readBranchVi(rd)) return false;
        return true;
    }
};
int main() {
    for (unsigned i = 0; i < 512; ++i) {
        State ref{};
        ref.m_viBranchBackupReg = i & 15;
        ref.m_viBranchBackupValid = i & 16;
        ref.m_viBranchBackupValue = -100;
        for (int j = 0; j < 16; ++j) ref.m_state.vi[j] = 500 - j * 5000;
        State fast = ref;
        const unsigned wr = i >> 5;
        ref.recordViWriteForBranch(wr, ref.m_state.vi[wr]);
        ref.m_state.vi[wr] = 123456;
        if (!fast.check(wr, ref)) return 1;
    }
    std::puts("8192 VI branch reads matched");
}
"""
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / 'branch'
        subprocess.run(['clang++', '-std=c++20', '-O3', '-x', 'c++', '-', '-o', exe],
                       input=source, text=True, check=True)
        subprocess.run([exe], check=True)


if __name__ == '__main__':
    main()
