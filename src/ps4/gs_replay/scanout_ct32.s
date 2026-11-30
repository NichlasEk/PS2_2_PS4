    .text
    .globl scanout_ct32_cs
scanout_ct32_cs:
    // User SGPRs (16):
    //   s[0:3]  = V# VideoOut linear A8R8G8B8 framebuffer (1280x720x4)
    //   s[4:7]  = V# PS2 VRAM (4 MiB)
    //   s[8:11] = V# CT32 64x32 page offset LUT (2048 * uint32_t)
    //   s12     = basePtr (fbp * 8192)
    //   s13     = fbw (pages per row)
    //   s14     = originX
    //   s15     = originY1 | (originY2 << 11) | (alp << 22)
    //             (if alp == 0, single-circuit CRT1 only; else blend CRT1 over CRT2 with factor=alp)
    // System SGPRs:
    //   s16 = tgid_x (0..79), s17 = tgid_y (0..55)
    // VGPRs:
    //   v0 = tid_x (0..7), v1 = tid_y (0..7)

    // gx = tgid_x * 8 + tid_x, gy = tgid_y * 8 + tid_y
    v_lshlrev_b32_e64 v2, 3, s16
    v_add_i32 v2, vcc, v2, v0
    v_lshlrev_b32_e64 v3, 3, s17
    v_add_i32 v3, vcc, v3, v1

    // Unpack originY1 (s18), originY2 (s19), alp (s20)
    s_and_b32 s18, s15, 0x7ff
    s_lshr_b32 s19, s15, 11
    s_and_b32 s19, s19, 0x7ff
    s_lshr_b32 s20, s15, 22

    // sx = gx + originX
    v_add_i32 v4, vcc, s14, v2
    // sy1 = gy + originY1
    v_add_i32 v5, vcc, s18, v3

    // --- Sample CRT1 pixel at (sx, sy1) -> v10 ---
    v_lshrrev_b32 v6, 5, v5
    v_mul_lo_u32 v6, v6, s13
    v_lshrrev_b32 v7, 6, v4
    v_add_i32 v6, vcc, v6, v7
    v_lshlrev_b32 v6, 13, v6
    v_and_b32 v7, 31, v5
    v_lshlrev_b32 v7, 6, v7
    v_and_b32 v8, 63, v4
    v_or_b32 v7, v7, v8
    v_lshlrev_b32 v7, 2, v7
    buffer_load_dword v9, v7, s[8:11], 0 offen
    s_waitcnt vmcnt(0)
    v_add_i32 v6, vcc, s12, v6
    v_add_i32 v6, vcc, v6, v9
    v_and_b32 v6, 0x3fffff, v6
    buffer_load_dword v10, v6, s[4:7], 0 offen
    s_waitcnt vmcnt(0)

    // If alp == 0, skip CRT2 blend
    s_cmp_eq_u32 s20, 0
    s_cbranch_scc1 .Lsingle_crt

    // --- Sample CRT2 pixel at (sx, sy2 = gy + originY2) -> v15 ---
    v_add_i32 v5, vcc, s19, v3
    v_lshrrev_b32 v6, 5, v5
    v_mul_lo_u32 v6, v6, s13
    v_lshrrev_b32 v7, 6, v4
    v_add_i32 v6, vcc, v6, v7
    v_lshlrev_b32 v6, 13, v6
    v_and_b32 v7, 31, v5
    v_lshlrev_b32 v7, 6, v7
    v_and_b32 v8, 63, v4
    v_or_b32 v7, v7, v8
    v_lshlrev_b32 v7, 2, v7
    buffer_load_dword v9, v7, s[8:11], 0 offen
    s_waitcnt vmcnt(0)
    v_add_i32 v6, vcc, s12, v6
    v_add_i32 v6, vcc, v6, v9
    v_and_b32 v6, 0x3fffff, v6
    buffer_load_dword v15, v6, s[4:7], 0 offen
    s_waitcnt vmcnt(0)

    // Exact blendPresentationChannel(src=v10, dst=v15, factor=s20) for R, G, B:
    // out = dst + sign(n) * ((|n| * 257 + 257) >> 16), where n = (src - dst) * factor
    s_mov_b32 s21, 257

    // --- R (bits 7:0) -> v11 (shifted << 16 for A8R8G8B8) ---
    v_and_b32 v6, 0xff, v10
    v_and_b32 v7, 0xff, v15
    v_sub_i32 v8, vcc, v6, v7
    v_mul_lo_u32 v8, v8, s20
    v_ashrrev_i32 v9, 31, v8         // sign mask: 0 or -1
    v_xor_b32 v12, v8, v9
    v_sub_i32 v12, vcc, v12, v9      // |n|
    v_mul_lo_u32 v12, v12, s21
    v_add_i32 v12, vcc, v12, s21
    v_lshrrev_b32 v12, 16, v12       // |n| / 255
    v_xor_b32 v12, v12, v9
    v_sub_i32 v12, vcc, v12, v9      // signed n / 255
    v_add_i32 v11, vcc, v7, v12
    v_max_i32 v11, 0, v11
    v_min_i32 v11, 0xff, v11
    v_lshlrev_b32 v11, 16, v11

    // --- G (bits 15:8) -> or into v11 (shifted << 8) ---
    v_lshrrev_b32 v6, 8, v10
    v_and_b32 v6, 0xff, v6
    v_lshrrev_b32 v7, 8, v15
    v_and_b32 v7, 0xff, v7
    v_sub_i32 v8, vcc, v6, v7
    v_mul_lo_u32 v8, v8, s20
    v_ashrrev_i32 v9, 31, v8
    v_xor_b32 v12, v8, v9
    v_sub_i32 v12, vcc, v12, v9
    v_mul_lo_u32 v12, v12, s21
    v_add_i32 v12, vcc, v12, s21
    v_lshrrev_b32 v12, 16, v12
    v_xor_b32 v12, v12, v9
    v_sub_i32 v12, vcc, v12, v9
    v_add_i32 v12, vcc, v7, v12
    v_max_i32 v12, 0, v12
    v_min_i32 v12, 0xff, v12
    v_lshlrev_b32 v12, 8, v12
    v_or_b32 v11, v11, v12

    // --- B (bits 23:16) -> or into v11 ---
    v_lshrrev_b32 v6, 16, v10
    v_and_b32 v6, 0xff, v6
    v_lshrrev_b32 v7, 16, v15
    v_and_b32 v7, 0xff, v7
    v_sub_i32 v8, vcc, v6, v7
    v_mul_lo_u32 v8, v8, s20
    v_ashrrev_i32 v9, 31, v8
    v_xor_b32 v12, v8, v9
    v_sub_i32 v12, vcc, v12, v9
    v_mul_lo_u32 v12, v12, s21
    v_add_i32 v12, vcc, v12, s21
    v_lshrrev_b32 v12, 16, v12
    v_xor_b32 v12, v12, v9
    v_sub_i32 v12, vcc, v12, v9
    v_add_i32 v12, vcc, v7, v12
    v_max_i32 v12, 0, v12
    v_min_i32 v12, 0xff, v12
    v_or_b32 v11, v11, v12
    v_or_b32 v11, 0xff000000, v11
    s_branch .Lstore

.Lsingle_crt:
    v_and_b32 v11, 0xff, v10
    v_lshlrev_b32 v11, 16, v11
    v_and_b32 v12, 0xff00, v10
    v_or_b32 v11, v11, v12
    v_lshrrev_b32 v12, 16, v10
    v_and_b32 v12, 0xff, v12
    v_or_b32 v11, v11, v12
    v_or_b32 v11, 0xff000000, v11

.Lstore:
    // dst_off = ((gy + 136) * 1280 + (gx + 320)) << 2
    s_mov_b32 s18, 136
    v_add_i32 v13, vcc, s18, v3
    s_mov_b32 s19, 1280
    v_mul_lo_u32 v13, v13, s19
    s_mov_b32 s20, 320
    v_add_i32 v14, vcc, s20, v2
    v_add_i32 v13, vcc, v13, v14
    v_lshlrev_b32 v13, 2, v13

    buffer_store_dword v11, v13, s[0:3], 0 offen
    s_endpgm
