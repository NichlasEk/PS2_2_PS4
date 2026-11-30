"""Specialize the pinned VU interpreter for instruction pairs recorded on the local game disc.

The scheduler, numeric operations and the register decoder come from the same
sources as the interpreter. Only the instruction words and PCs are constants.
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
            counts[pc, lo, hi] += count
    selected = defaultdict(list)
    for (pc, lo, hi), _ in sorted(counts.items(), key=lambda kv: -kv[1])[:limit]:
        selected[pc].append((lo, hi))
    lines = ['if (m_unit == Unit::VU1 && canUseCache) switch (m_state.pc) {']
    for pc in sorted(selected):
        lines.append(f'case {pc}u:')
        for lo, hi in selected[pc]:
            lines += [f'    if (m_decodedCodeCache[{pc//8}].lower == {lo}u && '
                      f'm_decodedCodeCache[{pc//8}].upper == {hi}u) {{',
                      f'        if (!nativeIssue.template operator()<{lo}u, {hi}u>()) goto finished;',
                      '        if (m_cycle >= budgetEnd || m_stopRequested) goto finished;']
            if pc + 8 in selected:
                lines.append(f'        if (m_state.pc == {pc+8}u && {pc+16}u <= codeSize) goto native_{pc+8};')
            lines.extend(['        continue;', '    }'])
        lines.append('    break;')
        if pc + 8 in selected:
            lines.append(f'native_{pc+8}: ;')
    lines.append('}')
    return '\n'.join(lines)


def generate(core, vu, profile, limit):
    upper = vu / 'ps2_vu1_upper.cpp'
    lower = vu / 'ps2_vu1_lower.cpp'
    # Place helpers from both opcode implementations before the specialized run().
    if profile is not None:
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
    issue = issue.replace('execUpper(', 'executeUpper(').replace('execLower(', 'executeLower(')
    issue = issue.replace('calculatePairReadyCycle(decoded)', 'readyCycleFor(decoded)')
    issue += '        return !programEnded;\n'
    upper_impl = body(upper.read_text(), 'VU1Interpreter::execUpper(')
    lower_impl = body(lower.read_text(), 'VU1Interpreter::execLower(')
    ops = '''
    auto issue = [&](const DecodedInstructionPair& decoded, auto&& executeUpper,
                     auto&& executeLower, auto&& readyCycleFor) __attribute__((always_inline)) -> bool {
''' + issue + '    };\n'
    generic_ready = body(core, 'VU1Interpreter::calculatePairReadyCycle(')
    resources = generic_ready[generic_ready.index('    if (decoded.lowerUsage.pipeline == PipelineFdiv'):]
    ops += """
    auto nativeReady = [&](const DecodedInstructionPair& decoded) __attribute__((always_inline)) {
        uint64_t ready = m_cycle;
        auto waitFor = [&](const InstructionUsage& usage) __attribute__((always_inline)) {
            #pragma GCC unroll 2
            for (unsigned i = 0; i < 2; ++i) {
                const auto input = usage.vfRead[i];
                if (i >= usage.vfReadCount || !input.reg) continue;
                #pragma GCC unroll 4
                for (unsigned c = 0; c < 4; ++c)
                    if (input.lanes & laneForComponent(c))
                        ready = std::max(ready, m_vfReady[input.reg][c]);
            }
        };
        waitFor(decoded.upperUsage);
        waitFor(decoded.lowerUsage);
        #pragma GCC unroll 15
        for (unsigned r = 1; r < 16; ++r)
            if ((decoded.lowerUsage.viRead | decoded.upperUsage.viRead) & (1u << r))
                ready = std::max(ready, m_viReady[r]);
        #pragma GCC unroll 4
        for (unsigned c = 0; c < 4; ++c)
            if ((decoded.lowerUsage.accRead | decoded.upperUsage.accRead) & laneForComponent(c))
                ready = std::max(ready, m_accReady[c]);
""" + resources + ';\n'
    ops += native_decoder(core, (vu / 'ps2_vu1_detail.h').read_text())
    ops += '''
    auto nativeIssue = [&]<uint32_t lo, uint32_t hi>() __attribute__((noinline)) {
        static constexpr auto decoded = NativeDecoder::decodeInstructionPair(lo, hi);
        auto upper = [&](uint32_t instr) __attribute__((always_inline)) ''' + upper_impl + ''';
        auto lower = [&](uint32_t instr, uint8_t* vuData, uint32_t dataSize, GS& gs,
                         PS2Memory* memory, uint32_t upperInstr) __attribute__((always_inline)) ''' + lower_impl + ''';
        return issue(decoded, upper, lower, nativeReady);
    };
'''
    loop = core[start:issue_start]
    i = loop.index('        DecodedInstructionPair fallbackDecoded;')
    loop = loop[:i] + emit_dispatch(profile, limit) + '\n' + loop[i:]
    loop += '''
        if (!issue(decoded, [&](uint32_t op){ execUpper(op); },
                   [&](auto&&... args){ execLower(args...); },
                   [&](const auto& pair){ return calculatePairReadyCycle(pair); }))
            break;
    }
finished:
'''
    return core[:start] + ops + loop + core[end:]


if __name__ == '__main__':
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('core', type=Path)
    ap.add_argument('vu', type=Path)
    ap.add_argument('output', type=Path)
    ap.add_argument('--profile', type=Path, action='append', help='local capture (repeat for multiple scenes)')
    ap.add_argument('--limit', type=int, default=256)
    args = ap.parse_args()
    result = generate(args.core.read_text(), args.vu.resolve(), args.profile, args.limit)
    if not args.output.exists() or args.output.read_text() != result:
        args.output.write_text(result)
