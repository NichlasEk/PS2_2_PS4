"""Generate guarded straight-line VU1 blocks from a local game profile."""
import argparse
from collections import Counter, defaultdict
from pathlib import Path

from gow2_vu_specialize import generate as generate_words, profile_rows
from vu_native import body, native_decoder


def select_blocks(profile, limit):
    slots = defaultdict(Counter)
    for pc, lo, hi, count in profile_rows(profile):
        slots[pc][lo, hi] += count
    weights = Counter()
    for pc, counts in slots.items():
        weights[pc // 32] += max(counts.values())
    chosen = {block for block, _ in weights.most_common(limit)}
    return {pc: counts.most_common(1)[0][0] for pc, counts in slots.items() if pc // 32 in chosen}


def dispatch(slots):
    # Recheck the live word at every issue, including sequential fallthrough.
    # VIF can replace a program at the same address.
    lines = ['        if (m_unit == Unit::VU1) switch (m_state.pc) {']
    for pc in sorted(slots):
        lo, hi = slots[pc]
        lines += [f'        case {pc}u:', '        {',
                  f'            if (codeSize < {pc + 8}u) goto finished;',
                  '            uint64_t word;',
                  f'            std::memcpy(&word, vuCode + {pc}u, sizeof(word));',
                  f'            if (word != 0x{hi:08x}{lo:08x}ull) break;',
                  f'            if (!nativeStep.template operator()<0x{lo:08x}u, 0x{hi:08x}u>()) goto finished;',
                  '        }']
        if pc % 32 != 24 and pc + 8 in slots:
            lines += [f'            if (m_state.pc != {pc + 8}u || m_cycle >= budgetEnd || m_stopRequested) continue;',
                      '            [[fallthrough]];']
        else:
            lines.append('            continue;')
    return '\n'.join(lines + ['        }\n'])


def native_fmac(core):
    # The upper opcode is constant here. Inline the interpreter's actual arithmetic
    # and flag handling so the compiler can discard unused opcode and lane cases.
    signatures = [
        ('calculateFmacExactResult', 'uint32_t component, long double &result'),
        ('normalizeFmacResult', 'float *result, uint8_t dest, uint8_t laneFlags[4]'),
        ('calculateFmacProductSticky', 'uint8_t dest'),
        ('applyFmacDest', 'float *dst, float *result, uint8_t dest'),
        ('applyFmacDestAcc', 'float *result, uint8_t dest'),
    ]
    lines = []
    for name, args in signatures:
        impl = body(core, f'VU1Interpreter::{name}(').replace('m_currentUpperInstruction', 'hi')
        lines.append(f'        auto {name} = [&]({args}) __attribute__((always_inline)) {impl};')
    return '\n'.join(lines)


def generate(core, upper, lower, detail, slots):
    for signature in ('uint64_t VU1Interpreter::calculatePairReadyCycle',
                      'void VU1Interpreter::markPairWrites'):
        core = core.replace(signature, '__attribute__((always_inline)) inline ' + signature)
    run = core.index('void VU1Interpreter::run(')
    loop = core.index('    while (m_cycle < budgetEnd && !m_stopRequested)', run)
    lookup = core.index('        const DecodedInstructionPair decoded = ', loop)
    begin = core.index('        if (decoded.upperUsage.reserved', lookup)
    end = core.index('        if (programEnded)\n            break;', begin)
    step = core[begin:end]
    # The other breaks stay inside their original hazard-wait loop.
    step = step.replace('            break;\n        }\n\n        uint64_t readyCycle',
                        '            return false;\n        }\n\n        uint64_t readyCycle')
    step = step.replace('if (m_cycle >= budgetEnd)\n            break;',
                        'if (m_cycle >= budgetEnd)\n            return false;')
    step = step.replace('execUpper(', 'upperOp(').replace('execLower(', 'lowerOp(')
    decoder = native_decoder(core, detail)
    ops = '''
    auto issue = [&](const DecodedInstructionPair &decoded, auto &&upperOp, auto &&lowerOp)
                     __attribute__((always_inline)) -> bool {
''' + step + '''        return !programEnded;
    };
''' + decoder + '''
    auto nativeStep = [&]<uint32_t lo, uint32_t hi>() __attribute__((noinline)) {
        static constexpr auto decoded = NativeDecoder::decodeInstructionPair(lo, hi);
''' + native_fmac(core) + '''
        auto upperOp = [&](uint32_t instr) __attribute__((always_inline)) ''' + body(upper, 'VU1Interpreter::execUpper(') + ''';
        auto lowerOp = [&](uint32_t instr, uint8_t *vuData, uint32_t dataSize, GS &gs,
                           PS2Memory *memory, uint32_t upperInstr) __attribute__((always_inline)) ''' + body(lower, 'VU1Interpreter::execLower(') + ''';
        return issue(decoded, upperOp, lowerOp);
    };
'''
    generic = '''        if (!issue(decoded, [&](uint32_t instr) { execUpper(instr); },
                   [&](uint32_t instr, uint8_t *data, uint32_t size, GS &gsRef, PS2Memory *mem, uint32_t hi) {
                       execLower(instr, data, size, gsRef, mem, hi);
                   })) break;
    }
finished:
'''
    after = core.index('\n    if (programEnded)\n    {\n        flushPipelines()', end)
    helpers = '#include "vu_upper_specialized.cpp"\n#include "vu_lower_specialized.cpp"\n'
    return core[:run] + helpers + core[run:loop] + ops + core[loop:lookup] + dispatch(slots) + core[lookup:begin] + generic + core[after:]


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('profile', 'vu_dir', 'out'):
        parser.add_argument(name, type=Path)
    parser.add_argument('--limit', type=int, default=96)
    args = parser.parse_args()
    generate_words(args.profile, args.vu_dir, args.out)
    slots = select_blocks(args.profile, args.limit)
    source = generate((args.out / 'vu_scheduled.cpp').read_text(),
                      (args.vu_dir / 'ps2_vu1_upper.cpp').read_text(), (args.out / 'vu_lower.cpp').read_text(),
                      (args.vu_dir / 'ps2_vu1_detail.h').read_text(), slots)
    (args.out / 'vu_blocks.cpp').write_text(source)
