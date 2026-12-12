"""Check the generated VU wait logic against a cycle-at-a-time event model."""
import subprocess
import tempfile
from pathlib import Path

from vu1_recomp import deadline_lambda, emit_program_lambda


def main():
    program = emit_program_lambda([], fused=True)
    waits = program[program.index("auto stallUntil ="):program.index("auto writeClip =")]
    source = r"""
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <random>
struct Vu1PipelineMasks {
    std::array<uint8_t, 4> due{};
    unsigned vi, efu;
    bool operator==(const Vu1PipelineMasks &) const = default;
};
struct VU1Interpreter {
    struct Scalar {
        bool valid;
        uint64_t readyCycle;
        bool operator==(const Scalar &) const = default;
    } m_fdiv, m_efu[2];
    struct Kick {
        unsigned active;
        bool operator==(const Kick &) const = default;
    } m_xgkick;
    uint64_t m_cycle, hash;
    Vu1PipelineMasks masks;
    bool operator==(const VU1Interpreter &) const = default;

    uint64_t deadline() {
""" + "\n".join(deadline_lambda(efu_deadlines=True)) + r"""
        return nextDeadline(this, masks, m_cycle);
    }
    void step() {
        auto &slot = masks.due[m_cycle & 3];
        unsigned event = slot;
        slot = 0;
        if (masks.vi) { --masks.vi; event |= 8; }
        if (m_xgkick.active) { --m_xgkick.active; event |= 16; }
        if (m_fdiv.valid && m_fdiv.readyCycle <= m_cycle) {
            m_fdiv.valid = false;
            event |= 32;
        }
        for (int i = 0; i < 2; ++i)
            if ((masks.efu & (1u << i)) && m_efu[i].readyCycle <= m_cycle) {
                masks.efu &= ~(1u << i);
                event |= 64u << i;
            }
        if (event) hash = hash * 257 + event + 256 * m_cycle;
    }
    bool wait(bool efu, uint64_t target) {
        uint64_t clock = m_cycle;
        uint64_t nextEvent = deadline();
        auto advanceSlow = [](VU1Interpreter *vu, Vu1PipelineMasks &) {
            vu->step();
            return vu->deadline();
        };
""" + waits + r"""
        if (efu) stallEfu(clock);
        else stallUntil(clock, target);
        return clock == m_cycle && nextEvent == deadline();
    }
};
int main() {
    std::mt19937 rng(154);
    for (unsigned i = 0; i < 200000; ++i) {
        VU1Interpreter ref{};
        const uint64_t base = ref.m_cycle = rng();
        for (auto &slot : ref.masks.due) slot = rng() % 8;
        ref.masks.vi = rng() % 5;
        ref.masks.efu = rng() % 4;
        ref.m_xgkick.active = rng() % 7;
        ref.m_fdiv = {bool(rng() & 1), base + 1 + rng() % 13};
        for (auto &q : ref.m_efu) q.readyCycle = base + 1 + rng() % 54;
        auto test = ref;
        const bool efu = (i & 1) != 0;
        const uint64_t target = base + rng() % 60;
        while (efu ? ref.masks.efu != 0 : ref.m_cycle < target) {
            ++ref.m_cycle;
            ref.step();
        }
        if (!test.wait(efu, target) || !(test == ref)) return 1;
    }
    std::puts("200000 VU waits matched");
}
"""
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "deadline"
        subprocess.run(["clang++", "-std=c++20", "-O2", "-x", "c++", "-", "-o", exe],
                       input=source, text=True, check=True)
        subprocess.run([exe], check=True, timeout=15)


if __name__ == "__main__":
    main()
