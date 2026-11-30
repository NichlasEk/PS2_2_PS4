    .text
    .globl scanout_rgba_cs
scanout_rgba_cs:
    // User SGPRs (16):
    //   s[0:7]   = T# VideoOut 2D linear 1280x720 B8G8R8A8_UNORM framebuffer
    //   s[8:11]  = V# linear RGBA movie buffer (width * height * 4 bytes)
    //   s[12:15] = V# params buffer: 4 u32 at byte offset 8192:
    //              [0]=scaleX_fp16, [1]=0, [2]=movieW, [3]=scaleY_fp16
    // System SGPRs:
    //   s16 = tgid_x (0..119), s17 = tgid_y (0..89) -> 960x720 centered at x=160
    // VGPRs:
    //   v0 = tid_x (0..7), v1 = tid_y (0..7)

    s_mov_b32 s24, 8192
    s_buffer_load_dwordx4 s[20:23], s[12:15], s24
    s_waitcnt lgkmcnt(0)

    // dx = tgid_x * 8 + tid_x (0..959), dy = tgid_y * 8 + tid_y (0..719)
    v_lshlrev_b32_e64 v2, 3, s16
    v_add_i32 v2, vcc, v2, v0
    v_lshlrev_b32_e64 v3, 3, s17
    v_add_i32 v3, vcc, v3, v1

    // gx = (dx * scaleX_fp16) >> 16, gy = (dy * scaleY_fp16) >> 16
    v_mul_lo_u32 v4, v2, s20
    v_lshrrev_b32 v4, 16, v4
    v_mul_lo_u32 v5, v3, s23
    v_lshrrev_b32 v5, 16, v5

    // byte offset = (gy * movieW + gx) * 4
    v_mul_lo_u32 v6, v5, s22
    v_add_i32 v6, vcc, v6, v4
    v_lshlrev_b32 v6, 2, v6
    buffer_load_dword v10, v6, s[8:11], 0 offen
    s_waitcnt vmcnt(0)

    // Unpack RGBA8 -> UNORM float [0..1]
    v_and_b32 v16, 0xff, v10
    v_lshrrev_b32 v17, 8, v10
    v_and_b32 v17, 0xff, v17
    v_lshrrev_b32 v18, 16, v10
    v_and_b32 v18, 0xff, v18

    s_mov_b32 s25, 0x3b808081          // 1.0f / 255.0f
    v_cvt_f32_u32 v16, v16
    v_mul_f32 v16, s25, v16
    v_cvt_f32_u32 v17, v17
    v_mul_f32 v17, s25, v17
    v_cvt_f32_u32 v18, v18
    v_mul_f32 v18, s25, v18
    v_mov_b32 v19, 1.0

    // Destination image coords: (dx + 160, dy)
    s_mov_b32 s18, 160
    v_add_i32 v14, vcc, s18, v2
    v_mov_b32 v15, v3

    image_store v[16:19], v[14:15], s[0:7] dmask:0xf unorm
    s_endpgm
