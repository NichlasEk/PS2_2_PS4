#include "runtime/gs/gs_cpu_backend.h"
#include <array>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <orbis/VideoOut.h>
#include <orbis/libkernel.h>
#include <vector>

namespace {
constexpr unsigned screenW = 1280, screenH = 720;
class Display {
  static constexpr size_t align = 0x200000;
  static constexpr size_t stride =
      (screenW * screenH * 4 + align - 1) & ~(align - 1);
  int handle = -1;
  off_t offset = -1;
  void *mapping = nullptr;

public:
  ~Display() {
    if (handle >= 0)
      sceVideoOutClose(handle);
    if (mapping)
      sceKernelMunmap(mapping, 2 * stride);
    if (offset >= 0)
      sceKernelReleaseDirectMemory(offset, 2 * stride);
  }
  bool open() {
    handle = sceVideoOutOpen(0xff, 0, 0, nullptr);
    if (handle < 0)
      return false;
    off_t allocated;
    if (sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(),
                                      2 * stride, align, 3, &allocated) < 0)
      return false;
    offset = allocated;
    if (sceKernelMapDirectMemory(&mapping, 2 * stride, 0x33, 0, offset, align) <
        0)
      return false;
    memset(mapping, 0, 2 * stride);
    void *buffers[]{mapping, static_cast<char *>(mapping) + stride};
    OrbisVideoOutBufferAttribute attr{};
    sceVideoOutSetBufferAttribute(&attr, 0x80000000, 1, 0, screenW, screenH,
                                  screenW);
    return sceVideoOutRegisterBuffers(handle, 0, buffers, 2, &attr) == 0;
  }
  bool show(const PresentationFrame &frame, unsigned sequence) {
    if (!frame || frame.width > screenW || frame.height > screenH ||
        frame.width != 640 ||
        frame.pixels.size() < size_t(frame.width) * frame.height * 4)
      return false;
    unsigned slot = (sequence - 1) % 2;
    auto *pixels = reinterpret_cast<uint32_t *>(static_cast<char *>(mapping) +
                                                slot * stride);
    for (unsigned y = 0; y < frame.height; ++y) {
      const auto *src = frame.pixels.data() + y * frame.width * 4;
      auto *dst = pixels + (y + (screenH - frame.height) / 2) * screenW +
                  (screenW - frame.width) / 2;
      for (unsigned x = 0; x < frame.width; ++x, src += 4)
        dst[x] = 0xff000000u | uint32_t(src[0]) << 16 | uint32_t(src[1]) << 8 |
                 src[2];
    }
    if (sceVideoOutSubmitFlip(handle, slot, 1, sequence) < 0)
      return false;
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

bool run(FILE *f, FILE *log) {
  char magic[8];
  std::vector<uint8_t> vram(4u << 20);
  if (!get(f, magic) || memcmp(magic, "GRGS0001", 8) ||
      fread(vram.data(), 1, vram.size(), f) != vram.size())
    return false;
  GSCpuBackend gs;
  gs.Initialize(vram.data(), vram.size());
  Display display;
  if (!display.open())
    return false;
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
      auto frame = gs.Present(req);
      const auto renderUs = (nowNs() - begin) / 1000;
      if (!display.show(frame, ++frames)) {
        fprintf(log, "Display failure at frame %u, %ux%u, %zu bytes\n", frames,
                frame.width, frame.height, frame.pixels.size());
        return false;
      }
      uint64_t hash = 14695981039346656037ULL;
      for (auto pixel : frame.pixels)
        hash = (hash ^ pixel) * 1099511628211ULL;
      fprintf(log,
              "flip=%u width=%u height=%u rgba=%016llx draws=%u textured=%u "
              "render_us=%llu\n",
              frames, frame.width, frame.height, (unsigned long long)hash,
              draws, textured, (unsigned long long)renderUs);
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
