#include "runtime/gs/gs_cpu_backend.h"
#include "runtime/gs/ps2_gs_memory.h"
#include <array>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <orbis/GnmDriver.h>
#include <orbis/VideoOut.h>
#include <orbis/libkernel.h>
#include <vector>

extern "C" int32_t sceGnmSubmitDone(void);

namespace {
constexpr unsigned screenW = 1280, screenH = 720;
constexpr size_t kVramSize = 4u << 20;

#include "scanout_ct32_bin.inc"

struct Pm4Builder {
  uint32_t *buf;
  uint32_t count = 0;

  void emit(uint32_t w) { buf[count++] = w; }

  void setShRegCompute(uint32_t regOffset, const uint32_t *vals, uint32_t n) {
    emit(0xC0000000u | (n << 16) | (0x76u << 8) | 0x02u);
    emit(regOffset);
    for (uint32_t i = 0; i < n; ++i)
      emit(vals[i]);
  }

  void setShRegCompute1(uint32_t regOffset, uint32_t v) {
    setShRegCompute(regOffset, &v, 1);
  }

  void dispatchDirect(uint32_t dx, uint32_t dy, uint32_t dz) {
    emit(0xC0000000u | (3u << 16) | (0x15u << 8) | 0x02u);
    emit(dx);
    emit(dy);
    emit(dz);
    emit(1u);
  }

  void prepareFlip() {
    emit(0xC03E1000u);
    emit(0x68750777u);
    for (uint32_t i = 0; i < 62u; ++i)
      emit(0u);
  }
};

void makeBufferVSharp(uint32_t out[4], uint64_t addr, uint32_t sizeBytes) {
  out[0] = static_cast<uint32_t>(addr & 0xFFFFFFFFull);
  out[1] = static_cast<uint32_t>((addr >> 32) & 0xFFFFull);
  out[2] = sizeBytes;
  out[3] = (4u << 0) | (5u << 3) | (6u << 6) | (7u << 9) | (4u << 12) | (4u << 15);
}

class GpuDisplay {
  static constexpr size_t align = 0x200000;
  static constexpr size_t stride =
      (screenW * screenH * 4 + align - 1) & ~(align - 1);
  // 2 framebuffers + 4 MiB PS2 VRAM + 2 MiB aux (CT32 LUT, shader, DCBs)
  static constexpr size_t totalBytes = 2 * stride + kVramSize + align;
  int handle = -1;
  off_t offset = -1;
  void *mapping = nullptr;
  uint8_t *vramPtr = nullptr;
  uint32_t *ct32Lut = nullptr;
  uint8_t *shaderMem = nullptr;
  uint32_t *dcbSlot[2]{};

public:
  ~GpuDisplay() {
    if (handle >= 0)
      sceVideoOutClose(handle);
    if (mapping)
      sceKernelMunmap(mapping, totalBytes);
    if (offset >= 0)
      sceKernelReleaseDirectMemory(offset, totalBytes);
  }

  uint8_t *vram() const { return vramPtr; }

  bool open() {
    handle = sceVideoOutOpen(0xff, 0, 0, nullptr);
    if (handle < 0)
      return false;
    off_t allocated;
    if (sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(),
                                      totalBytes, align, 3, &allocated) < 0)
      return false;
    offset = allocated;
    if (sceKernelMapDirectMemory(&mapping, totalBytes, 0x33, 0, offset, align) <
        0)
      return false;
    memset(mapping, 0, totalBytes);

    auto *base = static_cast<uint8_t *>(mapping);
    void *buffers[]{base, base + stride};
    vramPtr = base + 2 * stride;
    uint8_t *aux = vramPtr + kVramSize;
    shaderMem = aux;                                       // 256B aligned
    ct32Lut = reinterpret_cast<uint32_t *>(aux + 0x10000); // 8 KiB LUT
    dcbSlot[0] = reinterpret_cast<uint32_t *>(aux + 0x20000);
    dcbSlot[1] = reinterpret_cast<uint32_t *>(aux + 0x24000);

    // CT32 LUT is populated via initCt32Lut() after GSCpuBackend::Initialize() builds GSMem tables.

    // Copy GCN compute shader + PS4 OrbShdr binary info
    memcpy(shaderMem, kScanoutCt32Bin, sizeof(kScanoutCt32Bin));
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
    ShaderBinaryInfo binInfo{};
    memcpy(binInfo.signature, "OrbShdr", 7);
    binInfo.version = 7;
    binInfo.flags_and_length =
        (static_cast<uint32_t>(sizeof(kScanoutCt32Bin)) << 8) | (1u << 2);
    binInfo.shader_hash0 = 0x43543332u; // "CT32"
    binInfo.shader_hash1 = 0x5343414Eu; // "SCAN"
    memcpy(shaderMem + sizeof(kScanoutCt32Bin), &binInfo, sizeof(binInfo));

    OrbisVideoOutBufferAttribute attr{};
    sceVideoOutSetBufferAttribute(&attr, 0x80000000, 1, 0, screenW, screenH,
                                  screenW);
    return sceVideoOutRegisterBuffers(handle, 0, buffers, 2, &attr) == 0;
  }

  void initCt32Lut() {
    for (uint32_t y = 0; y < 32u; ++y) {
      for (uint32_t x = 0; x < 64u; ++x) {
        ct32Lut[(y << 6) | x] = GSMem::TargetOffset<GSMem::C32>(0u, 1u, x, y);
      }
    }
  }

  bool showGpuCt32(uint32_t basePtr, uint32_t fbw, uint32_t originX,
                   uint32_t originY, unsigned sequence) {
    const unsigned slot = (sequence - 1u) % 2u;
    const uint64_t fbAddr =
        reinterpret_cast<uint64_t>(static_cast<uint8_t *>(mapping) + slot * stride);
    const uint64_t shaderAddr = reinterpret_cast<uint64_t>(shaderMem);

    Pm4Builder pm4{dcbSlot[slot], 0};
    uint32_t pgm[2] = {
        static_cast<uint32_t>(shaderAddr >> 8),
        static_cast<uint32_t>(shaderAddr >> 40),
    };
    pm4.setShRegCompute(0x20Cu, pgm, 2); // COMPUTE_PGM_LO / HI

    // 16 VGPRs (vgprs=3), 32 SGPRs (sgprs=3)
    // 16 user SGPRs, tgid_x_en=1, tgid_y_en=1, tidig_comp_cnt=1
    uint32_t rsrc[2] = {
        (3u << 0) | (3u << 6),
        (16u << 1) | (1u << 7) | (1u << 8) | (1u << 11),
    };
    pm4.setShRegCompute(0x212u, rsrc, 2); // COMPUTE_PGM_RSRC1 / RSRC2
    pm4.setShRegCompute1(0x215u, 0u);     // COMPUTE_RESOURCE_LIMITS

    uint32_t threads[3] = {8u, 8u, 1u};
    pm4.setShRegCompute(0x207u, threads, 3); // COMPUTE_NUM_THREAD_X/Y/Z

    uint32_t userData[16];
    makeBufferVSharp(userData + 0, fbAddr, screenW * screenH * 4u);
    makeBufferVSharp(userData + 4, reinterpret_cast<uint64_t>(vramPtr), kVramSize);
    makeBufferVSharp(userData + 8, reinterpret_cast<uint64_t>(ct32Lut), 2048u * 4u);
    userData[12] = basePtr;
    userData[13] = fbw ? fbw : 10u;
    userData[14] = originX;
    userData[15] = originY;
    pm4.setShRegCompute(0x240u, userData, 16); // COMPUTE_USER_DATA_0..15

    pm4.dispatchDirect(640u / 8u, 448u / 8u, 1u);
    pm4.prepareFlip();

    void *dcbAddrs[1] = {dcbSlot[slot]};
    uint32_t dcbSizes[1] = {pm4.count * 4u};
    sceGnmFlushGarlic();
    if (sceGnmSubmitAndFlipCommandBuffers(1, dcbAddrs, dcbSizes, nullptr, nullptr,
                                          handle, slot, 1, sequence) < 0)
      return false;
    sceGnmSubmitDone();

    for (unsigned i = 0; i < 240; ++i) {
      OrbisVideoOutFlipStatus status{};
      if (sceVideoOutGetFlipStatus(handle, &status) == 0 &&
          status.flipArg == sequence)
        return true;
      sceKernelUsleep(8333);
    }
    return false;
  }
};

template <class T> bool get(FILE *f, T &v) {
  return fread(&v, sizeof(v), 1, f) == 1;
}

uint64_t nowNs() {
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return uint64_t(ts.tv_sec) * 1000000000 + ts.tv_nsec;
}

void decodeDispfb(const GSPresentationRequest &req, uint32_t &basePtr,
                  uint32_t &fbw, uint32_t &originX, uint32_t &packedOriginY) {
  const bool en1 = (req.pmode & 1ull) != 0ull;
  const bool en2 = (req.pmode & 2ull) != 0ull;
  const bool mmod = ((req.pmode >> 5) & 1ull) != 0ull;
  const uint32_t alp = static_cast<uint32_t>((req.pmode >> 8) & 0xFFull);
  const uint64_t dispfb1 = (en2 && !en1) ? req.dispfb2 : req.dispfb1;
  uint32_t fbp = static_cast<uint32_t>(dispfb1 & 0x1FFull);
  fbw = static_cast<uint32_t>((dispfb1 >> 9) & 0x3Full);
  originX = static_cast<uint32_t>((dispfb1 >> 32) & 0x7FFull);
  uint32_t originY1 = static_cast<uint32_t>((dispfb1 >> 43) & 0x7FFull);
  uint32_t originY2 = originY1;
  uint32_t blendAlp = 0u;
  if (en1 && en2 && mmod && (req.dispfb2 & 0x1FFull) == fbp) {
    originY2 = static_cast<uint32_t>((req.dispfb2 >> 43) & 0x7FFull);
    blendAlp = alp;
  }
  if (req.hasPreferredSource && req.preferredDestFbp == fbp &&
      (req.preferredSource.fbw != 0u || req.preferredSource.fbp != fbp)) {
    fbp = req.preferredSource.fbp;
    fbw = req.preferredSource.fbw;
    originX = 0u;
    originY1 = 0u;
    originY2 = 0u;
    blendAlp = 0u;
  }
  basePtr = fbp * 8192u;
  if (!fbw)
    fbw = 10u;
  packedOriginY = (originY1 & 0x7FFu) | ((originY2 & 0x7FFu) << 11) | (blendAlp << 22);
}

bool run(FILE *f, FILE *log) {
  char magic[8];
  GpuDisplay display;
  if (!display.open())
    return false;
  if (!get(f, magic) || memcmp(magic, "GRGS0001", 8) ||
      fread(display.vram(), 1, kVramSize, f) != kVramSize)
    return false;
  GSCpuBackend gs;
  gs.Initialize(display.vram(), kVramSize);
  display.initCt32Lut();
  unsigned frames = 0, draws = 0, textured = 0;
  uint32_t op;
  uint64_t begin = nowNs();
  while (get(f, op)) {
    switch (op) {
    case 0: {
      GSPrimitiveBatch b;
      if (!get(f, b) || b.vertexCount > 3) {
        fprintf(log, "Bad batch at %ld, count %u, size %zu\n", ftell(f),
                b.vertexCount, sizeof(b));
        return false;
      }
      gs.Submit(b);
      ++draws;
      textured += b.state.prim.tme;
      break;
    }
    case 1: {
      GSTex0Reg t;
      GSTexClutReg c;
      if (!get(f, t) || !get(f, c))
        return false;
      gs.LoadClut(t, c);
      break;
    }
    case 2: {
      GSTransferCommand t;
      if (!get(f, t))
        return false;
      gs.BeginTransfer(t);
      break;
    }
    case 3: {
      uint32_t n;
      if (!get(f, n) || n > (16u << 20))
        return false;
      std::vector<uint8_t> buf(n);
      if (fread(buf.data(), 1, n, f) != n)
        return false;
      gs.UploadImage(buf.data(), n);
      break;
    }
    case 4:
      gs.TextureFlush();
      break;
    case 5: {
      GSContext c;
      uint32_t rgba;
      if (!get(f, c) || !get(f, rgba))
        return false;
      gs.ClearFramebuffer(c, rgba);
      break;
    }
    case 6: {
      uint32_t a[6];
      if (!get(f, a))
        return false;
      gs.WriteVram(a[0], a[1], a[2], a[3], a[4], a[5]);
      break;
    }
    case 7: {
      GSPresentationRequest req;
      if (!get(f, req))
        return false;
      gs.Sync(GSSyncReason::DebugReadback);
      uint32_t basePtr = 0, fbw = 10, originX = 0, originY = 0;
      decodeDispfb(req, basePtr, fbw, originX, originY);
      const auto renderUs = (nowNs() - begin) / 1000;
      if (!display.showGpuCt32(basePtr, fbw, originX, originY, ++frames)) {
        fprintf(log, "GPU display failure at frame %u\n", frames);
        return false;
      }
      fprintf(log,
              "flip=%u width=640 height=448 gpu_scanout=1 base=%x fbw=%u "
              "pmode=%llx d1=%llx d2=%llx pref=%d "
              "draws=%u textured=%u render_us=%llu\n",
              frames, basePtr, fbw, (unsigned long long)req.pmode,
              (unsigned long long)req.dispfb1, (unsigned long long)req.dispfb2,
              req.hasPreferredSource ? 1 : 0, draws, textured,
              (unsigned long long)renderUs);
      fflush(log);
      begin = nowNs();
      break;
    }
    default:
      fprintf(log, "Unknown command %u at offset %ld\n", op, ftell(f) - 4);
      return false;
    }
  }
  if (!feof(f) || ferror(f) || !frames || !textured)
    return false;
  sceKernelUsleep(5000000);
  return true;
}
} // namespace
int main() {
  FILE *log = fopen("/data/gradius-gs.log", "w");
  if (!log)
    log = stdout;
  FILE *f = fopen("/app0/frame.gs", "rb");
  bool ok = f && run(f, log);
  if (f)
    fclose(f);
  fprintf(log, "GS replay %s\n", ok ? "complete" : "failed");
  fflush(log);
  if (log != stdout)
    fclose(log);
  return ok ? 0 : 1;
}
