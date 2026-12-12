"""Specialize the pinned VU interpreter for instruction pairs recorded on the local game disc.

The scheduler, numeric operations and the register decoder come from the same
sources as the interpreter. The instruction words are constants and the PC stays dynamic.
"""
import argparse
from collections import defaultdict
from pathlib import Path


def body(source, name):
    start = source.index('{', source.index(name))
    # Member functions in the pinned source close in column zero.
    return source[start:source.index('\n}', start) + 2]


def native_decoder(core, detail):
    parts = ['struct NativeDecoder {']
    for fn in ('DEST', 'FT', 'FS', 'FD', 'VIT', 'VIS', 'VID'):
        line = next(line for line in detail.splitlines() if f' {fn}(' in line)
        parts.append(line.replace('static inline', 'static constexpr'))
    methods = [
        ('void', 'addVfRead', 'InstructionUsage& usage, uint8_t reg, uint8_t lanes'),
        ('void', 'addVfWrite', 'InstructionUsage& usage, uint8_t reg, uint8_t lanes'),
        ('uint8_t', 'vfReadLanes', 'const InstructionUsage& usage, uint8_t reg'),
        ('InstructionUsage', 'decodeUpperUsage', 'uint32_t upper'),
        ('InstructionUsage', 'decodeLowerUsage', 'uint32_t lower'),
        ('DecodedInstructionPair', 'decodeInstructionPair', 'uint32_t lo, uint32_t hi'),
    ]
    for typ, name, args in methods:
        impl = body(core, 'VU1Interpreter::' + name + '(').replace('m_unit == Unit::VU0', 'false')
        if name == 'decodeInstructionPair':
            start = impl.index('    std::memcpy')
            impl = impl[:start] + '    decoded.lower = lo; decoded.upper = hi;\n' + impl[impl.index('    decoded.iBit'):]
        parts.append(f'static constexpr {typ} {name}({args}) ' + impl)
    return '\n'.join(parts + ['};'])


def emit_dispatch(profiles, limit):
    if limit < 1:
        raise ValueError('VU1 specialization limit must be positive')
    counts = defaultdict(int)
    for profile in profiles:
        for line in profile.read_text().splitlines():
            pc, lo, hi, count = (int(x, 16) for x in line.split())
            if (pc & 7 or not 0 <= pc < 16384 or count < 1 or
                    any(not 0 <= word <= 0xffffffff for word in (lo, hi))):
                raise ValueError(f'Invalid VU1 instruction profile in {profile}')
            counts[hi, lo] += count
    # Native issue reads the live PC, including for relative branches. Gradius
    # relocates its microprograms, so rank and bind handlers by both words.
    words = sorted(sorted(counts, key=counts.get, reverse=True)[:limit])
    if not words:
        return '', ''
    keys = []
    cases = []
    for hi, lo in words:
        label = f'op_{hi:08x}_{lo:08x}'
        keys.append(f'        {{0x{hi:08x}{lo:08x}ull, &&{label}}},')
        cases += [label + ':', f'        if (!nativeIssue(std::integral_constant<uint32_t, {lo}u>{{}}, std::integral_constant<uint32_t, {hi}u>{{}})) goto finished;',
                  '        continue;']
    setup = """
    struct NativeOpcode { uint64_t words; void *entry; };
    static const NativeOpcode opcodes[] = {
""" + '\n'.join(keys) + """
    };
    struct Program {
        const VU1Interpreter *owner = nullptr;
        uint64_t revision = 0;
        bool active = false;
        std::array<void*, kMaxDecodedPairs> entries{};
    };
    static thread_local Program program;
    // Nested callers can execute the ordinary decoder without replacing a
    // table still used by the outer run. The TLS storage is plain data.
    const bool native = m_unit == Unit::VU1 && canUseCache && !program.active;
    struct Release {
        bool *active;
        ~Release() { if (active) *active = false; }
    } release{native ? &program.active : nullptr};
    if (native) {
        program.active = true;
        const auto revision = gradiusCodeRevision.load(std::memory_order_relaxed);
        if (program.owner != this || program.revision != revision) {
            program.owner = this;
            program.revision = revision;
            program.entries.fill(&&bindOpcode);
            vuMasks(this).safeDirect.fill(0u);
        }
    }
"""
    dispatch = """
        if (false && native && !(m_state.pc & 7u) && m_state.pc / 8u < kMaxDecodedPairs)
            goto *program.entries[m_state.pc / 8u];
        goto interpret;
bindOpcode:
        {
            const unsigned slot = m_state.pc / 8u;
            const auto &pair = m_decodedCodeCache[slot];
            const uint32_t pairCount = std::min<uint32_t>(m_cachedCodeSize / 8u, kMaxDecodedPairs);
            vuMasks(this).safeDirect[slot] = [&]() -> uint8_t {
                if (slot >= pairCount) return 0u;
                auto accumTouched = [&](uint32_t s, std::array<uint8_t, 32> &lanes) {
                    const auto &p = m_decodedCodeCache[s];
                    for (uint8_t k = 0; k < p.upperUsage.vfReadCount; ++k)
                        lanes[p.upperUsage.vfRead[k].reg] |= p.upperUsage.vfRead[k].lanes;
                    for (uint8_t k = 0; k < p.lowerUsage.vfReadCount; ++k)
                        lanes[p.lowerUsage.vfRead[k].reg] |= p.lowerUsage.vfRead[k].lanes;
                    if (p.upperUsage.vfWrite.reg)
                        lanes[p.upperUsage.vfWrite.reg] |= p.upperUsage.vfWrite.lanes;
                    if (p.lowerUsage.vfWrite.reg)
                        lanes[p.lowerUsage.vfWrite.reg] |= p.lowerUsage.vfWrite.lanes;
                };
                auto pairReadsFlags = [&](uint32_t s) -> bool {
                    const auto &p = m_decodedCodeCache[s];
                    if (p.iBit) return false;
                    const uint32_t hi7 = (p.lower >> 25) & 0x7Fu;
                    return (hi7 == 0x14u || hi7 == 0x15u || hi7 == 0x16u || hi7 == 0x17u ||
                            hi7 == 0x1Au || hi7 == 0x1Bu || hi7 == 0x1Cu);
                };
                auto isDirectBranch = [&](uint32_t s, int32_t &targetSlot) -> bool {
                    const auto &p = m_decodedCodeCache[s];
                    if (p.iBit || p.lowerUsage.pipeline != PipelineBranch) return false;
                    const uint32_t hi7 = (p.lower >> 25) & 0x7Fu;
                    if (hi7 == 0x20u || hi7 == 0x21u || hi7 == 0x28u || hi7 == 0x29u ||
                        (hi7 >= 0x2Cu && hi7 <= 0x2Fu)) {
                        int32_t imm = static_cast<int32_t>(p.lower & 0x7FFu);
                        if (imm & 0x400) imm |= ~0x7FF;
                        targetSlot = static_cast<int32_t>(s) + 1 + imm;
                        return true;
                    }
                    return false;
                };
                std::array<uint8_t, 32> touched{};
                bool flagHazard = false;
                bool conservative = false;
                auto visit = [&](auto &&self, uint32_t cur, int depth, int pendingBranchTarget) -> void {
                    if (conservative || depth > 3) return;
                    if (cur >= pairCount) { conservative = true; return; }
                    if (depth > 0) {
                        accumTouched(cur, touched);
                        if (pairReadsFlags(cur)) flagHazard = true;
                    }
                    if (depth == 3) return;
                    const auto &cp = m_decodedCodeCache[cur];
                    if (cp.dBit || cp.tBit) { conservative = true; return; }
                    if (pendingBranchTarget >= 0) {
                        self(self, static_cast<uint32_t>(pendingBranchTarget), depth + 1, -1);
                        return;
                    }
                    if (!cp.iBit && cp.lowerUsage.pipeline == PipelineBranch) {
                        int32_t tgt = -1;
                        if (!isDirectBranch(cur, tgt) || tgt < 0 || static_cast<uint32_t>(tgt) >= pairCount) {
                            conservative = true;
                            return;
                        }
                        self(self, cur + 1u, depth + 1, tgt);
                        const uint32_t hi7 = (cp.lower >> 25) & 0x7Fu;
                        if (hi7 != 0x20u && hi7 != 0x21u)
                            self(self, cur + 1u, depth + 1, -1);
                        return;
                    }
                    self(self, cur + 1u, depth + 1, -1);
                };
                visit(visit, slot, 0, -1);
                if (conservative) return 0u;
                uint8_t flags = 0u;
                const auto uW = pair.upperUsage.vfWrite;
                const auto lW = pair.lowerUsage.vfWrite;
                const bool sameRegOverlap = (uW.reg != 0u && uW.reg == lW.reg && (uW.lanes & lW.lanes) != 0u);
                if (!sameRegOverlap && pair.upperVfShadowReg == 0u && uW.reg != 0u && (touched[uW.reg] & uW.lanes) == 0u)
                    flags |= 1u;
                if (!sameRegOverlap && lW.reg != 0u && (touched[lW.reg] & lW.lanes) == 0u)
                    flags |= 2u;
                if (!flagHazard && !pairReadsFlags(slot))
                    flags |= 4u;
                return flags;
            }();
            const uint64_t words = (uint64_t(pair.upper) << 32) | pair.lower;
            const auto end = std::end(opcodes);
            const auto it = std::lower_bound(std::begin(opcodes), end, words,
                [](const NativeOpcode &op, uint64_t key) { return op.words < key; });
            void *entry = it != end && it->words == words ? it->entry : &&interpret;
            program.entries[slot] = entry;
            goto *entry;
        }
""" + '\n'.join(cases) + '\ninterpret: ;\n'
    return setup, dispatch


def generate(core, vu, profile, limit, recomp_captures=None, kernel_image=None, direct_jr=False):
    if profile is None and (kernel_image or recomp_captures):
        profile = []  # Whole-program compilation with generic fallback.
    upper = vu / 'ps2_vu1_upper.cpp'
    lower = vu / 'ps2_vu1_lower.cpp'
    # Place helpers from both opcode implementations before the specialized run().
    if profile is not None:
        # Tie bindings to the pinned decoder's rebuild, including resets and
        # reuse of an interpreter address. Other threads may rebuild a cache.
        core = ('#include <atomic>\n#include <cstdint>\n'
                'static std::atomic<std::uint64_t> gradiusCodeRevision{0};\n' + core)
        anchor = '    m_cachedVuCode = vuCode;'
        core = core.replace(anchor, '    if (m_unit == Unit::VU1)\n'
                            '        gradiusCodeRevision.fetch_add(1, std::memory_order_relaxed);\n' + anchor)
        # The destination register and its four lane masks are compile-time constants.
        core = core.replace('void VU1Interpreter::markPairWrites(',
                            '__attribute__((always_inline)) inline void VU1Interpreter::markPairWrites(')
    run = core.index('void VU1Interpreter::run(')
    core = core[:run] + f'#include "{upper}"\n#include "{lower}"\n' + core[run:]
    lookup = '        if (decoded.upperUsage.reserved || decoded.lowerUsage.reserved)'
    if profile is None:
        return '#include "native/vu_profile.h"\n' + core.replace(lookup, '''
        if (m_unit == Unit::VU1)
            GradiusVuProfile::record(m_state.pc, decoded.lower, decoded.upper);
''' + lookup)
    start = core.index('    while (m_cycle < budgetEnd && !m_stopRequested)', run)
    end = core.index('\n    if (programEnded)\n    {\n        flushPipelines()', start)
    issue_start = core.index(lookup, start)
    issue_end = core.index('        if (programEnded)\n            break;', issue_start)
    issue = core[issue_start:issue_end].replace('            break;', '            return false;')
    first = issue.index('        const VfAccess upperWrite')
    last = issue.index('        // ACC is already', first)
    generic_operations = issue[first:last]
    issue = issue[:first] + '        executeOperations();\n        m_viBranchBackupValid = false;\n' + issue[last:]
    generic_operations = generic_operations.replace('        m_viBranchBackupValid = false;\n', '')
    issue += '        return !programEnded;\n'
    upper_impl = body(upper.read_text(), 'VU1Interpreter::execUpper(')
    upper_impl = upper_impl.replace('float *vd = m_state.vf[fd];',
                                    'float *vd = upperResult ? upperResult : m_state.vf[fd];')
    upper_impl = upper_impl.replace('float *vtDest = m_state.vf[ft];',
                                    'float *vtDest = upperResult ? upperResult : m_state.vf[ft];')
    lower_impl = body(lower.read_text(), 'VU1Interpreter::execLower(').replace('applyDest(', 'writeLower(')
    ops = '''
    auto issue = [&](const DecodedInstructionPair& decoded, auto&& executeOperations)
                 __attribute__((always_inline)) -> bool {
''' + issue + '    };\n'
    ops += native_decoder(core, (vu / 'ps2_vu1_detail.h').read_text())
    ops += '''
    auto nativeIssue = [&](auto loTag, auto hiTag) __attribute__((noinline)) {
        constexpr uint32_t lo = decltype(loTag)::value;
        constexpr uint32_t hi = decltype(hiTag)::value;
        static constexpr auto decoded = NativeDecoder::decodeInstructionPair(lo, hi);
        return issue(decoded, [&]() __attribute__((always_inline)) {
            // Keep source registers visible to both halves until retirement.
            constexpr auto upperWrite = decoded.upperUsage.vfWrite;
            constexpr auto lowerWrite = decoded.lowerUsage.vfWrite;
            constexpr bool writeLowerVf = lowerWrite.reg && decoded.suppressedLowerVf != lowerWrite.reg;
            constexpr auto vfLatency = [](const InstructionUsage &usage) {
                return usage.vfLatency ? usage.vfLatency : usage.latency;
            };
            static_assert(!upperWrite.reg || vfLatency(decoded.upperUsage) == kFmacLatency);
            static_assert(!writeLowerVf || vfLatency(decoded.lowerUsage) == kFmacLatency);
            auto &masks = vuMasks(this);
            const uint8_t safeFlags = masks.safeDirect[(m_state.pc >> 3) & 2047u];
            float *upperResult = nullptr, *lowerResult = nullptr;
            if constexpr (upperWrite.reg != 0) {
                if (__builtin_expect((safeFlags & 1u) != 0u, 1))
                    upperResult = m_state.vf[upperWrite.reg];
                else
                    upperResult = reserveVfWrite(masks, m_vfWritePipeline, m_cycle,
                                                 upperWrite.reg, upperWrite.lanes);
            }
            if constexpr (writeLowerVf) {
                if (__builtin_expect((safeFlags & 2u) != 0u, 1)) {
                    lowerResult = m_state.vf[lowerWrite.reg];
                } else {
                    lowerResult = reserveVfWrite(masks, m_vfWritePipeline, m_cycle,
                                                 lowerWrite.reg, lowerWrite.lanes);
                    // A load outside the provided VU RAM can leave the old value intact.
                    std::memcpy(lowerResult, m_state.vf[lowerWrite.reg], 16u);
                }
            }
            auto writeLower = [&](float *dst, const float *value, uint8_t lanes) __attribute__((always_inline)) {
                if constexpr (writeLowerVf) applyDest(lowerResult, value, lanes);
                else if constexpr (!lowerWrite.reg) applyDest(dst, value, lanes);
            };
            auto upper = [&](uint32_t instr) __attribute__((always_inline)) ''' + upper_impl + ''';
            auto lower = [&](uint32_t instr, uint8_t* vuData, uint32_t dataSize, GS& gs,
                             PS2Memory* memory, uint32_t upperInstr) __attribute__((always_inline)) ''' + lower_impl + ''';
            if (!isUpperNop(hi)) upper(hi);
            if constexpr (decoded.iBit) {
                float immediate;
                std::memcpy(&immediate, &decoded.lower, sizeof(immediate));
                m_state.i = normalizeOperand(immediate);
            } else if constexpr (lo != 0u && lo != 0x8000033cu) {
                lower(lo, vuData, dataSize, gs, memory, hi);
            }
        });
    };
'''
    loop = core[start:issue_start]
    i = loop.index('        DecodedInstructionPair fallbackDecoded;')
    setup, dispatch = emit_dispatch(profile, limit)
    recomp_code = ''
    recomp_hdr = ''
    if recomp_captures or kernel_image:
        import vu1_recomp
        recomp_code = vu1_recomp.generate_snippet(recomp_captures or [], kernel_image, direct_jr=direct_jr)
        if recomp_code:
            recomp_hdr = '#include <smmintrin.h>\n'
    loop = setup + recomp_code + loop[:i] + dispatch + loop[i:]
    loop += '''
        if (!issue(decoded, [&] {
''' + generic_operations + '''        }))
            break;
    }
finished:
'''
    return recomp_hdr + core[:start] + ops + loop + core[end:]


if __name__ == '__main__':
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('core', type=Path)
    ap.add_argument('vu', type=Path)
    ap.add_argument('output', type=Path)
    ap.add_argument('--profile', type=Path, action='append', help='local capture (repeat for multiple scenes)')
    ap.add_argument('--recomp-kernel-image', type=Path, help='local Gradius V EE load segment for known VU1 uploads')
    ap.add_argument('--recomp-capture', type=Path, action='append', help='VU1 replay capture for static whole-program SSE4.1 recompilation')
    ap.add_argument('--limit', type=int, default=256)
    ap.add_argument('--direct-jr', action='store_true', help='read current VI directly for JR/JALR (God of War II)')
    args = ap.parse_args()
    result = generate(args.core.read_text(), args.vu.resolve(), args.profile, args.limit, args.recomp_capture, args.recomp_kernel_image, args.direct_jr)
    if not args.output.exists() or args.output.read_text() != result:
        args.output.write_text(result)
