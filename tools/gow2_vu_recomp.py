"""Generate parallel-compilable static SSE4.1 VU1 microprograms for God of War II.

Uses tools/vu1_recomp.py to statically compile:
  1. Full 16 KiB VU1 microcode images from --capture (100% recompiled).
  2. Unique 10 KiB base images (0x0000..0x27FF) from --capture and --base-capture.
  3. Unique 256-byte overlay banks (24 banks covering 0x2800..0x3FFF) from --capture
     and --base-capture, enabling full-speed SSE4.1 execution across arbitrary
     combinations of GoW2's dynamic shader overlays without combinatorial explosion.
"""
import argparse
import shutil
import subprocess
from pathlib import Path

import vu1_recomp
import vu_native


BASE_SIZE = 0x2800
BANK_SIZE = 0x0100
NUM_BANKS = (0x4000 - BASE_SIZE) // BANK_SIZE  # 24 banks: 0x2800..0x3FFF
CHUNKS_PER_TU = 40

SHARED_HEADER = """#pragma once
#include "runtime/ps2_vu1.h"
#include <array>
#include <cstdint>
#include <cstring>
#include <smmintrin.h>

struct Vu1PipelineMasks
{
    const VU1Interpreter *owner = nullptr;
    std::array<uint8_t, 4> due{};
    std::array<uint16_t, 32> pendingVf{};
    bool hasFmacWork() const
    {
        return due[0] || due[1] || due[2] || due[3];
    }
    uint32_t efu = 0u;
    uint32_t vi = 0u;
    std::array<uint8_t, 2048> safeDirect{};

    unsigned flagSlot(uint64_t cycle)
    {
        const unsigned slot = cycle & 3u;
        due[slot] |= 1u;
        return slot;
    }
};

Vu1PipelineMasks &vuMasks(const VU1Interpreter *self);

template<typename Pipeline>
@VF_WRITE_INLINE@ float *reserveVfWrite(Vu1PipelineMasks &masks, Pipeline &pipeline,
                                                       uint64_t cycle, uint8_t reg, uint8_t laneMask)
{
    const unsigned slot = cycle & 3u;
    auto &due = masks.due[slot];
    const unsigned half = (due & 2u) != 0u;
    const unsigned idx = 2u * slot + half;
    due |= 2u << half;
    auto &write = pipeline[idx];
    write.reg = reg;
    auto &pending = masks.pendingVf[reg];
    pending = (pending & ~(laneMask * 0x1111u)) | (laneMask << (4u * slot));
    return write.value.data();
}
"""


def write_if_changed(path: Path, text: str) -> bool:
    if path.exists() and path.read_text() == text:
        return False
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text)
    return True


def collect_raw_images(captures: list[Path]) -> list[bytes]:
    images: list[bytes] = []
    files: list[Path] = []
    for cap in captures:
        if cap.is_dir():
            files.extend(sorted(cap.glob('*.vu1')))
            files.extend(sorted(cap.glob('*.trace')))
        elif cap.exists():
            files.append(cap)
    for path in files:
        raw = path.read_bytes()
        if len(raw) == 16384:
            images.append(raw)
        elif len(raw) >= vu1_recomp.SAMPLE_SIZE and len(raw) % vu1_recomp.SAMPLE_SIZE == 0:
            for start in range(0, len(raw), vu1_recomp.SAMPLE_SIZE):
                images.append(raw[start + vu1_recomp.CODE_OFF:start + vu1_recomp.CODE_OFF + 16384])
    return images


def emit_prog_fn(key: int, code: bytes, base_slot: int = 0, direct_jr: bool = True, fused: bool = False) -> str:
    pairs = vu1_recomp.analyze_program(code, base_slot=base_slot)
    body = vu1_recomp.emit_program_lambda([pairs], direct_jr=direct_jr, base_slot=base_slot, fused=fused)
    lines = body.splitlines()
    assert lines[0].startswith('    auto runRecompiled = [&](unsigned overlay)'), lines[0]
    assert lines[-1] == '    };', lines[-1]
    inner = '\n'.join(lines[1:-1])
    return (
        f'template <>\n'
        f'bool VU1Interpreter::runRecompiledProg<0x{key:016x}ull>(\n'
        '    uint8_t *vuData, uint32_t dataSize, GS &gs, PS2Memory *memory, uint32_t maxCycles, bool &programEnded)\n'
        '{\n'
        '    constexpr unsigned overlay = 1u;\n'
        '    (void)overlay;\n'
        f'{inner}\n'
        '}\n'
    )


def emit_tu(functions: list[str]) -> str:
    return (
        '#include "vu1_recomp_shared.h"\n'
        '#include <algorithm>\n'
        '#include <cmath>\n\n'
        + '\n'.join(functions)
    )


def bank_key(bank: int, h: int) -> int:
    # Distinct 64-bit template key per (bank, chunk_hash) so identical slices at
    # different base addresses never collide as template specializations.
    return (h ^ ((bank + 1) * 0x9e3779b97f4a7c15)) & 0xFFFFFFFFFFFFFFFF


def emit_dispatch_snippets(
    full_hashes: list[int],
    base_hashes: list[int],
    bank_hashes: list[list[int]],
) -> tuple[str, str, str]:
    all_keys = list(full_hashes) + list(base_hashes)
    for b, hs in enumerate(bank_hashes):
        all_keys.extend(bank_key(b, h) for h in hs)

    decls = [
        f'template <> bool VU1Interpreter::runRecompiledProg<0x{k:016x}ull>'
        '(uint8_t *, uint32_t, GS &, PS2Memory *, uint32_t, bool &);'
        for k in all_keys
    ]
    full_cases = [
        f'            case 0x{h:016x}ull: match = {idx}; break;'
        for idx, h in enumerate(full_hashes, 1)
    ]
    base_cases = [
        f'            case 0x{h:016x}ull: baseMatch = {idx}; break;'
        for idx, h in enumerate(base_hashes, 1)
    ]
    full_calls = [
        f'            case {idx}: if (runRecompiledProg<0x{h:016x}ull>(vuData, dataSize, gs, memory, maxCycles, programEnded)) goto finished; break;'
        for idx, h in enumerate(full_hashes, 1)
    ]
    base_calls = [
        f'            case {idx}: done = runRecompiledProg<0x{h:016x}ull>(vuData, dataSize, gs, memory, static_cast<uint32_t>(budgetEnd - m_cycle), programEnded); break;'
        for idx, h in enumerate(base_hashes, 1)
    ]

    bank_hash_code = []
    for b, hs in enumerate(bank_hashes):
        off = BASE_SIZE + b * BANK_SIZE
        if not full_hashes:
            bank_hash_code.append(f'            if (reuse && !std::memcmp(lastCode + {off}, vuCode + {off}, {BANK_SIZE})) bankMatch[{b}] = s_rcBankMatch[{b}]; else')
        bank_hash_code.append(f'            {{ uint64_t bh = 14695981039346656037ull;')
        bank_hash_code.append(f'              for (unsigned i = {off}u; i < {off + BANK_SIZE}u; ++i) {{ const uint8_t v = vuCode[i]; h = (h ^ v) * 1099511628211ull; bh = (bh ^ v) * 1099511628211ull; }}')
        if not full_hashes:
            bank_hash_code[-1] = bank_hash_code[-1].replace('h = (h ^ v) * 1099511628211ull; ', '')
        bank_hash_code.append(f'              switch (bh) {{')
        for idx, h in enumerate(hs, 1):
            bank_hash_code.append(f'              case 0x{h:016x}ull: bankMatch[{b}] = {idx}; break;')
        bank_hash_code.append(f'              }} }}')

    bank_dispatch_cases = []
    for b, hs in enumerate(bank_hashes):
        bank_dispatch_cases.append(f'                case {b}u: switch (rcBankMatch[{b}]) {{')
        for idx, h in enumerate(hs, 1):
            k = bank_key(b, h)
            bank_dispatch_cases.append(
                f'                    case {idx}: done = runRecompiledProg<0x{k:016x}ull>(vuData, dataSize, gs, memory, static_cast<uint32_t>(budgetEnd - m_cycle), programEnded); break;'
            )
        bank_dispatch_cases.append('                } break;')

    pre_loop = [
        '    int rcBaseMatch = 0;',
        f'    int rcBankMatch[{NUM_BANKS}] = {{}};',
        '    uint32_t rcSkipPc = ~0u;',
        '    if (m_unit == Unit::VU1 && canUseCache && codeSize == 16384u && !(m_state.pc & 7u)) {',
        '        static thread_local const VU1Interpreter *s_rcOwner = nullptr;',
        '        static thread_local uint64_t s_rcRev = 0u;',
        '        static thread_local int s_rcMatch = 0;',
        '        static thread_local int s_rcBaseMatch = 0;',
        f'        static thread_local int s_rcBankMatch[{NUM_BANKS}] = {{}};',
        '        const uint64_t rcRev = gradiusCodeRevision.load(std::memory_order_relaxed);',
        '        if (s_rcOwner != this || s_rcRev != rcRev) {',
        '            uint64_t h = 14695981039346656037ull;',
        '            int match = 0;',
        '            int baseMatch = 0;',
        f'            int bankMatch[{NUM_BANKS}] = {{}};',
        *([] if full_hashes else [
            '            static thread_local uint8_t lastCode[16384];',
            '            const bool reuse = s_rcOwner == this;',
            f'            if (reuse && !std::memcmp(lastCode, vuCode, {BASE_SIZE})) baseMatch = s_rcBaseMatch; else {{',
        ]),
        f'            for (unsigned i = 0; i < {BASE_SIZE}u; ++i) h = (h ^ vuCode[i]) * 1099511628211ull;',
        '            switch (h) {',
        *base_cases,
        '            }',
        *([] if full_hashes else ['            }']),
        *bank_hash_code,
        *([] if full_hashes else ['            std::memcpy(lastCode, vuCode, sizeof(lastCode));']),
        '            switch (h) {',
        *full_cases,
        '            }',
        '            s_rcOwner = this; s_rcRev = rcRev; s_rcMatch = match; s_rcBaseMatch = baseMatch;',
        f'            for (unsigned b = 0; b < {NUM_BANKS}u; ++b) s_rcBankMatch[b] = bankMatch[b];',
        '            bool anyMiss = (match == 0 && baseMatch == 0);',
        f'            for (unsigned b = 0; b < {NUM_BANKS}u && !anyMiss; ++b) if (match == 0 && bankMatch[b] == 0) anyMiss = true;',
        '            if (anyMiss) {',
        '                if (const char *dumpDir = std::getenv("GOW2_DUMP_VU1_DIR")) {',
        *([] if full_hashes else [
            '                    h = 14695981039346656037ull;',
            '                    for (unsigned i=0; i<16384; ++i) h = (h ^ vuCode[i]) * 1099511628211ull;',
        ]),
        '                    static uint64_t s_dumpedHashes[2048] = {};',
        '                    static unsigned s_dumpedCount = 0;',
        '                    bool seen = false;',
        '                    for (unsigned d = 0; d < s_dumpedCount; ++d) { if (s_dumpedHashes[d] == h) { seen = true; break; } }',
        '                    if (!seen && s_dumpedCount < 2048u) {',
        '                        s_dumpedHashes[s_dumpedCount++] = h;',
        '                        char path[512];',
        '                        std::snprintf(path, sizeof(path), "%s/vu1_miss_%016llx.vu1", dumpDir, (unsigned long long)h);',
        '                        if (FILE *out = std::fopen(path, "wb")) { std::fwrite(vuCode, 1, 16384u, out); std::fclose(out); }',
        '                    }',
        '                }',
        '            }',
        '        }',
        '        switch (s_rcMatch) {',
        *full_calls,
        '        }',
        '        rcBaseMatch = s_rcBaseMatch;',
        f'        for (unsigned b = 0; b < {NUM_BANKS}u; ++b) rcBankMatch[b] = s_rcBankMatch[b];',
        '    }',
    ]
    # An interpreted boundary branch or E-bit owns its delay slot.
    # Resume compiled code after the interpreter commits the target or halt.
    in_loop = [
        '        if (__builtin_expect(rcBaseMatch != 0 && !m_state.branchPending && !m_state.ebit && !m_state.haltAfterDelaySlot && m_state.pc != rcSkipPc && !(m_state.pc & 7u), 1)) {',
        '            const uint32_t entryPc = m_state.pc;',
        '            bool done = false;',
        '            bool ran = false;',
        f'            if (entryPc < {BASE_SIZE}u) {{',
        '                ran = true;',
        '                switch (rcBaseMatch) {',
        *base_calls,
        '                }',
        '            } else if (entryPc < 16384u) {',
        f'                const unsigned bank = (entryPc - {BASE_SIZE}u) / {BANK_SIZE}u;',
        '                if (rcBankMatch[bank] != 0) {',
        '                    ran = true;',
        '                    switch (bank) {',
        *bank_dispatch_cases,
        '                    }',
        '                }',
        '            }',
        '            if (done) goto finished;',
        '            if (ran) {',
        '                if (m_cycle >= budgetEnd || m_stopRequested) break;',
        '                if (m_state.pc != entryPc) { rcSkipPc = ~0u; continue; }',
        '                rcSkipPc = entryPc;',
        '            }',
        '        }',
        '        rcSkipPc = ~0u;',
    ]
    return '\n'.join(decls), '\n'.join(pre_loop) + '\n', '\n'.join(in_loop) + '\n'


def patch_gow2_efu_core(core: str) -> str:
    old_efu = '''    case 0x74:
    case 0x75:
    case 0x76:
    case 0x77:
    case 0x78:
    case 0x79:
    case 0x7A:
    case 0x7C:
    case 0x7D:'''
    new_efu = '''    case 0x74:
    case 0x75:
    case 0x76:
    case 0x79:
    case 0x78:
    case 0x7C:
    case 0x7A:
    case 0x7D:
    case 0x7E:'''
    assert old_efu in core, 'Expected EFU switch block not found in vu_core_fast.cpp'
    core = core.replace(old_efu, new_efu, 1)
    core = core.replace('        case 0x77:\n            usage.latency = 18u;', '        case 0x79:\n            usage.latency = 18u;', 1)
    core = core.replace('        case 0x7C:\n            usage.latency = 54u;', '        case 0x7D:\n            usage.latency = 54u;', 1)
    core = core.replace('        case 0x79:\n            usage.latency = 29u;', '        case 0x7C:\n            usage.latency = 29u;', 1)
    core = core.replace('        case 0x7D:\n            usage.latency = 44u;', '        case 0x7E:\n            usage.latency = 44u;', 1)
    return core


def lift_shared_masks(core: str) -> str:
    start = core.index('    struct Vu1PipelineMasks')
    end = core.index('    inline bool isUpperNop(uint32_t upper)')
    exported = (
        '    thread_local Vu1PipelineMasks g_vuMasks[4]{};\n'
        '}\n\n'
        'Vu1PipelineMasks &vuMasks(const VU1Interpreter *self)\n'
        '{\n'
        '    if (__builtin_expect(g_vuMasks[0].owner == self, 1))\n'
        '        return g_vuMasks[0];\n'
        '    for (int i = 1; i < 4; ++i)\n'
        '        if (g_vuMasks[i].owner == self) return g_vuMasks[i];\n'
        '    for (int i = 0; i < 4; ++i)\n'
        '        if (g_vuMasks[i].owner == nullptr) { g_vuMasks[i] = {}; g_vuMasks[i].owner = self; return g_vuMasks[i]; }\n'
        '    g_vuMasks[3] = {};\n'
        '    g_vuMasks[3].owner = self;\n'
        '    return g_vuMasks[3];\n'
        '}\n\n'
        'namespace\n'
        '{\n'
    )
    return '#include "vu1_recomp_shared.h"\n#include <cstdlib>\n' + core[:start] + exported + core[end:]


def fmac_only_body(core: str) -> str:
    """Reuse the flag and vector operations from the full retirement path."""
    start = core.index('    const uint64_t cycle = m_cycle;', core.index(
        'void VU1Interpreter::commitReadyPipelines(Vu1PipelineMasks &masks)'))
    div = core.index('    if (m_fdiv.valid && m_fdiv.readyCycle <= cycle)', start)
    vector = core.index('    auto retireVector =', div)
    integer = core.index('    for (uint32_t m = masks.vi;', vector)
    assert 'masks.efu' in core[div:vector]
    assert 'if (due & 4u) retireVector(1);' in core[vector:integer]
    return core[start:div] + core[vector:integer]


def compiled_fallback(core: str, vu: Path) -> str:
    """Keep the original issue loop for bank boundaries and uncompiled code."""
    # Do not bind a second dispatch table or predecode 2048 pairs on each
    # overlay upload. Only the interpreter needs decoded instructions.
    anchor = '    m_cachedVuCode = vuCode;'
    assert core.count(anchor) == 1
    core = core.replace(anchor, '''    if (m_unit == Unit::VU1)
        gradiusCodeRevision.fetch_add(1, std::memory_order_relaxed);
    m_cachedVuCode = vuCode;''')
    start = core.index('    const uint32_t pairCount', core.index('void VU1Interpreter::rebuildDecodedCodeCache'))
    end = core.index('    vuMasks(this).safeDirect', start)
    core = core[:start] + core[end:]
    # The cache is value-initialized. An all-zero pair must be decoded even
    # on a word match because the default usage metadata can differ.
    lookup = '    return m_decodedCodeCache[pairIndex];'
    assert core.count(lookup) == 1
    core = core.replace(lookup, '''    auto &pair = m_decodedCodeCache[pairIndex];
    uint32_t words[2];
    std::memcpy(words, vuCode + pc, sizeof(words));
    if (!(words[0] | words[1]) || pair.lower != words[0] || pair.upper != words[1])
        pair = decodeInstructionPair(vuCode, pc);
    return pair;''')
    run = core.index('void VU1Interpreter::run(')
    start = core.index('        DecodedInstructionPair fallbackDecoded;', run)
    end = core.index('        if (decoded.upperUsage.reserved', start)
    core = (core[:start] +
            '        const auto decoded = getDecodedInstructionPairForPc(vuCode, codeSize, memory, m_state.pc);\n'
            + core[end:])
    end = core.index('\n    if (programEnded)\n    {\n        flushPipelines()', run)
    return ('#include <atomic>\n#include <cstdint>\n'
            'static std::atomic<std::uint64_t> gradiusCodeRevision{0};\n' +
            core[:run] + f'#include "{vu / "ps2_vu1_upper.cpp"}"\n#include "{vu / "ps2_vu1_lower.cpp"}"\n'
            + core[run:end] + '\nfinished:' + core[end:])


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--vu-dir', type=Path, required=True)
    ap.add_argument('--include-dir', type=Path, required=True)
    ap.add_argument('--out', type=Path, required=True)
    ap.add_argument('--capture', type=Path, action='append', default=[])
    ap.add_argument('--base-capture', type=Path, action='append', default=[])
    ap.add_argument('--profile', type=Path, action='append', default=[])
    ap.add_argument('--limit', type=int, default=64)
    ap.add_argument('--no-full', action='store_true', help='test base + banks only without full 16 KiB fast path')
    ap.add_argument('--batch-drain', action='store_true', help='bulk transfer remaining PATH1 data after all writes retire')
    ap.add_argument('--fuse-events', action='store_true', help='share pipeline retirement across compiled programs')
    args = ap.parse_args()

    out = args.out
    out.mkdir(parents=True, exist_ok=True)

    # 1. Shadow ps2_vu1.h with non-ABI-changing template method declaration
    hdr = (args.include_dir / 'runtime/ps2_vu1.h').read_text()
    anchor = '    void run(uint8_t *vuCode, uint32_t codeSize,'
    decl = (
        '    template <uint64_t Hash>\n'
        '    bool runRecompiledProg(uint8_t *vuData, uint32_t dataSize,\n'
        '                           GS &gs, PS2Memory *memory, uint32_t maxCycles, bool &programEnded);\n\n'
    )
    if args.fuse_events:
        decl += '    uint64_t retireEvents(struct Vu1PipelineMasks &masks);\n'
        decl += '    void commitReadyPipelines(struct Vu1PipelineMasks &masks);\n'
    assert anchor in hdr
    write_if_changed(out / 'runtime/ps2_vu1.h', hdr.replace(anchor, decl + anchor, 1))
    # Compiled instruction pairs supply constant register and lane masks.
    # Inline their reservations on Linux so the compiler can fold both.
    vf_inline = ('__attribute__((always_inline)) static inline' if args.fuse_events
                 else '__attribute__((noinline)) static')
    write_if_changed(out / 'vu1_recomp_shared.h', SHARED_HEADER.replace('@VF_WRITE_INLINE@', vf_inline))

    # 2. Patch core & lower
    core_fast = out / 'vu_core_fast_raw.cpp'
    subprocess.run(['patch', '--silent', '-o', str(core_fast),
                    str(args.vu_dir / 'ps2_vu1_core.cpp'), 'tools/vu1_core_fast.patch'], check=True)
    core_text = patch_gow2_efu_core(core_fast.read_text())
    if args.batch_drain:
        # At program end no instructions can modify VU memory. Once pending
        # writes retire, copy contiguous payload up to the next tag boundary.
        # Keep tag parsing and wrapped transfers on the per-cycle path.
        drain = """    while (pipelinesPending())
        advanceOneCycle();"""
        assert core_text.count(drain) == 1
        core_text = core_text.replace(drain, """    while (pipelinesPending())
    {
        const auto &masks = vuMasks(this);
        if (m_xgkick.active && !m_fdiv.valid && !masks.hasFmacWork() &&
            !masks.efu && !masks.vi && m_activeVuData && m_activeVuDataSize &&
            m_xgkick.currentTagEnd > m_xgkick.copiedBytes && m_xgkick.cycleCredit <= 1u)
        {
            const unsigned bytes = m_xgkick.currentTagEnd - m_xgkick.copiedBytes;
            const unsigned source = (m_xgkick.sourceAddress + m_xgkick.copiedBytes) % m_activeVuDataSize;
            if (bytes <= m_activeVuDataSize - source)
            {
                std::memcpy(m_xgkick.packet.data() + m_xgkick.copiedBytes, m_activeVuData + source, bytes);
                m_cycle += bytes / 8u - m_xgkick.cycleCredit;
                m_state.cycles = m_cycle;
                m_xgkick.cycleCredit = 0;
                m_xgkick.copiedBytes += bytes;
                if (m_xgkick.currentTagEop)
                    finishXgkick();
                else
                    m_xgkick.currentTagEnd = 0u;
                continue;
            }
        }
        advanceOneCycle();
    }""")

    # Overlay uploads invalidate the generation of the entire microprogram.
    # An instruction pair is decoded solely from its two 32-bit words.
    old = """    for (uint32_t i = 0; i < pairCount; ++i)
        m_decodedCodeCache[i] = decodeInstructionPair(vuCode, i * 8u);"""
    new = """    const bool reuse = m_decodedCodeCacheValid && m_cachedCodeSize == codeSize &&
                       m_cachedVuCode == vuCode && m_cachedMemory == memory;
    for (uint32_t i = 0; i < pairCount; ++i)
    {
        auto &pair = m_decodedCodeCache[i];
        if (reuse)
        {
            uint32_t words[2];
            std::memcpy(words, vuCode + i * 8u, sizeof(words));
            if (pair.lower == words[0] && pair.upper == words[1]) continue;
        }
        pair = decodeInstructionPair(vuCode, i * 8u);
    }"""
    assert core_text.count(old) == 1
    core_text = lift_shared_masks(core_text if args.fuse_events else core_text.replace(old, new))

    if args.fuse_events:
        # Compiled programs already hold the thread-local mask reference.
        # Pass it through instead of looking it up on every pipeline event.
        original = """void VU1Interpreter::commitReadyPipelines()
{
    auto &masks = vuMasks(this);"""
        assert core_text.count(original) == 1
        core_text = core_text.replace(original, """void VU1Interpreter::commitReadyPipelines()
{
    commitReadyPipelines(vuMasks(this));
}

__attribute__((always_inline)) void VU1Interpreter::commitReadyPipelines(Vu1PipelineMasks &masks)
{""")
        core_text += """
uint64_t VU1Interpreter::retireEvents(Vu1PipelineMasks &masks)
{
    // Keep the full path out of the hot function so a flags/vector-only
    // cycle needs neither scalar retirement nor the XGKICK call frame.
    if (masks.efu | masks.vi | unsigned(m_fdiv.valid) | unsigned(m_xgkick.active))
    {
        auto uncommon = [&]() __attribute__((noinline)) -> uint64_t {
            if (masks.due[m_cycle & 3u] | masks.vi | masks.efu | unsigned(m_fdiv.valid))
                commitReadyPipelines(masks);
            if (m_xgkick.active) progressXgkick();
""" + '\n'.join(vu1_recomp.deadline_lambda(efu_deadlines=True)) + """
            return nextDeadline(this, masks, m_cycle);
        };
        return uncommon();
    }
""" + fmac_only_body(core_text) + """
    // Only the four little-endian FMAC slot bytes can still be pending.
    uint32_t slots;
    std::memcpy(&slots, masks.due.data(), sizeof(slots));
    if (!slots) return UINT64_MAX;
    const unsigned shift = 8u * ((cycle + 1u) & 3u);
    const uint32_t ordered = (slots >> shift) | (slots << ((32u - shift) & 31u));
    return cycle + 1u + __builtin_ctz(ordered) / 8u;
}
"""

    lower_patched = out / 'ps2_vu1_lower.cpp'
    subprocess.run(['patch', '--silent', '-o', str(lower_patched),
                    str(args.vu_dir / 'ps2_vu1_lower.cpp'), 'tools/gow2_vu_lower.patch'], check=True)
    for extra in ('ps2_vu1_upper.cpp', 'ps2_vu1_detail.h'):
        dst = out / extra
        src = args.vu_dir / extra
        if not dst.exists() or dst.read_bytes() != src.read_bytes():
            shutil.copy(src, dst)

    # 3. Generate fallback native-dispatch core
    profiles = [p for p in args.profile if p.exists()]
    if args.fuse_events:
        core_gen = compiled_fallback(core_text, out.resolve())
    else:
        core_gen = vu_native.generate(core_text, out.resolve(), profiles if profiles else [], args.limit)

    # 4. Collect full 16 KiB images, 10 KiB base images, and 24x 256-byte overlay banks
    full_imgs = collect_raw_images(args.capture)
    all_imgs = full_imgs + collect_raw_images(args.base_capture)
    full_programs = {} if args.no_full else {vu1_recomp.fnv1a64(img): img for img in full_imgs}
    base_programs = {vu1_recomp.fnv1a64(img[:BASE_SIZE]): img[:BASE_SIZE] for img in all_imgs}
    bank_programs: list[dict[int, bytes]] = [{} for _ in range(NUM_BANKS)]
    zero_bank = bytes(BANK_SIZE)
    for img in all_imgs:
        for b in range(NUM_BANKS):
            off = BASE_SIZE + b * BANK_SIZE
            chunk = img[off:off + BANK_SIZE]
            if chunk != zero_bank:
                bank_programs[b][vu1_recomp.fnv1a64(chunk)] = chunk

    full_hashes = sorted(full_programs.keys())
    base_hashes = sorted(base_programs.keys())
    bank_hashes = [sorted(bp.keys()) for bp in bank_programs]

    progs_list = []
    for h in full_hashes:
        name = f'vu1_prog_{h:016x}'
        progs_list.append(name)
        write_if_changed(out / f'{name}.cpp', emit_tu([emit_prog_fn(h, full_programs[h], base_slot=0, fused=args.fuse_events)]))
    for h in base_hashes:
        name = f'vu1_base_{h:016x}'
        progs_list.append(name)
        write_if_changed(out / f'{name}.cpp', emit_tu([emit_prog_fn(h, base_programs[h], base_slot=0, fused=args.fuse_events)]))
    total_bank_chunks = 0
    for b, hs in enumerate(bank_hashes):
        base_slot = (BASE_SIZE + b * BANK_SIZE) // 8
        total_bank_chunks += len(hs)
        for g in range(0, len(hs), CHUNKS_PER_TU):
            group = hs[g:g + CHUNKS_PER_TU]
            name = f'vu1_bank{b}_g{g // CHUNKS_PER_TU:02d}'
            progs_list.append(name)
            fns = [emit_prog_fn(bank_key(b, h), bank_programs[b][h], base_slot=base_slot, fused=args.fuse_events) for h in group]
            write_if_changed(out / f'{name}.cpp', emit_tu(fns))

    write_if_changed(out / 'progs.list', '\n'.join(progs_list) + ('\n' if progs_list else ''))

    if full_hashes or base_hashes or total_bank_chunks:
        decls, pre_loop, in_loop = emit_dispatch_snippets(full_hashes, base_hashes, bank_hashes)
        ftz_anchor = '    const bool useVuRounding = std::fesetround(FE_TOWARDZERO) == 0;'
        ftz_end = '    if (useVuRounding && previousRoundingMode != -1)'
        assert ftz_anchor in core_gen and ftz_end in core_gen
        core_gen = core_gen.replace(
            ftz_anchor,
            ftz_anchor + '\n    const unsigned prevMxcsr = _mm_getcsr();\n'
            '    _mm_setcsr(prevMxcsr | 0x8040u); // FTZ + DAZ for VU1 SSE',
            1,
        )
        core_gen = core_gen.replace(
            ftz_end,
            '    _mm_setcsr(prevMxcsr);\n' + ftz_end,
            1,
        )
        run_pos = core_gen.index('void VU1Interpreter::run(')
        anchor_loop = '    while (m_cycle < budgetEnd && !m_stopRequested)\n    {\n'
        loop_pos = core_gen.index(anchor_loop, run_pos)
        loop_body_pos = loop_pos + len(anchor_loop)
        core_gen = (
            core_gen[:run_pos]
            + decls + '\n\n'
            + core_gen[run_pos:loop_pos]
            + pre_loop
            + anchor_loop
            + in_loop
            + core_gen[loop_body_pos:]
        )

    write_if_changed(out / 'vu_core.cpp', core_gen)
    print(f'Generated {len(full_hashes)} full + {len(base_hashes)} 10 KiB base + {total_bank_chunks} 256-byte bank chunks ({len(progs_list)} TUs) in {out}')


if __name__ == '__main__':
    main()
