#include "ps4/gs_gnm_backend.h"
#include "runtime/gs/gs_types.h"
#include <cstdio>
#include <cstring>
#include <ctime>
#include <orbis/libkernel.h>
#include <vector>

namespace {
constexpr size_t kVramSize = 4u << 20;

template <class T> bool get(FILE *f, T &v) {
  return fread(&v, sizeof(v), 1, f) == 1;
}

uint64_t nowNs() {
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return uint64_t(ts.tv_sec) * 1000000000ull + ts.tv_nsec;
}

bool run(FILE *f, FILE *log) {
  char magic[8];
  std::vector<uint8_t> initVram(kVramSize);
  if (!get(f, magic) || memcmp(magic, "GRGS0001", 8) != 0 ||
      fread(initVram.data(), 1, kVramSize, f) != kVramSize)
    return false;

  auto backend = createPs4GnmBackend();
  backend->Initialize(initVram.data(), static_cast<uint32_t>(initVram.size()));
  initVram.clear();
  initVram.shrink_to_fit();

  unsigned frames = 0, draws = 0, textured = 0;
  uint32_t op = 0;
  uint64_t begin = nowNs();
  while (get(f, op)) {
    switch (op) {
    case 0: {
      GSPrimitiveBatch b;
      if (!get(f, b) || b.vertexCount > 3)
        return false;
      backend->Submit(b);
      ++draws;
      textured += b.state.prim.tme;
      break;
    }
    case 1: {
      GSTex0Reg t;
      GSTexClutReg c;
      if (!get(f, t) || !get(f, c))
        return false;
      backend->LoadClut(t, c);
      break;
    }
    case 2: {
      GSTransferCommand t;
      if (!get(f, t))
        return false;
      backend->BeginTransfer(t);
      break;
    }
    case 3: {
      uint32_t n = 0;
      if (!get(f, n) || n > (16u << 20))
        return false;
      std::vector<uint8_t> img(n);
      if (n && fread(img.data(), 1, n, f) != n)
        return false;
      backend->UploadImage(img.data(), n);
      break;
    }
    case 4:
      backend->TextureFlush();
      break;
    case 5: {
      GSContext c;
      uint32_t rgba = 0;
      if (!get(f, c) || !get(f, rgba))
        return false;
      backend->ClearFramebuffer(c, rgba);
      break;
    }
    case 6: {
      uint32_t a[6];
      if (!get(f, a))
        return false;
      backend->WriteVram(a[0], a[1], a[2], a[3], a[4], a[5]);
      break;
    }
    case 7: {
      GSPresentationRequest req;
      if (!get(f, req))
        return false;
      const auto prepUs = (nowNs() - begin) / 1000;
      const PresentationFrame pf = backend->Present(req);
      ++frames;
      if (pf.width == 0u || pf.height == 0u) {
        fprintf(log, "GSPs4GnmBackend::Present failed at frame %u\n", frames);
        return false;
      }
      const auto totalUs = (nowNs() - begin) / 1000;
      fprintf(log,
              "flip=%u width=%u height=%u gpu_raster=1 draws=%u textured=%u "
              "prep_us=%llu total_us=%llu\n",
              frames, pf.width, pf.height, draws, textured,
              (unsigned long long)prepUs, (unsigned long long)totalUs);
      fflush(log);
      begin = nowNs();
      break;
    }
    default:
      return false;
    }
  }
  if (!feof(f) || ferror(f) || !frames)
    return false;
  sceKernelUsleep(2000000);
  return true;
}
} // namespace

int main() {
  FILE *log = fopen("/data/gradius-gs-gpu.log", "w");
  if (!log)
    log = stdout;
  FILE *f = fopen("/app0/frame.gs", "rb");
  std::vector<char> ioBuf(1u << 20);
  if (f)
    setvbuf(f, ioBuf.data(), _IOFBF, ioBuf.size());
  bool ok = f && run(f, log);
  if (f)
    fclose(f);
  fprintf(log, "GS GPU replay %s\n", ok ? "complete" : "failed");
  fflush(log);
  if (log != stdout)
    fclose(log);
  return ok ? 0 : 1;
}
