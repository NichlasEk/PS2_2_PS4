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
    if (word & ~(31 << 16)) in (0x40806000, 0x4080f000):
        return f'guest_write_cop0({word >> 11 & 31}, (uint32_t)r[{rt}].low);'
    if (word & ~(31 << 16)) == 0x40006000:
        return f'r[{rt}].low = sx32(guest_irq_status());'
    if word in (0x42000038, 0x42000039):
        return f'guest_set_eie({int(word == 0x42000038)});'
    if (word & ~(31 << 16)) == 0x4000e000:
        # Coherent EE RAM has no resident dirty lines; an indexed tag read is invalid.
        return f'r[{rt}].low = 0;'
    if word == 15 or (op == 47 and rt in (0x10, 0x14, 0x18)):  # Coherent host RAM: order EE cache writebacks.
        return 'atomic_thread_fence(memory_order_seq_cst);'
    if op == 0x33:  # PREF is a cache hint with no architectural memory access.
        return ';'
    rd, fn, shift = word >> 11 & 31, word & 63, word >> 6 & 31
    if op in (0, 28) and fn in (0x11, 0x13) and rt == rd == shift == 0:  # MTHI/MTLO, either accumulator
        target = 'hi' if fn == 0x11 else 'lo'
        return f'{target}[{int(op == 28)}] = r[{rs}].low;'
    if op == 10:
        return f'r[{rt}].low = (int64_t)r[{rs}].low < {disp};'
    if op == 14:
        return f'r[{rt}].low = r[{rs}].low ^ {word & 65535}u;'
    if op == 0 and fn in (33, 35):
        operator = '+' if fn == 33 else '-'
        return f'r[{rd}].low = sx32((uint32_t)r[{rs}].low {operator} (uint32_t)r[{rt}].low);'
    if op == 0 and fn == 42:
        return f'r[{rd}].low = (int64_t)r[{rs}].low < (int64_t)r[{rt}].low;'
    if op == 0 and fn == 3:
        return f'r[{rd}].low = sx32((int32_t)r[{rt}].low >> {shift});'
    if op == 0 and fn in (38, 39):
        expr = f'r[{rs}].low ^ r[{rt}].low' if fn == 38 else f'~(r[{rs}].low | r[{rt}].low)'
        return f'r[{rd}].low = {expr};'
    if op in (0, 28) and fn in (26, 27):
        bank = int(op == 28)
        integer = 'int32_t' if fn == 26 else 'uint32_t'
        zero = '(a < 0 ? 1 : -1)' if fn == 26 else 'UINT32_MAX'
        return (f'{{ int64_t a = ({integer})r[{rs}].low, b = ({integer})r[{rt}].low; '
                f'lo[{bank}] = sx32(b ? a / b : {zero}); hi[{bank}] = sx32(b ? a % b : a); }}')
    if op in (0, 28) and fn in (24, 25):
        bank = int(op == 28)
        cast = '(int64_t)(int32_t)' if fn == 24 else '(uint64_t)(uint32_t)'
        result = f'r[{rd}].low = lo[{bank}];' if rd else ''
        return (f'{{ uint64_t product = {cast}r[{rs}].low * {cast}r[{rt}].low; '
                f'lo[{bank}] = sx32(product); hi[{bank}] = sx32(product >> 32); {result} }}')
    if op in (0, 28) and fn in (16, 18):
        return f'r[{rd}].low = {"hi" if fn == 16 else "lo"}[{int(op == 28)}];'
    if op == 0 and fn in (4, 6, 7):
        cast = '(int32_t)' if fn == 7 else '(uint32_t)'
        operator = '<<' if fn == 4 else '>>'
        return f'r[{rd}].low = sx32({cast}r[{rt}].low {operator} (r[{rs}].low & 31));'
    if op == 0 and fn == 47:
        return f'r[{rd}].low = r[{rs}].low - r[{rt}].low;'
    if op == 0 and fn in (22, 23, 58, 59, 63):
        amount = f'(r[{rs}].low & 63)' if fn in (22, 23) else str(shift + (32 if fn == 63 else 0))
        cast = '(int64_t)' if fn in (23, 59, 63) else ''
        return f'r[{rd}].low = {cast}r[{rt}].low >> {amount};'
    if op == 0 and fn == 11:
        return f'if (r[{rt}].low) r[{rd}].low = r[{rs}].low;'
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
    if op == 28 and (word & 2047) in (0x428, 0x528, 0x628) and (not rs or not rt):
        # Unsigned saturating addition with zero copies all 128 bits.
        return f'r[{word >> 11 & 31}] = r[{rs or rt}];'
    if op in (26, 27, 34, 38, 42, 44, 45, 46):
        width = 8 if op in (26, 27, 44, 45) else 4
        left = int(op in (26, 34, 42, 44))
        store = int(op in (42, 44, 45, 46))
        return f'merge_unaligned({ea}, {rt}, {width}, {left}, {store});'
    if op == 28 and word & 2047 in (0x008, 0x048):  # PADDW, PSUBW
        operator = '+' if word & 2047 == 0x008 else '-'
        return (f'{{ uint32_t a[4], b[4]; memcpy(a, &r[{rs}], 16); memcpy(b, &r[{rt}], 16); '
                f'for (unsigned i = 0; i < 4; ++i) a[i] {operator}= b[i]; memcpy(&r[{rd}], a, 16); }}') if rd else ';'
    if op == 28 and word & 2047 == 0x248:  # PSUBB
        return f'r[{rd}] = subtract_bytes(r[{rs}], r[{rt}]);'
    if op == 28 and word & 2047 == 0x4c9:  # PXOR
        return (f'r[{rd}] = (Reg){{r[{rs}].low ^ r[{rt}].low, '
                f'r[{rs}].high ^ r[{rt}].high}};')
    if op == 28 and word & 2047 in (0x489, 0x4e9):  # PAND, PNOR
        lanes = [f'r[{rs}].{lane} & r[{rt}].{lane}' if word & 2047 == 0x489
                 else f'~(r[{rs}].{lane} | r[{rt}].{lane})' for lane in ('low', 'high')]
        return f'r[{rd}] = (Reg){{{lanes[0]}, {lanes[1]}}};'
    if op == 28 and word & 2047 == 0x3a9:  # PCPYUD
        return f'r[{rd}] = (Reg){{r[{rs}].high, r[{rt}].high}};'
    if op == 28 and word & 2047 == 0x6e9:  # PCPYH
        repeat = 'UINT64_C(0x0001000100010001)'
        return (f'r[{rd}] = (Reg){{(uint16_t)r[{rt}].low * {repeat}, '
                f'(uint16_t)r[{rt}].high * {repeat}}};')
    if op == 28 and word & 2047 in (0x488, 0x4a8):  # PEXTLW, PEXTUW
        half = 'high' if word & 2047 == 0x4a8 else 'low'
        return f'r[{rd}] = guest_pextw(r[{rs}].{half}, r[{rt}].{half});' if rd else ';'
    if op == 28 and word & 2047 in (0x588, 0x5a8):  # PEXTLH, PEXTUH
        half = 'high' if word & 2047 == 0x5a8 else 'low'
        return f'r[{rd}] = guest_pexth(r[{rs}].{half}, r[{rt}].{half});' if rd else ';'
    if op == 28 and word & 2047 == 0x0a8:  # PCEQW
        return f'r[{rd}] = guest_pceqw(r[{rs}], r[{rt}]);' if rd else ';'
    if op == 28 and word & 2047 == 0x5c8:  # PPACH
        return f'r[{rd}] = (Reg){{guest_pack_halfwords(r[{rt}]), guest_pack_halfwords(r[{rs}])}};' if rd else ';'
    if op == 28 and word & 2047 == 0x4c8:  # PPACW
        return f'r[{rd}] = guest_ppacw(r[{rs}], r[{rt}]);' if rd else ';'
    if op == 28 and word & 2047 == 0x389:  # PCPYLD
        return f'r[{rd}] = (Reg){{r[{rt}].low, r[{rs}].low}};'
    if op == 28 and word & 2047 == 0x789:  # PEXEW
        return f'r[{rd}] = guest_pexew(r[{rt}]);' if rd else ';'
    if op == 28 and word & 2047 == 0x709:  # PMULTH
        return f'guest_pmulth({rd}, r[{rs}], r[{rt}]);'
    if op == 28 and word & 2047 == 0x7c9:  # PROT3W
        return f'r[{rd}] = guest_prot3w(r[{rt}]);'
    if op == 28 and word & 2047 == 0x4a9:  # POR
        return f'r[{rd}] = (Reg){{r[{rs}].low | r[{rt}].low, r[{rs}].high | r[{rt}].high}};'
    if op == 28 and word & 2047 in (0x108, 0x188, 0x1c8, 0x1e8):  # PADDH, PCGTH, PMAXH, PMINH
        mop = {0x108: 0, 0x188: 1, 0x1c8: 2, 0x1e8: 3}[word & 2047]
        return f'r[{rd}] = mmi_half_op(r[{rs}], r[{rt}], {mop});'
    if op == 28 and rs == 0 and fn in (0x3c, 0x3e, 0x3f):  # PSLLW, PSRLW, PSRAW
        intrinsic = {0x3c: '_mm_slli_epi32', 0x3e: '_mm_srli_epi32', 0x3f: '_mm_srai_epi32'}[fn]
        return (f'{{ __m128i lanes; memcpy(&lanes, &r[{rt}], 16); lanes = {intrinsic}(lanes, {shift}); '
                f'memcpy(&r[{rd}], &lanes, 16); }}') if rd else ';'
    if op == 28 and fn in (0x34, 0x36, 0x37):  # PSLLH, PSRLH, PSRAH
        sop = {0x34: 0, 0x36: 1, 0x37: 2}[fn]
        return f'r[{rd}] = mmi_shift_h(r[{rt}], {shift}, {sop});'
    if op == 28 and word & 2047 in (0x688, 0x6a8):  # PEXTLB, PEXTUB
        return f'r[{rd}] = mmi_pextb(r[{rs}], r[{rt}], {int((word & 2047) == 0x6a8)});'
    if op == 28 and word & 2047 == 0x6c8:  # PPACB
        return f'r[{rd}] = mmi_ppacb(r[{rs}], r[{rt}]);'
    if op == 28 and shift == 0 and fn in (0, 1):  # MADD, MADDU
        t = 'int64_t' if fn == 0 else 'uint64_t'
        cast = '(int64_t)(int32_t)' if fn == 0 else '(uint64_t)(uint32_t)'
        wr = f' r[{rd}].low = lo[0];' if rd else ''
        return (f'{{ uint64_t acc64 = ((uint64_t)(uint32_t)hi[0] << 32) | (uint32_t)lo[0]; '
                f'{t} res = ({t})acc64 + {cast}r[{rs}].low * {cast}r[{rt}].low; '
                f'lo[0] = sx32((uint32_t)res); hi[0] = sx32((uint32_t)((uint64_t)res >> 32));{wr} }}')
    if op == 28 and shift == 0 and fn == 4:  # PLZCW
        return (f'r[{rd}].low = ((uint64_t)guest_plzcw32((uint32_t)(r[{rs}].low >> 32)) << 32) | '
                f'guest_plzcw32((uint32_t)r[{rs}].low);')
    if op == 8:  # ADDI
        return f'r[{rt}].low = sx32((uint32_t)r[{rs}].low + (uint32_t)({disp}));'
    if op == 0 and shift == 0 and fn in (32, 34):  # ADD, SUB
        sign = '+' if fn == 32 else '-'
        return f'r[{rd}].low = sx32((uint32_t)r[{rs}].low {sign} (uint32_t)r[{rt}].low);'
    if op == 28 and fn == 0x28 and shift == 0x1b:  # QFSRV
        return f'r[{rd}] = guest_qfsrv(r[{rs}], r[{rt}], sa);'
    if op == 1 and rt == 24:  # MTSAB
        return f'sa = (((uint32_t)r[{rs}].low ^ (uint32_t)(int32_t)({disp})) & 15u) << 3;'
    if op == 1 and rt == 25:  # MTSAH
        return f'sa = (((uint32_t)r[{rs}].low ^ (uint32_t)(int32_t)({disp})) & 7u) << 4;'
    if op == 54:  # LQC2
        return f'vu_lqc2({ea}, {rt});'
    if op == 62:  # SQC2
        return f'vu_sqc2({ea}, {rt});'
    if (word & ~(31 << 16)) == 0x4840e000:
        return f'r[{rt}].low = sx32(read_fbrst());'
    if (word & ~(31 << 16)) == 0x48c0e000:
        return f'write_fbrst((uint32_t)r[{rt}].low);'
    if (word & ~(31 << 16)) == 0x48409000:  # CFC2 $rt, $vi18 (CLIP)
        return f'r[{rt}].low = sx32(read_vclip());'
    if (word & ~(31 << 16)) == 0x48c09000:  # CTC2 $rt, $vi18 (CLIP)
        return f'write_vclip((uint32_t)r[{rt}].low);'
    if (word & ~(31 << 16)) == 0x4840a800:  # CFC2 $rt, $vi21 (I)
        return f'{{ float v = read_vi_reg(); uint32_t bits; memcpy(&bits, &v, 4); r[{rt}].low = sx32(bits); }}'
    if (word & ~(31 << 16)) == 0x48c0a800:  # CTC2 $rt, $vi21 (I)
        return f'write_vi_reg((uint32_t)r[{rt}].low);'
    if op == 18 and rs == 1 and (word & 0x7fe) == 0:  # QMFC2
        return f'vu_qmfc2({rt}, {rd});'
    if op == 18 and rs == 5 and (word & 0x7fe) == 0:  # QMTC2
        return f'vu_qmtc2({rt}, {rd});'
    if op == 18 and (rs & 16):  # VU0 macro mode
        dest = rs & 15
        to_acc = 1 if fn >= 0x3c else 0
        vfn = ((shift << 2) | (fn & 3)) if to_acc else fn
        if to_acc and 0x10 <= vfn <= 0x17:  # VITOF / VFTOI
            frac = (0, 4, 12, 15)[vfn & 3]
            return f'vu_convert_lanes({rt}, {rd}, {dest}, {frac}, {int(vfn >= 0x14)});'
        if to_acc and vfn == 0x1d:  # VABS
            return ' '.join(f'vf[{rt}][{i}] = __builtin_fabsf(vf[{rd}][{i}]);'
                            for i in range(4) if rt and dest & (8 >> i)) or ';'
        if vfn == 0x2e:  # VOPMULA and VOPMSUB
            return f'vu_outer_product({shift}, {rd}, {rt}, {dest}, {to_acc});'
        if to_acc and vfn == 0x1f:  # VCLIPw
            return f'vu_vclip({rd}, {rt});'
        if to_acc and vfn == 0x2f:  # VNOP
            return ';'
        if to_acc and vfn in (0x30, 0x31):  # VMOVE, VMR32
            if not rt or (rd == rt and vfn == 0x30):
                return ';'
            return f'vu_move_lanes({rt}, {rd}, {dest}, {int(vfn == 0x31)});'
        if to_acc and vfn == 0x38:  # VDIV
            return f'vq = guest_fdiv(vf[{rd}][{rs & 3}], vf[{rt}][{(rs >> 2) & 3}]);'
        if to_acc and vfn == 0x39:  # VSQRT
            return f'vq = guest_fsqrt(vf[{rt}][{(rs >> 2) & 3}]);'
        if to_acc and vfn == 0x3a:  # VRSQRT
            return f'vq = guest_fdiv(vf[{rd}][{rs & 3}], guest_fsqrt(vf[{rt}][{(rs >> 2) & 3}]));'
        if to_acc and vfn == 0x3b:  # VWAITQ
            return ';'
        if not to_acc and vfn in (0x2b, 0x2f):  # VMAX, VMINI
            return ' '.join(f'vf[{shift}][{i}] = guest_minmax(vf[{rd}][{i}], vf[{rt}][{i}], {int(vfn == 0x2b)});'
                            for i in range(4) if shift and dest & (8 >> i)) or ';'
        if not to_acc and 0x10 <= vfn <= 0x17:  # VMAXbc, VMINIbc
            return f'vu_minmax_bc({shift}, {rd}, {rt}, {dest}, {vfn & 3}, {int(vfn < 0x14)});'
        bc_ops = {0x00: 0, 0x04: 1, 0x08: 3, 0x0c: 4, 0x18: 2}
        if (vfn & ~3) in bc_ops:
            return f'vu_arith({bc_ops[vfn & ~3]}, {to_acc}, {shift}, {rd}, {rt}, {dest}, 1, {vfn & 3});'
        q_ops = {0x1c: 2, 0x20: 0, 0x21: 3, 0x24: 1, 0x25: 4}
        if vfn in q_ops:
            return f'vu_arith({q_ops[vfn]}, {to_acc}, {shift}, {rd}, {rt}, {dest}, 2, 0);'
        i_ops = {0x1e: 2, 0x22: 0, 0x23: 3, 0x26: 1, 0x27: 4}
        if vfn in i_ops:
            return f'vu_arith({i_ops[vfn]}, {to_acc}, {shift}, {rd}, {rt}, {dest}, 3, 0);'
        vec_ops = {0x28: 0, 0x29: 3, 0x2a: 2, 0x2c: 1, 0x2d: 4}
        if vfn in vec_ops:
            return f'vu_arith({vec_ops[vfn]}, {to_acc}, {shift}, {rd}, {rt}, {dest}, 0, 0);'
    if op == 17 and rs in (0, 4) and (word & 2047) == 0:
        if rs == 4:  # MTC1
            return f'{{ uint32_t bits = r[{rt}].low; memcpy(&f[{rd}], &bits, 4); }}'
        return f'{{ uint32_t bits; memcpy(&bits, &f[{rd}], 4); r[{rt}].low = sx32(bits); }}'
    if op == 17 and rs == 16 and fn in (0, 1, 2, 3):
        operation = ('fadd', 'fsub', 'fmul', 'fdiv')[fn]
        return f'f[{shift}] = guest_{operation}(f[{rd}], f[{rt}]);'
    if op == 17 and rs == 16 and fn in (0x28, 0x29):  # MAX.S / MIN.S
        return f'f[{shift}] = guest_minmax(f[{rd}], f[{rt}], {int(fn == 0x28)});'
    if op == 17 and rs == 16 and rd == 0 and fn == 4:  # SQRT.S (R5900 uses ft)
        return f'f[{shift}] = guest_fsqrt(f[{rt}]);'
    if op == 17 and rs == 16 and shift == 0 and fn in (24, 25, 26):
        operation = {24: 'fadd', 25: 'fsub', 26: 'fmul'}[fn]
        return f'acc = guest_{operation}(f[{rd}], f[{rt}]);'
    if op == 17 and rs == 16 and fn in (28, 29):
        operation = 'fadd' if fn == 28 else 'fsub'
        return f'f[{shift}] = guest_{operation}(acc, guest_fmul(f[{rd}], f[{rt}]));'
    if op == 17 and rs == 16 and shift == 0 and fn in (30, 31):
        operation = 'fadd' if fn == 30 else 'fsub'
        return f'acc = guest_{operation}(acc, guest_fmul(f[{rd}], f[{rt}]));'
    if op == 17 and rs == 16 and rt == 0 and fn == 36:
        return f'{{ int32_t n = guest_cvt_word(f[{rd}]); memcpy(&f[{shift}], &n, 4); }}'
    if op == 17 and rs == 16 and shift == 0 and fn in (50, 52, 54):
        relation = {50: '==', 52: '<', 54: '<='}[fn]
        return (f'fcr_written = (fcr_written & ~(1u << 23)) | '
                f'((unsigned)(f[{rd}] {relation} f[{rt}]) << 23);')
    if op == 17 and rs == 20 and rt == 0 and fn == 32:  # CVT.S.W
        return f'{{ int32_t n; memcpy(&n, &f[{rd}], 4); f[{shift}] = (float)n; }}'
    if op == 17 and rs == 16 and rt == 0 and fn in (5, 7):  # ABS.S, NEG.S
        sign = '& UINT32_C(0x7fffffff)' if fn == 5 else '^ UINT32_C(0x80000000)'
        return f'{{ uint32_t bits; memcpy(&bits, &f[{rd}], 4); bits = bits {sign}; memcpy(&f[{shift}], &bits, 4); }}'
    if op == 17 and rs == 16 and fn == 6:  # MOV.S
        return f'f[{shift}] = f[{rd}];'
    if op == 49:
        return f'{{ uint32_t bits = read_guest({ea}, 4); memcpy(&f[{rt}], &bits, 4); }}'
    if op == 57:
        return f'{{ uint32_t bits; memcpy(&bits, &f[{rt}], 4); write_guest({ea}, 4, bits); }}'
    if op in (30, 31):  # LQ / SQ: EE ignores the low four address bits.
        access = f'(({ea}) & ~15u)'
        if op == 30:
            return f'r[{rt}] = (Reg){{read_guest({access}, 8), read_guest({access} + 8, 8)}};'
        return f'write_guest_quad({access}, r[{rt}].low, r[{rt}].high);'
    if op in (40, 41):
        return f'write_guest({ea}, {1 if op == 40 else 2}, r[{rt}].low);'
    if op in (32, 33, 36, 37):
        width = 1 if op in (32, 36) else 2
        cast = f'(int{width * 8}_t)' if op in (32, 33) else ''
        return f'r[{rt}].low = {cast}read_guest({ea}, {width});'
    if op in (43, 63):
        return f'write_guest({ea}, {4 if op == 43 else 8}, r[{rt}].low);'
    if op == 39:
        return f'r[{rt}].low = read_guest({ea}, 4);'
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


def emit_block(elf, offset, base, start, end, output, *, calls=None, exits=(), syscall="runtime_syscall", indirect_exits=()):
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
        if op in (4, 5, 7, 20, 21) or (op == 1 and rt in (0, 1, 3)):
            displacement = struct.unpack('<h', struct.pack('<H', word & 65535))[0]
            target = pc + 4 + 4 * displacement
            labels.add(target)
            cond = '==' if op in (4, 20) else '!='
            test = f'r[{word >> 21 & 31}].low {cond} r[{word >> 16 & 31}].low'
            slot = words[pc + 4]
            # Some EE division guards put BREAK in a branch-likely delay slot.
            delay = 'abort();' if slot & 0xfc00003f == 13 else statement(slot, pc + 4)
            if op == 7:
                test = f'(int64_t)r[{word >> 21 & 31}].low > 0'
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
        elif pc in indirect_exits:
            if word & 0xfc1f07ff != 9:
                raise ValueError(f'Expected JALR at {pc:#x}')
            rs, rd = word >> 21 & 31, word >> 11 & 31
            delay = statement(words[pc + 4], pc + 4)
            link = f'r[{rd}].low = 0x{pc+8:x};' if rd else ''
            code[pc] = f'{{ unsigned target = (unsigned)r[{rs}].low; {link} {delay} return target; }}'
        elif word == 0x42000018:  # ERET has no delay slot.
            code[pc] = 'return guest_eret();'
            pc += 4
            continue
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
            ('call_worker_init', 0x10a078, 0x10a080, {}, (0x101b38,)),
            ('create_sema', 0x100d60, 0x100d70, {}, ()),
            ('delete_sema', 0x100d70, 0x100d80, {}, ()),
            ('create_thread', 0x100b60, 0x100b70, {}, ()),
            ('worker_init', 0x101b38, 0x101be0,
             {0x100d60: 'create_sema', 0x100d70: 'delete_sema', 0x100b60: 'create_thread'},
             (0x101bf8, 0x100b80)),
            ('worker_return', 0x101bf8, 0x101c0c, {}, ()),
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
        from dispatch import generate
        generate(elf, offset, base, build, statement)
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
