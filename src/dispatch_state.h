#pragma once
#include <stdint.h>
#include <stdatomic.h>
#include <string.h>
#include <smmintrin.h>

typedef struct { uint64_t low, high; } Reg;
extern Reg r[32];
extern uint64_t hi[2], lo[2];
extern unsigned sa, fcr_written;
extern float f[32], acc;
extern float vf[32][4], vacc[4], vq;
extern unsigned device_touched;
extern volatile unsigned gradius_cheat_invincible;
extern volatile unsigned gradius_cheat_inf_lives;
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
void merge_unaligned(uint32_t addr, unsigned reg, unsigned width, int left, int store);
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
