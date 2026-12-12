    .text
    .globl scanout_ct32_cs
scanout_ct32_cs:
    // User SGPRs (16):
    //   s[0:7]   = T# VideoOut 2D linear 1280x720 B8G8R8A8_UNORM framebuffer
    //   s[8:11]  = V# PS2 VRAM (4 MiB) or linear RGBA movie buffer (when fbw == 0)
    //   s[12:15] = V# CT32 64x32 page offset LUT (2048 u32) + scanout params at byte offset 8192
    //              CT32 mode (fbw != 0): [0]=basePtr (fbp*8192), [1]=fbw, [2]=originX, [3]=originY1|(originY2<<11)|(alp<<22)
    //              RGBA mode (fbw == 0): [0]=scaleX_fp16, [1]=0, [2]=movieW, [3]=scaleY_fp16
    // System SGPRs:
    //   s16 = tgid_x (0..119), s17 = tgid_y (0..89)  -> 960x720 4:3 output centered at x=160
    // VGPRs:
    //   v0 = tid_x (0..7), v1 = tid_y (0..7)

    // Load 4 uniform params from end of LUT buffer (offset 8192 = 0x2000)
    s_mov_b32 s24, 8192
    s_buffer_load_dwordx4 s[20:23], s[12:15], s24
    s_waitcnt lgkmcnt(0)

    // dx = tgid_x * 8 + tid_x (0..959), dy = tgid_y * 8 + tid_y (0..719)
    v_lshlrev_b32_e64 v2, 3, s16
    v_add_i32 v2, vcc, v2, v0
    v_lshlrev_b32_e64 v3, 3, s17
    v_add_i32 v3, vcc, v3, v1

    // Horizontal scale comes from DISPLAY.DW and MAGH for the active circuit.
    s_mov_b32 s24, 8208
    s_buffer_load_dword s25, s[12:15], s24
    s_waitcnt lgkmcnt(0)
    v_mul_lo_u32 v14, v2, s25
    v_lshrrev_b32 v14, 16, v14
    s_mov_b32 s25, 40778
    v_mul_lo_u32 v15, v3, s25
    v_lshrrev_b32 v15, 16, v15

    // Unpack originY1 (s18), originY2 (s19), alp (s24)
    s_and_b32 s18, s23, 0x7ff
    s_lshr_b32 s19, s23, 11
    s_and_b32 s19, s19, 0x7ff
    s_lshr_b32 s24, s23, 22

    // sx = gx + originX, sy1 = min(gy + originY1, 447)
    v_add_i32 v4, vcc, s22, v14
    v_add_i32 v5, vcc, s18, v15
    v_min_u32 v5, 447, v5

    // --- Sample CRT1 pixel at (sx, sy1) -> v10 ---
    v_lshrrev_b32 v6, 5, v5
    v_mul_lo_u32 v6, v6, s21
    v_lshrrev_b32 v7, 6, v4
    v_add_i32 v6, vcc, v6, v7
    v_lshlrev_b32 v6, 13, v6
    v_and_b32 v7, 31, v5
    v_lshlrev_b32 v7, 6, v7
    v_and_b32 v8, 63, v4
    v_or_b32 v7, v7, v8
    v_lshlrev_b32 v7, 2, v7
    buffer_load_dword v9, v7, s[12:15], 0 offen
    s_waitcnt vmcnt(0)
    v_add_i32 v6, vcc, s20, v6
    v_add_i32 v6, vcc, v6, v9
    v_and_b32 v6, 0x3fffff, v6
    buffer_load_dword v10, v6, s[8:11], 0 offen
    s_waitcnt vmcnt(0)

    // If alp == 0, skip CRT2 blend
    s_cmp_eq_u32 s24, 0
    s_cbranch_scc1 .Lsingle_crt

    // --- Sample CRT2 pixel at (sx, sy2 = min(gy + originY2, 447)) -> v15 ---
    v_add_i32 v5, vcc, s19, v15
    v_min_u32 v5, 447, v5
    v_lshrrev_b32 v6, 5, v5
    v_mul_lo_u32 v6, v6, s21
    v_lshrrev_b32 v7, 6, v4
    v_add_i32 v6, vcc, v6, v7
    v_lshlrev_b32 v6, 13, v6
    v_and_b32 v7, 31, v5
    v_lshlrev_b32 v7, 6, v7
    v_and_b32 v8, 63, v4
    v_or_b32 v7, v7, v8
    v_lshlrev_b32 v7, 2, v7
    buffer_load_dword v9, v7, s[12:15], 0 offen
    s_waitcnt vmcnt(0)
    v_add_i32 v6, vcc, s20, v6
    v_add_i32 v6, vcc, v6, v9
    v_and_b32 v6, 0x3fffff, v6
    buffer_load_dword v15, v6, s[8:11], 0 offen
    s_waitcnt vmcnt(0)

    s_mov_b32 s25, 257

    // --- R (bits 7:0) -> v16 ---
    v_and_b32 v6, 0xff, v10
    v_and_b32 v7, 0xff, v15
    v_sub_i32 v8, vcc, v6, v7
    v_mul_lo_u32 v8, v8, s24
    v_ashrrev_i32 v9, 31, v8
    v_xor_b32 v12, v8, v9
    v_sub_i32 v12, vcc, v12, v9
    v_mul_lo_u32 v12, v12, s25
    v_add_i32 v12, vcc, v12, s25
    v_lshrrev_b32 v12, 16, v12
    v_xor_b32 v12, v12, v9
    v_sub_i32 v12, vcc, v12, v9
    v_add_i32 v16, vcc, v7, v12
    v_max_i32 v16, 0, v16
    v_min_i32 v16, 0xff, v16

    // --- G (bits 15:8) -> v17 ---
    v_lshrrev_b32 v6, 8, v10
    v_and_b32 v6, 0xff, v6
    v_lshrrev_b32 v7, 8, v15
    v_and_b32 v7, 0xff, v7
    v_sub_i32 v8, vcc, v6, v7
    v_mul_lo_u32 v8, v8, s24
    v_ashrrev_i32 v9, 31, v8
    v_xor_b32 v12, v8, v9
    v_sub_i32 v12, vcc, v12, v9
    v_mul_lo_u32 v12, v12, s25
    v_add_i32 v12, vcc, v12, s25
    v_lshrrev_b32 v12, 16, v12
    v_xor_b32 v12, v12, v9
    v_sub_i32 v12, vcc, v12, v9
    v_add_i32 v17, vcc, v7, v12
    v_max_i32 v17, 0, v17
    v_min_i32 v17, 0xff, v17

    // --- B (bits 23:16) -> v18 ---
    v_lshrrev_b32 v6, 16, v10
    v_and_b32 v6, 0xff, v6
    v_lshrrev_b32 v7, 16, v15
    v_and_b32 v7, 0xff, v7
    v_sub_i32 v8, vcc, v6, v7
    v_mul_lo_u32 v8, v8, s24
    v_ashrrev_i32 v9, 31, v8
    v_xor_b32 v12, v8, v9
    v_sub_i32 v12, vcc, v12, v9
    v_mul_lo_u32 v12, v12, s25
    v_add_i32 v12, vcc, v12, s25
    v_lshrrev_b32 v12, 16, v12
    v_xor_b32 v12, v12, v9
    v_sub_i32 v12, vcc, v12, v9
    v_add_i32 v18, vcc, v7, v12
    v_max_i32 v18, 0, v18
    v_min_i32 v18, 0xff, v18
    s_branch .Lstore

.Lsingle_crt:
    v_and_b32 v16, 0xff, v10
    v_lshrrev_b32 v17, 8, v10
    v_and_b32 v17, 0xff, v17
    v_lshrrev_b32 v18, 16, v10
    v_and_b32 v18, 0xff, v18

.Lstore:
    // Convert (R, G, B, 1.0) to UNORM float [0..1] for image_store
    s_mov_b32 s25, 0x3b808081          // 1.0f / 255.0f
    v_cvt_f32_u32 v16, v16
    v_mul_f32 v16, s25, v16
    v_cvt_f32_u32 v17, v17
    v_mul_f32 v17, s25, v17
    v_cvt_f32_u32 v18, v18
    v_mul_f32 v18, s25, v18
    v_mov_b32 v19, 1.0

    // Destination image coords: (dx + 160, dy) -> 960x720 centered in 1280x720
    s_mov_b32 s18, 160
    v_add_i32 v14, vcc, s18, v2
    v_mov_b32 v15, v3

    image_store v[16:19], v[14:15], s[0:7] dmask:0xf unorm
    s_endpgm
