#pragma once
#include <stdint.h>
#include <stdatomic.h>
#include <string.h>

typedef struct { uint64_t low, high; } Reg;
extern Reg r[32];
extern uint64_t hi[2], lo[2];
extern unsigned sa, fcr_written;
extern float f[32], acc;
extern float vf[32][4], vacc[4], vq;
static inline uint64_t sx32(uint32_t x) { return (uint64_t)(int64_t)(int32_t)x; }
uint64_t read_guest(uint32_t addr, unsigned width);
float guest_fadd(float a, float b);
float guest_fsub(float a, float b);
float guest_fmul(float a, float b);
float guest_fdiv(float a, float b);
float guest_fsqrt(float a);
int32_t guest_cvt_word(float value);
unsigned read_fbrst(void);
void write_fbrst(unsigned value);
void write_guest_quad(uint32_t addr, uint64_t low, uint64_t high);
void write_guest(uint32_t addr, unsigned width, uint64_t value);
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

enum {
    VU_ADD = 0, VU_SUB = 1, VU_MUL = 2, VU_MADD = 3, VU_MSUB = 4
};

// mode: 0 = vector ft, 1 = broadcast ft[bc], 2 = q register
static inline void vu_arith(unsigned op, unsigned to_acc, unsigned fd, unsigned fs, unsigned ft,
                            unsigned dest, unsigned mode, unsigned bc) {
    float out[4];
    float rhs_scalar = mode == 1 ? vf[ft][bc] : vq;
    for (unsigned i = 0; i < 4; ++i) {
        if (!(dest & (8u >> i))) continue;
        float a = vf[fs][i];
        float b = mode == 0 ? vf[ft][i] : rhs_scalar;
        switch (op) {
        case VU_ADD: out[i] = guest_fadd(a, b); break;
        case VU_SUB: out[i] = guest_fsub(a, b); break;
        case VU_MUL: out[i] = guest_fmul(a, b); break;
        case VU_MADD: out[i] = guest_fadd(vacc[i], guest_fmul(a, b)); break;
        case VU_MSUB: out[i] = guest_fsub(vacc[i], guest_fmul(a, b)); break;
        default: out[i] = 0.0f; break;
        }
    }
    if (to_acc) {
        for (unsigned i = 0; i < 4; ++i)
            if (dest & (8u >> i)) vacc[i] = out[i];
    } else if (fd != 0) {
        for (unsigned i = 0; i < 4; ++i)
            if (dest & (8u >> i)) vf[fd][i] = out[i];
    }
}
