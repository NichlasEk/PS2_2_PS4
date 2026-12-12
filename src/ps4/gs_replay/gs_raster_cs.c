// PS4 GCN (bonaire / Sea Islands) Compute Shader Tile Rasterizer for PS2 GS
// Full format coverage:
//   Textures: CT32, CT24, CT16, CT16S, T8, T4, T8H, T4HL, T4HH
//   Targets:  CT32, CT24, CT16, CT16S + linear 32-bit Z-buffer
//   Modes:    STQ & FST=1 UV, MODULATE/DECAL/HIGHLIGHT/HIGHLIGHT2,
//             independent WMS/WMT (REPEAT/CLAMP/REGION_CLAMP/REGION_REPEAT),
//             TRI/SPRITE/LINE/POINT, IIP, bilinear/nearest, ATE, DATE, FGE,
//             ABE, PABE, FBA, FBMSK, ZTE/ZTST/ZMSK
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

// LUT + Z buffer layout (4 MiB):
//   0x000000: PageTableC32  (32 * 32 * 64  * 2 = 131072 B)
//   0x020000: PageTableC16  (32 * 64 * 64  * 2 = 262144 B)
//   0x060000: PageTableP8   (32 * 64 * 128 * 2 = 524288 B)
//   0x0E0000: PageTableP4   (32 * 128* 128 * 2 = 1048576 B)
//   0x1E0000: PageTableC16S (32 * 64 * 64  * 2 = 262144 B)
//   0x220000: Linear 32-bit Z-buffer (640 * 448 * 4 = 1146880 B)
static inline u32 load_u16(u32x4 luts, u32 byteOff) {
    u32 w = buf_load_u32(luts, byteOff & ~3u, 0u, 0);
    return (byteOff & 2u) ? (w >> 16) : (w & 0xFFFFu);
}

static inline u32 addr_ct32_blk(u32x4 luts, u32 bp, u32 bw, u32 x, u32 y) {
    u32 blk = bp & 31u;
    u32 page = ((bp >> 5) + (y >> 5) * bw + (x >> 6)) & 511u;
    u32 idx = (blk << 11) | ((y & 31u) << 6) | (x & 63u);
    u32 inPage = load_u16(luts, idx << 1);
    return (((page << 11) + inPage) << 2) & 0x3FFFFCu;
}

static inline u32 addr_ct16_blk(u32x4 luts, u32 tableOff, u32 bp, u32 bw, u32 x, u32 y) {
    u32 blk = bp & 31u;
    u32 page = ((bp >> 5) + (y >> 6) * bw + (x >> 6)) & 511u;
    u32 idx = (blk << 12) | ((y & 63u) << 6) | (x & 63u);
    u32 inPage = load_u16(luts, tableOff + (idx << 1));
    return (((page << 12) + inPage) << 1) & 0x3FFFFEu;
}

static inline u32 unpack_ct16(u32 raw, u32 ta0, u32 ta1, u32 aem) {
    u32 r = (raw & 0x1Fu) << 3;
    u32 g = ((raw >> 5) & 0x1Fu) << 3;
    u32 b = ((raw >> 10) & 0x1Fu) << 3;
    u32 a = (raw & 0x8000u) ? ta1 : ((aem && (raw & 0x7FFFu) == 0u) ? 0u : ta0);
    return r | (g << 8) | (b << 16) | (a << 24);
}

static inline u16 pack_ct16(u32 rgba) {
    u32 r = (rgba >> 3) & 0x1Fu;
    u32 g = (rgba >> 11) & 0x1Fu;
    u32 b = (rgba >> 19) & 0x1Fu;
    u32 a = (rgba >> 31) & 1u;
    return (u16)(r | (g << 5) | (b << 10) | (a << 15));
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

// Uniform-TPSM texel fetch supporting all 9 PS2 GS texture storage formats
static inline u32 sample_texel(u32x4 vram, u32x4 luts, u32x4 scene,
                               u32 tbp0, u32 tbw, u32 clutOff, u32 tpsm,
                               u32 ta0, u32 ta1, u32 aem, u32 tx, u32 ty) {
    if (tpsm == 19u) { // GS_PSM_T8 (most common)
        return sample_texel_p8(vram, luts, scene, tbp0, tbw, clutOff, tx, ty);
    }
    if (tpsm == 20u) { // GS_PSM_T4
        return sample_texel_p4(vram, luts, scene, tbp0, tbw, clutOff, tx, ty);
    }
    if (tpsm == 0u) { // GS_PSM_CT32
        u32 addr = addr_ct32_blk(luts, tbp0, tbw, tx, ty);
        return buf_load_u32(vram, addr, 0u, 0);
    }
    if (tpsm == 1u) { // GS_PSM_CT24
        u32 addr = addr_ct32_blk(luts, tbp0, tbw, tx, ty);
        u32 rgb = buf_load_u32(vram, addr, 0u, 0) & 0xFFFFFFu;
        u32 a = (aem && rgb == 0u) ? 0u : ta0;
        return rgb | (a << 24);
    }
    if (tpsm == 2u || tpsm == 10u) { // GS_PSM_CT16 / GS_PSM_CT16S
        u32 tableOff = (tpsm == 10u) ? 0x1E0000u : 0x020000u;
        u32 addr = addr_ct16_blk(luts, tableOff, tbp0, tbw, tx, ty);
        u32 w = buf_load_u32(vram, addr & ~3u, 0u, 0);
        u32 raw = (addr & 2u) ? (w >> 16) : (w & 0xFFFFu);
        return unpack_ct16(raw, ta0, ta1, aem);
    }
    // T8H (27), T4HL (36), T4HH (44): stored in CT32 upper 8 bits
    u32 addr = addr_ct32_blk(luts, tbp0, tbw, tx, ty);
    u32 word = buf_load_u32(vram, addr, 0u, 0);
    u32 palIdx = (tpsm == 27u) ? (word >> 24)
                 : ((tpsm == 36u) ? ((word >> 24) & 0xFu) : (word >> 28));
    return buf_load_u32(scene, clutOff + (palIdx << 2), 0u, 0);
}

static inline u32 wrap_coord(i32 c, i32 size, u32 mode, i32 rMin, i32 rMax) {
    if (mode == 0u) // REPEAT
        return (u32)(c & (size - 1));
    if (mode == 1u) // CLAMP
        return (u32)clamp_i32(c, 0, size - 1);
    if (mode == 2u) // REGION_CLAMP
        return (u32)clamp_i32(c, rMin, rMax);
    // REGION_REPEAT: (c & min) | max
    return (u32)(((c & rMin) | rMax) & (size - 1));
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
//   s[4:7]  = luts (4 MiB RW: PageTables + linear 32-bit Z-buffer at 0x220000)
//   s[8:11] = scene (tileMeta[4480*2], tileIndices[], clutPool[], prims[])
//   s12     = fbp (0..8) | (fbw << 9) (6b) | (fpsmCode << 16) (2b: 0=CT32,1=CT24,2=CT16,3=CT16S)
//   s13     = zbp | (fbw << 16)
//   s14     = primsByteOff
//   s15     = clutByteOff
void cs_main(u32x4 vram, u32x4 luts, u32x4 scene,
             u32 fbMeta, u32 zbpFbw, u32 primsOff, u32 clutBaseOff,
             u32 tgid_x, u32 tgid_y, u32 tid_x, u32 tid_y) {
    (void)zbpFbw;
    u32 x = (tgid_x << 3) + tid_x;
    u32 y = (tgid_y << 3) + tid_y;
    if (x >= 640u || y >= 896u)
        return;

    u32 tileId = tgid_y * 80u + tgid_x;
    u32 tileStart = buf_load_u32(scene, tileId << 3, 0u, 0);
    u32 tileCount = buf_load_u32(scene, (tileId << 3) + 4u, 0u, 0);
    if (tileCount == 0u)
        return;

    u32 fbp = fbMeta & 0x1FFu;
    u32 fbw = (fbMeta >> 9) & 0x3Fu;
    u32 fpsmCode = (fbMeta >> 16) & 3u;

    u32 colorOff;
    u32 dstRgba;
    if (fpsmCode < 2u) { // CT32 / CT24
        colorOff = addr_ct32_blk(luts, fbp << 5, fbw, x, y);
        dstRgba = buf_load_u32(vram, colorOff, 0u, 0);
    } else { // CT16 / CT16S
        u32 tableOff = (fpsmCode == 3u) ? 0x1E0000u : 0x020000u;
        colorOff = addr_ct16_blk(luts, tableOff, fbp << 5, fbw, x, y);
        u32 w = buf_load_u32(vram, colorOff & ~3u, 0u, 0);
        u32 raw = (colorOff & 2u) ? (w >> 16) : (w & 0xFFFFu);
        dstRgba = unpack_ct16(raw, 0u, 0x80u, 0u);
    }

    u32 depthOff = 0x220000u + ((y * 640u + x) << 2);
    u32 dstZ = buf_load_u32(luts, depthOff, 0u, 0);
    u32 colorDirty = 0u;
    u32 depthDirty = 0u;

    float px = (float)x + 0.5f;
    float py = (float)y + 0.5f;

    for (u32 ti = 0u; ti < tileCount; ++ti) {
        u32 primIdx = buf_load_u32(scene, tileStart + (ti << 2), 0u, 0);
        u32 pOff = primsOff + (primIdx << 7); // 128 bytes per GpuPrim

        // Scissor check
        u32 sc0 = buf_load_u32(scene, pOff + 28u * 4u, 0u, 0);
        u32 sc1 = buf_load_u32(scene, pOff + 29u * 4u, 0u, 0);
        u32 hit = (x >= (sc0 & 0xFFFFu) && x <= (sc1 & 0xFFFFu) &&
                   y >= (sc0 >> 16) && y <= (sc1 >> 16)) ? 1u : 0u;

        u32 fogFlags = buf_load_u32(scene, pOff + 21u * 4u, 0u, 0);
        u32 flags = fogFlags >> 24;
        u32 clutPsm = buf_load_u32(scene, pOff + 24u * 4u, 0u, 0);
        u32 primKind = (clutPsm >> 30) & 3u; // 0=TRI, 1=SPRITE, 2=LINE, 3=POINT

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
        if (primKind == 0u) { // TRIANGLE
            float invDen = u32_to_f32(buf_load_u32(scene, pOff + 22u * 4u, 0u, 0));
            w0 = ((fy1 - fy2) * (px - fx2) + (fx2 - fx1) * (py - fy2)) * invDen;
            w1 = ((fy2 - fy0) * (px - fx2) + (fx0 - fx2) * (py - fy2)) * invDen;
            w2 = 1.0f - w0 - w1;
            hit &= (w0 >= -1.0e-5f && w1 >= -1.0e-5f && w2 >= -1.0e-5f) ? 1u : 0u;
            zf = fz0 * w0 + fz1 * w1 + fz2 * w2;
        } else if (primKind == 1u) { // SPRITE
            // GS sprite coverage and UV interpolation sample at integer raster coordinates.
            float sx = (float)x, sy = (float)y;
            hit &= (sx >= fx0 && sx < fx1 && sy >= fy0 && sy < fy1) ? 1u : 0u;
            float dx = fx1 - fx0;
            float dy = fy1 - fy0;
            w0 = (dx > 0.0f) ? (sx - fx0) * f_rcp(dx) : 0.0f;
            w1 = (dy > 0.0f) ? (sy - fy0) * f_rcp(dy) : 0.0f;
            zf = fz1;
        } else if (primKind == 2u) { // LINE
            float dx = fx1 - fx0;
            float dy = fy1 - fy0;
            float len2 = dx * dx + dy * dy;
            float t = (len2 > 1.0e-6f) ? ((px - fx0) * dx + (py - fy0) * dy) * f_rcp(len2) : 0.0f;
            float cx = fx0 + t * dx;
            float cy = fy0 + t * dy;
            hit &= (t >= 0.0f && t <= 1.0f && f_abs(px - cx) <= 0.5f && f_abs(py - cy) <= 0.5f) ? 1u : 0u;
            w0 = 1.0f - t;
            w1 = t;
            w2 = 0.0f;
            zf = fz0 * w0 + fz1 * w1;
        } else { // POINT
            hit &= (x == (u32)(i32)fx0 && y == (u32)(i32)fy0) ? 1u : 0u;
            w0 = 1.0f; w1 = 0.0f; w2 = 0.0f;
            zf = fz0;
        }

        u32 testReg = buf_load_u32(scene, pOff + 25u * 4u, 0u, 0);
        // DATE (Destination Alpha Test)
        if ((testReg >> 14) & 1u) {
            u32 datm = (testReg >> 15) & 1u;
            u32 dstBit = (dstRgba >> 31) & 1u;
            hit &= (dstBit == datm) ? 1u : 0u;
        }

        u32 depthFormat = (testReg >> 20) & 3u;
        u32 maxZ = depthFormat == 0u ? 0xFFFFFFFFu : (depthFormat == 1u ? 0xFFFFFFu : 0xFFFFu);
        u32 zVal = zf >= (float)maxZ ? maxZ : (zf > 0.0f ? (u32)zf : 0u);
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
        if ((primKind == 0u || primKind == 2u) && (flags & 4u)) {
            vr = clamp_u8((i32)((float)(c0 & 0xFFu) * w0 + (float)(c1 & 0xFFu) * w1 + (float)(c2 & 0xFFu) * w2));
            vg = clamp_u8((i32)((float)((c0 >> 8) & 0xFFu) * w0 + (float)((c1 >> 8) & 0xFFu) * w1 + (float)((c2 >> 8) & 0xFFu) * w2));
            vb = clamp_u8((i32)((float)((c0 >> 16) & 0xFFu) * w0 + (float)((c1 >> 16) & 0xFFu) * w1 + (float)((c2 >> 16) & 0xFFu) * w2));
            va = clamp_u8((i32)((float)(c0 >> 24) * w0 + (float)(c1 >> 24) * w1 + (float)(c2 >> 24) * w2));
        } else {
            u32 cf = (primKind == 0u) ? c2 : ((primKind == 3u) ? c0 : c1);
            vr = cf & 0xFFu;
            vg = (cf >> 8) & 0xFFu;
            vb = (cf >> 16) & 0xFFu;
            va = cf >> 24;
        }

        u32 texInfo = buf_load_u32(scene, pOff + 23u * 4u, 0u, 0);
        u32 alphaReg = buf_load_u32(scene, pOff + 26u * 4u, 0u, 0);
        u32 fogCol = buf_load_u32(scene, pOff + 27u * 4u, 0u, 0);

        // Texture sampling (uniform TME / TPSM / linear / FST / TFX branches)
        if (flags & 2u) {
            u32 tbp0 = texInfo & 0x3FFFu;
            u32 tbw = (texInfo >> 14) & 0x3Fu;
            if (tbw == 0u) tbw = 1u;
            u32 tw = 1u << ((texInfo >> 20) & 0xFu);
            u32 th = 1u << ((texInfo >> 24) & 0xFu);
            u32 tcc = (texInfo >> 28) & 1u;
            u32 tfx = (texInfo >> 29) & 3u;

            u32 clutOff = clutBaseOff + ((clutPsm & 0xFFFFFu) << 2);
            u32 tpsm = (clutPsm >> 20) & 0x3Fu;
            u32 wms = (clutPsm >> 26) & 3u;
            u32 wmt = (clutPsm >> 28) & 3u;

            u32 ta0 = (alphaReg >> 16) & 0xFFu;
            u32 ta1 = (alphaReg >> 24) & 0xFFu;
            u32 aem = (fogCol >> 24) & 1u;
            u32 linear = (flags >> 5) & 1u;
            u32 fst = (flags >> 6) & 1u;

            u32 clampReg = buf_load_u32(scene, pOff + 31u * 4u, 0u, 0);
            i32 minU = (i32)(clampReg & 0xFFu);
            i32 maxU = (i32)((clampReg >> 8) & 0xFFu);
            i32 minV = (i32)((clampReg >> 16) & 0xFFu);
            i32 maxV = (i32)((clampReg >> 24) & 0xFFu);

            float s0 = u32_to_f32(buf_load_u32(scene, pOff + 9u * 4u, 0u, 0));
            float t0 = u32_to_f32(buf_load_u32(scene, pOff + 10u * 4u, 0u, 0));
            float q0 = u32_to_f32(buf_load_u32(scene, pOff + 11u * 4u, 0u, 0));
            float s1 = u32_to_f32(buf_load_u32(scene, pOff + 12u * 4u, 0u, 0));
            float t1 = u32_to_f32(buf_load_u32(scene, pOff + 13u * 4u, 0u, 0));
            float q1 = u32_to_f32(buf_load_u32(scene, pOff + 14u * 4u, 0u, 0));
            float texU, texV;
            if (primKind == 1u) { // SPRITE
                float uVal = s0 + (s1 - s0) * w0;
                float vVal = t0 + (t1 - t0) * w1;
                texU = fst ? uVal : (uVal * (float)tw);
                texV = fst ? vVal : (vVal * (float)th);
            } else if (fst) { // UV texel coordinates (FST=1)
                float s2 = u32_to_f32(buf_load_u32(scene, pOff + 15u * 4u, 0u, 0));
                float t2 = u32_to_f32(buf_load_u32(scene, pOff + 16u * 4u, 0u, 0));
                texU = s0 * w0 + s1 * w1 + s2 * w2;
                texV = t0 * w0 + t1 * w1 + t2 * w2;
            } else { // Perspective STQ (FST=0)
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
                u32 u0 = wrap_coord(iu0, (i32)tw, wms, minU, maxU);
                u32 u1 = wrap_coord(iu0 + 1, (i32)tw, wms, minU, maxU);
                u32 v0 = wrap_coord(iv0, (i32)th, wmt, minV, maxV);
                u32 v1 = wrap_coord(iv0 + 1, (i32)th, wmt, minV, maxV);
                u32 t00 = sample_texel(vram, luts, scene, tbp0, tbw, clutOff, tpsm, ta0, ta1, aem, u0, v0);
                u32 t10 = sample_texel(vram, luts, scene, tbp0, tbw, clutOff, tpsm, ta0, ta1, aem, u1, v0);
                u32 t01 = sample_texel(vram, luts, scene, tbp0, tbw, clutOff, tpsm, ta0, ta1, aem, u0, v1);
                u32 t11 = sample_texel(vram, luts, scene, tbp0, tbw, clutOff, tpsm, ta0, ta1, aem, u1, v1);
                texel = bilerp_rgba(t00, t10, t01, t11, fracU, fracV);
            } else {
                i32 iu = (i32)texU; if (texU < (float)iu) --iu;
                i32 iv = (i32)texV; if (texV < (float)iv) --iv;
                u32 u0 = wrap_coord(iu, (i32)tw, wms, minU, maxU);
                u32 v0 = wrap_coord(iv, (i32)th, wmt, minV, maxV);
                texel = sample_texel(vram, luts, scene, tbp0, tbw, clutOff, tpsm, ta0, ta1, aem, u0, v0);
            }

            i32 tr = (i32)(texel & 0xFFu);
            i32 tg = (i32)((texel >> 8) & 0xFFu);
            i32 tb = (i32)((texel >> 16) & 0xFFu);
            i32 ta = (i32)(texel >> 24);
            if (tfx == 0u) { // MODULATE
                vr = clamp_u8(((i32)vr * tr) >> 7);
                vg = clamp_u8(((i32)vg * tg) >> 7);
                vb = clamp_u8(((i32)vb * tb) >> 7);
                if (tcc)
                    va = clamp_u8(((i32)va * ta) >> 7);
            } else if (tfx == 1u) { // DECAL
                vr = (u32)tr;
                vg = (u32)tg;
                vb = (u32)tb;
                if (tcc)
                    va = (u32)ta;
            } else { // HIGHLIGHT (2) / HIGHLIGHT2 (3)
                i32 addA = (i32)va;
                vr = clamp_u8((((i32)vr * tr) >> 7) + addA);
                vg = clamp_u8((((i32)vg * tg) >> 7) + addA);
                vb = clamp_u8((((i32)vb * tb) >> 7) + addA);
                if (tcc)
                    va = (tfx == 2u) ? clamp_u8(addA + ta) : (u32)ta;
            }
        }

        // Alpha test (uniform ATE / atst / afail, branchless per-lane pass)
        u32 writeColor = hit;
        u32 writeAlpha = hit;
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
                writeAlpha &= pass;
                writeDepth &= pass;
            } else if (afail == 1u) {
                writeDepth &= pass;
            } else if (afail == 2u) {
                writeColor &= pass;
                writeAlpha &= pass;
            } else { // RGB_ONLY (3)
                writeAlpha &= pass;
                writeDepth &= pass;
            }
        }

        // Fog (uniform FGE branch)
        if ((flags & 16u) && primKind != 1u) {
            u32 f0 = fogFlags & 0xFFu;
            u32 f1 = (fogFlags >> 8) & 0xFFu;
            u32 f2 = (fogFlags >> 16) & 0xFFu;
            i32 fog = (i32)clamp_u8((i32)((float)f0 * w0 + (float)f1 * w1 + (float)f2 * w2));
            i32 fr = (i32)(fogCol & 0xFFu);
            i32 fg = (i32)((fogCol >> 8) & 0xFFu);
            i32 fb = (i32)((fogCol >> 16) & 0xFFu);
            vr = clamp_u8(((fog * (i32)vr) + ((255 - fog) * fr)) >> 8);
            vg = clamp_u8(((fog * (i32)vg) + ((255 - fog) * fg)) >> 8);
            vb = clamp_u8(((fog * (i32)vb) + ((255 - fog) * fb)) >> 8);
        }

        // Alpha blending (uniform ABE + PABE, branchless per-lane writeback)
        u32 outR = vr, outG = vg, outB = vb, outA = va;
        if (flags & 8u) {
            i32 aSel = (i32)(alphaReg & 3u);
            i32 bSel = (i32)((alphaReg >> 2) & 3u);
            i32 cSel = (i32)((alphaReg >> 4) & 3u);
            i32 dSel = (i32)((alphaReg >> 6) & 3u);
            i32 fixA = (i32)((alphaReg >> 8) & 0xFFu);
            i32 dR = (i32)(dstRgba & 0xFFu);
            i32 dG = (i32)((dstRgba >> 8) & 0xFFu);
            i32 dB = (i32)((dstRgba >> 16) & 0xFFu);
            i32 dA = (i32)(dstRgba >> 24);
            u32 doBlend = ((flags & 128u) && ((va & 0x80u) == 0u)) ? 0u : 1u;
            u32 bR = (u32)blend_chan((i32)vr, dR, aSel, bSel, cSel, dSel, (i32)va, dA, fixA);
            u32 bG = (u32)blend_chan((i32)vg, dG, aSel, bSel, cSel, dSel, (i32)va, dA, fixA);
            u32 bB = (u32)blend_chan((i32)vb, dB, aSel, bSel, cSel, dSel, (i32)va, dA, fixA);
            outR = doBlend ? bR : vr;
            outG = doBlend ? bG : vg;
            outB = doBlend ? bB : vb;
        }
        // FBA (Frame Buffer Alpha Correction)
        if (texInfo >> 31)
            outA |= 0x80u;

        u32 fbmsk = buf_load_u32(scene, pOff + 30u * 4u, 0u, 0);
        if (fpsmCode == 1u) // CT24 preserves destination alpha
            fbmsk |= 0xFF000000u;
        u32 finalA = writeAlpha ? outA : (dstRgba >> 24);
        u32 newRgba = outR | (outG << 8) | (outB << 16) | (finalA << 24);
        newRgba = (newRgba & ~fbmsk) | (dstRgba & fbmsk);

        dstRgba = writeColor ? newRgba : dstRgba;
        colorDirty |= writeColor;
        dstZ = writeDepth ? zVal : dstZ;
        depthDirty |= writeDepth;
    }

    if (colorDirty) {
        if (fpsmCode < 2u) {
            buf_store_u32(dstRgba, vram, colorOff, 0u, 0);
        } else {
            buf_store_u16(pack_ct16(dstRgba), vram, colorOff, 0u, 0);
        }
    }
    if (depthDirty) {
        buf_store_u32(dstZ, luts, depthOff, 0u, 0);
    }
}
