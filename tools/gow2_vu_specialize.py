"""Generate constant-word VU instruction handlers for a local execution profile."""
import argparse
from collections import Counter
from pathlib import Path

from vu_native import body


def specialize(source, method, counts, limit):
    original = body(source, f'VU1Interpreter::{method}(')
    # The original implementation remains the fallback for every other word.
    # Both paths use the same register file, flags, and pipeline scheduler.
    lines = ['{', '    auto execute = [&](uint32_t instr) __attribute__((always_inline)) ' + original + ';',
             '    switch (instr)', '    {']
    for word, _ in counts.most_common(limit):
        lines.append(f'    case 0x{word:08x}u: return execute(0x{word:08x}u);')
    lines += ['    default: return execute(instr);', '    }', '}']
    return source.replace(original, '\n'.join(lines), 1)


def profile_rows(profile):
    for line in profile.read_text().splitlines():
        pc, lo, hi, count = (int(field, 16) for field in line.split())
        if pc % 8 or not 0 <= pc < 16384 or not (0 <= lo <= 0xffffffff and 0 <= hi <= 0xffffffff) or count <= 0:
            raise ValueError(f'Invalid VU1 sample in {profile}')
        yield pc, lo, hi, count


def generate(profile, vu_dir, out):
    upper, lower = Counter(), Counter()
    for _, lo, hi, count in profile_rows(profile):
        upper[hi] += count
        if not hi & 0x80000000:
            lower[lo] += count
    for name, counts, source in [('upper', upper, vu_dir / 'ps2_vu1_upper.cpp'),
                                  ('lower', lower, out / 'vu_lower.cpp')]:
        code = specialize(source.read_text(), 'exec' + name.capitalize(), counts, 96)
        (out / f'vu_{name}_specialized.cpp').write_text(code)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('profile', 'vu_dir', 'out'):
        parser.add_argument(name, type=Path)
    args = parser.parse_args()
    generate(args.profile, args.vu_dir, args.out)
