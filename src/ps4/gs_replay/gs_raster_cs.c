// PS4 GCN (bonaire / Sea Islands) Compute Shader Tile Rasterizer for PS2 GS (Stage 1)
// Compiled via: clang -x c -target amdgcn-- -mcpu=bonaire -O3 -emit-llvm -> amdgpu_cs -> llc

typedef unsigned int u32;
typedef int i32;
typedef unsigned short u16;
typedef u32 u32x4 __attribute__((ext_vector_type(4)));

extern u32 buf_load_u32(u32x4 rsrc, u32 voff, u32 soff, i32 aux)
    __asm__("llvm.amdgcn.raw.buffer.load.i32");
extern void buf_store_u32(u32 val, u32x4 rsrc, u32 voff, u32 soff, i32 aux)
    __asm__("llvm.amdgcn.raw.buffer.store.i32");
extern void buf_store_u16(u16 val, u32x4 rsrc, u32 voff, u32 soff, i32 aux)
    __asm__("llvm.amdgcn.raw.buffer.store.i16");

static inline float u32_to_f32(u32 x) {
    union { u32 u; float f; } v;
    v.u = x;
    return v.f;
}

static inline float f_abs(float x) { return x < 0.0f ? -x : x; }
static inline float f_rcp(float x) { return __builtin_amdgcn_rcpf(x); }
static inline i32 clamp_i32(i32 v, i32 lo, i32 hi) { return v < lo ? lo : (v > hi ? hi : v); }
static inline u32 clamp_u8(i32 v) { return (u32)(v < 0 ? 0 : (v > 255 ? 255 : v)); }

// LUT buffer layout (2 MiB, packed uint16_t entries):
//   0x000000: PageTableC32  (32 * 32 * 64  * 2 = 131072 B)
//   0x020000: PageTableZ16S (32 * 64 * 64  * 2 = 262144 B)
//   0x060000: PageTableP8   (32 * 64 * 128 * 2 = 524288 B)
//   0x0E0000: PageTableP4   (32 * 128* 128 * 2 = 1048576 B)
static inline u32 load_u16(u32x4 luts, u32 byteOff) {
    u32 w = buf_load_u32(luts, byteOff & ~3u, 0u, 0);
    return (byteOff & 2u) ? (w >> 16) : (w & 0xFFFFu);
}

static inline u32 addr_ct32(u32x4 luts, u32 fbp, u32 fbw, u32 x, u32 y) {
    u32 page = (fbp + (y >> 5) * fbw + (x >> 6)) & 511u;
    u32 idx = ((y & 31u) << 6) | (x & 63u);
    u32 inPage = load_u16(luts, idx << 1);
    return ((page << 11) + inPage) << 2;
}

static inline u32 addr_z16s(u32x4 luts, u32 zbp, u32 fbw, u32 x, u32 y) {
    u32 page = (zbp + (y >> 6) * fbw + (x >> 6)) & 511u;
    u32 idx = ((y & 63u) << 6) | (x & 63u);
    u32 inPage = load_u16(luts, 0x020000u + (idx << 1));
    return ((page << 12) + inPage) << 1;
}

static inline u32 sample_texel_p8(u32x4 vram, u32x4 luts, u32x4 scene,
                                  u32 tbp0, u32 tbw, u32 clutOff, u32 tx, u32 ty) {
    u32 blk = tbp0 & 31u;
    u32 page = ((tbp0 >> 5) + (ty >> 6) * (tbw >> 1) + (tx >> 7)) & 511u;
    u32 idx = (blk << 13) | ((ty & 63u) << 7) | (tx & 127u);
    u32 inPage = load_u16(luts, 0x060000u + (idx << 1));
    u32 byteAddr = ((page << 13) + inPage) & 0x3FFFFFu;
    u32 word = buf_load_u32(vram, byteAddr & ~3u, 0u, 0);
    u32 palIdx = (word >> ((byteAddr & 3u) << 3)) & 0xFFu;
    return buf_load_u32(scene, clutOff + (palIdx << 2), 0u, 0);
}

static inline u32 sample_texel_p4(u32x4 vram, u32x4 luts, u32x4 scene,
                                  u32 tbp0, u32 tbw, u32 clutOff, u32 tx, u32 ty) {
    u32 blk = tbp0 & 31u;
    u32 page = ((tbp0 >> 5) + (ty >> 7) * (tbw >> 1) + (tx >> 7)) & 511u;
    u32 idx = (blk << 14) | ((ty & 127u) << 7) | (tx & 127u);
    u32 inPage = load_u16(luts, 0x0E0000u + (idx << 1));
    u32 nibAddr = ((page << 14) + inPage) & 0x7FFFFFu;
    u32 byteAddr = nibAddr >> 1;
    u32 word = buf_load_u32(vram, byteAddr & ~3u, 0u, 0);
    u32 byteVal = (word >> ((byteAddr & 3u) << 3)) & 0xFFu;
    u32 palIdx = (nibAddr & 1u) ? (byteVal >> 4) : (byteVal & 0xFu);
    return buf_load_u32(scene, clutOff + (palIdx << 2), 0u, 0);
}

static inline u32 sample_texel(u32x4 vram, u32x4 luts, u32x4 scene,
                               u32 tbp0, u32 tbw, u32 clutOff, u32 isP4, u32 tx, u32 ty) {
    if (isP4)
        return sample_texel_p4(vram, luts, scene, tbp0, tbw, clutOff, tx, ty);
    return sample_texel_p8(vram, luts, scene, tbp0, tbw, clutOff, tx, ty);
}

static inline u32 wrap_coord(i32 c, i32 size, u32 clampMode) {
    if (clampMode)
        return (u32)clamp_i32(c, 0, size - 1);
    return (u32)(c & (size - 1));
}

static inline u32 bilerp_rgba(u32 c00, u32 c10, u32 c01, u32 c11, float fx, float fy) {
    u32 out = 0u;
    for (u32 sh = 0; sh < 32u; sh += 8u) {
        float a = (float)((c00 >> sh) & 0xFFu);
        float b = (float)((c10 >> sh) & 0xFFu);
        float c = (float)((c01 >> sh) & 0xFFu);
        float d = (float)((c11 >> sh) & 0xFFu);
        float top = a + (b - a) * fx;
        float bot = c + (d - c) * fx;
        float val = top + (bot - top) * fy;
        i32 iv = (i32)(val + 0.5f);
        out |= (clamp_u8(iv) << sh);
    }
    return out;
}

static inline i32 blend_chan(i32 src, i32 dst, i32 aSel, i32 bSel, i32 cSel, i32 dSel,
                             i32 srcA, i32 dstA, i32 fixA) {
    i32 cvA = (aSel == 0) ? src : ((aSel == 1) ? dst : 0);
    i32 cvB = (bSel == 0) ? src : ((bSel == 1) ? dst : 0);
    i32 cvC = (cSel == 0) ? srcA : ((cSel == 1) ? dstA : fixA);
    i32 cvD = (dSel == 0) ? src : ((dSel == 1) ? dst : 0);
    return clamp_i32((((cvA - cvB) * cvC) >> 7) + cvD, 0, 255);
}

// Entry point: 8x8 workgroup per tile (80 x 56 workgroups = 640 x 448 pixels)
// User SGPRs (16):
//   s[0:3]  = vram (4 MiB RW)
//   s[4:7]  = luts (2 MiB RO: C32, Z16S, P8, P4)
//   s[8:11] = scene (tileMeta[4480*2], tileIndices[], clutPool[], prims[])
//   s12     = fbp | (fbw << 16)
//   s13     = zbp | (fbw << 16)
//   s14     = primsByteOff
//   s15     = clutByteOff
void cs_main(u32x4 vram, u32x4 luts, u32x4 scene,
             u32 fbpFbw, u32 zbpFbw, u32 primsOff, u32 clutBaseOff,
             u32 tgid_x, u32 tgid_y, u32 tid_x, u32 tid_y) {
    u32 x = (tgid_x << 3) + tid_x;
    u32 y = (tgid_y << 3) + tid_y;
    if (x >= 640u || y >= 448u)
        return;

    u32 tileId = tgid_y * 80u + tgid_x;
    u32 tileStart = buf_load_u32(scene, tileId << 3, 0u, 0);
    u32 tileCount = buf_load_u32(scene, (tileId << 3) + 4u, 0u, 0);
    if (tileCount == 0u)
        return;

    u32 fbp = fbpFbw & 0xFFFFu;
    u32 fbw = fbpFbw >> 16;
    u32 zbp = zbpFbw & 0xFFFFu;

    u32 colorOff = addr_ct32(luts, fbp, fbw, x, y);
    u32 depthOff = 0x200000u + ((y * 640u + x) << 2);

    u32 dstRgba = buf_load_u32(vram, colorOff, 0u, 0);
    u32 dstZ = buf_load_u32(luts, depthOff, 0u, 0);
    u32 colorDirty = 0u;
    u32 depthDirty = 0u;

    float px = (float)x + 0.5f;
    float py = (float)y + 0.5f;

    for (u32 ti = 0u; ti < tileCount; ++ti) {
        u32 primIdx = buf_load_u32(scene, tileStart + (ti << 2), 0u, 0);
        u32 pOff = primsOff + (primIdx << 7); // 128 bytes per GpuPrim

        // Scissor check (packed: [28]=x0|(y0<<16), [29]=x1|(y1<<16))
        u32 sc0 = buf_load_u32(scene, pOff + 28u * 4u, 0u, 0);
        u32 sc1 = buf_load_u32(scene, pOff + 29u * 4u, 0u, 0);
        u32 hit = (x >= (sc0 & 0xFFFFu) && x <= (sc1 & 0xFFFFu) &&
                   y >= (sc0 >> 16) && y <= (sc1 >> 16)) ? 1u : 0u;

        u32 fogFlags = buf_load_u32(scene, pOff + 21u * 4u, 0u, 0);
        u32 flags = fogFlags >> 24;
        u32 isSprite = flags & 1u;

        float fx0 = u32_to_f32(buf_load_u32(scene, pOff + 0u * 4u, 0u, 0));
        float fy0 = u32_to_f32(buf_load_u32(scene, pOff + 1u * 4u, 0u, 0));
        float fz0 = u32_to_f32(buf_load_u32(scene, pOff + 2u * 4u, 0u, 0));
        float fx1 = u32_to_f32(buf_load_u32(scene, pOff + 3u * 4u, 0u, 0));
        float fy1 = u32_to_f32(buf_load_u32(scene, pOff + 4u * 4u, 0u, 0));
        float fz1 = u32_to_f32(buf_load_u32(scene, pOff + 5u * 4u, 0u, 0));
        float fx2 = u32_to_f32(buf_load_u32(scene, pOff + 6u * 4u, 0u, 0));
        float fy2 = u32_to_f32(buf_load_u32(scene, pOff + 7u * 4u, 0u, 0));
        float fz2 = u32_to_f32(buf_load_u32(scene, pOff + 8u * 4u, 0u, 0));

        float w0 = 0.0f, w1 = 0.0f, w2 = 1.0f;
        float zf = fz1;
        if (isSprite) {
            hit &= (px >= fx0 && px < fx1 && py >= fy0 && py < fy1) ? 1u : 0u;
            float dx = fx1 - fx0;
            float dy = fy1 - fy0;
            w0 = (dx > 0.0f) ? (px - fx0) * f_rcp(dx) : 0.0f;
            w1 = (dy > 0.0f) ? (py - fy0) * f_rcp(dy) : 0.0f;
            zf = fz1;
        } else {
            float invDen = u32_to_f32(buf_load_u32(scene, pOff + 22u * 4u, 0u, 0));
            w0 = ((fy1 - fy2) * (px - fx2) + (fx2 - fx1) * (py - fy2)) * invDen;
            w1 = ((fy2 - fy0) * (px - fx2) + (fx0 - fx2) * (py - fy2)) * invDen;
            w2 = 1.0f - w0 - w1;
            hit &= (w0 >= -1.0e-5f && w1 >= -1.0e-5f && w2 >= -1.0e-5f) ? 1u : 0u;
            zf = fz0 * w0 + fz1 * w1 + fz2 * w2;
        }

        u32 testReg = buf_load_u32(scene, pOff + 25u * 4u, 0u, 0);
        u32 zVal = (u32)clamp_i32((i32)(zf + 0.5f), 0, 65535);
        u32 zte = (testReg >> 16) & 1u;
        u32 ztst = (testReg >> 17) & 3u;
        if (zte) {
            u32 zpass = 1u;
            if (ztst == 0u) zpass = 0u;
            else if (ztst == 2u) zpass = (zVal >= dstZ) ? 1u : 0u;
            else if (ztst == 3u) zpass = (zVal > dstZ) ? 1u : 0u;
            hit &= zpass;
        }

        // Vertex color (uniform IIP branch)
        u32 c0 = buf_load_u32(scene, pOff + 18u * 4u, 0u, 0);
        u32 c1 = buf_load_u32(scene, pOff + 19u * 4u, 0u, 0);
        u32 c2 = buf_load_u32(scene, pOff + 20u * 4u, 0u, 0);
        u32 vr, vg, vb, va;
        if (!isSprite && (flags & 4u)) {
            vr = clamp_u8((i32)((float)(c0 & 0xFFu) * w0 + (float)(c1 & 0xFFu) * w1 + (float)(c2 & 0xFFu) * w2));
            vg = clamp_u8((i32)((float)((c0 >> 8) & 0xFFu) * w0 + (float)((c1 >> 8) & 0xFFu) * w1 + (float)((c2 >> 8) & 0xFFu) * w2));
            vb = clamp_u8((i32)((float)((c0 >> 16) & 0xFFu) * w0 + (float)((c1 >> 16) & 0xFFu) * w1 + (float)((c2 >> 16) & 0xFFu) * w2));
            va = clamp_u8((i32)((float)(c0 >> 24) * w0 + (float)(c1 >> 24) * w1 + (float)(c2 >> 24) * w2));
        } else {
            u32 cf = isSprite ? c1 : c2;
            vr = cf & 0xFFu;
            vg = (cf >> 8) & 0xFFu;
            vb = (cf >> 16) & 0xFFu;
            va = cf >> 24;
        }

        // Texture sampling (uniform TME / linear / isP4 branches)
        if (flags & 2u) {
            u32 texInfo = buf_load_u32(scene, pOff + 23u * 4u, 0u, 0);
            u32 tbp0 = texInfo & 0x3FFFu;
            u32 tbw = (texInfo >> 14) & 0x3Fu;
            if (tbw == 0u) tbw = 1u;
            u32 tw = 1u << ((texInfo >> 20) & 0xFu);
            u32 th = 1u << ((texInfo >> 24) & 0xFu);
            u32 tcc = (texInfo >> 28) & 1u;
            u32 clutOff = clutBaseOff + (buf_load_u32(scene, pOff + 24u * 4u, 0u, 0) << 2);
            u32 isP4 = (flags >> 6) & 1u;
            u32 clampMode = (flags >> 7) & 1u;
            u32 linear = (flags >> 5) & 1u;

            float s0 = u32_to_f32(buf_load_u32(scene, pOff + 9u * 4u, 0u, 0));
            float t0 = u32_to_f32(buf_load_u32(scene, pOff + 10u * 4u, 0u, 0));
            float q0 = u32_to_f32(buf_load_u32(scene, pOff + 11u * 4u, 0u, 0));
            float s1 = u32_to_f32(buf_load_u32(scene, pOff + 12u * 4u, 0u, 0));
            float t1 = u32_to_f32(buf_load_u32(scene, pOff + 13u * 4u, 0u, 0));
            float q1 = u32_to_f32(buf_load_u32(scene, pOff + 14u * 4u, 0u, 0));
            float texU, texV;
            if (isSprite) {
                texU = (s0 + (s1 - s0) * w0) * (float)tw;
                texV = (t0 + (t1 - t0) * w1) * (float)th;
            } else {
                float s2 = u32_to_f32(buf_load_u32(scene, pOff + 15u * 4u, 0u, 0));
                float t2 = u32_to_f32(buf_load_u32(scene, pOff + 16u * 4u, 0u, 0));
                float q2 = u32_to_f32(buf_load_u32(scene, pOff + 17u * 4u, 0u, 0));
                float is = s0 * w0 + s1 * w1 + s2 * w2;
                float it = t0 * w0 + t1 * w1 + t2 * w2;
                float iq = q0 * w0 + q1 * w1 + q2 * w2;
                float invQ = (f_abs(iq) > 1.0e-8f) ? f_rcp(iq) : 1.0f;
                texU = is * invQ * (float)tw;
                texV = it * invQ * (float)th;
            }

            u32 texel;
            if (linear) {
                float fu = texU - 0.5f;
                float fv = texV - 0.5f;
                i32 iu0 = (i32)fu; if (fu < (float)iu0) --iu0;
                i32 iv0 = (i32)fv; if (fv < (float)iv0) --iv0;
                float fracU = fu - (float)iu0;
                float fracV = fv - (float)iv0;
                u32 u0 = wrap_coord(iu0, (i32)tw, clampMode);
                u32 u1 = wrap_coord(iu0 + 1, (i32)tw, clampMode);
                u32 v0 = wrap_coord(iv0, (i32)th, clampMode);
                u32 v1 = wrap_coord(iv0 + 1, (i32)th, clampMode);
                u32 t00 = sample_texel(vram, luts, scene, tbp0, tbw, clutOff, isP4, u0, v0);
                u32 t10 = sample_texel(vram, luts, scene, tbp0, tbw, clutOff, isP4, u1, v0);
                u32 t01 = sample_texel(vram, luts, scene, tbp0, tbw, clutOff, isP4, u0, v1);
                u32 t11 = sample_texel(vram, luts, scene, tbp0, tbw, clutOff, isP4, u1, v1);
                texel = bilerp_rgba(t00, t10, t01, t11, fracU, fracV);
            } else {
                i32 iu = (i32)texU; if (texU < (float)iu) --iu;
                i32 iv = (i32)texV; if (texV < (float)iv) --iv;
                u32 u0 = wrap_coord(iu, (i32)tw, clampMode);
                u32 v0 = wrap_coord(iv, (i32)th, clampMode);
                texel = sample_texel(vram, luts, scene, tbp0, tbw, clutOff, isP4, u0, v0);
            }

            vr = clamp_u8(((i32)vr * (i32)(texel & 0xFFu)) >> 7);
            vg = clamp_u8(((i32)vg * (i32)((texel >> 8) & 0xFFu)) >> 7);
            vb = clamp_u8(((i32)vb * (i32)((texel >> 16) & 0xFFu)) >> 7);
            if (tcc)
                va = clamp_u8(((i32)va * (i32)(texel >> 24)) >> 7);
        }

        // Alpha test (uniform ATE / atst / afail, branchless per-lane pass)
        u32 writeColor = hit;
        u32 writeDepth = hit & (((testReg >> 19) & 1u) == 0u ? 1u : 0u);
        if (testReg & 1u) {
            u32 atst = (testReg >> 1) & 7u;
            u32 aref = (testReg >> 4) & 0xFFu;
            u32 afail = (testReg >> 12) & 3u;
            u32 pass = 1u;
            if (atst == 0u) pass = 0u;
            else if (atst == 2u) pass = (va < aref) ? 1u : 0u;
            else if (atst == 3u) pass = (va <= aref) ? 1u : 0u;
            else if (atst == 4u) pass = (va == aref) ? 1u : 0u;
            else if (atst == 5u) pass = (va >= aref) ? 1u : 0u;
            else if (atst == 6u) pass = (va > aref) ? 1u : 0u;
            else if (atst == 7u) pass = (va != aref) ? 1u : 0u;
            if (afail == 0u) {
                writeColor &= pass;
                writeDepth &= pass;
            } else if (afail == 1u || afail == 3u) {
                writeDepth &= pass;
            } else if (afail == 2u) {
                writeColor &= pass;
            }
        }

        // Fog (uniform FGE branch)
        if ((flags & 16u) && !isSprite) {
            u32 f0 = fogFlags & 0xFFu;
            u32 f1 = (fogFlags >> 8) & 0xFFu;
            u32 f2 = (fogFlags >> 16) & 0xFFu;
            i32 fog = (i32)clamp_u8((i32)((float)f0 * w0 + (float)f1 * w1 + (float)f2 * w2));
            u32 fogCol = buf_load_u32(scene, pOff + 27u * 4u, 0u, 0);
            i32 fr = (i32)(fogCol & 0xFFu);
            i32 fg = (i32)((fogCol >> 8) & 0xFFu);
            i32 fb = (i32)((fogCol >> 16) & 0xFFu);
            vr = clamp_u8(((fog * (i32)vr) + ((255 - fog) * fr)) >> 8);
            vg = clamp_u8(((fog * (i32)vg) + ((255 - fog) * fg)) >> 8);
            vb = clamp_u8(((fog * (i32)vb) + ((255 - fog) * fb)) >> 8);
        }

        // Alpha blending (uniform ABE branch, branchless per-lane writeback)
        u32 outR = vr, outG = vg, outB = vb, outA = va;
        if (flags & 8u) {
            u32 alphaReg = buf_load_u32(scene, pOff + 26u * 4u, 0u, 0);
            i32 aSel = (i32)(alphaReg & 3u);
            i32 bSel = (i32)((alphaReg >> 2) & 3u);
            i32 cSel = (i32)((alphaReg >> 4) & 3u);
            i32 dSel = (i32)((alphaReg >> 6) & 3u);
            i32 fixA = (i32)((alphaReg >> 8) & 0xFFu);
            i32 dR = (i32)(dstRgba & 0xFFu);
            i32 dG = (i32)((dstRgba >> 8) & 0xFFu);
            i32 dB = (i32)((dstRgba >> 16) & 0xFFu);
            i32 dA = (i32)(dstRgba >> 24);
            outR = (u32)blend_chan((i32)vr, dR, aSel, bSel, cSel, dSel, (i32)va, dA, fixA);
            outG = (u32)blend_chan((i32)vg, dG, aSel, bSel, cSel, dSel, (i32)va, dA, fixA);
            outB = (u32)blend_chan((i32)vb, dB, aSel, bSel, cSel, dSel, (i32)va, dA, fixA);
        }
        u32 newRgba = outR | (outG << 8) | (outB << 16) | (outA << 24);
        dstRgba = writeColor ? newRgba : dstRgba;
        colorDirty |= writeColor;
        dstZ = writeDepth ? zVal : dstZ;
        depthDirty |= writeDepth;
    }

    if (colorDirty) {
        buf_store_u32(dstRgba, vram, colorOff, 0u, 0);
    }
    if (depthDirty) {
        buf_store_u32(dstZ, luts, depthOff, 0u, 0);
    }
}
