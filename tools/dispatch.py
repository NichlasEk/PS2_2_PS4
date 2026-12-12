"""Emit reachable guest basic blocks for the Linux scheduler."""
from collections import deque
import struct


def reachable_blocks(pending, word, allowed, statement, adjust_branch=None):
    """Translate direct successors and leave indirect destinations to the caller."""
    pending = deque(pending)
    blocks = {}
    def delay_slot(pc):
        instruction = word(pc)
        if instruction >> 26 == 0 and instruction & 63 == 13:
            # A compiler divide guard executes BREAK only if the divisor is zero.
            return f'*unknown_pc = 0x{pc:x}; return 0x{pc:x};'
        if instruction == 12:
            raise ValueError("Syscall in delay slot requires scheduler transfer")
        return statement(instruction, pc)

    def destination(pc):
        pending.append(pc)
        return f'0x{pc:x}u'

    while pending:
        start = pending.popleft()
        if start in blocks or not allowed(start):
            continue
        lines = blocks[start] = []
        pc = start
        while True:
            w = word(pc)
            op, rs, rt, fn = w >> 26, w >> 21 & 31, w >> 16 & 31, w & 63
            try:
                if w == 0x42000018:
                    lines.append('return guest_eret();')
                    break
                if w == 12:
                    lines.append(f'*syscall_pc = 0x{pc:x}; return {destination(pc + 4)};')
                    break
                if op in (2, 3) or (op == 0 and fn in (8, 9)):
                    indirect = op == 0
                    delay = delay_slot(pc + 4)
                    target = f'(uint32_t)r[{rs}].low' if indirect else destination((w & 0x3ffffff) << 2)
                    lines.append(f'unsigned target = {target};')
                    if op == 3 or (indirect and fn == 9):
                        rd = (w >> 11 & 31) if indirect else 31
                        lines.append(f'r[{rd}].low = {destination(pc + 8)};')
                    lines.extend([delay, 'return target;'])
                    break
                cop_branch = op in (16, 17) and rs == 8 and rt < 4
                if cop_branch or op in (4, 5, 6, 7, 20, 21, 22, 23) or (op == 1 and rt in (0, 1, 2, 3)):
                    disp = struct.unpack('<h', struct.pack('<H', w & 65535))[0]
                    if cop_branch and op == 16:
                        mask = '(read_guest(0x1000e020u, 4) & 0x3ffu)'
                        unfinished = f'({mask} & ~read_guest(0x1000e010u, 4))'
                        cond = unfinished + (' == 0' if rt & 1 else ' != 0')
                    elif cop_branch:
                        cond = '(fcr_written & (1u << 23)) ' + ('!= 0' if rt & 1 else '== 0')
                    elif op in (4, 5, 20, 21):
                        cmp = '==' if op in (4, 20) else '!='
                        cond = f'r[{rs}].low {cmp} r[{rt}].low'
                    else:
                        cmp = {6: '<=', 7: '>', 22: '<=', 23: '>'}.get(op, '<' if rt in (0, 2) else '>=')
                        cond = f'(int64_t)r[{rs}].low {cmp} 0'
                    delay = delay_slot(pc + 4)
                    if adjust_branch:
                        cond, delay = adjust_branch(pc, cond, delay)
                    lines.append(f'int taken = {cond};')
                    if op in (20, 21, 22, 23) or ((op == 1 or cop_branch) and rt in (2, 3)):
                        delay = 'if (taken) { ' + delay + ' }'
                    lines.extend([delay, f'return taken ? {destination(pc+4+4*disp)} : {destination(pc+8)};'])
                    break
                lines.append(statement(w, pc))
            except ValueError:
                lines.append(f'*unknown_pc = 0x{pc:x}; return 0x{pc:x};')
                break
            pc += 4
            if pc - start >= 256:
                lines.append(f'return {destination(pc)};')
                break
    return blocks


def generate(elf, offset, base, build, statement):
    # Observed indirect calls, scheduler callbacks, relocated syscall entries
    # and saved return addresses at the handoff from the startup probe.
    pending = deque([
        0x1001f0, 0x100b80, 0x101a60, 0x101be0, 0x102fe8, 0x1035c8,
        0x103ac0, 0x1095f0, 0x10a080, 0x18cf40, 0x18d380, 0x18eff0,
        0x18f630, 0x199f80, 0x1b7460, 0x1b75b0, 0x1b7940, 0x1b7bb0,
        0x1b8d80, 0x1b9b90, 0x1baee0, 0x1c3660, 0x1c3700, 0x1c3a10,
        0x1c3cd0, 0x1c3d20, 0x1c3ff0, 0x1c5430, 0x1c9d20, 0x289b40,
        0x80075000,
    ])
    def word(pc):
        if 0x80075000 <= pc < 0x80075330:
            pc = 0x3e7468 + pc - 0x80075000
        return struct.unpack_from('<I', elf, offset + pc - base)[0]

    # The constructor iterator at 0x100890 calls the entries in this ELF range.
    pending.extend(word(slot) for slot in range(0x471100, 0x471284, 4))
    # Indexed JR at 0x121160 checks the index against 0x79.
    pending.extend(word(0x44df30 + 4 * i) for i in range(0x79))

    # Address-taken functions often start with an aligned stack frame. Include
    # those entries even when the caller constructs its pointer at runtime.
    # Guest registration routines also materialize callback pointers via LUI
    # and ADDIU/ORI. These are candidate roots; runtime dispatch selects them.
    upper = {}
    for addr in range(base, 0x471100, 4):
        instruction = word(addr)
        op, rs, rt = instruction >> 26, instruction >> 21 & 31, instruction >> 16 & 31
        if op == 15:
            upper[rt] = (addr, (instruction & 0xffff) << 16)
        elif op in (9, 13) and rs in upper:
            at, high = upper[rs]
            imm = instruction & 0xffff
            target = high + (imm - 65536 if op == 9 and imm >= 32768 else imm)
            if addr - at <= 128 and base <= target < 0x471100 and target % 8 == 0:
                pending.append(target)
        leaf = addr % 16 == 0 and (instruction == 0x03e00008 or word(addr + 4) == 0x03e00008
                                     or instruction >> 26 == 2 or word(addr + 4) >> 26 == 2)
        if instruction & 0xffff8000 == 0x27bd8000 or leaf:
            pending.append(addr)

    # Switch tables also point to instructions inside functions. A sequence of
    # neighboring text addresses is a candidate table, even at four-byte alignment.
    table = []
    for slot in range(0x3e0000, 0x486400, 4):
        target = word(slot)
        if base <= target < 0x471100 and target % 4 == 0:
            table.append(target)
        else:
            if len(table) >= 3:
                pending.extend(table)
            table.clear()
    if len(table) >= 3:
        pending.extend(table)

    # Title scripts also embed isolated callback pointers among their operands
    # (e.g. 0x408180 -> 0x2df680). These leaves need no stack-frame prologue.
    for slot in range(0x3e0000, 0x486400, 4):
        target = word(slot)
        if base <= target < 0x471100 and target % 16 == 0:
            pending.append(target)

    def gradius_branch(pc, cond, delay):
        if (pc + 4) in (0x287c3c, 0x2885bc):
            delay = 'if (!gradius_cheat_inf_lives) { ' + delay + ' }'
        if pc == 0x2c725c:
            cond = f'gradius_cheat_invincible ? 1 : ({cond})'
        return cond, delay

    def in_text(pc):
        return base <= pc < 0x471100 or 0x80075000 <= pc < 0x80075330

    blocks = reachable_blocks(pending, word, in_text, statement, gradius_branch)
    # Small source files keep the C compiler's peak memory bounded. Unchanged
    # partitions retain their timestamps so Ninja can reuse their objects.
    def write(path, data):
        if not path.exists() or path.read_text() != data:
            path.write_text(data)

    special_pcs = {
        0x101a60, 0x11957c, 0x1195d4, 0x119680, 0x1196a4,
        0x3cf430, 0x3cf8f4, 0x3d0050, 0x3d00d4,
    }
    import re
    re_direct = re.compile(r'^return 0x([0-9a-f]+)u;$')
    re_branch = re.compile(r'^return taken \? 0x([0-9a-f]+)u : 0x([0-9a-f]+)u;$')

    groups = {}
    for pc, lines in sorted(blocks.items()):
        groups.setdefault(pc >> 16, []).append((pc, lines))
    output = build / 'dispatch'
    output.mkdir(exist_ok=True)
    # Remove stale run_page_*.c files from smaller page size
    expected_pages = {f'run_page_{page:x}.c' for page in groups}
    for old in output.glob('run_page_*.c'):
        if old.name not in expected_pages:
            old.unlink()
    dispatch = []
    for page, items in groups.items():
        # Split each 64 KiB file into 2 KiB static sub-functions (~100 blocks each)
        # so browser WASM Clang 8 compiles every page in a few seconds at -O2.
        subgroups = {}
        for pc, lines in items:
            subgroups.setdefault(pc >> 11, []).append((pc, lines))
        sub_defs = []
        sub_dispatch = []
        for sub, sitems in subgroups.items():
            sub_set = {pc for pc, _ in sitems}
            sub_special = [sp for sp in sorted(special_pcs) if (sp >> 11) == sub]
            ind_special_chk = ''.join(f' || target == 0x{sp:x}u' for sp in sub_special)
            body = []
            for pc, lines in sitems:
                no_chain = pc in special_pcs
                block_src = '\n'.join(lines)
                touches_r0 = ('r[0].' in block_src or 'r[0] =' in block_src or 'vu_qmfc2(0,' in block_src or 'merge_unaligned' in block_src)
                r0_clear = 'r[0] = (Reg){0, 0}; ' if touches_r0 else ''
                may_touch_dev = ('read_guest' in block_src or 'write_guest' in block_src or 'store_zero' in block_src or 'merge_unaligned' in block_src or 'vu_lqc2' in block_src or 'vu_sqc2' in block_src)
                dev_chk = ' || device_touched' if may_touch_dev else ''
                rewritten = []
                for line in lines:
                    m_b = re_branch.match(line)
                    m_d = re_direct.match(line)
                    if m_b:
                        t_pc = int(m_b.group(1), 16)
                        f_pc = int(m_b.group(2), 16)
                        can_t = (not no_chain) and (t_pc in sub_set) and (t_pc not in special_pcs)
                        can_f = (not no_chain) and (f_pc in sub_set) and (f_pc not in special_pcs)
                        if can_t and can_f:
                            rewritten.append(
                                f'{r0_clear}if (__builtin_expect(--budget == 0{dev_chk}, 0)) {{ *rem = budget; return taken ? 0x{t_pc:x}u : 0x{f_pc:x}u; }} '
                                f'if (taken) goto L_{t_pc:x}; else goto L_{f_pc:x};'
                            )
                        elif can_t:
                            rewritten.append(
                                f'{r0_clear}if (__builtin_expect(--budget == 0{dev_chk}, 0) || !taken) {{ *rem = budget; return taken ? 0x{t_pc:x}u : 0x{f_pc:x}u; }} '
                                f'goto L_{t_pc:x};'
                            )
                        elif can_f:
                            rewritten.append(
                                f'{r0_clear}if (__builtin_expect(--budget == 0{dev_chk}, 0) || taken) {{ *rem = budget; return taken ? 0x{t_pc:x}u : 0x{f_pc:x}u; }} '
                                f'goto L_{f_pc:x};'
                            )
                        else:
                            rewritten.append(f'*rem = budget - 1; {line}')
                    elif m_d:
                        t_pc = int(m_d.group(1), 16)
                        if (not no_chain) and (t_pc in sub_set) and (t_pc not in special_pcs):
                            rewritten.append(
                                f'{r0_clear}if (__builtin_expect(--budget == 0{dev_chk}, 0)) {{ *rem = budget; return 0x{t_pc:x}u; }} '
                                f'goto L_{t_pc:x};'
                            )
                        else:
                            rewritten.append(f'*rem = budget - 1; {line}')
                    elif line == 'return target;':
                        if not no_chain:
                            rewritten.append(
                                f'{r0_clear}if (__builtin_expect(--budget == 0{dev_chk}, 0) || (target >> 11) != {sub}u{ind_special_chk}) '
                                f'{{ *rem = budget; return target; }} pc = target; goto dispatch;'
                            )
                        else:
                            rewritten.append('*rem = budget - 1; return target;')
                    elif 'return ' in line:
                        rewritten.append(line.replace('return ', '*rem = budget - 1; return ', 1))
                    else:
                        rewritten.append(line)
                body.extend([f'case 0x{pc:x}: L_{pc:x}: {{', *rewritten, '}'])
            sub_name = f'run_sub_{sub:x}'
            sub_defs.extend([
                f'static __attribute__((noinline)) unsigned {sub_name}(unsigned pc, unsigned *rem, unsigned *syscall_pc, unsigned *unknown_pc) {{',
                'unsigned budget = *rem;',
                'dispatch: switch (pc) {',
                *body,
                'default: *unknown_pc = pc; *rem = budget - 1; return pc;',
                '}',
                '}',
            ])
            sub_dispatch.append(f'case {sub}u: return {sub_name}(pc, rem, syscall_pc, unknown_pc);')
        name = f'run_page_{page:x}'
        signature = f'unsigned {name}(unsigned pc, unsigned *rem, unsigned *syscall_pc, unsigned *unknown_pc)'
        write(output / f'{name}.c', '\n'.join([
            '#include "dispatch_state.h"',
            *sub_defs,
            signature + ' {',
            'switch (pc >> 11) {',
            *sub_dispatch,
            'default: *unknown_pc = pc; *rem = *rem - 1; return pc;',
            '}',
            '}',
            '',
        ]))
        dispatch.append(f'case {page}: {{ extern {signature}; return {name}(pc, rem, syscall_pc, unknown_pc); }}')
    write(build/'dispatch.inc', '\n'.join(dispatch) + '\n')
    write(build/'dispatch_addresses.inc', ''.join(f'0x{pc:x},\n' for pc in sorted(blocks)))
    write(build/'dispatch_sources.cmake', 'set(gradius_pages\n' +
          ''.join(f'  "${{root}}/build/dispatch/run_page_{page:x}.c"\n' for page in groups) + ')\n')
