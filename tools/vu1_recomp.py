"""Static whole-microprogram VU1-to-C++ SSE4.1 recompiler for Gradius V.

Reads one or more 256-call VU1 replay captures (33448-byte Sample records),
extracts every distinct 16 KiB VU1 microcode image, performs static CFG,
3-cycle lane-exact hazard analysis, and dead-flag liveness analysis, and emits
a shared C++ control-flow graph inside VU1Interpreter::run() using SSE4.1
vector math and block-relative issue cycles.

Unrecognized microcode images automatically fall back to vu_native.py / interpreter.
"""
import argparse
import hashlib
import re
import struct
from pathlib import Path

SAMPLE_SIZE = 33448
CODE_OFF = SAMPLE_SIZE - 32768
BRANCH_HI7 = {0x20, 0x21, 0x24, 0x25, 0x28, 0x29, 0x2C, 0x2D, 0x2E, 0x2F}
DIRECT_BRANCH_HI7 = {0x20, 0x21, 0x28, 0x29, 0x2C, 0x2D, 0x2E, 0x2F}
FLAG_READ_HI7 = {0x14, 0x15, 0x16, 0x17, 0x18, 0x1A, 0x1B}


def fnv1a64(data: bytes) -> int:
    h = 14695981039346656037
    for b in data:
        h = ((h ^ b) * 1099511628211) & 0xFFFFFFFFFFFFFFFF
    return h


def dest_to_sse_blend(dest: int) -> int:
    return ((dest & 8) >> 3) | ((dest & 4) >> 1) | ((dest & 2) << 1) | ((dest & 1) << 3)


def sign_ext(val: int, bits: int) -> int:
    sign = 1 << (bits - 1)
    return (val & (sign - 1)) - (val & sign)


def decode_upper_info(hi: int):
    dest = (hi >> 21) & 0xF
    ft = (hi >> 16) & 0x1F
    fs = (hi >> 11) & 0x1F
    fd = (hi >> 6) & 0x1F
    op = hi & 0x3F
    bc = hi & 3
    bc_lane = 8 >> bc
    reads = []
    write = (0, 0)
    writes_flags = False
    reads_q = False

    if op < 0x3C:
        if op <= 0x1B:
            reads = [(fs, dest), (ft, bc_lane)]
            write = (fd, dest)
            writes_flags = op not in range(0x10, 0x18)
        elif op in (0x1C, 0x20, 0x21, 0x24, 0x25):
            reads = [(fs, dest)]
            write = (fd, dest)
            writes_flags = True
            reads_q = True
        elif op in (0x1D, 0x1F):
            reads = [(fs, dest)]
            write = (fd, dest)
        elif op in (0x1E, 0x22, 0x23, 0x26, 0x27):
            reads = [(fs, dest)]
            write = (fd, dest)
            writes_flags = True
        elif op in (0x28, 0x29, 0x2A, 0x2C, 0x2D):
            reads = [(fs, dest), (ft, dest)]
            write = (fd, dest)
            writes_flags = True
        elif op in (0x2B, 0x2F):
            reads = [(fs, dest), (ft, dest)]
            write = (fd, dest)
        elif op == 0x2E:
            reads = [(fs, 0xE), (ft, 0xE)]
            write = (fd, 0xE)
            writes_flags = True
        return reads, write, writes_flags, reads_q, False

    spec = (hi & 3) | ((hi >> 4) & 0x7C)
    if spec in (0x2F, 0x30):
        return [], (0, 0), False, False, True
    if spec <= 0x0F or (0x18 <= spec <= 0x1B):
        reads = [(fs, dest), (ft, bc_lane)]
        writes_flags = True
    elif spec in (0x1C, 0x20, 0x21, 0x24, 0x25):
        reads = [(fs, dest)]
        writes_flags = True
        reads_q = True
    elif spec in (0x1E, 0x22, 0x23, 0x26, 0x27):
        reads = [(fs, dest)]
        writes_flags = True
    elif spec in (0x28, 0x29, 0x2A, 0x2C, 0x2D):
        reads = [(fs, dest), (ft, dest)]
        writes_flags = True
    elif spec == 0x2E:
        reads = [(fs, 0xE), (ft, 0xE)]
        writes_flags = True
    elif 0x10 <= spec <= 0x17:
        reads = [(fs, dest)]
        write = (ft, dest)
    elif spec == 0x1D:
        reads = [(fs, dest)]
        write = (ft, dest)
    elif spec == 0x1F:
        reads = [(fs, 0xE), (ft, 0x1)]
    return reads, write, writes_flags, reads_q, False


def decode_lower_info(lo: int, i_bit: bool):
    """Return (reads, write, is_branch, branch_tgt_rel, reads_flags, is_nop, vi_write_reg)."""
    if i_bit:
        return [], (0, 0), False, None, False, False, 0
    hi7 = (lo >> 25) & 0x7F
    dest = (lo >> 21) & 0xF
    ft = (lo >> 16) & 0x1F
    fs = (lo >> 11) & 0x1F
    vit = (lo >> 16) & 0xF
    vis = (lo >> 11) & 0xF
    vid = (lo >> 6) & 0xF
    reads = []
    write = (0, 0)
    vi_w = 0
    if hi7 == 0x00:  # LQ
        write = (ft, dest)
    elif hi7 == 0x01:  # SQ
        reads = [(fs, dest)]
    elif hi7 == 0x04:  # ILW
        vi_w = vit
    elif hi7 in (0x08, 0x09):  # IADDIU, ISUBIU
        vi_w = vit
    elif hi7 in (0x10, 0x12, 0x13):  # FCEQ, FCAND, FCOR
        vi_w = 1
    elif hi7 in FLAG_READ_HI7:
        vi_w = vit if hi7 != 0x15 else 0
        return [], (0, 0), False, None, True, False, vi_w
    elif hi7 == 0x1C:  # FCGET
        vi_w = vit
    elif hi7 in BRANCH_HI7:
        rel = sign_ext(lo & 0x7FF, 11) if hi7 in DIRECT_BRANCH_HI7 else None
        return [], (0, 0), True, rel, False, False, (vit if hi7 in (0x21, 0x25) else 0)
    elif hi7 == 0x40:
        lop = lo & 0x3F
        if lop in (0x30, 0x31, 0x34, 0x35):  # IADD, ISUB, IAND, IOR
            vi_w = vid
        elif lop == 0x32:  # IADDI
            vi_w = vit
        elif lop >= 0x3C:
            spec = (lo & 3) | ((lo >> 4) & 0x7C)
            if spec == 0x30:
                if ft == 0:
                    return [], (0, 0), False, None, False, True, 0
                reads = [(fs, dest)]
                write = (ft, dest)
            elif spec == 0x31:
                reads = [(fs, 0xF)]
                write = (ft, dest)
            elif spec in (0x34, 0x36):
                write = (ft, dest)
                vi_w = vis
            elif spec in (0x35, 0x37):
                reads = [(fs, dest)]
                vi_w = vit
            elif spec == 0x38:
                fsf = (lo >> 21) & 3
                ftf = (lo >> 23) & 3
                reads = [(fs, 8 >> fsf), (ft, 8 >> ftf)]
            elif spec == 0x39:
                ftf = (lo >> 23) & 3
                reads = [(ft, 8 >> ftf)]
            elif spec == 0x3A:
                fsf = (lo >> 21) & 3
                ftf = (lo >> 23) & 3
                reads = [(fs, 8 >> fsf), (ft, 8 >> ftf)]
            elif spec == 0x3C:
                fsf = (lo >> 21) & 3
                reads = [(fs, 8 >> fsf)]
                vi_w = vit
            elif spec == 0x3D:
                write = (ft, dest)
            elif spec == 0x3E:
                vi_w = vit
            elif spec in (0x40, 0x41, 0x64):
                write = (ft, dest)
            elif spec in (0x42, 0x43):
                fsf = (lo >> 21) & 3
                reads = [(fs, 8 >> fsf)]
            elif spec in (0x68, 0x69):
                vi_w = vit
            elif 0x70 <= spec <= 0x7E and spec != 0x7B:
                reads = [(fs, 0xF)]
    return reads, write, False, None, False, False, vi_w


def analyze_program(code: bytes, base_slot: int = 0):
    pairs = []
    last_nz = 0
    total_slots = len(code) // 8
    partial = (base_slot != 0 or total_slots < 2048)
    for s in range(total_slots):
        lo, hi = struct.unpack_from('<2I', code, s * 8)
        if lo != 0 or hi != 0:
            last_nz = s
        i_bit = bool(hi & (1 << 31))
        e_bit = bool(hi & (1 << 30))
        d_bit = bool(hi & (1 << 28))
        t_bit = bool(hi & (1 << 27))
        u_reads, u_write, u_flags, u_reads_q, u_nop = decode_upper_info(hi)
        l_reads, l_write, l_br, l_rel, l_reads_flags, l_nop, l_vi_w = decode_lower_info(lo, i_bit)
        pairs.append({
            'slot': base_slot + s, 'lo': lo, 'hi': hi,
            'i_bit': i_bit, 'e_bit': e_bit, 'd_bit': d_bit, 't_bit': t_bit,
            'u_reads': u_reads, 'u_write': u_write, 'u_flags': u_flags,
            'u_reads_q': u_reads_q, 'u_nop': u_nop,
            'l_reads': l_reads, 'l_write': l_write, 'l_br': l_br,
            'l_rel': l_rel, 'l_reads_flags': l_reads_flags, 'l_nop': l_nop,
            'l_vi_w': l_vi_w,
        })
    pair_count = min(total_slots, last_nz + 2)

    for s in range(pair_count):
        p = pairs[s]
        touched = [0] * 32
        flag_hazard = False
        conservative = False

        def visit(cur, depth, pending_tgt):
            nonlocal flag_hazard, conservative
            if conservative or depth > 3:
                return
            if cur < 0 or cur >= pair_count:
                conservative = True
                return
            cp = pairs[cur]
            if depth > 0:
                for reg, lanes in cp['u_reads']:
                    touched[reg] |= lanes
                for reg, lanes in cp['l_reads']:
                    touched[reg] |= lanes
                if cp['u_write'][0]:
                    touched[cp['u_write'][0]] |= cp['u_write'][1]
                if cp['l_write'][0]:
                    touched[cp['l_write'][0]] |= cp['l_write'][1]
                if cp['l_reads_flags']:
                    flag_hazard = True
            if depth == 3:
                return
            if cp['d_bit'] or cp['t_bit'] or cp['e_bit']:
                conservative = True
                return
            if pending_tgt is not None:
                visit(pending_tgt, depth + 1, None)
                return
            if cp['l_br']:
                if cp['l_rel'] is None:
                    conservative = True
                    return
                tgt = cur + 1 + cp['l_rel']
                if tgt < 0 or tgt >= pair_count:
                    conservative = True
                    return
                visit(cur + 1, depth + 1, tgt)
                hi7 = (cp['lo'] >> 25) & 0x7F
                if hi7 not in (0x20, 0x21):
                    visit(cur + 1, depth + 1, None)
                return
            visit(cur + 1, depth + 1, None)

        if s > 0 and pairs[s - 1]['l_br']:
            br = pairs[s - 1]
            if br['l_rel'] is None:
                conservative = True
            else:
                btgt = (s - 1) + 1 + br['l_rel']
                visit(btgt, 1, None)
                hi7_br = (br['lo'] >> 25) & 0x7F
                if hi7_br not in (0x20, 0x21):
                    visit(s + 1, 1, None)
        else:
            visit(s, 0, None)
        u_reg, u_lanes = p['u_write']
        l_reg, l_lanes = p['l_write']
        same_overlap = (u_reg != 0 and u_reg == l_reg and (u_lanes & l_lanes) != 0)
        p['upper_direct'] = (not conservative and not same_overlap and u_reg != 0 and
                             (touched[u_reg] & u_lanes) == 0)
        p['lower_direct'] = (not conservative and not same_overlap and l_reg != 0 and
                             (touched[l_reg] & l_lanes) == 0)
        p['flag_direct'] = (not conservative and not flag_hazard and not p['l_reads_flags'])
        # Track whether this slot can immediately precede a branch (linearly or as a delay slot).
        next_br = (s + 1 < pair_count and pairs[s + 1]['l_br']) or (partial and s == pair_count - 1)
        delay_to_br = False
        if s > 0 and pairs[s - 1]['l_br']:
            br = pairs[s - 1]
            if br['l_rel'] is None:
                delay_to_br = True  # JR/JALR can jump to a branch
            else:
                btgt = (s - 1) + 1 + br['l_rel']
                if (0 <= btgt < pair_count and pairs[btgt]['l_br']) or (partial and not (0 <= btgt < pair_count)):
                    delay_to_br = True
                if s + 1 < pair_count and pairs[s + 1]['l_br']:
                    delay_to_br = True
        p['next_is_branch'] = next_br or delay_to_br
        p['prev_writes_vi'] = True  # Always use readBranchVi() on branches (1 check, 100% sound across jumps)

    # Backward liveness for MAC/status flags across the 4-cycle FMAC pipeline.
    # Bit k (0..3) means a flag reader is reachable in k cycles; bit 4 (0x10)
    # means >= 4 cycles. A u_flags write only satisfies/kills bit 4 because its
    # flags take 4 cycles to retire.
    live_in = [0] * pair_count
    live_out = [0] * pair_count
    indirect_live = [False] * pair_count
    succs = [[] for _ in range(pair_count)]
    for s in range(pair_count):
        p = pairs[s]
        if p['e_bit']:
            continue
        if s > 0 and pairs[s - 1]['l_br']:
            br = pairs[s - 1]
            if br['l_rel'] is None:
                indirect_live[s] = True
            else:
                btgt = (s - 1) + 1 + br['l_rel']
                if 0 <= btgt < pair_count:
                    succs[s].append(btgt)
                else:
                    indirect_live[s] = True
                hi7_br = (br['lo'] >> 25) & 0x7F
                if hi7_br not in (0x20, 0x21):
                    if s + 1 < pair_count:
                        succs[s].append(s + 1)
                    else:
                        indirect_live[s] = True
            continue
        if p['l_br']:
            if p['l_rel'] is not None:
                tgt = s + 1 + p['l_rel']
                if 0 <= tgt < pair_count:
                    succs[s].append(tgt)
                else:
                    indirect_live[s] = True
                hi7 = (p['lo'] >> 25) & 0x7F
                if hi7 not in (0x20, 0x21):
                    if s + 2 < pair_count:
                        succs[s].append(s + 2)
                    else:
                        indirect_live[s] = True
                if s + 1 < pair_count:
                    succs[s].append(s + 1)
                else:
                    indirect_live[s] = True
            else:
                indirect_live[s] = True
                if s + 1 < pair_count:
                    succs[s].append(s + 1)
        else:
            if s + 1 < pair_count:
                succs[s].append(s + 1)
            else:
                indirect_live[s] = True

    changed = True
    while changed:
        changed = False
        for s in range(pair_count - 1, -1, -1):
            p = pairs[s]
            su = 0x10 if indirect_live[s] else 0
            for nx in succs[s]:
                su |= live_in[nx]
            out_v = ((su & 0x0F) << 1) | (su & 0x10)
            in_v = (1 if p['l_reads_flags'] else 0) | (out_v & (0x0F if p['u_flags'] else 0x1F))
            if out_v != live_out[s] or in_v != live_in[s]:
                live_out[s] = out_v
                live_in[s] = in_v
                changed = True

    for s in range(pair_count):
        p = pairs[s]
        p['flag_dead'] = (p['u_flags'] and (live_out[s] & 0x18) == 0 and not p['e_bit'] and not p['l_br'])

    # Local WAW pipeline ordering fix: a direct write at slot s can only be clobbered
    # by an older in-flight pipelined write issued within the preceding 3 cycles.
    # Build reverse CFG edges (predecessors) and walk at most 3 cycles backward.
    preds = [[] for _ in range(pair_count)]
    for s in range(pair_count):
        p = pairs[s]
        if p['e_bit']:
            continue
        if s > 0 and pairs[s - 1]['l_br']:
            br = pairs[s - 1]
            if br['l_rel'] is not None:
                btgt = (s - 1) + 1 + br['l_rel']
                if 0 <= btgt < pair_count:
                    preds[btgt].append(s)
                hi7_br = (br['lo'] >> 25) & 0x7F
                if hi7_br not in (0x20, 0x21) and s + 1 < pair_count:
                    preds[s + 1].append(s)
        elif p['l_br']:
            if s + 1 < pair_count:
                preds[s + 1].append(s)
        else:
            if s + 1 < pair_count:
                preds[s + 1].append(s)

    def has_recent_pipelined_write(start_slot, reg, lanes):
        stack = [(pr, 1) for pr in preds[start_slot]]
        seen = set()
        while stack:
            cur, depth = stack.pop()
            if (cur, depth) in seen:
                continue
            seen.add((cur, depth))
            cp = pairs[cur]
            if cp['u_write'][0] == reg and not cp['upper_direct'] and (cp['u_write'][1] & lanes):
                return True
            if cp['l_write'][0] == reg and not cp['lower_direct'] and (cp['l_write'][1] & lanes):
                return True
            if depth < 3:
                for pr in preds[cur]:
                    stack.append((pr, depth + 1))
        return False

    changed_waw = True
    while changed_waw:
        changed_waw = False
        for s in range(pair_count):
            p = pairs[s]
            u_reg, u_lanes = p['u_write']
            l_reg, l_lanes = p['l_write']
            if u_reg and p['upper_direct'] and has_recent_pipelined_write(s, u_reg, u_lanes):
                p['upper_direct'] = False
                changed_waw = True
            if l_reg and p['lower_direct'] and has_recent_pipelined_write(s, l_reg, l_lanes):
                p['lower_direct'] = False
                changed_waw = True

    # Track which (reg, lanes) can EVER be written via reserveVfWrite (non-direct)
    non_direct_regs = [0xF] * 32 if partial else [0] * 32
    for s in range(pair_count):
        p = pairs[s]
        if p['u_write'][0] and not p['upper_direct']:
            non_direct_regs[p['u_write'][0]] |= p['u_write'][1]
        if p['l_write'][0] and not p['lower_direct']:
            non_direct_regs[p['l_write'][0]] |= p['l_write'][1]

    for s in range(pair_count):
        p = pairs[s]
        stall_reads = {}
        for reg, lanes in p['u_reads'] + p['l_reads']:
            if reg != 0 and (non_direct_regs[reg] & lanes):
                stall_reads[reg] = stall_reads.get(reg, 0) | (lanes & non_direct_regs[reg])
        p['vf_stall_reads'] = sorted(stall_reads.items())

    return pairs[:pair_count]


def emit_sse_store(dst_expr: str, val_expr: str, dest: int) -> str:
    if dest == 0:
        return ''
    if dest == 0xF:
        return f'_mm_storeu_ps({dst_expr}, {val_expr});'
    mask = dest_to_sse_blend(dest)
    return f'_mm_storeu_ps({dst_expr}, _mm_blend_ps(_mm_loadu_ps({dst_expr}), {val_expr}, {mask}));'


def sync_before_reserve(pair):
    # The fused programs pass issueCycle directly to reserveVfWrite.
    # Stalls, retirement, interpreter calls and exits publish their own clock.
    return '' if pair.get('direct_scalar') else 'm_cycle = issueCycle; '


def emit_upper_sse(p, indent: str):
    hi = p['hi']
    if p['u_nop']:
        return [], [], False

    dest = (hi >> 21) & 0xF
    ft = (hi >> 16) & 0x1F
    fs = (hi >> 11) & 0x1F
    op = hi & 0x3F
    bc = hi & 3

    def bcast_ft():
        return f'_mm_set1_ps(vf[{ft}][{bc}])'

    def load_fs():
        return f'_mm_loadu_ps(vf[{fs}])'

    def load_ft():
        return f'_mm_loadu_ps(vf[{ft}])'

    def load_acc():
        return '_mm_loadu_ps(acc)'

    def load_i():
        return '_mm_set1_ps(m_state.i)'

    def load_q():
        return '_mm_set1_ps(m_state.q)'

    expr = None
    to_acc = False
    is_fmac_flags = p['u_flags']
    write_reg = p['u_write'][0]

    if op < 0x3C:
        if 0x00 <= op <= 0x03: expr = f'_mm_add_ps({load_fs()}, {bcast_ft()})'
        elif 0x04 <= op <= 0x07: expr = f'_mm_sub_ps({load_fs()}, {bcast_ft()})'
        elif 0x08 <= op <= 0x0B: expr = f'_mm_add_ps({load_acc()}, _mm_mul_ps({load_fs()}, {bcast_ft()}))'
        elif 0x0C <= op <= 0x0F: expr = f'_mm_sub_ps({load_acc()}, _mm_mul_ps({load_fs()}, {bcast_ft()}))'
        elif 0x10 <= op <= 0x13: expr = f'_mm_max_ps({load_fs()}, {bcast_ft()})'
        elif 0x14 <= op <= 0x17: expr = f'_mm_min_ps({load_fs()}, {bcast_ft()})'
        elif 0x18 <= op <= 0x1B: expr = f'_mm_mul_ps({load_fs()}, {bcast_ft()})'
        elif op == 0x1C: expr = f'_mm_mul_ps({load_fs()}, {load_q()})'
        elif op == 0x1D: expr = f'_mm_max_ps({load_fs()}, {load_i()})'
        elif op == 0x1E: expr = f'_mm_mul_ps({load_fs()}, {load_i()})'
        elif op == 0x1F: expr = f'_mm_min_ps({load_fs()}, {load_i()})'
        elif op == 0x20: expr = f'_mm_add_ps({load_fs()}, {load_q()})'
        elif op == 0x21: expr = f'_mm_add_ps({load_acc()}, _mm_mul_ps({load_fs()}, {load_q()}))'
        elif op == 0x22: expr = f'_mm_add_ps({load_fs()}, {load_i()})'
        elif op == 0x23: expr = f'_mm_add_ps({load_acc()}, _mm_mul_ps({load_fs()}, {load_i()}))'
        elif op == 0x24: expr = f'_mm_sub_ps({load_fs()}, {load_q()})'
        elif op == 0x25: expr = f'_mm_sub_ps({load_acc()}, _mm_mul_ps({load_fs()}, {load_q()}))'
        elif op == 0x26: expr = f'_mm_sub_ps({load_fs()}, {load_i()})'
        elif op == 0x27: expr = f'_mm_sub_ps({load_acc()}, _mm_mul_ps({load_fs()}, {load_i()}))'
        elif op == 0x28: expr = f'_mm_add_ps({load_fs()}, {load_ft()})'
        elif op == 0x29: expr = f'_mm_add_ps({load_acc()}, _mm_mul_ps({load_fs()}, {load_ft()}))'
        elif op == 0x2A: expr = f'_mm_mul_ps({load_fs()}, {load_ft()})'
        elif op == 0x2B: expr = f'_mm_max_ps({load_fs()}, {load_ft()})'
        elif op == 0x2C: expr = f'_mm_sub_ps({load_fs()}, {load_ft()})'
        elif op == 0x2D: expr = f'_mm_sub_ps({load_acc()}, _mm_mul_ps({load_fs()}, {load_ft()}))'
        elif op == 0x2E:  # OPMSUB: acc - (fs.yzx * ft.zxy)
            expr = f'_mm_sub_ps({load_acc()}, _mm_mul_ps(_mm_shuffle_ps({load_fs()}, {load_fs()}, _MM_SHUFFLE(3,0,2,1)), _mm_shuffle_ps({load_ft()}, {load_ft()}, _MM_SHUFFLE(3,1,0,2))))'
        elif op == 0x2F: expr = f'_mm_min_ps({load_fs()}, {load_ft()})'
    else:
        spec = (hi & 3) | ((hi >> 4) & 0x7C)
        to_acc = True
        if 0x00 <= spec <= 0x03: expr = f'_mm_add_ps({load_fs()}, {bcast_ft()})'
        elif 0x04 <= spec <= 0x07: expr = f'_mm_sub_ps({load_fs()}, {bcast_ft()})'
        elif 0x08 <= spec <= 0x0B: expr = f'_mm_add_ps({load_acc()}, _mm_mul_ps({load_fs()}, {bcast_ft()}))'
        elif 0x0C <= spec <= 0x0F: expr = f'_mm_sub_ps({load_acc()}, _mm_mul_ps({load_fs()}, {bcast_ft()}))'
        elif spec == 0x10:
            to_acc = False; expr = f'_mm_cvtepi32_ps(_mm_castps_si128({load_fs()}))'
        elif spec == 0x11:
            to_acc = False; expr = f'_mm_mul_ps(_mm_cvtepi32_ps(_mm_castps_si128({load_fs()})), _mm_set1_ps(1.0f / 16.0f))'
        elif spec == 0x12:
            to_acc = False; expr = f'_mm_mul_ps(_mm_cvtepi32_ps(_mm_castps_si128({load_fs()})), _mm_set1_ps(1.0f / 4096.0f))'
        elif spec == 0x13:
            to_acc = False; expr = f'_mm_mul_ps(_mm_cvtepi32_ps(_mm_castps_si128({load_fs()})), _mm_set1_ps(1.0f / 32768.0f))'
        elif spec == 0x14:
            to_acc = False; expr = f'_mm_castsi128_ps(_mm_cvttps_epi32({load_fs()}))'
        elif spec == 0x15:
            to_acc = False; expr = f'_mm_castsi128_ps(_mm_cvttps_epi32(_mm_mul_ps({load_fs()}, _mm_set1_ps(16.0f))))'
        elif spec == 0x16:
            to_acc = False; expr = f'_mm_castsi128_ps(_mm_cvttps_epi32(_mm_mul_ps({load_fs()}, _mm_set1_ps(4096.0f))))'
        elif spec == 0x17:
            to_acc = False; expr = f'_mm_castsi128_ps(_mm_cvttps_epi32(_mm_mul_ps({load_fs()}, _mm_set1_ps(32768.0f))))'
        elif 0x18 <= spec <= 0x1B: expr = f'_mm_mul_ps({load_fs()}, {bcast_ft()})'
        elif spec == 0x1C: expr = f'_mm_mul_ps({load_fs()}, {load_q()})'
        elif spec == 0x1D:
            to_acc = False
            expr = f'_mm_andnot_ps(_mm_set1_ps(-0.0f), {load_fs()})'
        elif spec == 0x1E: expr = f'_mm_mul_ps({load_fs()}, {load_i()})'
        elif spec == 0x1F:  # CLIP inline
            if p.get('direct_scalar'):
                return [f'{indent}issueClip(vf[{fs}], vf[{ft}][3], issueCycle);'], [], False
            return [f'{indent}m_cycle = issueCycle; execClipInline(vf[{fs}], vf[{ft}][3]); nextEvent = std::min(nextEvent, issueCycle + 4u);'], [], False
        elif spec == 0x20: expr = f'_mm_add_ps({load_fs()}, {load_q()})'
        elif spec == 0x21: expr = f'_mm_add_ps({load_acc()}, _mm_mul_ps({load_fs()}, {load_q()}))'
        elif spec == 0x22: expr = f'_mm_add_ps({load_fs()}, {load_i()})'
        elif spec == 0x23: expr = f'_mm_add_ps({load_acc()}, _mm_mul_ps({load_fs()}, {load_i()}))'
        elif spec == 0x24: expr = f'_mm_sub_ps({load_fs()}, {load_q()})'
        elif spec == 0x25: expr = f'_mm_sub_ps({load_acc()}, _mm_mul_ps({load_fs()}, {load_q()}))'
        elif spec == 0x26: expr = f'_mm_sub_ps({load_fs()}, {load_i()})'
        elif spec == 0x27: expr = f'_mm_sub_ps({load_acc()}, _mm_mul_ps({load_fs()}, {load_i()}))'
        elif spec == 0x28: expr = f'_mm_add_ps({load_fs()}, {load_ft()})'
        elif spec == 0x29: expr = f'_mm_add_ps({load_acc()}, _mm_mul_ps({load_fs()}, {load_ft()}))'
        elif spec == 0x2A: expr = f'_mm_mul_ps({load_fs()}, {load_ft()})'
        elif spec == 0x2C: expr = f'_mm_sub_ps({load_fs()}, {load_ft()})'
        elif spec == 0x2D: expr = f'_mm_sub_ps({load_acc()}, _mm_mul_ps({load_fs()}, {load_ft()}))'
        elif spec == 0x2E:  # OPMULA: acc = fs.yzx * ft.zxy
            expr = f'_mm_mul_ps(_mm_shuffle_ps({load_fs()}, {load_fs()}, _MM_SHUFFLE(3,0,2,1)), _mm_shuffle_ps({load_ft()}, {load_ft()}, _MM_SHUFFLE(3,1,0,2)))'

    if expr is None:
        # Rare upper op (CLIP, ITOF*, FTOI*, OPMULA, OPMSUB) -> exact execUpper
        comp = []
        commit = []
        if write_reg != 0:
            comp.append(f'{indent}const __m128 uSaved = _mm_loadu_ps(vf[{write_reg}]);')
            comp.append(f'{indent}m_state.pc = {p["slot"] * 8}u;')
            comp.append(f'{indent}execUpper(0x{hi:08x}u);')
            comp.append(f'{indent}const __m128 uNew = _mm_loadu_ps(vf[{write_reg}]);')
            comp.append(f'{indent}_mm_storeu_ps(vf[{write_reg}], uSaved);')
            if p['upper_direct']:
                commit.append(f'{indent}_mm_storeu_ps(vf[{write_reg}], uNew);')
            else:
                commit.append(f'{indent}{sync_before_reserve(p)}float *uDst = reserveVfWrite(masks, m_vfWritePipeline, issueCycle, {write_reg}u, {p["u_write"][1]}u);')
                commit.append(f'{indent}_mm_storeu_ps(uDst, uNew); nextEvent = std::min(nextEvent, issueCycle + 4u);')
        else:
            comp.append(f'{indent}m_state.pc = {p["slot"] * 8}u; m_cycle = issueCycle;')
            comp.append(f'{indent}execUpper(0x{hi:08x}u); nextEvent = std::min(nextEvent, issueCycle + 1u);')
        return comp, commit, False

    comp = [f'{indent}const __m128 uRes = {expr};']
    if is_fmac_flags:
        if p['flag_dead']:
            comp.append('#ifdef GRADIUS_VU1_EXACT_FLAGS')
            comp.append(f'{indent}updateFlagsSse(issueCycle, uRes, {dest}u, {"true" if p["flag_direct"] else "false"});')
            comp.append('#endif')
        else:
            comp.append(f'{indent}updateFlagsSse(issueCycle, uRes, {dest}u, {"true" if p["flag_direct"] else "false"});')

    commit = []
    if to_acc:
        commit.append(f'{indent}{emit_sse_store("acc", "uRes", dest)}')
    elif write_reg != 0:
        if p['upper_direct']:
            commit.append(f'{indent}{emit_sse_store(f"vf[{write_reg}]", "uRes", dest)}')
        else:
            commit.append(f'{indent}{sync_before_reserve(p)}float *uDst = reserveVfWrite(masks, m_vfWritePipeline, issueCycle, {write_reg}u, {dest}u);')
            commit.append(f'{indent}_mm_storeu_ps(uDst, uRes); nextEvent = std::min(nextEvent, issueCycle + 4u);')
    return comp, commit, False


# Match the signed bit comparisons in the scalar CLIP implementation.
# Interleaving positive and negative masks puts each axis in two adjacent bits.
CLIP_LAMBDAS = """        auto writeClip = [&](uint32_t clip, uint64_t clock) {
            m_workingClip = clip & 0xFFFFFFu;
            auto &entry = m_flagPipeline[masks.flagSlot(clock)];
            entry.clip = m_workingClip;
            entry.writesClip = true;
            nextEvent = std::min(nextEvent, clock + 4u);
        };
        auto issueClip = [&](const float *v, float w, uint64_t clock) {
            uint32_t wb;
            std::memcpy(&wb, &w, sizeof(wb));
            const auto lim = _mm_set1_epi32(std::max(wb & 0x7fffffffu, 0x007fffffu));
            const auto bits = _mm_castps_si128(_mm_loadu_ps(v));
            const auto negated = _mm_xor_si128(bits, _mm_set1_epi32(INT32_MIN));
            const auto pos = _mm_cmpgt_epi32(bits, lim);
            const auto neg = _mm_cmpgt_epi32(negated, lim);
            const auto xy = _mm_unpacklo_epi32(pos, neg);
            const auto zw = _mm_unpackhi_epi32(pos, neg);
            const unsigned flags = _mm_movemask_ps(_mm_castsi128_ps(xy)) |
                                   ((_mm_movemask_ps(_mm_castsi128_ps(zw)) & 3u) << 4);
            writeClip((m_workingClip << 6) | flags, clock);
        };"""


# Inline the interpreter's one-instruction branch backup for constant VI
# indices, including register zero and jumps entering a branch directly.
BRANCH_VI_LAMBDAS = """        auto readBranchVi = [&](unsigned reg) -> int32_t {
            if (!reg) return 0;
            return m_viBranchBackupValid && m_viBranchBackupReg == reg ? m_viBranchBackupValue : vi[reg];
        };
        auto recordViWriteForBranch = [&](unsigned reg, int32_t value) {
            if (reg) {
                m_viBranchBackupValue = value;
                m_viBranchBackupReg = reg;
                m_viBranchBackupValid = true;
            }
        };
"""


# The fused kernels can issue Q directly after the existing FDIV
# interlock. Q ignores lane flags, so operands and results use the same
# signed-zero and finite-magnitude normalization.
DIV_LAMBDA = """        auto issueDiv = [&](float numerator, float denominator, uint64_t clock) {
            auto clean = [](float value) {
                uint32_t bits;
                std::memcpy(&bits, &value, 4u);
                const uint32_t mag = bits & 0x7fffffffu;
                bits = (bits & 0x80000000u) | (mag < 0x00800000u ? 0u : std::min(mag, 0x7f7fffffu));
                std::memcpy(&value, &bits, 4u);
                return value;
            };
            const float num = clean(numerator), den = clean(denominator);
            float result;
            uint32_t di = 0;
            if (den == 0.0f) {
                di = num == 0.0f ? 0x10u : 0x20u;
                result = std::signbit(num) != std::signbit(den) ? -0x1.fffffep127f : 0x1.fffffep127f;
            } else {
                result = clean(num / den);
            }
            m_fdiv.valid = true;
            m_fdiv.readyCycle = clock + 7u;
            m_fdiv.value = result;
            m_fdiv.statusDi = di;
            nextEvent = std::min(nextEvent, clock + 7u);
        };
"""


def normalized_immediate(bits):
    mag = bits & 0x7fffffff
    return (bits & 0x80000000) | (0 if mag < 0x00800000 else min(mag, 0x7f7fffff))


def emit_lower_inline(p, indent: str):
    lo = p['lo']
    if p['i_bit']:
        if p.get('direct_scalar'):
            bits = normalized_immediate(lo)
            return [f'{indent}{{ const uint32_t ibits = 0x{bits:08x}u; std::memcpy(&m_state.i, &ibits, 4u); }}']
        return [
            f'{indent}{{ float immf; const uint32_t ibits = 0x{lo:08x}u; std::memcpy(&immf, &ibits, 4u); m_state.i = normalizeOperand(immf); }}'
        ]
    if p['l_nop']:
        return []

    hi7 = (lo >> 25) & 0x7F
    dest = (lo >> 21) & 0xF
    fs = (lo >> 11) & 0x1F
    vit = (lo >> 16) & 0xF
    vis = (lo >> 11) & 0xF
    vid = (lo >> 6) & 0xF
    imm11 = sign_ext(lo & 0x7FF, 11)
    imm15 = ((lo >> 21) & 0xF) << 11 | (lo & 0x7FF)
    imm12 = (((lo >> 21) & 1) << 11) | (lo & 0x7FF)
    imm24 = lo & 0xFFFFFF
    l_reg, l_lanes = p['l_write']
    rec_vi = p['next_is_branch']

    def vi_pre(r: int):
        return [f'{indent}recordViWriteForBranch({r}u, vi[{r}]);'] if (rec_vi and r) else []

    def store_lower_vf(val_expr: str):
        if l_reg == 0 or dest == 0:
            return []
        if p['lower_direct']:
            return [f'{indent}{emit_sse_store(f"vf[{l_reg}]", val_expr, dest)}']
        return [
            f'{indent}{sync_before_reserve(p)}float *lDst = reserveVfWrite(masks, m_vfWritePipeline, issueCycle, {l_reg}u, {dest}u);',
            f'{indent}_mm_storeu_ps(lDst, _mm_loadu_ps(vf[{l_reg}]));',
            f'{indent}{emit_sse_store("lDst", val_expr, dest)} nextEvent = std::min(nextEvent, issueCycle + 4u);',
        ]

    if hi7 == 0x00:  # LQ
        lines = [f'{indent}const uint32_t addr = (static_cast<uint32_t>(static_cast<int32_t>(vi[{vis}] + ({imm11}))) * 16u) & dataMask;']
        lines += store_lower_vf('_mm_loadu_ps(reinterpret_cast<const float *>(vuData + addr))')
        return lines
    if hi7 == 0x01:  # SQ
        lines = [f'{indent}const uint32_t addr = (static_cast<uint32_t>(static_cast<int32_t>(vi[{vit}] + ({imm11}))) * 16u) & dataMask;']
        lines.append(f'{indent}{emit_sse_store("reinterpret_cast<float *>(vuData + addr)", f"_mm_loadu_ps(vf[{fs}])", dest)}')
        return lines
    if hi7 == 0x04:  # ILW
        lane = next((c for c in range(4) if dest & (8 >> c)), None)
        if vit == 0 or lane is None:
            return []
        return [
            f'{indent}{{ const uint32_t addr = (static_cast<uint32_t>(static_cast<int32_t>(vi[{vis}] + ({imm11}))) * 16u) & dataMask;',
            f'{indent}  uint32_t w; std::memcpy(&w, vuData + addr + {lane * 4}u, 4u);',
            f'{indent}  vi[{vit}] = static_cast<int32_t>(static_cast<int16_t>(w & 0xFFFFu)); }}',
        ]
    if hi7 == 0x05:  # ISW
        lines = [
            f'{indent}{{ const uint32_t addr = (static_cast<uint32_t>(static_cast<int32_t>(vi[{vis}] + ({imm11}))) * 16u) & dataMask;',
            f'{indent}  const uint32_t w = static_cast<uint32_t>(static_cast<uint16_t>(vi[{vit}] & 0xFFFF));',
        ]
        for c in range(4):
            if dest & (8 >> c):
                lines.append(f'{indent}  std::memcpy(vuData + addr + {c * 4}u, &w, 4u);')
        lines.append(f'{indent}}}')
        return lines
    if hi7 == 0x08:  # IADDIU
        return (vi_pre(vit) + [f'{indent}vi[{vit}] = static_cast<int16_t>(vi[{vis}] + ({imm15}));']) if vit else []
    if hi7 == 0x09:  # ISUBIU
        return (vi_pre(vit) + [f'{indent}vi[{vit}] = static_cast<int16_t>(vi[{vis}] - ({imm15}));']) if vit else []
    if hi7 == 0x10:  # FCEQ
        return [f'{indent}vi[1] = ((m_state.clip & 0xFFFFFFu) == 0x{imm24:x}u) ? 1 : 0;']
    if hi7 == 0x11:  # FCSET
        if p.get('direct_scalar'):
            return [f'{indent}writeClip(0x{imm24:x}u, issueCycle);']
        return [f'{indent}m_cycle = issueCycle; queueFcset(0x{imm24:x}u); nextEvent = std::min(nextEvent, issueCycle + 4u);']
    if hi7 == 0x12:  # FCAND
        return [f'{indent}vi[1] = ((m_state.clip & 0x{imm24:x}u) != 0u) ? 1 : 0;']
    if hi7 == 0x13:  # FCOR
        return [f'{indent}vi[1] = ((m_state.clip | 0x{imm24:x}u) == 0xFFFFFFu) ? 1 : 0;']
    if hi7 == 0x16:  # FSAND
        return [f'{indent}vi[{vit}] = static_cast<int32_t>((m_state.status & 0xFFFu) & 0x{imm12:x}u);'] if vit else []
    if hi7 == 0x18:  # FMEQ
        return [f'{indent}vi[{vit}] = ((m_state.mac & 0xFFFFu) == (static_cast<uint32_t>(vi[{vis}]) & 0xFFFFu)) ? 1 : 0;'] if vit else []
    if hi7 == 0x1A:  # FMAND
        return [f'{indent}vi[{vit}] = static_cast<int32_t>((m_state.mac & 0xFFFFu) & (static_cast<uint32_t>(vi[{vis}]) & 0xFFFFu));'] if vit else []
    if hi7 == 0x1B:  # FMOR
        return [f'{indent}vi[{vit}] = static_cast<int32_t>((m_state.mac & 0xFFFFu) | (static_cast<uint32_t>(vi[{vis}]) & 0xFFFFu));'] if vit else []
    if hi7 == 0x1C:  # FCGET
        return [f'{indent}vi[{vit}] = static_cast<int32_t>(m_state.clip & 0xFFFu);'] if vit else []

    if hi7 == 0x40:
        lop = lo & 0x3F
        if lop == 0x30:
            return (vi_pre(vid) + [f'{indent}vi[{vid}] = static_cast<int16_t>(vi[{vis}] + vi[{vit}]);']) if vid else []
        if lop == 0x31:
            return (vi_pre(vid) + [f'{indent}vi[{vid}] = static_cast<int16_t>(vi[{vis}] - vi[{vit}]);']) if vid else []
        if lop == 0x32:
            imm5 = sign_ext((lo >> 6) & 0x1F, 5)
            return (vi_pre(vit) + [f'{indent}vi[{vit}] = static_cast<int16_t>(vi[{vis}] + ({imm5}));']) if vit else []
        if lop == 0x34:
            return (vi_pre(vid) + [f'{indent}vi[{vid}] = vi[{vis}] & vi[{vit}];']) if vid else []
        if lop == 0x35:
            return (vi_pre(vid) + [f'{indent}vi[{vid}] = vi[{vis}] | vi[{vit}];']) if vid else []
        if lop >= 0x3C:
            spec = (lo & 3) | ((lo >> 4) & 0x7C)
            if spec == 0x30:  # MOVE
                return store_lower_vf(f'_mm_loadu_ps(vf[{fs}])')
            if spec == 0x31:  # MR32
                return store_lower_vf(f'_mm_shuffle_ps(_mm_loadu_ps(vf[{fs}]), _mm_loadu_ps(vf[{fs}]), _MM_SHUFFLE(0, 3, 2, 1))')
            if spec == 0x34:  # LQI
                lines = vi_pre(vis) + [f'{indent}{{ const uint32_t addr = (static_cast<uint32_t>(static_cast<uint16_t>(vi[{vis}])) * 16u) & dataMask;']
                if vis:
                    lines.append(f'{indent}  vi[{vis}] = static_cast<int16_t>(vi[{vis}] + 1);')
                lines += [f'  {l}' for l in store_lower_vf('_mm_loadu_ps(reinterpret_cast<const float *>(vuData + addr))')]
                lines.append(f'{indent}}}')
                return lines
            if spec == 0x35:  # SQI
                lines = vi_pre(vit) + [f'{indent}{{ const uint32_t addr = (static_cast<uint32_t>(static_cast<uint16_t>(vi[{vit}])) * 16u) & dataMask;']
                lines.append(f'{indent}  {emit_sse_store("reinterpret_cast<float *>(vuData + addr)", f"_mm_loadu_ps(vf[{fs}])", dest)}')
                if vit:
                    lines.append(f'{indent}  vi[{vit}] = static_cast<int16_t>(vi[{vit}] + 1);')
                lines.append(f'{indent}}}')
                return lines
            if spec == 0x36:  # LQD
                lines = vi_pre(vis) + [f'{indent}{{']
                if vis:
                    lines.append(f'{indent}  vi[{vis}] = static_cast<int16_t>(vi[{vis}] - 1);')
                lines.append(f'{indent}  const uint32_t addr = (static_cast<uint32_t>(static_cast<uint16_t>(vi[{vis}])) * 16u) & dataMask;')
                lines += [f'  {l}' for l in store_lower_vf('_mm_loadu_ps(reinterpret_cast<const float *>(vuData + addr))')]
                lines.append(f'{indent}}}')
                return lines
            if spec == 0x37:  # SQD
                lines = vi_pre(vit) + [f'{indent}{{']
                if vit:
                    lines.append(f'{indent}  vi[{vit}] = static_cast<int16_t>(vi[{vit}] - 1);')
                lines.append(f'{indent}  const uint32_t addr = (static_cast<uint32_t>(static_cast<uint16_t>(vi[{vit}])) * 16u) & dataMask;')
                lines.append(f'{indent}  {emit_sse_store("reinterpret_cast<float *>(vuData + addr)", f"_mm_loadu_ps(vf[{fs}])", dest)}')
                lines.append(f'{indent}}}')
                return lines
            if p.get('direct_scalar'):
                if spec == 0x38:  # DIV
                    ft = (lo >> 16) & 31
                    return [f'{indent}issueDiv(vf[{fs}][{dest & 3}], vf[{ft}][{dest >> 2}], issueCycle);']
                if spec == 0x7B:  # WAITP already stalled in emit_pair_body
                    return []
            if spec == 0x3B:  # WAITQ (stall already emitted in emit_pair_body)
                return []
            if spec == 0x3C:  # MTIR
                fsf = (lo >> 21) & 3
                if vit == 0:
                    return []
                return vi_pre(vit) + [
                    f'{indent}{{ uint32_t bits; std::memcpy(&bits, &vf[{fs}][{fsf}], 4u);',
                    f'{indent}  vi[{vit}] = static_cast<int32_t>(static_cast<int16_t>(bits & 0xFFFFu)); }}',
                ]
            if spec == 0x3D:  # MFIR
                lines = [
                    f'{indent}{{ const uint32_t bits = static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(vi[{vis}])));',
                    f'{indent}  float fv; std::memcpy(&fv, &bits, 4u);',
                ]
                lines += [f'  {l}' for l in store_lower_vf('_mm_set1_ps(fv)')]
                lines.append(f'{indent}}}')
                return lines
            if spec == 0x3E:  # ILWR
                lane = next((c for c in range(4) if dest & (8 >> c)), None)
                if vit == 0 or lane is None:
                    return []
                return [
                    f'{indent}{{ const uint32_t addr = (static_cast<uint32_t>(static_cast<uint16_t>(vi[{vis}])) * 16u) & dataMask;',
                    f'{indent}  uint32_t w; std::memcpy(&w, vuData + addr + {lane * 4}u, 4u);',
                    f'{indent}  vi[{vit}] = static_cast<int32_t>(static_cast<int16_t>(w & 0xFFFFu)); }}',
                ]
            if spec == 0x3F:  # ISWR
                lines = [
                    f'{indent}{{ const uint32_t addr = (static_cast<uint32_t>(static_cast<uint16_t>(vi[{vis}])) * 16u) & dataMask;',
                    f'{indent}  const uint32_t w = static_cast<uint32_t>(static_cast<uint16_t>(vi[{vit}] & 0xFFFF));',
                ]
                for c in range(4):
                    if dest & (8 >> c):
                        lines.append(f'{indent}  std::memcpy(vuData + addr + {c * 4}u, &w, 4u);')
                lines.append(f'{indent}}}')
                return lines
            if spec == 0x68:  # XTOP
                return [f'{indent}vi[{vit}] = static_cast<int32_t>(m_state.top & 0x3FFu);'] if vit else []
            if spec == 0x69:  # XITOP
                return [f'{indent}vi[{vit}] = static_cast<int32_t>(m_state.itop & 0x3FFu);'] if vit else []
            if spec == 0x6C:  # XGKICK
                return [f'{indent}m_cycle = issueCycle; startXgkick(static_cast<uint32_t>(static_cast<uint16_t>(vi[{vis}]))); nextEvent = std::min(nextEvent, issueCycle + 1u);']

    # Fallback to execLower for DIV/SQRT/RSQRT/EFU/R*/etc.
    lines = [f'{indent}m_state.pc = {p["slot"] * 8}u; m_cycle = issueCycle;']
    if l_reg != 0 and not p['lower_direct']:
        lines.append(f'{indent}const __m128 lSaved = _mm_loadu_ps(vf[{l_reg}]);')
        lines.append(f'{indent}execLower(0x{lo:08x}u, vuData, dataSize, gs, memory, 0x{p["hi"]:08x}u);')
        lines.append(f'{indent}float *lDst = reserveVfWrite(masks, m_vfWritePipeline, issueCycle, {l_reg}u, {l_lanes}u);')
        lines.append(f'{indent}_mm_storeu_ps(lDst, _mm_loadu_ps(vf[{l_reg}]));')
        lines.append(f'{indent}_mm_storeu_ps(vf[{l_reg}], lSaved); nextEvent = std::min(nextEvent, issueCycle + 1u);')
    else:
        lines.append(f'{indent}execLower(0x{lo:08x}u, vuData, dataSize, gs, memory, 0x{p["hi"]:08x}u); nextEvent = std::min(nextEvent, issueCycle + 1u);')
    return lines


def emit_pair_body(p, indent: str, emit_branch_eval: bool = False, offset: int = 0,
                   finish_block: bool = True):
    lines = [f'{indent}uint64_t issueCycle = cyc + {offset}u;']
    lo = p['lo']
    hi7 = (lo >> 25) & 0x7F
    is_fdiv_op = (not p['i_bit'] and hi7 == 0x40 and (lo & 0x3F) >= 0x3C and
                  ((lo & 3) | ((lo >> 4) & 0x7C)) in (0x38, 0x39, 0x3A, 0x3B))
    is_efu_op = (not p['i_bit'] and hi7 == 0x40 and (lo & 0x3F) >= 0x3C and
                 (((lo & 3) | ((lo >> 4) & 0x7C)) in (0x64, 0x7B) or
                  0x70 <= ((lo & 3) | ((lo >> 4) & 0x7C)) <= 0x7E))
    is_xgkick = (not p['i_bit'] and hi7 == 0x40 and (lo & 0x3F) >= 0x3C and
                 ((lo & 3) | ((lo >> 4) & 0x7C)) == 0x6C)
    if p['vf_stall_reads']:
        terms = ' | '.join(f'(masks.pendingVf[{r}] & 0x{l * 0x1111:04x}u)' for r, l in p['vf_stall_reads'])
        lines.append(f'{indent}{{ const unsigned vfHz = {terms}; if (__builtin_expect(vfHz != 0u, 0)) stallVf(issueCycle, vfHz); }}')
    if is_fdiv_op:
        lines.append(f'{indent}if (__builtin_expect(m_fdiv.valid, 0)) stallUntil(issueCycle, m_fdiv.readyCycle);')
    if is_efu_op:
        lines.append(f'{indent}if (__builtin_expect(masks.efu != 0u, 0)) stallEfu(issueCycle);')
    if is_xgkick:
        lines.append(f'{indent}if (__builtin_expect(m_xgkick.active, 0)) stallXgkick(issueCycle);')

    u_comp, u_commit, _ = emit_upper_sse(p, indent)
    if emit_branch_eval:
        lines += u_comp
        lines += u_commit
    else:
        l_lines = emit_lower_inline(p, indent)
        lines += u_comp
        lines += l_lines
        lines += u_commit

    lines.append(f'{indent}if (__builtin_expect(issueCycle + 1u >= nextEvent, 0)) {{ m_cycle = issueCycle + 1u; nextEvent = advanceSlow(this, masks); }}')
    # A stall advances the block base by its actual duration. With no stall
    # the subtraction cancels the constant offset and emits no clock update.
    if finish_block:
        lines.append(f'{indent}cyc = issueCycle + 1u;')
    elif p['vf_stall_reads'] or is_fdiv_op or is_efu_op or is_xgkick:
        lines.append(f'{indent}cyc = issueCycle - {offset}u;')
    return lines


def block_offsets(pairs):
    n = len(pairs)
    # Static edges enter at a block boundary. An indirect jump or resume may
    # enter at any pair and compensates for its offset in dispatch_target.
    starts = {0, n}
    for slot, pair in enumerate(pairs):
        if pair['l_br'] or pair['e_bit']:
            starts.update((slot, slot + 1, slot + 2))
            if pair['l_rel'] is not None:
                starts.add(slot + 1 + pair['l_rel'])
    offsets = []
    for slot in range(n):
        offsets.append(0 if slot in starts else offsets[-1] + 1)

    return starts, offsets


def emit_slot(s, pairs, starts, offsets, direct_jr=False, base_slot=0):
    out = []
    n = len(pairs)
    p = pairs[s]
    phys_s = base_slot + s
    if (p['e_bit'] or p['l_br']) and s + 1 >= n and (base_slot != 0 or n < 2048):
        # Boundary branch/E-bit whose delay slot lies in the next bank: hand off cleanly.
        out.append(f'        m_cycle = cyc; m_state.pc = {(phys_s & 0x7FF) * 8}u; return false;')
        return out
    if p['e_bit']:
        out.append('        {')
        out.append('            {')
        out += emit_pair_body(p, '                ')
        out.append('            }')
        if s + 1 < n:
            out.append('            {')
            out += emit_pair_body(pairs[s + 1], '                ')
            out.append('            }')
        out.append(f'            m_cycle = cyc; m_state.pc = {((phys_s + 2) & 0x7FF) * 8}u;')
        out.append('            programEnded = true;')
        out.append('            return true;')
        out.append('        }')
        return out

    if p['l_br']:
        lo = p['lo']
        hi7 = (lo >> 25) & 0x7F
        vit = (lo >> 16) & 0xF
        vis = (lo >> 11) & 0xF
        out.append('        {')
        rd_it = f'readBranchVi({vit}u)' if p['prev_writes_vi'] else f'vi[{vit}]'
        rd_is = f'readBranchVi({vis}u)' if p['prev_writes_vi'] else f'vi[{vis}]'
        if hi7 == 0x20:
            out.append('            const bool taken = true;')
        elif hi7 == 0x21:
            out.append('            const bool taken = true;')
            if vit:
                out.append(f'            vi[{vit}] = {(phys_s + 2) & 0x7FF};')
        elif hi7 == 0x24:
            jr_is = f'vi[{vis}]' if direct_jr else rd_is
            out.append(f'            const uint32_t jTarget = static_cast<uint32_t>(static_cast<uint16_t>({jr_is})) & 0x7FFu;')
        elif hi7 == 0x25:
            jr_is = f'vi[{vis}]' if direct_jr else rd_is
            out.append(f'            const uint32_t jTarget = static_cast<uint32_t>(static_cast<uint16_t>({jr_is})) & 0x7FFu;')
            if vit:
                out.append(f'            vi[{vit}] = {(phys_s + 2) & 0x7FF};')
        elif hi7 == 0x28:
            out.append(f'            const bool taken = (static_cast<int16_t>({rd_it}) == static_cast<int16_t>({rd_is}));')
        elif hi7 == 0x29:
            out.append(f'            const bool taken = (static_cast<int16_t>({rd_it}) != static_cast<int16_t>({rd_is}));')
        elif hi7 == 0x2C:
            out.append(f'            const bool taken = (static_cast<int16_t>({rd_is}) < 0);')
        elif hi7 == 0x2D:
            out.append(f'            const bool taken = (static_cast<int16_t>({rd_is}) > 0);')
        elif hi7 == 0x2E:
            out.append(f'            const bool taken = (static_cast<int16_t>({rd_is}) <= 0);')
        elif hi7 == 0x2F:
            out.append(f'            const bool taken = (static_cast<int16_t>({rd_is}) >= 0);')
        if p['prev_writes_vi']:
            out.append('            m_viBranchBackupValid = false;')

        out.append('            {')
        out += emit_pair_body(p, '                ', emit_branch_eval=True)
        out.append('            }')
        if s + 1 < n:
            out.append('            {')
            out += emit_pair_body(pairs[s + 1], '                ')
            out.append('            }')

        if hi7 in (0x24, 0x25):
            out.append('            if (__builtin_expect(cyc >= cycLimit, 0)) { m_cycle = cyc; m_state.pc = jTarget * 8u; return true; }')
            out.append('            targetSlot = jTarget;')
            out.append('            goto dispatch_target;')
        else:
            tgt = s + 1 + p['l_rel']
            phys_tgt_pc = ((base_slot + tgt) & 0x7FF) * 8
            phys_ft_pc = ((phys_s + 2) & 0x7FF) * 8
            if 0 <= tgt < n:
                clear_tgt = '' if pairs[tgt]['l_br'] else 'm_viBranchBackupValid = false; '
                clear_ft = '' if (s + 2 < n and pairs[s + 2]['l_br']) else 'm_viBranchBackupValid = false; '
                if hi7 in (0x20, 0x21):
                    if tgt <= s:
                        out.append(f'            if (__builtin_expect(cyc >= cycLimit, 0)) {{ m_cycle = cyc; m_state.pc = {phys_tgt_pc}u; return true; }}')
                    out.append(f'            {clear_tgt}goto L_{tgt:04x};')
                else:
                    if tgt <= s:
                        out.append(f'            if (taken) {{ if (__builtin_expect(cyc >= cycLimit, 0)) {{ m_cycle = cyc; m_state.pc = {phys_tgt_pc}u; return true; }} {clear_tgt}goto L_{tgt:04x}; }}')
                    else:
                        out.append(f'            if (taken) {{ {clear_tgt}goto L_{tgt:04x}; }}')
                    if s + 2 < n:
                        out.append(f'            {clear_ft}goto L_{s + 2:04x};')
                    else:
                        out.append(f'            m_cycle = cyc; m_state.pc = {phys_ft_pc}u; return false;')
            else:
                if hi7 in (0x20, 0x21):
                    out.append(f'            m_cycle = cyc; m_state.pc = {phys_tgt_pc}u; return false;')
                else:
                    out.append(f'            if (taken) {{ m_cycle = cyc; m_state.pc = {phys_tgt_pc}u; return false; }}')
                    if s + 2 < n:
                        out.append(f'            goto L_{s + 2:04x};')
                    else:
                        out.append(f'            m_cycle = cyc; m_state.pc = {phys_ft_pc}u; return false;')
        out.append('        }')
        return out

    out.append('        {')
    out += emit_pair_body(p, '            ', offset=offsets[s], finish_block=s + 1 in starts)
    out.append('        }')

    if s + 1 < n:
        out.append(f'        goto L_{s + 1:04x};')
    else:
        out.append(f'        m_cycle = cyc; m_state.pc = {((base_slot + n) & 0x7FF) * 8}u; return false;')
    return out


def deadline_lambda(efu_deadlines=False):
    out = []
    # On SSE4.1 hosts the four due-slot bytes occupy a little-endian word.
    # Rotate the next cycle's slot to the low byte, then find the first
    # occupied slot. VI, EFU and GIF transfers still advance cycle by cycle.
    out.append('        auto nextDeadline = [](const VU1Interpreter *vu, const Vu1PipelineMasks &masks, uint64_t now) __attribute__((always_inline)) {')
    if efu_deadlines:
        out.append('            if (vu->m_xgkick.active || masks.vi) return now + 1u;')
    else:
        out.append('            if (vu->m_xgkick.active || masks.efu || masks.vi) return now + 1u;')
    out.append('            uint64_t deadline = vu->m_fdiv.valid ? vu->m_fdiv.readyCycle : UINT64_MAX;')
    out.append('            uint32_t due; std::memcpy(&due, masks.due.data(), 4u);')
    out.append('            if (due) {')
    out.append('                unsigned shift = 8u * ((now + 1u) & 3u);')
    out.append('                uint32_t ordered = (due >> shift) | (due << ((32u - shift) & 31u));')
    out.append('                deadline = std::min(deadline, now + 1u + __builtin_ctz(ordered) / 8u);')
    out.append('            }')
    if efu_deadlines:
        # Either of the two scalar result slots can be the next to retire.
        out.append('            if (masks.efu & 1u) deadline = std::min(deadline, vu->m_efu[0].readyCycle);')
        out.append('            if (masks.efu & 2u) deadline = std::min(deadline, vu->m_efu[1].readyCycle);')
    out.append('            return deadline;')
    out.append('        };')
    return out


def emit_program_lambda(programs, direct_jr=False, base_slot=0, fused=False):
    out = []
    out.append('    auto runRecompiled = [&](unsigned overlay) __attribute__((noinline)) -> bool {')
    out.append('        if (dataSize < 16u || (dataSize & (dataSize - 1u)) != 0u) return false;')
    out.append('        const uint32_t dataMask = static_cast<uint32_t>(dataSize - 16u);')
    out.append('        auto &masks = vuMasks(this);')
    out.append('        float (*const vf)[4] = m_state.vf;')
    out.append('        int32_t *const vi = m_state.vi;')
    out.append('        float *const acc = m_state.acc;')
    out.append('        uint64_t cyc = m_cycle;')
    out.append('        const uint64_t cycLimit = cyc + maxCycles;')
    out.append('        uint32_t targetSlot = m_state.pc >> 3;')
    out.extend(deadline_lambda())
    out.append('        uint64_t nextEvent = nextDeadline(this, masks, cyc);')
    if fused:
        out.extend(BRANCH_VI_LAMBDAS.splitlines())
        out.extend(DIV_LAMBDA.splitlines())
        out.append('        auto advanceSlow = [](VU1Interpreter *vu, Vu1PipelineMasks &masks) __attribute__((always_inline)) {')
        out.append('            return vu->retireEvents(masks);')
        out.append('        };')
    else:
        out.append('        auto advanceSlow = [nextDeadline](VU1Interpreter *vu, const Vu1PipelineMasks &masks) __attribute__((noinline)) {')
        out.append('            if (masks.due[vu->m_cycle & 3u] | masks.vi | masks.efu | static_cast<unsigned>(vu->m_fdiv.valid))')
        out.append('                vu->commitReadyPipelines();')
        out.append('            if (vu->m_xgkick.active) vu->progressXgkick();')
        out.append('            return nextDeadline(vu, masks, vu->m_cycle);')
        out.append('        };')
    out.append('        auto stallUntil = [&](uint64_t &clock, uint64_t readyCycle) __attribute__((noinline)) {')
    if fused:
        # The issue path maintains nextEvent for each new write. Preserve
        # every intervening event, including per-cycle GIF and VI work.
        out.append('            while (nextEvent <= readyCycle) {')
        out.append('                m_cycle = nextEvent;')
        out.append('                nextEvent = advanceSlow(this, masks);')
        out.append('            }')
        out.append('            m_cycle = clock = readyCycle;')
    else:
        out.append('            m_cycle = clock;')
        out.append('            while (m_cycle < readyCycle) {')
        out.append('                ++m_cycle;')
        out.append('                commitReadyPipelines();')
        out.append('                if (m_xgkick.active) progressXgkick();')
        out.append('            }')
        out.append('            clock = m_cycle;')
        out.append('            nextEvent = nextDeadline(this, masks, clock);')
    out.append('        };')
    out.append('        auto stallVf = [&](uint64_t &clock, unsigned hz) __attribute__((noinline)) {')
    out.append('            const unsigned rel = ((hz | (hz << 16)) >> (4u * (clock & 3u))) & 0xffffu;')
    out.append('            const uint64_t tgt = clock + (31u - static_cast<unsigned>(__builtin_clz(rel))) / 4u;')
    out.append('            stallUntil(clock, tgt);')
    out.append('        };')
    out.append('        auto stallEfu = [&](uint64_t &clock) __attribute__((noinline)) {')
    if fused:
        out.append('            uint64_t ready = clock;')
        out.append('            if (masks.efu & 1u) ready = std::max(ready, m_efu[0].readyCycle);')
        out.append('            if (masks.efu & 2u) ready = std::max(ready, m_efu[1].readyCycle);')
        out.append('            stallUntil(clock, ready);')
    else:
        out.append('            m_cycle = clock;')
        out.append('            while (masks.efu != 0u) {')
        out.append('                ++m_cycle;')
        out.append('                commitReadyPipelines();')
        out.append('                if (m_xgkick.active) progressXgkick();')
        out.append('            }')
        out.append('            clock = m_cycle;')
        out.append('            nextEvent = nextDeadline(this, masks, clock);')
    out.append('        };')
    if fused:
        out.extend(CLIP_LAMBDAS.splitlines())
    else:
        out.append('        auto execClipInline = [&](const float *v, float w) __attribute__((always_inline)) {')
        out.append('            uint32_t wb; std::memcpy(&wb, &w, 4u);')
        out.append('            const int32_t lim = (wb & 0x7F800000u) ? static_cast<int32_t>(wb & 0x7FFFFFFFu) : 0x007FFFFF;')
        out.append('            auto ex = [lim](float f, uint32_t sm) __attribute__((always_inline)) {')
        out.append('                uint32_t b; std::memcpy(&b, &f, 4u); b ^= sm;')
        out.append('                return static_cast<int32_t>(b) > lim;')
        out.append('            };')
        out.append('            uint32_t fl = (ex(v[0], 0u) ? 1u : 0u) | (ex(v[0], 0x80000000u) ? 2u : 0u) |')
        out.append('                          (ex(v[1], 0u) ? 4u : 0u) | (ex(v[1], 0x80000000u) ? 8u : 0u) |')
        out.append('                          (ex(v[2], 0u) ? 16u : 0u) | (ex(v[2], 0x80000000u) ? 32u : 0u);')
        out.append('            queueClip(fl);')
        out.append('        };')
    out.append('        auto stallXgkick = [&](uint64_t &clock) __attribute__((noinline)) {')
    out.append('            m_cycle = clock;')
    out.append('            while (m_xgkick.active) {')
    out.append('                ++m_cycle;')
    out.append('                commitReadyPipelines();')
    out.append('                progressXgkick();')
    out.append('            }')
    out.append('            clock = m_cycle;')
    out.append('            nextEvent = nextDeadline(this, masks, clock);')
    out.append('        };')
    out.append('        auto updateFlagsSse = [&](uint64_t clock, __m128 v, uint8_t dest, bool directFlag) {')
    if fused:
        # Reverse XYZW to match the VU bit order. Inspect integer bit patterns
        # so denormals and signed zero survive the host FTZ/DAZ mode.
        out.append('''            const auto bits = _mm_castps_si128(_mm_shuffle_ps(v, v, _MM_SHUFFLE(0,1,2,3)));
            const auto expMask = _mm_set1_epi32(0x7f800000);
            const auto exp = _mm_and_si128(bits, expMask);
            const auto zero = _mm_setzero_si128();
            auto lanes = [dest](__m128i x) { return unsigned(_mm_movemask_ps(_mm_castsi128_ps(x))) & dest; };
            const unsigned z = lanes(_mm_cmpeq_epi32(exp, zero));
            const unsigned neg = lanes(bits);
            const unsigned tiny = z & ~lanes(_mm_cmpeq_epi32(_mm_slli_epi32(bits, 9), zero));
            const unsigned overflow = lanes(_mm_cmpeq_epi32(exp, expMask));
            const unsigned mac = z | (neg << 4) | (tiny << 8) | (overflow << 12);
            const unsigned status = (z != 0) | ((neg != 0) << 1) | ((tiny != 0) << 2) | ((overflow != 0) << 3);''')
    else:
        out.append('            alignas(16) float tmp[4];')
        out.append('            _mm_store_ps(tmp, v);')
        out.append('            uint32_t mac = 0u, status = 0u;')
        out.append('            for (int c = 0; c < 4; ++c) {')
        out.append('                if (!(dest & (8u >> c))) continue;')
        out.append('                uint32_t bits; std::memcpy(&bits, &tmp[c], 4u);')
        out.append('                const uint32_t sign = (bits >> 31) & 1u;')
        out.append('                const uint32_t exp = (bits >> 23) & 0xFFu;')
        out.append('                const uint32_t frac = bits & 0x7FFFFFu;')
        out.append('                const bool isZero = (exp == 0u);')
        out.append('                if (isZero && frac != 0u) { mac |= (1u << (11 - c)); status |= 4u; }')
        out.append('                if (isZero) { mac |= (1u << (3 - c)); status |= 1u; }')
        out.append('                if (sign) { mac |= (1u << (7 - c)); status |= 2u; }')
        out.append('                if (exp == 0xFFu) { mac |= (1u << (15 - c)); status |= 8u; }')
        out.append('            }')
    out.append('            if (directFlag) {')
    out.append('                m_state.mac = mac;')
    out.append('                const uint32_t cur = status & 0xFu;')
    out.append('                m_state.status = (m_state.status & 0xFF0u) | cur | (cur << 6);')
    out.append('            } else {')
    out.append('                auto &entry = m_flagPipeline[masks.flagSlot(clock)];')
    out.append('                entry.mac = mac; entry.status = status; entry.extraSticky = 0u;')
    out.append('                entry.writesMac = true; entry.writesStatus = true; nextEvent = std::min(nextEvent, clock + 4u);')
    out.append('            }')
    out.append('        };')
    out.append('        goto dispatch_target;')
    out.append('')

    # Keep the generated instructions and their helpers in sync for both
    # resident and overlay programs, without mutating shared analysis data.
    if fused:
        programs = [[dict(pair, direct_scalar=True) for pair in pairs] for pairs in programs]
    out.extend(emit_overlay_cfg(programs, direct_jr=direct_jr, base_slot=base_slot))
    out.append('    };')
    return '\n'.join(out)


def emit_overlay_cfg(programs, direct_jr=False, base_slot=0):
    out = []
    # Group by the emitted operations, which include overlay-specific hazard
    # and flag analysis. Equal instruction words alone are insufficient.
    blocks = []
    entries = []
    for overlay, pairs in enumerate(programs, 1):
        starts, offsets = block_offsets(pairs)
        entry = []
        for slot, pair in enumerate(pairs):
            if slot == len(blocks):
                blocks.append({})
            code = tuple(emit_slot(slot, pairs, starts, offsets, direct_jr=direct_jr, base_slot=base_slot))
            variants = blocks[slot]
            if code not in variants:
                variants[code] = []
            variants[code].append(overlay)
            entry.append((offsets[slot], pair['l_br']))
        entries.append(entry)

    # Direct edges within a common region need no overlay check. Select the
    # destination at runtime only where paths from that region diverge.
    labels = {}
    for slot, variants in enumerate(blocks):
        for version, overlays in enumerate(variants.values()):
            for overlay in overlays:
                labels[slot, overlay] = f'L_{slot:04x}_{version}'

    def destination(slot, overlays):
        choices = {labels[slot, overlay] for overlay in overlays}
        return next(iter(choices)) if len(choices) == 1 else f'select_{slot:04x}'

    for slot, variants in enumerate(blocks):
        if len(variants) > 1:
            out.append(f'select_{slot:04x}: switch (overlay) {{')
            for overlays in variants.values():
                cases = ' '.join(f'case {overlay}:' for overlay in overlays)
                out.append(f'        {cases} goto {labels[slot, overlays[0]]};')
            out.append('        default: __builtin_unreachable(); }')
        for code, overlays in variants.items():
            out.append(labels[slot, overlays[0]] + ':')
            def bind(match):
                return destination(int(match[1], 16), overlays)
            out.extend(re.sub(r'L_([0-9a-f]{4})', bind, line) for line in code)

    out.append('dispatch_target:')
    out.append('        switch (targetSlot) {')
    for slot in range(len(blocks)):
        actions = {}
        for overlay, entry in enumerate(entries, 1):
            if slot < len(entry):
                actions.setdefault(entry[slot], []).append(overlay)
        out.append(f'        case {base_slot + slot}u:')
        select = len(actions) > 1 or sum(map(len, actions.values())) != len(programs)
        if select:
            out.append('            switch (overlay) {')
        for (offset, branch), overlays in actions.items():
            if select:
                out.append('            ' + ' '.join(f'case {i}:' for i in overlays))
            if offset:
                out.append(f'            cyc -= {offset}u;')
            if not branch:
                out.append('            m_viBranchBackupValid = false;')
            out.append(f'            goto {destination(slot, overlays)};')
        if select:
            out.append('            default: goto outsideProgram; }')
    out.append('        }')
    out.append('outsideProgram:')
    out.append('        m_cycle = cyc; m_state.pc = targetSlot * 8u; return false;')
    return out


def gradius_program_images(kernel_image):
    # VIF MPG uploads from the SLUS-20712 load segment. Each pair is a source
    # offset and a byte count; the game appends each piece at the end of VU RAM
    # already populated. Two observed upload orders share the first ten pieces.
    image = Path(kernel_image).read_bytes()
    if hashlib.sha256(image).hexdigest() != 'c241cef150ba6f4cbe9a32bd4d3f4f67d23121968dc8c96b2b92b96dd067630b':
        return
    common = [
        (0x2d1290, 0x260), (0x2d1ca0, 0x210), (0x2ddfa0, 0x060),
        (0x2de290, 0xa70), (0x2dc5d0, 0x150), (0x2ded00, 0x1b0),
        (0x2dca10, 0x0e0), (0x2d3bb0, 0x260), (0x2dccb0, 0x240),
        (0x2d2880, 0x210),
    ]
    combat = [
        (0x2dde70, 0x070), (0x2dc430, 0x1a0), (0x2d1eb0, 0x230),
        (0x2df8c0, 0x150), (0x2dfff0, 0x0e0), (0x2ddee0, 0x060),
        (0x2d6c10, 0x200), (0x2d1a60, 0x240),
    ]
    for tail, checkpoints in [
        (combat, {12, 15, 16, 18}),
        ([combat[i] for i in (2, 0, 3, 1, 4, 6, 7, 5)], {18}),
    ]:
        code = bytearray()
        for count, (offset, size) in enumerate(common + tail, 1):
            code.extend(image[offset:offset + size])
            if count in checkpoints:
                yield bytes(code).ljust(16384, b'\0')


def generate_snippet(captures, kernel_image=None, direct_jr=False):
    programs = set(gradius_program_images(kernel_image)) if kernel_image else set()
    for cap_path in captures:
        raw = Path(cap_path).read_bytes()
        if len(raw) == 16384:
            programs.add(raw)
        else:
            for start in range(0, len(raw) - SAMPLE_SIZE + 1, SAMPLE_SIZE):
                programs.add(raw[start + CODE_OFF:start + CODE_OFF + 16384])
    if not programs:
        return ''

    # A shorter upload can have exactly the same prefix as a live program
    # whose indirect branches execute its tail. Match the full resident image.
    ordered = sorted(programs, key=lambda code: (len(code.rstrip(b'\0')), fnv1a64(code)))
    parts = ['    // Static whole-microprogram SSE4.1 recompiled VU1 fast path']
    parts.append(emit_program_lambda([analyze_program(code) for code in ordered], direct_jr=direct_jr))
    parts.append('    if (m_unit == Unit::VU1 && canUseCache && codeSize == 16384u && !(m_state.pc & 7u)) {')
    parts.append('        static thread_local const VU1Interpreter *s_rcOwner = nullptr;')
    parts.append('        static thread_local uint64_t s_rcRev = 0u;')
    parts.append('        static thread_local int s_rcMatch = 0;')
    parts.append('        const uint64_t rcRev = gradiusCodeRevision.load(std::memory_order_relaxed);')
    parts.append('        if (s_rcOwner != this || s_rcRev != rcRev) {')
    parts.append('            uint64_t h = 14695981039346656037ull;')
    parts.append('            int match = 0;')
    parts.append('            for (unsigned i = 0; i < codeSize; ++i) h = (h ^ vuCode[i]) * 1099511628211ull;')
    parts.append('            switch (h) {')
    for idx, code in enumerate(ordered, 1):
        parts.append(f'            case 0x{fnv1a64(code):016x}ull: match = {idx}; break;')
    parts.append('            }')
    parts.append('            s_rcOwner = this; s_rcRev = rcRev; s_rcMatch = match;')
    parts.append('            if (match == 0) {')
    parts.append('                static uint64_t s_dumpedHashes[16] = {};')
    parts.append('                static unsigned s_dumpedCount = 0;')
    parts.append('                bool seen = false;')
    parts.append('                for (unsigned d = 0; d < s_dumpedCount; ++d) { if (s_dumpedHashes[d] == h) { seen = true; break; } }')
    parts.append('                if (!seen && s_dumpedCount < 16u) {')
    parts.append('                    s_dumpedHashes[s_dumpedCount++] = h;')
    parts.append('                    char path[128];')
    parts.append('                    std::snprintf(path, sizeof(path), "/data/gradius-v/vu1_miss_%016llx.vu1", (unsigned long long)h);')
    parts.append('                    if (FILE *out = std::fopen(path, "wb")) { std::fwrite(vuCode, 1, 16384u, out); std::fclose(out); }')
    parts.append('                }')
    parts.append('            }')
    parts.append('        }')
    parts.append('        if (s_rcMatch && runRecompiled(s_rcMatch)) goto finished;')
    parts.append('    }')
    return '\n'.join(parts) + '\n'


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('output')
    ap.add_argument('captures', nargs='+')
    args = ap.parse_args()
    snippet = generate_snippet(args.captures)
    Path(args.output).write_text(snippet)
    print(f'Generated recompiled VU1 snippet ({len(snippet)} bytes) into {args.output}')


if __name__ == '__main__':
    main()
