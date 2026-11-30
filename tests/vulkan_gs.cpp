#include "native/parallel_gs.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/ps2_memory.h"
#include <array>
#include <cstdio>

static uint64_t vertex(unsigned x, unsigned y) {
    return x * 16u | (uint64_t(y) * 16u << 16) | (1ull << 32);
}

static bool checkRenderer(bool gpu) {
    std::vector<uint8_t> memory(4 * 1024 * 1024);
    GSRegisters regs{};
    GS gs;
    gs.init(memory.data(), memory.size(), &regs);
    if (gpu) gs.setRasterBackend(createGradiusVulkanBackend(regs));
    gs.writeRegister(GS_REG_PRMODECONT, 1);
    gs.writeRegister(GS_REG_FRAME_1, 1ull << 16);
    gs.writeRegister(GS_REG_ZBUF_1, (1ull << 32) | 8);
    gs.writeRegister(GS_REG_TEST_1, (1u << 16) | (1u << 17));
    gs.writeRegister(GS_REG_SCISSOR_1, (63ull << 16) | (63ull << 48));
    gs.writeRegister(GS_REG_COLCLAMP, 1);
    gs.writeRegister(GS_REG_PRIM, GS_PRIM_TRIANGLE);
    // A short REGLIST with one complete colour and no final qword padding.
    const uint64_t colour[] = {(1ull << 60) | (1ull << 58) | 1, GS_REG_RGBAQ, 0x3f80000080402010ull};
    gs.processGIFPacket(reinterpret_cast<const uint8_t*>(colour), sizeof(colour));
    const uint64_t triangle[] = {(1ull << 60) | (1ull << 15) | 3, 14,
                                vertex(2, 2), GS_REG_XYZ2, vertex(25, 2), GS_REG_XYZ2,
                                vertex(2, 25), GS_REG_XYZ2};
    gs.processGIFPacket(reinterpret_cast<const uint8_t*>(triangle), sizeof(triangle));
    const auto interior = gs.ReadVram(GS_PSM_CT32, 0, 1, 5, 5);
    const auto outside = gs.ReadVram(GS_PSM_CT32, 0, 1, 32, 32);
    const std::array<uint32_t, 4> pixels{0xff102030, 0xff405060, 0xff708090, 0xffa0b0c0};
    gs.uploadImageNative((1ull << 48) | (64ull << 32), 0, (1ull << 32) | 4, 0,
                         reinterpret_cast<const uint8_t*>(pixels.data()), sizeof(pixels));
    bool upload = true;
    for (unsigned x = 0; x < pixels.size(); ++x)
        upload &= gs.ReadVram(GS_PSM_CT32, 64, 1, x, 0) == pixels[x];
    std::printf("%s interior=%08x outside=%08x upload=%s\n", gpu ? "GPU" : "CPU",
                interior, outside, upload ? "pass" : "fail");
    return interior == 0x80402010 && outside == 0 && upload;
}

int main() {
    return checkRenderer(false) && checkRenderer(true) ? 0 : 1;
}
