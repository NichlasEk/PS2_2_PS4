"""Translate the verified Gradius V entry block up to its first kernel call."""
import argparse
import hashlib
from pathlib import Path
import struct
import subprocess

from inspect_disc import Disc

ROOT = Path(__file__).resolve().parents[1]
ELF_HASH = '3ac1210c3679c95b459bd49ee8b837517b474ad2521594137a7e831dc4d75bcb'


def translate(word, pc):
    op = word >> 26
    rs, rt, rd = (word >> 21) & 31, (word >> 16) & 31, (word >> 11) & 31
    imm = word & 0xffff
    signed = imm - 65536 if imm >= 32768 else imm
    # Only emit forms observed in this startup. Reject other encodings.
    if word & ~(31 << 11) == 0x70000428:
        return f'r[{rd}] = (Reg){{0, 0}};'
    special = {0: ';', 0x11: 'hi[0] = 0;', 0x70000011: 'hi[1] = 0;',
               0x13: 'lo[0] = 0;', 0x70000013: 'lo[1] = 0;',
               0x04190000: 'sa = 0;', 0x46010018: 'acc = f[0] + f[1];',
               0x40f: 'atomic_thread_fence(memory_order_seq_cst);',
               0x44c0f800: 'fcr_written = 0;', 12: f'return 0x{pc:x};'}
    if word in special:
        return special[word]
    if word & ~(31 << 11) == 0x44800000:
        return f'f[{rd}] = 0;'
    if op == 15:
        return f'r[{rt}].low = sx32(0x{imm << 16:x}u);'
    if op == 9:
        return f'r[{rt}].low = sx32((uint32_t)r[{rs}].low + (uint32_t)({signed}));'
    if op in (12, 13):
        operator = '&' if op == 12 else '|'
        return f'r[{rt}].low = r[{rs}].low {operator} {imm}u;'
    if op == 0 and word & 63 in (36, 37):
        operator = '&' if word & 63 == 36 else '|'
        return f'r[{rd}].low = r[{rs}].low {operator} r[{rt}].low;'
    if op in (40, 31) and rt == 0:
        return f'store_zero((uint32_t)r[{rs}].low + (uint32_t)({signed}), {1 if op == 40 else 16});'
    raise ValueError(f'Unsupported instruction at {pc:#x}: {word:#010x}')


def statement(word, addr):
    op, rs, rt = word >> 26, word >> 21 & 31, word >> 16 & 31
    disp = struct.unpack('<h', struct.pack('<H', word & 65535))[0]
    ea = f'(uint32_t)r[{rs}].low + (uint32_t)({disp})'
    if (word & ~(31 << 16)) == 0x40006000:
        return f'r[{rt}].low = sx32(guest_irq_status());'
    if word in (0x42000038, 0x42000039):
        return f'guest_set_eie({int(word == 0x42000038)});'
    if word == 15:
        return 'atomic_thread_fence(memory_order_seq_cst);'
    if op == 25:  # DADDIU
        return f'r[{rt}].low = r[{rs}].low + (uint64_t)(int64_t)({disp});'
    if op == 0 and word & 63 in (0, 20, 56, 60, 62) and word:
        rd, shift = word >> 11 & 31, word >> 6 & 31
        fn = word & 63
        if fn == 0:
            return f'r[{rd}].low = sx32((uint32_t)r[{rt}].low << {shift});'
        if fn == 20:
            return f'r[{rd}].low = r[{rt}].low << (r[{rs}].low & 63);'
        shift += 32 if fn in (60, 62) else 0
        operator = '>>' if fn == 62 else '<<'
        return f'r[{rd}].low = r[{rt}].low {operator} {shift};'
    if op == 11:
        return f'r[{rt}].low = r[{rs}].low < (uint64_t)(int64_t)({disp});'
    if op in (43, 63):
        return f'write_guest({ea}, {4 if op == 43 else 8}, r[{rt}].low);'
    if op == 35:
        return f'r[{rt}].low = sx32((uint32_t)read_guest({ea}, 4));'
    if op == 55:
        return f'r[{rt}].low = read_guest({ea}, 8);'
    if op == 0 and word & 63 == 2:
        return f'r[{word >> 11 & 31}].low = sx32((uint32_t)r[{rt}].low >> {word >> 6 & 31});'
    if op == 0 and word & 63 == 45:
        return f'r[{word >> 11 & 31}].low = r[{rs}].low + r[{rt}].low;'
    if op == 0 and word & 63 == 43:
        return f'r[{word >> 11 & 31}].low = r[{rs}].low < r[{rt}].low;'
    if op == 0 and word & 63 == 10:
        return f'if (!r[{rt}].low) r[{word >> 11 & 31}].low = r[{rs}].low;'
    if word == 12:
        return f'runtime_syscall(0x{addr:x}, r, ram);'
    return translate(word, addr)


def emit_kernel_calls(elf, offset, base, pc, output):
    """Follow direct calls up to the next init routine; check returns at runtime."""
    def word_at(addr):
        return struct.unpack_from('<I', elf, offset + addr - base)[0]

    returns = []
    for _ in range(256):
        if pc == 0x109f84:
            print(f'    return 0x{pc:x};', file=output)
            return
        word = word_at(pc)
        if word >> 26 == 3:
            returns.append(pc + 8)
            print(f'    r[31].low = 0x{pc + 8:x};', file=output)
            target = ((pc + 4) & 0xf0000000) | ((word & 0x3ffffff) << 2)
        elif word == 0x03e00008 and returns:
            target = returns.pop()
            print(f'    if (r[31].low != 0x{target:x}) abort();', file=output)
        else:
            print('    ' + statement(word, pc), file=output)
            pc += 4
            continue
        print('    ' + statement(word_at(pc + 4), pc + 4), file=output)
        pc = target
    raise ValueError('Kernel init exceeded probe instruction bound')


def emit_block(elf, offset, base, start, end, output, *, calls=None, exits=(), syscall="runtime_syscall"):
    """Translate one bounded function, including R5900 branch-likely delay slots."""
    words = {pc: struct.unpack_from('<I', elf, offset + pc - base)[0]
             for pc in range(start, end, 4)}
    labels = set()
    code = {}
    pc = start
    while pc < end:
        word = words[pc]
        op = word >> 26
        rt = word >> 16 & 31
        if op in (4, 5, 20, 21) or (op == 1 and rt in (0, 1, 3)):
            displacement = struct.unpack('<h', struct.pack('<H', word & 65535))[0]
            target = pc + 4 + 4 * displacement
            labels.add(target)
            cond = '==' if op in (4, 20) else '!='
            test = f'r[{word >> 21 & 31}].low {cond} r[{word >> 16 & 31}].low'
            delay = statement(words[pc + 4], pc + 4)
            if op == 1:
                sign_test = '<' if rt == 0 else '>='
                test = f'(int64_t)r[{word >> 21 & 31}].low {sign_test} 0'
            if op in (20, 21) or (op == 1 and rt == 3):
                code[pc] = f'if ({test}) {{ {delay} goto pc_{target:x}; }}'
            else:
                code[pc] = f'{{ int taken = {test}; {delay} if (taken) goto pc_{target:x}; }}'
        elif op == 2:
            target = ((pc + 4) & 0xf0000000) | ((word & 0x3ffffff) << 2)
            if not calls or target not in calls:
                raise ValueError(f'Unexpected tail call at {pc:#x}')
            delay = statement(words[pc + 4], pc + 4)
            code[pc] = f'{delay} return {calls[target]}();'
        elif op == 3:
            target = ((pc + 4) & 0xf0000000) | ((word & 0x3ffffff) << 2)
            delay = statement(words[pc + 4], pc + 4)
            link = f'r[31].low = 0x{pc+8:x}; {delay}'
            if target in exits:
                code[pc] = f'{link} return 0x{target:x};'
            elif calls and target in calls:
                code[pc] = f'{link} if ({calls[target]}() != 0x{pc+8:x}) abort();'
            else:
                raise ValueError(f'Unexpected guest call at {pc:#x}')
        elif word == 0x03e00008:
            delay = statement(words[pc + 4], pc + 4)
            code[pc] = f'{{ unsigned ret = (unsigned)r[31].low; {delay} return ret; }}'
        else:
            if word == 12:
                code[pc] = f'{syscall}(0x{pc:x}, r, ram);'
            else:
                code[pc] = statement(word, pc)
            pc += 4
            continue
        pc += 8
    if end in exits:
        code[end] = f'return 0x{end:x};'
    for target in labels.intersection(exits):
        code[target] = f'return 0x{target:x};'
    if labels - code.keys():
        raise ValueError('Branch outside translated block')
    for pc, line in code.items():
        if pc in labels:
            print(f'pc_{pc:x}:', file=output)
        print('    '+line, file=output)


def read_gradius_elf(image):
    with image.open('rb') as disc:
        elf = Disc(disc).lookup('SLUS_207.12')
    if hashlib.sha256(elf).hexdigest() != ELF_HASH:
        raise SystemExit('Expected Gradius V US boot ELF')
    return elf


def main():
    args = argparse.ArgumentParser(description=__doc__)
    args.add_argument('disc', type=Path)
    args.add_argument('--kernel', action='store_true', help='also generate the SetupHeap continuation')
    options = args.parse_args()
    elf = read_gradius_elf(options.disc)
    entry, phoff = struct.unpack_from('<II', elf, 24)
    kind, offset, base, _, length = struct.unpack_from('<5I', elf, phoff)
    if kind != 1 or not base <= entry < base + length:
        raise ValueError('Entry outside first load segment')
    labels = set()
    lines = {}
    pc = entry
    while pc < base + length:
        word, = struct.unpack_from('<I', elf, offset + pc - base)
        op = word >> 26
        if op in (2, 4):
            delay, = struct.unpack_from('<I', elf, offset + pc + 4 - base)
            if delay:
                raise ValueError(f'Expected nop delay slot at {pc+4:#x}')
            if op == 4:
                target = pc + 4 + 4 * struct.unpack('<h', struct.pack('<H', word & 65535))[0]
                condition = f'if (r[{word >> 21 & 31}].low == r[{word >> 16 & 31}].low) '
            else:
                target = ((pc + 4) & 0xf0000000) | ((word & 0x3ffffff) << 2)
                condition = ''
            labels.add(target)
            lines[pc] = f'{condition}goto pc_{target:x};'
            pc += 8
        else:
            lines[pc] = translate(word, pc)
            if word == 12:
                break
            pc += 4
    if word != 12 or labels - lines.keys():
        raise ValueError('Startup block is incomplete')
    build = ROOT/'build'
    build.mkdir(exist_ok=True)
    with (build/'startup.inc').open('w') as generated:
        for address, line in lines.items():
            if address in labels:
                print(f'pc_{address:x}:', file=generated)
            print('    ' + line, file=generated)
    # Translate the straight-line continuation after SetupThread so the game
    # itself consumes the return value and supplies the SetupHeap arguments.
    if options.kernel:
        with (build/'startup_heap.inc').open('w') as generated:
            for address in range(pc + 4, pc + 4 + 128, 4):
                word, = struct.unpack_from('<I', elf, offset + address - base)
                print('    ' + translate(word, address), file=generated)
                if word == 12:
                    break
            else:
                raise ValueError('Missing second startup syscall')
        # Bytes below the guest's clear loop are initialized by the ELF loader.
        (build/'kernel-image.bin').write_bytes(elf[offset:offset + (0x486400 - base)])
        with (build/'startup_calls.inc').open('w') as generated:
            emit_kernel_calls(elf, offset, base, address + 4, generated)
        for name, start, end in [('handler', 0x109eb0, 0x109ef0),
                                 ('wrapper', 0x109ef0, 0x109f00),
                                 ('caller', 0x109f84, 0x10a034)]:
            with (build/f'search_{name}.inc').open('w') as generated:
                emit_block(elf, offset, base, start, end, generated,
                           calls={0x109ef0: 'search_wrapper'}, syscall='search_syscall')
        for name, start, end, calls, exits in [
            ('call_timer2', 0x10a068, 0x10a070, {}, (0x10a6a0,)),
            ('timer2_entry', 0x10a6a0, 0x10a770,
             {0x1196a4: 'guest_memset', 0x10b968: 'init_small_pool', 0x100a50: 'add_irq'},
             (0x109da0, 0x10a7d4)),
            ('irq_disable', 0x109da0, 0x109df4, {}, ()),
            ('irq_restore', 0x109df8, 0x109e10, {}, ()),
            ('intc_enable', 0x100aa0, 0x100ab0, {}, ()),
            ('enable_cause', 0x1018a8, 0x101910,
             {0x109da0: 'irq_disable', 0x109df8: 'irq_restore', 0x100aa0: 'intc_enable'}, ()),
            ('timer2_program', 0x10a770, 0x10a7f4,
             {0x10a670: 'timer2_count', 0x10a680: 'timer2_mode', 0x10a690: 'timer2_compare',
              0x1018a8: 'enable_cause', 0x109df8: 'irq_restore'}, ()),
            ('irq_enter', 0x10ac40, 0x10ac94, {}, (0x10ac94, 0x10ade4)),
            ('irq_no_alarm', 0x10ade4, 0x10aee0,
             {0x10a680: 'timer2_mode', 0x10a9f0: 'update_alarm'}, ()),
            ('update_alarm', 0x10a9f0, 0x10aa5c,
             {0x10a690: 'timer2_compare', 0x10a680: 'timer2_mode'}, (0x10ab68, 0x10aa5c)),
            ('resume_call', 0x10a070, 0x10a078, {}, (0x10a8e0,)),
            ('timer_running', 0x10a8e0, 0x10a928,
             {0x109da0: 'irq_disable', 0x109df8: 'irq_restore'}, (0x10a928, 0x10a960)),
            ('running_return', 0x10a960, 0x10a970, {}, ()),
            ('init_small_pool', 0x10b968, 0x10b9b4, {}, ()),
            ('add_irq', 0x100a50, 0x100a60, {}, ()),
            ('call_timer', 0x10a060, 0x10a068, {}, (0x10a528,)),
            ('timer_entry', 0x10a528, 0x10a5fc,
             {0x10a4c0: 'set_handler', 0x10a4d0: 'copy_wrapper', 0x100fe0: 'flush_cache',
              0x10a518: 'lookup_wrapper'}, ()),
            ('flush_cache', 0x100fe0, 0x100ff0, {}, ()),
            ('set_handler', 0x10a4c0, 0x10a4d0, {}, ()),
            ('copy_wrapper', 0x10a4d0, 0x10a4e0, {}, ()),
            ('copy_handler', 0x10a4e0, 0x10a518, {}, ()),
            ('lookup_wrapper', 0x10a518, 0x10a528, {}, ()),
        ]:
            with (build/f'{name}.inc').open('w') as generated:
                syscall = {'copy_wrapper': 'copy_syscall', 'lookup_wrapper': 'lookup_syscall'}.get(
                    name, 'runtime_syscall')
                emit_block(elf, offset, base, start, end, generated,
                           calls=calls, exits=exits, syscall=syscall)
        # Decode the 56-byte lookup leaf at its guest execution address.
        with (build/'lookup_handler.inc').open('w') as generated:
            emit_block(elf, offset + 0x3e82a0 - base, 0x80076000,
                       0x80076000, 0x80076038, generated)
    exe = build/'startup-host'
    subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-O2',
                    '-I', str(build), str(ROOT/'src/startup_probe.c'), '-o', str(exe)], check=True)
    subprocess.run([exe], check=True, timeout=5)


if __name__ == '__main__':
    main()
