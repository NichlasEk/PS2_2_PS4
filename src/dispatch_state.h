#pragma once
#include <stdint.h>
#include <stdatomic.h>
#include <string.h>
#include <smmintrin.h>

typedef struct { uint64_t low, high; } Reg;
#ifdef GOW2_DIRECT_GPR
extern Reg *r;
#else
extern Reg r[32];
#endif
extern uint64_t hi[2], lo[2];
extern unsigned sa, fcr_written;
extern float f[32], acc;
extern float vf[32][4], vacc[4], vq;
extern unsigned device_touched;
extern volatile unsigned gradius_cheat_invincible;
extern volatile unsigned gradius_cheat_inf_lives;
// Compare EE encodings directly, including exponent 255 and signed zero.
static inline float guest_minmax(float a, float b, int maximum) {
    uint32_t x, y;
    memcpy(&x, &a, sizeof(x));
    memcpy(&y, &b, sizeof(y));
    uint32_t key_x = x & 0x80000000u ? ~x : (x ^ 0x80000000u);
    uint32_t key_y = y & 0x80000000u ? ~y : (y ^ 0x80000000u);
    return (maximum ? key_x > key_y : key_x < key_y) ? a : b;
}

static inline uint64_t sx32(uint32_t x) { return (uint64_t)(int64_t)(int32_t)x; }
#ifdef PS2RECOMP_KERNEL
extern unsigned char *guest_ram_base;
uint64_t read_guest_slow(uint32_t addr, unsigned width);
void write_guest_slow(uint32_t addr, unsigned width, uint64_t value);

static inline uint64_t read_guest(uint32_t addr, unsigned width) {
    if (__builtin_expect(addr < (32u << 20) && !(addr & (width - 1u)), 1)) {
        switch (width) {
        case 1: return guest_ram_base[addr];
        case 2: { uint16_t v; memcpy(&v, guest_ram_base + addr, 2); return v; }
        case 4: { uint32_t v; memcpy(&v, guest_ram_base + addr, 4); return v; }
        case 8: { uint64_t v; memcpy(&v, guest_ram_base + addr, 8); return v; }
        }
    }
    return read_guest_slow(addr, width);
}

static inline void write_guest(uint32_t addr, unsigned width, uint64_t value) {
    if (__builtin_expect(addr < (32u << 20) && !(addr & (width - 1u)), 1)) {
        switch (width) {
        case 1: guest_ram_base[addr] = (uint8_t)value; return;
        case 2: memcpy(guest_ram_base + addr, &value, 2); return;
        case 4: memcpy(guest_ram_base + addr, &value, 4); return;
        case 8: memcpy(guest_ram_base + addr, &value, 8); return;
        }
    }
    write_guest_slow(addr, width, value);
}
static inline void write_guest_quad(uint32_t addr, uint64_t low, uint64_t high) {
    if (__builtin_expect(addr < (32u << 20) && !(addr & 15u), 1)) {
        memcpy(guest_ram_base + addr, &low, 8);
        memcpy(guest_ram_base + addr + 8, &high, 8);
        return;
    }
    extern void write_guest_quad_slow(uint32_t addr, uint64_t low, uint64_t high);
    write_guest_quad_slow(addr, low, high);
}
#else
uint64_t read_guest(uint32_t addr, unsigned width);
void write_guest(uint32_t addr, unsigned width, uint64_t value);
void write_guest_quad(uint32_t addr, uint64_t low, uint64_t high);
#endif
float guest_fadd_slow(float a, float b);
float guest_fsub_slow(float a, float b);
float guest_fmul_slow(float a, float b);
float guest_fdiv_slow(float a, float b);
float guest_fsqrt_slow(float a);
#ifdef GOW2_DIRECT_GPR
float gow2_frsqrt(float a, float b);
#endif
static inline int ps2_fnormal_c(float x) {
    uint32_t b;
    memcpy(&b, &x, 4);
    uint32_t e = b & 0x7F800000u;
    return e != 0x7F800000u && (e != 0u || (b & 0x7FFFFFu) == 0u);
}
static inline float guest_fadd(float a, float b) {
    float res = a + b;
    return __builtin_expect(ps2_fnormal_c(res), 1) ? res : guest_fadd_slow(a, b);
}
static inline float guest_fsub(float a, float b) {
    float res = a - b;
    return __builtin_expect(ps2_fnormal_c(res), 1) ? res : guest_fsub_slow(a, b);
}
static inline float guest_fmul(float a, float b) {
    float res = a * b;
    return __builtin_expect(ps2_fnormal_c(res), 1) ? res : guest_fmul_slow(a, b);
}
static inline float guest_fdiv(float a, float b) {
    float res = a / b;
    return __builtin_expect(ps2_fnormal_c(a) && ps2_fnormal_c(b) && ps2_fnormal_c(res), 1) ? res : guest_fdiv_slow(a, b);
}
static inline float guest_fsqrt(float a) {
    float res = __builtin_sqrtf(a);
    return __builtin_expect(ps2_fnormal_c(a) && ps2_fnormal_c(res), 1) ? res : guest_fsqrt_slow(a);
}
static inline int32_t guest_cvt_word(float value) {
    if (__builtin_expect(value > -2147483648.0f && value < 2147483648.0f, 1))
        return (int32_t)value;
    if (value >= 2147483648.0f) return INT32_MAX;
    if (value <= -2147483648.0f) return INT32_MIN;
    uint32_t b;
    memcpy(&b, &value, 4);
    return (b >> 31) ? INT32_MIN : INT32_MAX;
}
unsigned read_fbrst(void);
void write_fbrst(unsigned value);
unsigned read_vclip(void);
void write_vclip(unsigned value);
float read_vi_reg(void);
void write_vi_reg(uint32_t bits);
void store_zero(uint32_t addr, unsigned size);
// Little-endian LDL/LDR/SDL/SDR merge bytes up to the aligned boundary.
static inline void merge_unaligned(uint32_t addr, unsigned reg, unsigned width, int left, int store) {
    unsigned offset = addr & (width - 1);
    unsigned count = left ? offset + 1 : width - offset;
    uint32_t first = left ? addr - offset : addr;
    unsigned reg_offset = left ? width - count : 0;
    for (unsigned i = 0; i < count; ++i) {
        unsigned shift = 8 * (reg_offset + i);
        if (store) write_guest(first + i, 1, r[reg].low >> shift);
        else {
            uint64_t byte = read_guest(first + i, 1);
            r[reg].low = (r[reg].low & ~(UINT64_C(255) << shift)) | (byte << shift);
        }
    }
    if (!store && width == 4) r[reg].low = sx32(r[reg].low);
}
unsigned guest_irq_status(void);
void guest_write_cop0(unsigned reg, uint32_t value);
unsigned guest_eret(void);
void guest_set_eie(int enabled);

static inline Reg subtract_bytes(Reg a, Reg b) {
    unsigned char *dst = (unsigned char *)&a;
    const unsigned char *src = (const unsigned char *)&b;
    for (unsigned i = 0; i < sizeof(Reg); ++i) dst[i] -= src[i];
    return a;
}

static inline Reg guest_pextw(uint64_t rs, uint64_t rt) {
    return (Reg){(uint32_t)rt | (rs << 32),
                 (rt >> 32) | (rs & UINT64_C(0xffffffff00000000))};
}

static inline Reg guest_pextlw(Reg rs, Reg rt) { return guest_pextw(rs.low, rt.low); }

static inline Reg guest_pexth(uint64_t rs, uint64_t rt) {
    __m128i lanes = _mm_unpacklo_epi16(_mm_cvtsi64_si128(rt), _mm_cvtsi64_si128(rs));
    Reg result;
    memcpy(&result, &lanes, sizeof(result));
    return result;
}

static inline void guest_pmulth(unsigned rd, Reg rs, Reg rt) {
    int16_t a[8], b[8];
    uint32_t products[8], even[4];
    memcpy(a, &rs, sizeof(a));
    memcpy(b, &rt, sizeof(b));
    for (unsigned i = 0; i < 8; ++i)
        products[i] = (uint32_t)((int32_t)a[i] * b[i]);
    for (unsigned bank = 0; bank < 2; ++bank) {
        memcpy(&lo[bank], &products[4 * bank], sizeof(uint64_t));
        memcpy(&hi[bank], &products[4 * bank + 2], sizeof(uint64_t));
    }
    if (rd) {
        for (unsigned i = 0; i < 4; ++i) even[i] = products[2 * i];
        memcpy(&r[rd], even, sizeof(even));
    }
}

static inline Reg guest_pceqw(Reg rs, Reg rt) {
    __m128i a, b;
    memcpy(&a, &rs, sizeof(a));
    memcpy(&b, &rt, sizeof(b));
    __m128i equal = _mm_cmpeq_epi32(a, b);
    Reg result;
    memcpy(&result, &equal, sizeof(result));
    return result;
}

static inline uint64_t guest_pack_halfwords(Reg r) {
    return (r.low & 0xffffu) | ((r.low >> 16) & 0xffff0000u) |
           ((r.high & 0xffffu) << 32) | ((r.high >> 32) << 48);
}

static inline Reg guest_ppacw(Reg rs, Reg rt) {
    return (Reg){(uint32_t)rt.low | (rt.high << 32),
                 (uint32_t)rs.low | (rs.high << 32)};
}

static inline Reg guest_pexew(Reg rt) {
    const uint64_t upper_word = UINT64_C(0xffffffff00000000);
    return (Reg){(rt.low & upper_word) | (uint32_t)rt.high,
                 (rt.high & upper_word) | (uint32_t)rt.low};
}

static inline Reg guest_prot3w(Reg rt) {
    return (Reg){(rt.low >> 32) | (rt.high << 32),
                 (rt.low & UINT64_C(0xffffffff)) | (rt.high & UINT64_C(0xffffffff00000000))};
}

static inline uint32_t guest_plzcw32(uint32_t x) {
    uint32_t sign = (x >> 31) & 1u, count = 0;
    for (int i = 30; i >= 0 && ((x >> i) & 1u) == sign; --i) ++count;
    return count;
}

static inline Reg mmi_half_op(Reg rs, Reg rt, unsigned op) {
    int16_t a[8], b[8], out[8];
    memcpy(a, &rs, 16);
    memcpy(b, &rt, 16);
    for (unsigned i = 0; i < 8; ++i) {
        switch (op) {
        case 0: out[i] = (int16_t)((uint16_t)a[i] + (uint16_t)b[i]); break; // PADDH
        case 1: out[i] = a[i] > b[i] ? (int16_t)-1 : 0; break;              // PCGTH
        case 2: out[i] = a[i] > b[i] ? a[i] : b[i]; break;                  // PMAXH
        case 3: out[i] = a[i] < b[i] ? a[i] : b[i]; break;                  // PMINH
        default: out[i] = 0; break;
        }
    }
    Reg res;
    memcpy(&res, out, 16);
    return res;
}

static inline Reg mmi_shift_h(Reg rt, unsigned sa, unsigned op) {
    uint16_t u[8];
    memcpy(u, &rt, 16);
    unsigned s = sa & 15u;
    for (unsigned i = 0; i < 8; ++i) {
        if (op == 0) u[i] = (uint16_t)(u[i] << s);                   // PSLLH
        else if (op == 1) u[i] = (uint16_t)(u[i] >> s);              // PSRLH
        else u[i] = (uint16_t)((int16_t)u[i] >> s);                  // PSRAH
    }
    Reg res;
    memcpy(&res, u, 16);
    return res;
}

static inline Reg mmi_pextb(Reg rs, Reg rt, unsigned upper) {
    uint8_t a[16], b[16], out[16];
    memcpy(a, &rs, 16);
    memcpy(b, &rt, 16);
    unsigned base = upper ? 8u : 0u;
    for (unsigned i = 0; i < 8; ++i) {
        out[2 * i] = b[base + i];
        out[2 * i + 1] = a[base + i];
    }
    Reg res;
    memcpy(&res, out, 16);
    return res;
}

static inline Reg mmi_ppacb(Reg rs, Reg rt) {
    uint8_t a[16], b[16], out[16];
    memcpy(a, &rs, 16);
    memcpy(b, &rt, 16);
    for (unsigned i = 0; i < 8; ++i) {
        out[i] = b[2 * i];
        out[8 + i] = a[2 * i];
    }
    Reg res;
    memcpy(&res, out, 16);
    return res;
}

static inline Reg guest_qfsrv(Reg rs, Reg rt, unsigned shift) {
    unsigned s = shift & 127u;
    if (s == 0) return rt;
    if (s < 64) {
        return (Reg){(rt.low >> s) | (rt.high << (64 - s)),
                     (rt.high >> s) | (rs.low << (64 - s))};
    }
    if (s == 64) return (Reg){rt.high, rs.low};
    s -= 64;
    return (Reg){(rt.high >> s) | (rs.low << (64 - s)),
                 (rs.low >> s) | (rs.high << (64 - s))};
}

static inline void vu_lqc2(uint32_t addr, unsigned ft) {
    uint32_t aligned = addr & ~15u;
    uint64_t lo = read_guest(aligned, 8), hi_w = read_guest(aligned + 8, 8);
    if (ft == 0) return;
    memcpy(&vf[ft][0], &lo, 8);
    memcpy(&vf[ft][2], &hi_w, 8);
}

static inline void vu_sqc2(uint32_t addr, unsigned ft) {
    uint64_t lo, hi_w;
    memcpy(&lo, &vf[ft][0], 8);
    memcpy(&hi_w, &vf[ft][2], 8);
    write_guest_quad(addr & ~15u, lo, hi_w);
}

static inline void vu_qmtc2(unsigned rt, unsigned fs) {
    if (fs == 0) return;
    memcpy(&vf[fs][0], &r[rt].low, 8);
    memcpy(&vf[fs][2], &r[rt].high, 8);
}

static inline void vu_qmfc2(unsigned rt, unsigned fs) {
    if (rt == 0) return;
    memcpy(&r[rt].low, &vf[fs][0], 8);
    memcpy(&r[rt].high, &vf[fs][2], 8);
}

static inline void vu_move_lanes(unsigned ft, unsigned fs, unsigned mask, unsigned rotation) {
    uint32_t source[4];
    memcpy(source, vf[fs], sizeof(source));
    for (unsigned lane = 0; lane < 4; ++lane)
        if (mask & (8u >> lane))
            memcpy(&vf[ft][lane], &source[(lane + rotation) & 3u], sizeof(uint32_t));
}

static inline void vu_minmax_bc(unsigned fd, unsigned fs, unsigned ft, unsigned dest,
                                unsigned bc, int maximum) {
    if (!fd) return;
    float broadcast = vf[ft][bc];
    for (unsigned lane = 0; lane < 4; ++lane)
        if (dest & (8u >> lane))
            vf[fd][lane] = guest_minmax(vf[fs][lane], broadcast, maximum);
}

static inline void vu_convert_lanes(unsigned ft, unsigned fs, unsigned mask, unsigned frac, int to_int) {
    if (!ft) return;
    const float scale = (float)(1u << frac);
    for (unsigned i = 0; i < 4; ++i) {
        if (!(mask & (8u >> i))) continue;
        int32_t n;
        if (to_int) {
            n = guest_cvt_word(vf[fs][i] * scale);
            memcpy(&vf[ft][i], &n, sizeof(n));
        } else {
            memcpy(&n, &vf[fs][i], sizeof(n));
            vf[ft][i] = (float)n / scale;
        }
    }
}

static inline void vu_outer_product(unsigned fd, unsigned fs, unsigned ft, unsigned mask, int to_acc) {
    if (!to_acc && !fd) return;
    float product[3];
    for (unsigned i = 0; i < 3; ++i)
        product[i] = guest_fmul(vf[fs][(i + 1) % 3], vf[ft][(i + 2) % 3]);
    for (unsigned i = 0; i < 3; ++i) {
        if (!(mask & (8u >> i))) continue;
        if (to_acc) vacc[i] = product[i];
        else vf[fd][i] = guest_fsub(vacc[i], product[i]);
    }
}

static inline void vu_vclip(unsigned fs, unsigned ft) {
    float w = vf[ft][3];
    if (w < 0.0f) w = -w;
    uint32_t c = 0;
    if (vf[fs][0] > w) c |= 1u;
    if (vf[fs][0] < -w) c |= 2u;
    if (vf[fs][1] > w) c |= 4u;
    if (vf[fs][1] < -w) c |= 8u;
    if (vf[fs][2] > w) c |= 16u;
    if (vf[fs][2] < -w) c |= 32u;
    write_vclip(((read_vclip() << 6) | c) & 0x00ffffffu);
}

enum {
    VU_ADD = 0, VU_SUB = 1, VU_MUL = 2, VU_MADD = 3, VU_MSUB = 4
};

// mode: 0 = vector ft, 1 = broadcast ft[bc], 2 = q register, 3 = i register
static inline void vu_arith(unsigned op, unsigned to_acc, unsigned fd, unsigned fs, unsigned ft,
                            unsigned dest, unsigned mode, unsigned bc) {
    if (!dest) return;
    __m128 a = _mm_loadu_ps(vf[fs]);
    __m128 b;
    if (mode == 0) b = _mm_loadu_ps(vf[ft]);
    else if (mode == 1) b = _mm_set1_ps(vf[ft][bc]);
    else if (mode == 3) b = _mm_set1_ps(read_vi_reg());
    else b = _mm_set1_ps(vq);

    __m128 res;
    switch (op) {
    case VU_ADD: res = _mm_add_ps(a, b); break;
    case VU_SUB: res = _mm_sub_ps(a, b); break;
    case VU_MUL: res = _mm_mul_ps(a, b); break;
    case VU_MADD: res = _mm_add_ps(_mm_loadu_ps(vacc), _mm_mul_ps(a, b)); break;
    case VU_MSUB: res = _mm_sub_ps(_mm_loadu_ps(vacc), _mm_mul_ps(a, b)); break;
    default: res = _mm_setzero_ps(); break;
    }

    float *dst = to_acc ? vacc : (fd ? vf[fd] : NULL);
    if (!dst) return;
    if (dest == 0xFu) {
        _mm_storeu_ps(dst, res);
    } else {
        // dest bit 3=x(lane0), bit 2=y(lane1), bit 1=z(lane2), bit 0=w(lane3)
        const __m128i m = _mm_set_epi32(
            (dest & 1u) ? -1 : 0, (dest & 2u) ? -1 : 0,
            (dest & 4u) ? -1 : 0, (dest & 8u) ? -1 : 0);
        __m128 old = _mm_loadu_ps(dst);
        _mm_storeu_ps(dst, _mm_blendv_ps(old, res, _mm_castsi128_ps(m)));
    }
}
