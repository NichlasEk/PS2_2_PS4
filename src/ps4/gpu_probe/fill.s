    .text
    .globl fill_cs
fill_cs:
    // s[0:3] = V# buffer descriptor for 1280x720x4 linear A8R8G8B8 VideoOut buffer
    // s4 = tgid_x, s5 = tgid_y
    // v0 = tid_x (0..7), v1 = tid_y (0..7)
    v_lshlrev_b32_e64 v2, 3, s4
    v_add_i32 v2, vcc, v2, v0
    v_lshlrev_b32_e64 v3, 3, s5
    v_add_i32 v3, vcc, v3, v1
    s_mov_b32 s6, 1280
    v_mul_lo_u32 v4, v3, s6
    v_add_i32 v4, vcc, v4, v2
    v_lshlrev_b32 v4, 2, v4
    // Color = 0xFF000080 | ((x & 0xFF) << 16) | ((y & 0xFF) << 8)
    v_and_b32 v5, 0xff, v2
    v_lshlrev_b32 v5, 16, v5
    v_and_b32 v6, 0xff, v3
    v_lshlrev_b32 v6, 8, v6
    v_or_b32 v5, v5, v6
    v_or_b32 v5, 0xff000080, v5
    buffer_store_dword v5, v4, s[0:3], 0 offen
    s_endpgm
