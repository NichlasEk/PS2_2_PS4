#include <cstdint>
#include <cstdio>
#include <cstring>
#include <orbis/GnmDriver.h>
#include <orbis/VideoOut.h>
#include <orbis/libkernel.h>

extern "C" int32_t sceGnmSubmitDone(void);

namespace {
constexpr uint32_t kWidth = 1280;
constexpr uint32_t kHeight = 720;
constexpr size_t kAlign = 0x200000;
constexpr size_t kFbStride = (kWidth * kHeight * 4 + kAlign - 1) & ~(kAlign - 1);

#include "fill_cs_bin.inc"

struct Pm4Builder {
  uint32_t *buf;
  uint32_t count = 0;

  void emit(uint32_t w) { buf[count++] = w; }

  void setShRegCompute(uint32_t regOffset, const uint32_t *vals, uint32_t n) {
    // PM4 Type 3 IT_SET_SH_REG (0x76), shader_type = 1 (compute)
    emit(0xC0000000u | (n << 16) | (0x76u << 8) | 0x02u);
    emit(regOffset);
    for (uint32_t i = 0; i < n; ++i)
      emit(vals[i]);
  }

  void setShRegCompute1(uint32_t regOffset, uint32_t v) {
    setShRegCompute(regOffset, &v, 1);
  }

  void dispatchDirect(uint32_t dx, uint32_t dy, uint32_t dz) {
    // PM4 Type 3 IT_DISPATCH_DIRECT (0x15), shader_type = 1 (compute)
    emit(0xC0000000u | (3u << 16) | (0x15u << 8) | 0x02u);
    emit(dx);
    emit(dy);
    emit(dz);
    emit(1u); // COMPUTE_SHADER_EN
  }
};

void makeBufferVSharp(uint32_t out[4], uint64_t addr, uint32_t sizeBytes) {
  // GCN Sea Islands (GFX7 / PS4) Buffer Resource Descriptor (V#)
  out[0] = static_cast<uint32_t>(addr & 0xFFFFFFFFull);
  out[1] = static_cast<uint32_t>((addr >> 32) & 0xFFFFull); // stride=0
  out[2] = sizeBytes;
  // dst_sel_x=4(R), y=5(G), z=6(B), w=7(A), num_format=4(UINT), data_format=4(32)
  out[3] = (4u << 0) | (5u << 3) | (6u << 6) | (7u << 9) | (4u << 12) | (4u << 15);
}
} // namespace

int main() {
  FILE *log = fopen("/data/gradius-gpu.log", "w");
  if (!log)
    log = stdout;

  int handle = sceVideoOutOpen(0xff, 0, 0, nullptr);
  if (handle < 0) {
    fprintf(log, "sceVideoOutOpen failed: %d\n", handle);
    fclose(log);
    return 1;
  }

  // Allocate direct memory for framebuffer + shader + DCB
  const size_t totalSize = kFbStride + kAlign;
  off_t dmemOffset = 0;
  int rc = sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(),
                                         totalSize, kAlign, 3, &dmemOffset);
  void *base = nullptr;
  if (rc == 0)
    rc = sceKernelMapDirectMemory(&base, totalSize, 0x33, 0, dmemOffset, kAlign);
  if (rc != 0 || !base) {
    fprintf(log, "direct memory alloc/map failed: %d\n", rc);
    fclose(log);
    return 1;
  }

  memset(base, 0, totalSize);
  void *fb = base;
  uint8_t *aux = static_cast<uint8_t *>(base) + kFbStride;
  void *shaderMem = aux;              // 256-byte aligned
  uint32_t *dcb = reinterpret_cast<uint32_t *>(aux + 0x10000);

  memcpy(shaderMem, kFillCsBin, sizeof(kFillCsBin));
  // Append PS4 ShaderBinaryInfo ("OrbShdr") immediately after s_endpgm so shadPS4 recognizes the shader.
  struct ShaderBinaryInfo {
    uint8_t signature[7];
    uint8_t version;
    uint32_t flags_and_length;
    uint8_t chunk_usage_base_offset_in_dw;
    uint8_t num_input_usage_slots;
    uint8_t srt_flags;
    uint8_t reserved3;
    uint32_t shader_hash0;
    uint32_t shader_hash1;
    uint32_t crc32;
  };
  static_assert(sizeof(ShaderBinaryInfo) == 28);
  ShaderBinaryInfo binInfo{};
  memcpy(binInfo.signature, "OrbShdr", 7);
  binInfo.version = 7;
  // type = 7 (or 0..7; length in bits [31:8])
  binInfo.flags_and_length = (static_cast<uint32_t>(sizeof(kFillCsBin)) << 8) | (1u << 2);
  binInfo.shader_hash0 = 0x47524144u; // "GRAD"
  binInfo.shader_hash1 = 0x55535635u; // "USV5"
  memcpy(static_cast<uint8_t *>(shaderMem) + sizeof(kFillCsBin), &binInfo, sizeof(binInfo));

  void *buffers[1] = {fb};
  OrbisVideoOutBufferAttribute attr{};
  sceVideoOutSetBufferAttribute(&attr, 0x80000000, 1, 0, kWidth, kHeight, kWidth);
  rc = sceVideoOutRegisterBuffers(handle, 0, buffers, 1, &attr);
  if (rc != 0) {
    fprintf(log, "sceVideoOutRegisterBuffers failed: %d\n", rc);
    fclose(log);
    return 1;
  }

  Pm4Builder pm4{dcb, 0};
  const uint64_t shaderAddr = reinterpret_cast<uint64_t>(shaderMem);
  uint32_t pgm[2] = {
      static_cast<uint32_t>(shaderAddr >> 8),
      static_cast<uint32_t>(shaderAddr >> 40),
  };
  pm4.setShRegCompute(0x20Cu, pgm, 2); // COMPUTE_PGM_LO / HI

  // RSRC1: vgprs = 1 (8 VGPRs), sgprs = 1 (16 SGPRs)
  // RSRC2: user_sgpr = 4 (<<1), tgid_x_en = 1 (<<7), tgid_y_en = 1 (<<8), tidig_comp_cnt = 1 (<<11)
  uint32_t rsrc[2] = {
      (1u << 0) | (1u << 6),
      (4u << 1) | (1u << 7) | (1u << 8) | (1u << 11),
  };
  pm4.setShRegCompute(0x212u, rsrc, 2); // COMPUTE_PGM_RSRC1 / RSRC2
  pm4.setShRegCompute1(0x215u, 0u);     // COMPUTE_RESOURCE_LIMITS

  uint32_t threads[3] = {8u, 8u, 1u};
  pm4.setShRegCompute(0x207u, threads, 3); // COMPUTE_NUM_THREAD_X/Y/Z

  uint32_t vsharp[4];
  makeBufferVSharp(vsharp, reinterpret_cast<uint64_t>(fb), kWidth * kHeight * 4);
  pm4.setShRegCompute(0x240u, vsharp, 4); // COMPUTE_USER_DATA_0..3

  pm4.dispatchDirect(kWidth / 8, kHeight / 8, 1);

  // Append 64-DWORD prepareFlip placeholder packet (0xc03e1000 + PrepareFlip magic 0x68750777)
  pm4.emit(0xC03E1000u);
  pm4.emit(0x68750777u);
  for (uint32_t i = 0; i < 62u; ++i)
    pm4.emit(0u);

  void *dcbAddrs[1] = {dcb};
  uint32_t dcbSizes[1] = {pm4.count * 4u};
  rc = sceGnmSubmitAndFlipCommandBuffers(1, dcbAddrs, dcbSizes, nullptr, nullptr,
                                         handle, 0, 1, 1);
  int rcDone = sceGnmSubmitDone();
  fprintf(log, "submit_flip=%d done=%d dwords=%u shader_bytes=%zu\n", rc,
          rcDone, pm4.count, sizeof(kFillCsBin));
  fflush(log);

  // Wait for flip 1
  for (unsigned i = 0; i < 120; ++i) {
    OrbisVideoOutFlipStatus st{};
    if (sceVideoOutGetFlipStatus(handle, &st) == 0 && st.flipArg == 1) {
      fprintf(log, "flip=1 ok\n");
      fflush(log);
      break;
    }
    sceKernelUsleep(8333);
  }
  // Sample a few pixels written by GPU (if visible in CPU mapping)
  const auto *px = static_cast<const uint32_t *>(fb);
  fprintf(log, "cpu_readback p(0,0)=%08x p(100,50)=%08x p(640,360)=%08x\n",
          px[0], px[50 * kWidth + 100], px[360 * kWidth + 640]);
  fflush(log);

  sceKernelUsleep(1500000);
  sceVideoOutClose(handle);
  sceKernelMunmap(base, totalSize);
  sceKernelReleaseDirectMemory(dmemOffset, totalSize);
  fclose(log);
  return 0;
}
