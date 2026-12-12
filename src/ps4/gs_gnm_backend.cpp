#include "ps4/gs_gnm_backend.h"
#include "cheat_menu.h"
#include "runtime/gs/ps2_gs_memory.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <orbis/GnmDriver.h>
#include <orbis/VideoOut.h>
#include <orbis/libkernel.h>
#include <thread>
#include <vector>

extern "C" int32_t sceGnmSubmitDone(void);

namespace {
constexpr uint32_t kScreenW = 1280u;
constexpr uint32_t kScreenH = 720u;
constexpr uint32_t kGameW = 640u;
constexpr uint32_t kGameH = 448u;
// The God of War II postprocess draws into a double-height offscreen target.
constexpr uint32_t kRasterH = 896u;
constexpr uint32_t kTilesX = kGameW / 8u;
constexpr uint32_t kTilesY = kRasterH / 8u;
constexpr uint32_t kNumTiles = kTilesX * kTilesY;
constexpr size_t kVramSize = 4u << 20;
constexpr size_t kLutsSize = 5u << 20;
static_assert(0x220000u + kGameW * kRasterH * sizeof(uint32_t) <= kLutsSize);
constexpr size_t kSceneSlotSize = 4u << 20; // 4 MiB per double-buffered scene slot
constexpr uint32_t kMaxPrims = 8192u;
constexpr uint32_t kMaxCluts = 512u;
constexpr uint32_t kMaxTileIndices = 380000u;

// Scene slot byte layout (matches gs_raster_cs.c):
constexpr uint32_t kTileMetaOff = 0x000000u;
constexpr uint32_t kTileIdxOff = 0x012000u;  // up to 380000 * 4 = ~1.52 MB
constexpr uint32_t kClutPoolOff = 0x190000u; // up to 512 * 1024 = 512 KB
constexpr uint32_t kPrimsOff = 0x220000u;    // up to 8192 * 128 = 1 MB

static_assert(kNumTiles * 8u <= kTileIdxOff);
static_assert(kTileIdxOff + kMaxTileIndices * 4u <= kClutPoolOff);

#include "gs_raster_bin.inc"
#include "scanout_ct32_bin.inc"
#if __has_include("scanout_rgba_bin.inc")
#include "scanout_rgba_bin.inc"
#define PS4_HAS_SCANOUT_RGBA 1
#else
#define PS4_HAS_SCANOUT_RGBA 0
#endif

struct GpuPrim {
  float fx0, fy0, fz0;
  float fx1, fy1, fz1;
  float fx2, fy2, fz2;
  float s0, t0, q0;
  float s1, t1, q1;
  float s2, t2, q2;
  uint32_t rgba0, rgba1, rgba2;
  uint32_t fogAndFlags;
  float invDen;
  uint32_t texInfo;
  uint32_t clutAndPsm;
  uint32_t testReg;
  uint32_t alphaReg;
  uint32_t fogCol;
  uint32_t sc0;
  uint32_t sc1;
  uint32_t fbmsk;
  uint32_t clampReg;
};
static_assert(sizeof(GpuPrim) == 128);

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

  void computeBarrier() {
    // IT_EVENT_WRITE: CS_PARTIAL_FLUSH (EventType=7 | EventIndex::CsVsPsPartialFlush=4 << 8)
    emit(0xC0004600u);
    emit(0x00000407u);
    // IT_ACQUIRE_MEM: writeback + invalidate L1/L2 caches (TC_WB | TCL1 | TC)
    emit(0xC0055800u);
    emit(0x00C40000u);
    emit(0xFFFFFFFFu);
    emit(0x000000FFu);
    emit(0u);
    emit(0u);
    emit(10u);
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

void makeDisplayTSharp(uint32_t out[8], uint64_t addr, uint32_t width, uint32_t height) {
  // PS4 GCN 2D Linear Display Image (1280x720 B8G8R8A8_UNORM, ARRAY_LINEAR_ALIGNED=8)
  // dst_sel = (6=B, 5=G, 4=R, 7=A) so shader's (R,G,B,A) stores as B,G,R,A (A8R8G8B8)
  out[0] = static_cast<uint32_t>(addr >> 8);
  out[1] = static_cast<uint32_t>((addr >> 40) & 0xFFull) | (10u << 20) | (0u << 26);
  out[2] = ((width - 1u) & 0x3FFFu) | (((height - 1u) & 0x3FFFu) << 14);
  out[3] = (6u << 0) | (5u << 3) | (4u << 6) | (7u << 9) | (8u << 20) | (9u << 28);
  out[4] = ((width - 1u) & 0x3FFFu) << 13;
  out[5] = 0u;
  out[6] = 0u;
  out[7] = 0u;
}

void writeShaderWithInfo(uint8_t *dst, const uint8_t *code, size_t codeSize,
                         uint32_t hash0, uint32_t hash1) {
  memcpy(dst, code, codeSize);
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
  ShaderBinaryInfo info{};
  memcpy(info.signature, "OrbShdr", 7);
  info.version = 7;
  info.flags_and_length = (static_cast<uint32_t>(codeSize) << 8) | (1u << 2);
  info.shader_hash0 = hash0;
  info.shader_hash1 = hash1;
  memcpy(dst + codeSize, &info, sizeof(info));
}

class GSPs4GnmBackend;
GSPs4GnmBackend *g_activeGnmBackend = nullptr;
std::atomic<uint64_t> g_perfBinUs{0};
std::atomic<uint64_t> g_perfWfUs{0};
std::atomic<uint64_t> g_perfPrims{0};
std::atomic<uint64_t> g_perfFlushes{0};

class GSPs4GnmBackend final : public GSRasterBackend {
  static constexpr size_t kAlign = 0x200000;
  static constexpr unsigned kFbCount = 3u;
  static constexpr size_t kFbStride =
      (kScreenW * kScreenH * 4 + kAlign - 1) & ~(kAlign - 1);
  static constexpr unsigned kSceneSlots = 8u;
  static constexpr unsigned kDcbSlots = 16u;
  static constexpr size_t kDcbSlotBytes = 0x1000u; // 4 KiB per DCB slot
  static constexpr size_t kMovieBufBytes = 2u << 20; // 2 MiB for linear RGBA FMV
  static constexpr size_t kTotalBytes =
      kFbCount * kFbStride + kVramSize + kLutsSize + kSceneSlots * kSceneSlotSize + kMovieBufBytes + kAlign;

  mutable std::mutex mutex_;
  std::mutex submitMutex_;
  std::condition_variable submitCv_;
  uint64_t nextSubmitOrder_ = 0;
  uint64_t completedSubmitOrder_ = 0;
  int handle_ = -1;
  off_t dmemOffset_ = -1;
  void *mapping_ = nullptr;
  uint8_t *vramPtr_ = nullptr;
  uint8_t *lutsPtr_ = nullptr;
  uint8_t *sceneSlot_[kSceneSlots]{};
  uint8_t *movieBuf_ = nullptr;
  uint8_t *rasterShaderMem_ = nullptr;
  uint8_t *scanoutShaderMem_ = nullptr;
  uint8_t *scanoutRgbaShaderMem_ = nullptr;
  uint32_t *ct32ScanoutLut_[kDcbSlots]{};
  uint32_t *dcbSlot_[kDcbSlots]{};
  bool initialized_ = false;
  uint32_t flipSequence_ = 0;
  uint32_t sceneCursor_ = 0;
  uint32_t dcbCursor_ = 0;

  // CPU-side CLUT state
  uint16_t clutRam_[512]{};
  uint32_t clutCbp_[2]{0xFFFFFFFFu, 0xFFFFFFFFu};
  uint64_t clutGen_ = 1u;

  // Per-frame staging lists (8x8 tile binning)
  struct PrimBBox { uint8_t tx0, ty0, tx1, ty1; };
  struct BinScratch {
    uint32_t tileRows = 0;
    std::vector<PrimBBox> bboxes;
    std::vector<uint32_t> tileCounts;
    std::vector<uint32_t> tileCursor;
  };
  std::vector<GpuPrim> prims_;
  std::vector<std::array<uint32_t, 256>> clutPool_;
  struct FlushJob {
    std::vector<GpuPrim> prims;
    std::vector<std::array<uint32_t, 256>> cluts;
    uint8_t *scene = nullptr;
    uint32_t *dcb = nullptr;
    uint32_t fbp = 0;
    uint32_t fbw = 10u;
    uint32_t fpsm = GS_PSM_CT32;
    uint32_t zbp = 0;
    uint64_t order = 0;
  };
  std::mutex flushMutex_;
  std::condition_variable flushCv_;
  std::deque<FlushJob> flushQueue_;
  std::vector<FlushJob> flushFreePool_;
  bool flushStop_ = false;
  std::thread flushThread_;
  BinScratch flushScratch_;
  std::vector<GpuPrim> presentPrims_;
  std::vector<std::array<uint32_t, 256>> presentCluts_;
  std::vector<GpuPrim> overlayPrims_;
  std::vector<std::array<uint32_t, 256>> emptyCluts_;
  BinScratch presentScratch_;
  struct ClutCacheEntry { uint64_t key; uint32_t idx; };
  ClutCacheEntry clutCache_[16]{};
  uint32_t clutCacheCount_ = 0;
  uint64_t clutCacheGen_ = 0;
  uint64_t lastClutGen_ = 0;
  uint64_t lastClutKey_ = 0;
  uint32_t lastFbp_ = 0;
  uint32_t lastFbw_ = 10;
  uint32_t lastFpsm_ = GS_PSM_CT32;
  uint32_t lastZbp_ = 0;

  // Active transfer state
  GSTransferCommand xfer_{};
  uint32_t xferX_ = 0;
  uint32_t xferY_ = 0;
  uint32_t xferCopied_ = 0;
  bool xferActive_ = false;

  static uint32_t encodeFpsm(uint32_t psm) {
    if (psm == GS_PSM_CT24) return 1u;
    if (psm == GS_PSM_CT16) return 2u;
    if (psm == GS_PSM_CT16S) return 3u;
    return 0u;
  }

  static uint32_t readRgba16(uint16_t c, uint8_t ta0, uint8_t ta1, bool aem) {
    uint32_t r = ((c >> 0) & 0x1Fu) << 3;
    uint32_t g = ((c >> 5) & 0x1Fu) << 3;
    uint32_t b = ((c >> 10) & 0x1Fu) << 3;
    uint32_t a = (c & 0x8000u) ? ta1 : ((aem && (c & 0x7FFFu) == 0u) ? 0u : ta0);
    return r | (g << 8) | (b << 16) | (a << 24);
  }

  static void writeVramPixel(uint8_t *vram, uint32_t psm, uint32_t bp, uint32_t bw,
                             uint32_t x, uint32_t y, uint32_t val) {
    switch (psm & 0x3Fu) {
    case GS_PSM_CT32: GSMem::WriteCT32(vram, bp, bw, x, y, val); break;
    case GS_PSM_CT24: GSMem::WriteCT24(vram, bp, bw, x, y, val); break;
    case GS_PSM_CT16: GSMem::WriteCT16(vram, bp, bw, x, y, val); break;
    case GS_PSM_CT16S: GSMem::WriteCT16S(vram, bp, bw, x, y, val); break;
    case GS_PSM_T8: GSMem::WriteP8(vram, bp, bw, x, y, val); break;
    case GS_PSM_T4: GSMem::WriteP4(vram, bp, bw, x, y, val); break;
    case GS_PSM_T8H: GSMem::WriteP8H(vram, bp, bw, x, y, val); break;
    case GS_PSM_T4HL: GSMem::WriteP4HL(vram, bp, bw, x, y, val); break;
    case GS_PSM_T4HH: GSMem::WriteP4HH(vram, bp, bw, x, y, val); break;
    default: break;
    }
  }

  static uint32_t readVramPixel(uint8_t *vram, uint32_t psm, uint32_t bp, uint32_t bw,
                                uint32_t x, uint32_t y) {
    switch (psm & 0x3Fu) {
    case GS_PSM_CT32: return GSMem::ReadCT32(vram, bp, bw, x, y);
    case GS_PSM_CT24: return GSMem::ReadCT24(vram, bp, bw, x, y);
    case GS_PSM_CT16: return GSMem::ReadCT16(vram, bp, bw, x, y);
    case GS_PSM_CT16S: return GSMem::ReadCT16S(vram, bp, bw, x, y);
    case GS_PSM_T8: return GSMem::ReadP8(vram, bp, bw, x, y);
    case GS_PSM_T4: return GSMem::ReadP4(vram, bp, bw, x, y);
    case GS_PSM_T8H: return GSMem::ReadP8H(vram, bp, bw, x, y);
    case GS_PSM_T4HL: return GSMem::ReadP4HL(vram, bp, bw, x, y);
    case GS_PSM_T4HH: return GSMem::ReadP4HH(vram, bp, bw, x, y);
    default: return 0u;
    }
  }

  bool openHardwareLocked() {
    if (initialized_)
      return true;
    handle_ = sceVideoOutOpen(0xff, 0, 0, nullptr);
    if (handle_ < 0)
      return false;
    off_t allocated = 0;
    if (sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(),
                                      kTotalBytes, kAlign, 0, &allocated) < 0)
      return false;
    dmemOffset_ = allocated;
    if (sceKernelMapDirectMemory(&mapping_, kTotalBytes, 0x33, 0, dmemOffset_,
                                 kAlign) < 0)
      return false;
    memset(mapping_, 0, kTotalBytes);

    auto *base = static_cast<uint8_t *>(mapping_);
    void *buffers[kFbCount] = {base, base + kFbStride, base + 2 * kFbStride};
    vramPtr_ = base + kFbCount * kFbStride;
    lutsPtr_ = vramPtr_ + kVramSize;
    for (unsigned i = 0; i < kSceneSlots; ++i)
      sceneSlot_[i] = lutsPtr_ + kLutsSize + i * kSceneSlotSize;
    movieBuf_ = lutsPtr_ + kLutsSize + kSceneSlots * kSceneSlotSize;
    uint8_t *aux = movieBuf_ + kMovieBufBytes;

    rasterShaderMem_ = aux;
    scanoutShaderMem_ = aux + 0x10000;
    scanoutRgbaShaderMem_ = aux + 0x18000;
    for (unsigned i = 0; i < kDcbSlots; ++i) {
      dcbSlot_[i] = reinterpret_cast<uint32_t *>(aux + 0x20000 + i * kDcbSlotBytes);
      ct32ScanoutLut_[i] = reinterpret_cast<uint32_t *>(aux + 0x40000 + i * 0x4000u);
    }

    GSMem::InitLookupTables();
    memcpy(lutsPtr_ + 0x000000u, &GSMem::PageTableC32, sizeof(GSMem::PageTableC32));
    memcpy(lutsPtr_ + 0x020000u, &GSMem::PageTableC16, sizeof(GSMem::PageTableC16));
    memcpy(lutsPtr_ + 0x1E0000u, &GSMem::PageTableC16S, sizeof(GSMem::PageTableC16S));
    {
      using P8T = GSMem::PixelStorageTraits<GSMem::P8>;
      using P4T = GSMem::PixelStorageTraits<GSMem::P4>;
      static constexpr P8T::BlockLookupTableT kBlockTableP8{{
          {0, 1, 4, 5, 16, 17, 20, 21},
          {2, 3, 6, 7, 18, 19, 22, 23},
          {8, 9, 12, 13, 24, 25, 28, 29},
          {10, 11, 14, 15, 26, 27, 30, 31},
      }};
      static constexpr P8T::ColumnLookupTableT kColumnTable8{{
          {0, 4, 16, 20, 32, 36, 48, 52, 2, 6, 18, 22, 34, 38, 50, 54},
          {8, 12, 24, 28, 40, 44, 56, 60, 10, 14, 26, 30, 42, 46, 58, 62},
          {33, 37, 49, 53, 1, 5, 17, 21, 35, 39, 51, 55, 3, 7, 19, 23},
          {41, 45, 57, 61, 9, 13, 25, 29, 43, 47, 59, 63, 11, 15, 27, 31},
          {96, 100, 112, 116, 64, 68, 80, 84, 98, 102, 114, 118, 66, 70, 82, 86},
          {104, 108, 120, 124, 72, 76, 88, 92, 106, 110, 122, 126, 74, 78, 90, 94},
          {65, 69, 81, 85, 97, 101, 113, 117, 67, 71, 83, 87, 99, 103, 115, 119},
          {73, 77, 89, 93, 105, 109, 121, 125, 75, 79, 91, 95, 107, 111, 123, 127},
          {128, 132, 144, 148, 160, 164, 176, 180, 130, 134, 146, 150, 162, 166, 178, 182},
          {136, 140, 152, 156, 168, 172, 184, 188, 138, 142, 154, 158, 170, 174, 186, 190},
          {161, 165, 177, 181, 129, 133, 145, 149, 163, 167, 179, 183, 131, 135, 147, 151},
          {169, 173, 185, 189, 137, 141, 153, 157, 171, 175, 187, 191, 139, 143, 155, 159},
          {224, 228, 240, 244, 192, 196, 208, 212, 226, 230, 242, 246, 194, 198, 210, 214},
          {232, 236, 248, 252, 200, 204, 216, 220, 234, 238, 250, 254, 202, 206, 218, 222},
          {193, 197, 209, 213, 225, 229, 241, 245, 195, 199, 211, 215, 227, 231, 243, 247},
          {201, 205, 217, 221, 233, 237, 249, 253, 203, 207, 219, 223, 235, 239, 251, 255},
      }};
      static constexpr P4T::BlockLookupTableT kBlockTableP4{{
          {0, 2, 8, 10},   {1, 3, 9, 11},   {4, 6, 12, 14},  {5, 7, 13, 15},
          {16, 18, 24, 26}, {17, 19, 25, 27}, {20, 22, 28, 30}, {21, 23, 29, 31},
      }};
      static constexpr P4T::ColumnLookupTableT kColumnTable4{{
          {0, 8, 32, 40, 64, 72, 96, 104, 2, 10, 34, 42, 66, 74, 98, 106, 4, 12, 36, 44, 68, 76, 100, 108, 6, 14, 38, 46, 70, 78, 102, 110},
          {16, 24, 48, 56, 80, 88, 112, 120, 18, 26, 50, 58, 82, 90, 114, 122, 20, 28, 52, 60, 84, 92, 116, 124, 22, 30, 54, 62, 86, 94, 118, 126},
          {65, 73, 97, 105, 1, 9, 33, 41, 67, 75, 99, 107, 3, 11, 35, 43, 69, 77, 101, 109, 5, 13, 37, 45, 71, 79, 103, 111, 7, 15, 39, 47},
          {81, 89, 113, 121, 17, 25, 49, 57, 83, 91, 115, 123, 19, 27, 51, 59, 85, 93, 117, 125, 21, 29, 53, 61, 87, 95, 119, 127, 23, 31, 55, 63},
          {192, 200, 224, 232, 128, 136, 160, 168, 194, 202, 226, 234, 130, 138, 162, 170, 196, 204, 228, 236, 132, 140, 164, 172, 198, 206, 230, 238, 134, 142, 166, 174},
          {208, 216, 240, 248, 144, 152, 176, 184, 210, 218, 242, 250, 146, 154, 178, 186, 212, 220, 244, 252, 148, 156, 180, 188, 214, 222, 246, 254, 150, 158, 182, 190},
          {129, 137, 161, 169, 193, 201, 225, 233, 131, 139, 163, 171, 195, 203, 227, 235, 133, 141, 165, 173, 197, 205, 229, 237, 135, 143, 167, 175, 199, 207, 231, 239},
          {145, 153, 177, 185, 209, 217, 241, 249, 147, 155, 179, 187, 211, 219, 243, 251, 149, 157, 181, 189, 213, 221, 245, 253, 151, 159, 183, 191, 215, 223, 247, 255},
          {256, 264, 288, 296, 320, 328, 352, 360, 258, 266, 290, 298, 322, 330, 354, 362, 260, 268, 292, 300, 324, 332, 356, 364, 262, 270, 294, 302, 326, 334, 358, 366},
          {272, 280, 304, 312, 336, 344, 368, 376, 274, 282, 306, 314, 338, 346, 370, 378, 276, 284, 308, 316, 340, 348, 372, 380, 278, 286, 310, 318, 342, 350, 374, 382},
          {321, 329, 353, 361, 257, 265, 289, 297, 323, 331, 355, 363, 259, 267, 291, 299, 325, 333, 357, 365, 261, 269, 293, 301, 327, 335, 359, 367, 263, 271, 295, 303},
          {337, 345, 369, 377, 273, 281, 305, 313, 339, 347, 371, 379, 275, 283, 307, 315, 341, 349, 373, 381, 277, 285, 309, 317, 343, 351, 375, 383, 279, 287, 311, 319},
          {448, 456, 480, 488, 384, 392, 416, 424, 450, 458, 482, 490, 386, 394, 418, 426, 452, 460, 484, 492, 388, 396, 420, 428, 454, 462, 486, 494, 390, 398, 422, 430},
          {464, 472, 496, 504, 400, 408, 432, 440, 466, 474, 498, 506, 402, 410, 434, 442, 468, 476, 500, 508, 404, 412, 436, 444, 470, 478, 502, 510, 406, 414, 438, 446},
          {385, 393, 417, 425, 449, 457, 481, 489, 387, 395, 419, 427, 451, 459, 483, 491, 389, 397, 421, 429, 453, 461, 485, 493, 391, 399, 423, 431, 455, 463, 487, 495},
          {401, 409, 433, 441, 465, 473, 497, 505, 403, 411, 435, 443, 467, 475, 499, 507, 405, 413, 437, 445, 469, 477, 501, 509, 407, 415, 439, 447, 471, 479, 503, 511},
      }};
      P8T::InitPageLookupTable(
          *reinterpret_cast<P8T::PageLookupTableT *>(lutsPtr_ + 0x060000u),
          kBlockTableP8, kColumnTable8);
      P4T::InitPageLookupTable(
          *reinterpret_cast<P4T::PageLookupTableT *>(lutsPtr_ + 0x0E0000u),
          kBlockTableP4, kColumnTable4);
    }
    for (uint32_t y = 0; y < 32u; ++y)
      for (uint32_t x = 0; x < 64u; ++x)
        ct32ScanoutLut_[0][(y << 6) | x] = GSMem::TargetOffset<GSMem::C32>(0u, 1u, x, y);
    for (unsigned i = 1; i < kDcbSlots; ++i)
      memcpy(ct32ScanoutLut_[i], ct32ScanoutLut_[0], 2048u * 4u);

    writeShaderWithInfo(rasterShaderMem_, kGsRasterCsBin, sizeof(kGsRasterCsBin),
                        0x52415354u, 0x47535635u);
    writeShaderWithInfo(scanoutShaderMem_, kScanoutCt32Bin, sizeof(kScanoutCt32Bin),
                        0x43543332u, 0x5343414Eu);
#if PS4_HAS_SCANOUT_RGBA
    writeShaderWithInfo(scanoutRgbaShaderMem_, kScanoutRgbaBin, sizeof(kScanoutRgbaBin),
                        0x52474241u, 0x4D4F5649u);
#endif

    prims_.reserve(kMaxPrims);
    clutPool_.reserve(kMaxCluts);
    flushScratch_.bboxes.reserve(kMaxPrims);
    flushScratch_.tileCounts.resize(kNumTiles);
    flushScratch_.tileCursor.resize(kNumTiles);
    presentPrims_.reserve(kMaxPrims);
    presentCluts_.reserve(kMaxCluts);
    presentScratch_.bboxes.reserve(kMaxPrims);
    presentScratch_.tileCounts.resize(kNumTiles);
    presentScratch_.tileCursor.resize(kNumTiles);

    OrbisVideoOutBufferAttribute attr{};
    sceVideoOutSetBufferAttribute(&attr, 0x80000000, 1, 0, kScreenW, kScreenH, kScreenW);
    if (sceVideoOutRegisterBuffers(handle_, 0, buffers, kFbCount, &attr) != 0)
      return false;

    flushStop_ = false;
    flushThread_ = std::thread([this] { flushWorkerLoop(); });
    initialized_ = true;
    return true;
  }

  static bool binScene(uint8_t *scene, const std::vector<GpuPrim> &prims,
                       const std::vector<std::array<uint32_t, 256>> &cluts,
                       BinScratch &sc) {
    std::fill(sc.tileCounts.begin(), sc.tileCounts.end(), 0u);
    sc.tileRows = 0;
    sc.bboxes.resize(prims.size());
    auto &bboxes = sc.bboxes;
    for (size_t i = 0; i < prims.size(); ++i) {
      const auto &p = prims[i];
      const uint32_t kind = (p.clutAndPsm >> 30) & 3u;
      float minX, maxX, minY, maxY;
      if (kind == 0u) {
        minX = std::min({p.fx0, p.fx1, p.fx2});
        maxX = std::max({p.fx0, p.fx1, p.fx2});
        minY = std::min({p.fy0, p.fy1, p.fy2});
        maxY = std::max({p.fy0, p.fy1, p.fy2});
      } else if (kind == 1u) {
        minX = p.fx0; maxX = p.fx1; minY = p.fy0; maxY = p.fy1;
      } else if (kind == 2u) {
        minX = std::min(p.fx0, p.fx1) - 1.0f; maxX = std::max(p.fx0, p.fx1) + 1.0f;
        minY = std::min(p.fy0, p.fy1) - 1.0f; maxY = std::max(p.fy0, p.fy1) + 1.0f;
      } else {
        minX = p.fx0; maxX = p.fx0; minY = p.fy0; maxY = p.fy0;
      }
      int ix0 = std::max<int>(static_cast<int>(p.sc0 & 0xFFFFu), static_cast<int>(std::floor(minX)));
      int ix1 = std::min<int>(static_cast<int>(p.sc1 & 0xFFFFu), static_cast<int>(std::ceil(maxX)));
      int iy0 = std::max<int>(static_cast<int>(p.sc0 >> 16), static_cast<int>(std::floor(minY)));
      int iy1 = std::min<int>(static_cast<int>(p.sc1 >> 16), static_cast<int>(std::ceil(maxY)));
      if (ix0 > ix1 || iy0 > iy1) {
        bboxes[i] = {255, 255, 0, 0};
        continue;
      }
      uint8_t tx0 = static_cast<uint8_t>(ix0 >> 3);
      uint8_t tx1 = static_cast<uint8_t>(ix1 >> 3);
      uint8_t ty0 = static_cast<uint8_t>(iy0 >> 3);
      uint8_t ty1 = static_cast<uint8_t>(iy1 >> 3);
      sc.tileRows = std::max(sc.tileRows, uint32_t(ty1) + 1u);
      bboxes[i] = {tx0, ty0, tx1, ty1};
      for (uint32_t ty = ty0; ty <= ty1; ++ty)
        for (uint32_t tx = tx0; tx <= tx1; ++tx)
          ++sc.tileCounts[ty * kTilesX + tx];
    }

    uint32_t totalIdx = 0;
    auto *meta = reinterpret_cast<uint32_t *>(scene + kTileMetaOff);
    for (uint32_t t = 0; t < sc.tileRows * kTilesX; ++t) {
      sc.tileCursor[t] = totalIdx;
      meta[t * 2u + 0u] = kTileIdxOff + totalIdx * 4u;
      meta[t * 2u + 1u] = sc.tileCounts[t];
      totalIdx += sc.tileCounts[t];
    }
    if (totalIdx == 0u || totalIdx > kMaxTileIndices)
      return false;

    auto *idxOut = reinterpret_cast<uint32_t *>(scene + kTileIdxOff);
    for (size_t i = 0; i < prims.size(); ++i) {
      const auto &bb = bboxes[i];
      if (bb.tx0 > bb.tx1) continue;
      for (uint32_t ty = bb.ty0; ty <= bb.ty1; ++ty)
        for (uint32_t tx = bb.tx0; tx <= bb.tx1; ++tx)
          idxOut[sc.tileCursor[ty * kTilesX + tx]++] = static_cast<uint32_t>(i);
    }

    if (!cluts.empty())
      memcpy(scene + kClutPoolOff, cluts.data(), cluts.size() * 1024u);
    if (!prims.empty())
      memcpy(scene + kPrimsOff, prims.data(), prims.size() * sizeof(GpuPrim));
    return true;
  }

  void emitRasterDispatch(Pm4Builder &pm4, uint8_t *scene, uint32_t fbp, uint32_t fbw,
                          uint32_t fpsm, uint32_t zbp, uint32_t tileRows) const {
    const uint64_t rasterAddr = reinterpret_cast<uint64_t>(rasterShaderMem_);
    uint32_t rPgm[2] = {static_cast<uint32_t>(rasterAddr >> 8),
                        static_cast<uint32_t>(rasterAddr >> 40)};
    pm4.setShRegCompute(0x20Cu, rPgm, 2);
    uint32_t rRsrc[2] = {
        (kGsRasterVgprBlocks << 0) | (kGsRasterSgprBlocks << 6),
        (16u << 1) | (1u << 7) | (1u << 8) | (1u << 11),
    };
    pm4.setShRegCompute(0x212u, rRsrc, 2);
    pm4.setShRegCompute1(0x215u, 0u);
    uint32_t threads[3] = {8u, 8u, 1u};
    pm4.setShRegCompute(0x207u, threads, 3);

    uint32_t rUser[16];
    makeBufferVSharp(rUser + 0, reinterpret_cast<uint64_t>(vramPtr_), kVramSize);
    makeBufferVSharp(rUser + 4, reinterpret_cast<uint64_t>(lutsPtr_), kLutsSize);
    makeBufferVSharp(rUser + 8, reinterpret_cast<uint64_t>(scene), kSceneSlotSize);
    rUser[12] = (fbp & 0x1FFu) | ((fbw & 0x3Fu) << 9) |
                (encodeFpsm(fpsm) << 16);
    rUser[13] = zbp | (fbw << 16);
    rUser[14] = kPrimsOff;
    rUser[15] = kClutPoolOff;
    pm4.setShRegCompute(0x240u, rUser, 16);
    pm4.dispatchDirect(kTilesX, tileRows, 1u);
  }

  void flushWorkerLoop() {
    while (true) {
      FlushJob job;
      {
        std::unique_lock<std::mutex> flock(flushMutex_);
        flushCv_.wait(flock, [&] { return flushStop_ || !flushQueue_.empty(); });
        if (flushStop_ && flushQueue_.empty())
          return;
        job = std::move(flushQueue_.front());
        flushQueue_.pop_front();
        flushCv_.notify_all();
      }
      const uint64_t tb0 = sceKernelGetProcessTime();
      const bool ok = binScene(job.scene, job.prims, job.cluts, flushScratch_);
      g_perfBinUs.fetch_add(sceKernelGetProcessTime() - tb0, std::memory_order_relaxed);
      g_perfPrims.fetch_add(job.prims.size(), std::memory_order_relaxed);
      g_perfFlushes.fetch_add(1u, std::memory_order_relaxed);
      Pm4Builder pm4{job.dcb, 0};
      if (ok) {
        pm4.computeBarrier();
        emitRasterDispatch(pm4, job.scene, job.fbp, job.fbw, job.fpsm, job.zbp, flushScratch_.tileRows);
        pm4.computeBarrier();
      }
      {
        std::unique_lock<std::mutex> slock(submitMutex_);
        submitCv_.wait(slock, [&] { return completedSubmitOrder_ == job.order; });
        if (ok) {
          void *dcbAddrs[1] = {job.dcb};
          uint32_t dcbSizes[1] = {pm4.count * 4u};
          sceGnmFlushGarlic();
          sceGnmSubmitCommandBuffers(1, dcbAddrs, dcbSizes, nullptr, nullptr);
          sceGnmSubmitDone();
        }
        ++completedSubmitOrder_;
        slock.unlock();
        submitCv_.notify_all();
      }
      job.prims.clear();
      job.cluts.clear();
      {
        std::lock_guard<std::mutex> flock(flushMutex_);
        if (flushFreePool_.size() < 4u)
          flushFreePool_.push_back(std::move(job));
      }
    }
  }

  void waitPendingSubmitsLocked() {
    const uint64_t target = nextSubmitOrder_;
    std::unique_lock<std::mutex> slock(submitMutex_);
    submitCv_.wait(slock, [&] { return completedSubmitOrder_ == target; });
  }

  void flushRasterOnlyLocked(bool sync = false) {
    if (!initialized_ || prims_.empty())
      return;
    FlushJob job;
    {
      std::unique_lock<std::mutex> flock(flushMutex_);
      flushCv_.wait(flock, [&] { return flushQueue_.size() < 3u; });
      if (!flushFreePool_.empty()) {
        job = std::move(flushFreePool_.back());
        flushFreePool_.pop_back();
      }
    }
    job.prims.clear();
    job.prims.swap(prims_);
    job.cluts.clear();
    job.cluts.swap(clutPool_);
    lastClutGen_ = 0;
    clutCacheCount_ = 0;
    job.scene = sceneSlot_[(sceneCursor_++) % kSceneSlots];
    job.dcb = dcbSlot_[(dcbCursor_++) % kDcbSlots];
    job.fbp = lastFbp_;
    job.fbw = lastFbw_;
    job.fpsm = lastFpsm_;
    job.zbp = lastZbp_;
    job.order = nextSubmitOrder_++;
    {
      std::lock_guard<std::mutex> flock(flushMutex_);
      flushQueue_.push_back(std::move(job));
    }
    flushCv_.notify_all();
    if (sync)
      waitPendingSubmitsLocked();
  }

public:
  ~GSPs4GnmBackend() override {
    {
      std::lock_guard<std::mutex> flock(flushMutex_);
      flushStop_ = true;
    }
    flushCv_.notify_all();
    if (flushThread_.joinable())
      flushThread_.join();
    if (g_activeGnmBackend == this)
      g_activeGnmBackend = nullptr;
    if (handle_ >= 0)
      sceVideoOutClose(handle_);
    if (mapping_)
      sceKernelMunmap(mapping_, kTotalBytes);
    if (dmemOffset_ >= 0)
      sceKernelReleaseDirectMemory(dmemOffset_, kTotalBytes);
  }

  void Initialize(uint8_t *vram, uint32_t vramSize) override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!openHardwareLocked())
      return;
    if (vram && vramSize > 0u) {
      memcpy(vramPtr_, vram, std::min<size_t>(vramSize, kVramSize));
    }
    g_activeGnmBackend = this;
  }

  void Reset() override {
    std::lock_guard<std::mutex> lock(mutex_);
    waitPendingSubmitsLocked();
    prims_.clear();
    clutPool_.clear();
    lastClutGen_ = 0;
    clutCacheCount_ = 0;
    lastClutKey_ = 0;
    clutCbp_[0] = 0xFFFFFFFFu;
    clutCbp_[1] = 0xFFFFFFFFu;
    xferActive_ = false;
    xferX_ = xferY_ = xferCopied_ = 0u;
    if (initialized_ && lutsPtr_) {
      memset(lutsPtr_ + 0x220000u, 0, kGameW * kRasterH * 4u);
    }
  }

  void LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut) override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!initialized_)
      return;
    const bool fourBit = (tex0.psm == GS_PSM_T4 || tex0.psm == GS_PSM_T4HL || tex0.psm == GS_PSM_T4HH);
    const bool eightBit = (tex0.psm == GS_PSM_T8 || tex0.psm == GS_PSM_T8H);
    if (!fourBit && !eightBit)
      return;
    switch (tex0.cld) {
    case 0u:
    case 6u:
    case 7u:
      return;
    case 1u:
      break;
    case 2u:
      clutCbp_[0] = tex0.cbp;
      break;
    case 3u:
      clutCbp_[1] = tex0.cbp;
      break;
    case 4u:
      if (clutCbp_[0] == tex0.cbp)
        return;
      clutCbp_[0] = tex0.cbp;
      break;
    case 5u:
      if (clutCbp_[1] == tex0.cbp)
        return;
      clutCbp_[1] = tex0.cbp;
      break;
    default:
      return;
    }
    const bool sixteenBit = (tex0.cpsm == GS_PSM_CT16 || tex0.cpsm == GS_PSM_CT16S);
    const bool thirtyTwoBit = (tex0.cpsm == GS_PSM_CT32 || tex0.cpsm == GS_PSM_CT24);
    if (!sixteenBit && !thirtyTwoBit)
      return;

    const uint32_t entryCount = fourBit ? 16u : 256u;
    const uint32_t csaMask = sixteenBit ? 0x1Fu : 0x0Fu;
    const uint32_t destinationBase = (static_cast<uint32_t>(tex0.csa) & csaMask) << 4u;
    const bool loadCsm1Suffix = (tex0.csm == 0u && thirtyTwoBit && !fourBit);
    const uint32_t firstEntry = loadCsm1Suffix ? destinationBase : 0u;

    for (uint32_t entry = firstEntry; entry < entryCount; ++entry) {
      uint32_t sx = 0u, sy = 0u, sw = 1u;
      if (tex0.csm == 0u) {
        const uint32_t si = (entry & 0xE7u) | ((entry & 0x08u) << 1u) | ((entry & 0x10u) >> 1u);
        sx = si & 0x0Fu;
        sy = si >> 4u;
      } else {
        sw = texclut.cbw ? static_cast<uint32_t>(texclut.cbw) : 1u;
        sx = (static_cast<uint32_t>(texclut.cou) << 4u) + entry;
        sy = static_cast<uint32_t>(texclut.cov);
      }
      uint32_t raw = 0u;
      if (tex0.cpsm == GS_PSM_CT32)
        raw = GSMem::ReadCT32(vramPtr_, tex0.cbp, sw, sx, sy);
      else if (tex0.cpsm == GS_PSM_CT24)
        raw = GSMem::ReadCT24(vramPtr_, tex0.cbp, sw, sx, sy);
      else if (tex0.cpsm == GS_PSM_CT16)
        raw = GSMem::ReadCT16(vramPtr_, tex0.cbp, sw, sx, sy);
      else
        raw = GSMem::ReadCT16S(vramPtr_, tex0.cbp, sw, sx, sy);

      const uint32_t dst = (loadCsm1Suffix ? entry : destinationBase + entry) & (sixteenBit ? 0x1FFu : 0x0FFu);
      if (sixteenBit) {
        clutRam_[dst] = static_cast<uint16_t>(raw);
      } else {
        clutRam_[dst] = static_cast<uint16_t>(raw & 0xFFFFu);
        clutRam_[dst + 256u] = static_cast<uint16_t>(raw >> 16u);
      }
    }
    ++clutGen_;
  }

  void BeginTransfer(const GSTransferCommand &cmd) override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!initialized_)
      return;
    if (!prims_.empty() && cmd.direction == 2u)
      flushRasterOnlyLocked(true);
    else if (cmd.direction == 2u)
      waitPendingSubmitsLocked();
    xfer_ = cmd;
    xferX_ = 0u;
    xferY_ = 0u;
    xferCopied_ = 0u;
    xferActive_ = (cmd.direction == 0u && cmd.trxreg.rrw > 0u && cmd.trxreg.rrh > 0u);
    if (cmd.direction == 2u && cmd.trxreg.rrw > 0u && cmd.trxreg.rrh > 0u) {
      const uint32_t sbw = cmd.bitbltbuf.sbw ? cmd.bitbltbuf.sbw : 1u;
      const uint32_t dbw = cmd.bitbltbuf.dbw ? cmd.bitbltbuf.dbw : 1u;
      for (uint32_t y = 0; y < cmd.trxreg.rrh; ++y) {
        for (uint32_t x = 0; x < cmd.trxreg.rrw; ++x) {
          uint32_t v = readVramPixel(vramPtr_, cmd.bitbltbuf.spsm, cmd.bitbltbuf.sbp, sbw,
                                     cmd.trxpos.ssax + x, cmd.trxpos.ssay + y);
          writeVramPixel(vramPtr_, cmd.bitbltbuf.dpsm, cmd.bitbltbuf.dbp, dbw,
                         cmd.trxpos.dsax + x, cmd.trxpos.dsay + y, v);
        }
      }
    }
  }

  void UploadImage(const uint8_t *data, uint32_t sizeBytes) override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!initialized_ || !xferActive_ || !data || !sizeBytes)
      return;
    const uint32_t psm = xfer_.bitbltbuf.dpsm & 0x3Fu;
    const uint32_t bp = xfer_.bitbltbuf.dbp;
    const uint32_t bw = xfer_.bitbltbuf.dbw ? xfer_.bitbltbuf.dbw : 1u;
    const uint32_t w = xfer_.trxreg.rrw;
    const uint32_t h = xfer_.trxreg.rrh;
    const uint32_t dx = xfer_.trxpos.dsax;
    const uint32_t dy = xfer_.trxpos.dsay;

    auto advance = [&]() {
      ++xferCopied_;
      if (++xferX_ >= w) {
        xferX_ = 0u;
        if (++xferY_ >= h)
          xferActive_ = false;
      }
    };

    if (psm == GS_PSM_CT32) {
      for (uint32_t off = 0; off + 4u <= sizeBytes && xferActive_; off += 4u) {
        uint32_t v = 0;
        memcpy(&v, data + off, 4u);
        GSMem::WriteCT32(vramPtr_, bp, bw, dx + xferX_, dy + xferY_, v);
        advance();
      }
    } else if (psm == GS_PSM_CT24) {
      for (uint32_t off = 0; off + 3u <= sizeBytes && xferActive_; off += 3u) {
        uint32_t v = uint32_t(data[off]) | (uint32_t(data[off + 1]) << 8) |
                     (uint32_t(data[off + 2]) << 16);
        GSMem::WriteCT24(vramPtr_, bp, bw, dx + xferX_, dy + xferY_, v);
        advance();
      }
    } else if (psm == GS_PSM_CT16 || psm == GS_PSM_CT16S) {
      for (uint32_t off = 0; off + 2u <= sizeBytes && xferActive_; off += 2u) {
        uint16_t v = 0;
        memcpy(&v, data + off, 2u);
        if (psm == GS_PSM_CT16)
          GSMem::WriteCT16(vramPtr_, bp, bw, dx + xferX_, dy + xferY_, v);
        else
          GSMem::WriteCT16S(vramPtr_, bp, bw, dx + xferX_, dy + xferY_, v);
        advance();
      }
    } else if (psm == GS_PSM_T8 || psm == GS_PSM_T8H) {
      for (uint32_t off = 0; off < sizeBytes && xferActive_; ++off) {
        if (psm == GS_PSM_T8)
          GSMem::WriteP8(vramPtr_, bp, bw, dx + xferX_, dy + xferY_, data[off]);
        else
          GSMem::WriteP8H(vramPtr_, bp, bw, dx + xferX_, dy + xferY_, data[off]);
        advance();
      }
    } else if (psm == GS_PSM_T4 || psm == GS_PSM_T4HL || psm == GS_PSM_T4HH) {
      for (uint32_t off = 0; off < sizeBytes && xferActive_; ++off) {
        uint8_t b = data[off];
        for (uint32_t n = 0; n < 2u && xferActive_; ++n) {
          uint32_t nib = n ? (b >> 4) : (b & 0xFu);
          if (psm == GS_PSM_T4)
            GSMem::WriteP4(vramPtr_, bp, bw, dx + xferX_, dy + xferY_, nib);
          else if (psm == GS_PSM_T4HL)
            GSMem::WriteP4HL(vramPtr_, bp, bw, dx + xferX_, dy + xferY_, nib);
          else
            GSMem::WriteP4HH(vramPtr_, bp, bw, dx + xferX_, dy + xferY_, nib);
          advance();
        }
      }
    }
  }

  void prepareRasterTargetLocked(const GSContext &ctx) {
    const uint32_t fbw = ctx.frame.fbw ? ctx.frame.fbw : 10u;
    if (!prims_.empty() &&
        (ctx.frame.fbp != lastFbp_ || fbw != lastFbw_ || ctx.frame.psm != lastFpsm_ ||
         ctx.zbuf.zbp != lastZbp_ || prims_.size() >= kMaxPrims))
      flushRasterOnlyLocked();
    lastFbp_ = ctx.frame.fbp;
    lastFbw_ = fbw;
    lastFpsm_ = ctx.frame.psm;
    lastZbp_ = ctx.zbuf.zbp;
  }

  bool ClearFramebuffer(const GSContext &ctx, uint32_t rgba) override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!initialized_)
      return false;
    prepareRasterTargetLocked(ctx);
    GpuPrim gp{};
    gp.fx0 = static_cast<float>(ctx.scissor.x0);
    gp.fy0 = static_cast<float>(ctx.scissor.y0);
    gp.fx1 = static_cast<float>(std::min<uint32_t>(kGameW, ctx.scissor.x1 + 1u));
    gp.fy1 = static_cast<float>(std::min<uint32_t>(kRasterH, ctx.scissor.y1 + 1u));
    gp.rgba1 = rgba;
    gp.fogAndFlags = 1u << 24;
    gp.clutAndPsm = 1u << 30;
    gp.testReg = 1u << 19;
    gp.sc0 = std::min<uint32_t>(kGameW - 1u, ctx.scissor.x0) |
             (std::min<uint32_t>(kRasterH - 1u, ctx.scissor.y0) << 16);
    gp.sc1 = std::min<uint32_t>(kGameW - 1u, ctx.scissor.x1) |
             (std::min<uint32_t>(kRasterH - 1u, ctx.scissor.y1) << 16);
    gp.fbmsk = ctx.frame.fbmsk;
    prims_.push_back(gp);
    return true;
  }

  void Submit(const GSPrimitiveBatch &b) override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!initialized_)
      return;
    const auto &st = b.state;
    const auto &ctx = st.context;
    const uint32_t type = st.prim.type;
    uint32_t primKind = 0u;
    if (type == GS_PRIM_SPRITE) {
      primKind = 1u;
      if (b.vertexCount < 2u) return;
    } else if (type == GS_PRIM_LINE || type == GS_PRIM_LINESTRIP) {
      primKind = 2u;
      if (b.vertexCount < 2u) return;
    } else if (type == GS_PRIM_POINT) {
      primKind = 3u;
      if (b.vertexCount < 1u) return;
    } else {
      if (b.vertexCount < 3u) return;
    }

    const uint32_t scx0 = std::min<uint32_t>(kGameW - 1u, ctx.scissor.x0);
    const uint32_t scx1 = std::min<uint32_t>(kGameW - 1u, ctx.scissor.x1);
    const uint32_t scy0 = std::min<uint32_t>(kRasterH - 1u, ctx.scissor.y0);
    const uint32_t scy1 = std::min<uint32_t>(kRasterH - 1u, ctx.scissor.y1);
    if (scx0 > scx1 || scy0 > scy1)
      return;

    const auto &v0 = b.vertices[0];
    const auto &v1 = (primKind == 3u) ? b.vertices[0] : b.vertices[1];
    const auto &v2 = (primKind == 0u) ? b.vertices[2] : v1;

    const float ofx = static_cast<float>(ctx.xyoffset.ofx >> 4);
    const float ofy = static_cast<float>(ctx.xyoffset.ofy >> 4);
    const float fScx0 = static_cast<float>(scx0);
    const float fScx1 = static_cast<float>(scx1);
    const float fScy0 = static_cast<float>(scy0);
    const float fScy1 = static_cast<float>(scy1);

    float fx0, fy0, fz0 = 0.0f, fx1, fy1, fz1 = 0.0f, fx2 = 0.0f, fy2 = 0.0f, fz2 = 0.0f;
    float invDen = 0.0f;
    bool flipX = false, flipY = false;
    if (primKind == 1u) {
      const float x0 = v0.x - ofx;
      const float y0 = v0.y - ofy;
      const float x1 = v1.x - ofx;
      const float y1 = v1.y - ofy;
      flipX = (x0 > x1);
      flipY = (y0 > y1);
      fx0 = flipX ? x1 : x0;
      fx1 = flipX ? x0 : x1;
      fy0 = flipY ? y1 : y0;
      fy1 = flipY ? y0 : y1;
      if (fx1 < fScx0 || fx0 > fScx1 || fy1 < fScy0 || fy0 > fScy1)
        return;
      fz1 = static_cast<float>(v1.z);
    } else if (primKind == 0u) {
      fx0 = v0.x - ofx;
      fy0 = v0.y - ofy;
      fx1 = v1.x - ofx;
      fy1 = v1.y - ofy;
      fx2 = v2.x - ofx;
      fy2 = v2.y - ofy;
      const float minX = std::min({fx0, fx1, fx2});
      const float maxX = std::max({fx0, fx1, fx2});
      const float minY = std::min({fy0, fy1, fy2});
      const float maxY = std::max({fy0, fy1, fy2});
      if (maxX < fScx0 || minX > fScx1 || maxY < fScy0 || minY > fScy1)
        return;
      const float denom =
          (fy1 - fy2) * (fx0 - fx2) + (fx2 - fx1) * (fy0 - fy2);
      if (std::fabs(denom) < 1.0e-6f)
        return;
      invDen = 1.0f / denom;
      fz0 = static_cast<float>(v0.z);
      fz1 = static_cast<float>(v1.z);
      fz2 = static_cast<float>(v2.z);
    } else {
      fx0 = v0.x - ofx;
      fy0 = v0.y - ofy;
      fz0 = static_cast<float>(v0.z);
      fx1 = v1.x - ofx;
      fy1 = v1.y - ofy;
      fz1 = static_cast<float>(v1.z);
    }

    prepareRasterTargetLocked(ctx);

    GpuPrim &gp = prims_.emplace_back();
    gp.fx0 = fx0; gp.fy0 = fy0; gp.fz0 = fz0;
    gp.fx1 = fx1; gp.fy1 = fy1; gp.fz1 = fz1;
    gp.fx2 = fx2; gp.fy2 = fy2; gp.fz2 = fz2;
    gp.invDen = invDen;

    const bool fst = st.prim.fst;
    auto texCoordU = [fst](const GSVertex &v) -> float {
      return fst ? (static_cast<float>(v.u) * (1.0f / 16.0f)) : v.s;
    };
    auto texCoordV = [fst](const GSVertex &v) -> float {
      return fst ? (static_cast<float>(v.v) * (1.0f / 16.0f)) : v.t;
    };

    if (primKind == 1u) {
      gp.s0 = flipX ? texCoordU(v1) : texCoordU(v0);
      gp.s1 = flipX ? texCoordU(v0) : texCoordU(v1);
      gp.t0 = flipY ? texCoordV(v1) : texCoordV(v0);
      gp.t1 = flipY ? texCoordV(v0) : texCoordV(v1);
      gp.q0 = v0.q; gp.q1 = v1.q;
      gp.s2 = 0.0f; gp.t2 = 0.0f; gp.q2 = 0.0f;
    } else if (primKind == 0u) {
      gp.s0 = texCoordU(v0); gp.t0 = texCoordV(v0); gp.q0 = v0.q;
      gp.s1 = texCoordU(v1); gp.t1 = texCoordV(v1); gp.q1 = v1.q;
      gp.s2 = texCoordU(v2); gp.t2 = texCoordV(v2); gp.q2 = v2.q;
    } else {
      gp.s0 = texCoordU(v0); gp.t0 = texCoordV(v0); gp.q0 = v0.q;
      gp.s1 = texCoordU(v1); gp.t1 = texCoordV(v1); gp.q1 = v1.q;
      gp.s2 = 0.0f; gp.t2 = 0.0f; gp.q2 = 0.0f;
    }

    auto packRgba = [](const GSVertex &v) -> uint32_t {
      return uint32_t(v.r) | (uint32_t(v.g) << 8) | (uint32_t(v.b) << 16) |
             (uint32_t(v.a) << 24);
    };
    gp.rgba0 = packRgba(v0);
    gp.rgba1 = packRgba(v1);
    gp.rgba2 = packRgba(v2);

    uint32_t flags = 0u;
    if (primKind == 1u) flags |= 1u;
    if (st.prim.tme) flags |= 2u;
    if (st.prim.iip) flags |= 4u;
    if (st.prim.abe) flags |= 8u;
    if (st.prim.fge) flags |= 16u;
    if (st.linearFilter) flags |= 32u;
    if (fst) flags |= 64u;
    if (st.pabe) flags |= 128u;
    gp.fogAndFlags = uint32_t(v0.fog) | (uint32_t(v1.fog) << 8) |
                     (uint32_t(v2.fog) << 16) | (flags << 24);

    uint32_t clutIdx = 0u;
    const uint32_t fbaBit = (ctx.fba & 1ull) ? 1u : 0u;
    gp.texInfo = fbaBit << 31;
    uint32_t tpsm = 0u;
    const uint32_t wms = static_cast<uint32_t>(ctx.clamp & 3ull);
    const uint32_t wmt = static_cast<uint32_t>((ctx.clamp >> 2) & 3ull);
    if (st.prim.tme) {
      const auto &tex = ctx.tex0;
      tpsm = tex.psm & 0x3Fu;
      const uint32_t twLog = st.textureWidth > 1u
          ? std::min<uint32_t>(10u, 32u - static_cast<uint32_t>(__builtin_clz(st.textureWidth - 1u)))
          : 0u;
      const uint32_t thLog = st.textureHeight > 1u
          ? std::min<uint32_t>(10u, 32u - static_cast<uint32_t>(__builtin_clz(st.textureHeight - 1u)))
          : 0u;
      gp.texInfo = (tex.tbp0 & 0x3FFFu) | ((tex.tbw & 0x3Fu) << 14) |
                   (twLog << 20) | (thLog << 24) | ((tex.tcc & 1u) << 28) |
                   ((tex.tfx & 3u) << 29) | (fbaBit << 31);

      const bool isPaletted = (tpsm == GS_PSM_T8 || tpsm == GS_PSM_T4 ||
                               tpsm == GS_PSM_T8H || tpsm == GS_PSM_T4HL ||
                               tpsm == GS_PSM_T4HH);
      if (isPaletted) {
        const uint64_t clutKey = uint64_t(tex.cpsm) | (uint64_t(tex.csa) << 8) |
                                 (uint64_t(tex.psm) << 16) | (uint64_t(tex.csm) << 23) |
                                 (uint64_t(st.texa.ta0) << 24) |
                                 (uint64_t(st.texa.ta1) << 32) |
                                 (uint64_t(st.texa.aem ? 1u : 0u) << 40);
        if (clutGen_ != clutCacheGen_) {
          clutCacheCount_ = 0;
          clutCacheGen_ = clutGen_;
        }
        bool found = false;
        if (!clutPool_.empty() && clutGen_ == lastClutGen_ && clutKey == lastClutKey_) {
          clutIdx = static_cast<uint32_t>((clutPool_.size() - 1u) * 256u);
          found = true;
        } else {
          for (uint32_t ci = 0; ci < clutCacheCount_; ++ci) {
            if (clutCache_[ci].key == clutKey) {
              clutIdx = clutCache_[ci].idx;
              found = true;
              break;
            }
          }
        }
        if (!found) {
          if (clutPool_.size() < kMaxCluts) {
            clutPool_.emplace_back();
            auto &dst = clutPool_.back();
            const bool sixteenBit = (tex.cpsm == GS_PSM_CT16 || tex.cpsm == GS_PSM_CT16S);
            const uint32_t csaMask = sixteenBit ? 0x1Fu : 0x0Fu;
            const uint32_t clutBase = (static_cast<uint32_t>(tex.csa) & csaMask) << 4u;
            const bool eightBit = (tpsm == GS_PSM_T8 || tpsm == GS_PSM_T8H);
            const bool fourBit = !eightBit;
            const uint32_t nEntries = fourBit ? 16u : 256u;
            for (uint32_t i = 0; i < nEntries; ++i) {
              uint32_t ci = (clutBase + i) & (sixteenBit ? 0x1FFu : 0x0FFu);
              if (!sixteenBit && tex.csm == 0u && eightBit) {
                const uint32_t blk = std::min((i & 0xF0u) + clutBase, 240u);
                ci = blk + (i & 0x0Fu);
              }
              if (sixteenBit) {
                dst[i] = readRgba16(clutRam_[ci], st.texa.ta0, st.texa.ta1, st.texa.aem);
              } else {
                uint32_t c = uint32_t(clutRam_[ci]) | (uint32_t(clutRam_[ci + 256u]) << 16u);
                if (tex.cpsm == GS_PSM_CT24) {
                  uint32_t a = (st.texa.aem && (c & 0xFFFFFFu) == 0u) ? 0u : st.texa.ta0;
                  c = (c & 0xFFFFFFu) | (a << 24);
                }
                dst[i] = c;
              }
            }
            lastClutGen_ = clutGen_;
            lastClutKey_ = clutKey;
            clutIdx = static_cast<uint32_t>((clutPool_.size() - 1u) * 256u);
            if (clutCacheCount_ < 16u)
              clutCache_[clutCacheCount_++] = {clutKey, clutIdx};
          } else {
            clutIdx = static_cast<uint32_t>((clutPool_.size() - 1u) * 256u);
          }
        }
      }
    }
    gp.clutAndPsm = (clutIdx & 0xFFFFFu) | (tpsm << 20) | (wms << 26) |
                    (wmt << 28) | (primKind << 30);

    const uint32_t zmsk = ctx.zbuf.zmask ? 1u : 0u;
    const uint32_t depthFormat = encodeFpsm(ctx.zbuf.psm & 0x0fu);
    gp.testReg = static_cast<uint32_t>(ctx.test & 0x7FFFFull) | (zmsk << 19) | (depthFormat << 20);
    gp.alphaReg = static_cast<uint32_t>(ctx.alpha & 0xFFull) |
                  static_cast<uint32_t>((ctx.alpha >> 24) & 0xFF00u) |
                  (uint32_t(st.texa.ta0) << 16) | (uint32_t(st.texa.ta1) << 24);
    gp.fogCol = uint32_t(st.fogR) | (uint32_t(st.fogG) << 8) |
                (uint32_t(st.fogB) << 16) | ((st.texa.aem ? 1u : 0u) << 24);

    gp.sc0 = scx0 | (scy0 << 16);
    gp.sc1 = scx1 | (scy1 << 16);
    gp.fbmsk = ctx.frame.fbmsk;

    const uint32_t minU = static_cast<uint32_t>((ctx.clamp >> 4) & 0x3FFull);
    const uint32_t maxU = static_cast<uint32_t>((ctx.clamp >> 14) & 0x3FFull);
    const uint32_t minV = static_cast<uint32_t>((ctx.clamp >> 24) & 0x3FFull);
    const uint32_t maxV = static_cast<uint32_t>((ctx.clamp >> 34) & 0x3FFull);
    gp.clampReg = std::min(minU, 255u) | (std::min(maxU, 255u) << 8) |
                  (std::min(minV, 255u) << 16) | (std::min(maxV, 255u) << 24);
  }

  void Flush() override {}

  void TextureFlush() override {
    // Textures are read directly from live VRAM on GPU; no CPU page cache to invalidate.
  }

  void Sync(GSSyncReason reason) override {
    if (reason == GSSyncReason::Reset) {
      std::lock_guard<std::mutex> lock(mutex_);
      flushRasterOnlyLocked(true);
      waitPendingSubmitsLocked();
    }
  }

  static void getGlyph5x7(char c, uint8_t out[7]) {
    static const struct { char ch; uint8_t rows[7]; } kFont[] = {
      {'A', {0x0E,0x11,0x11,0x1F,0x11,0x11,0x11}},
      {'B', {0x1E,0x11,0x11,0x1E,0x11,0x11,0x1E}},
      {'C', {0x0E,0x11,0x10,0x10,0x10,0x11,0x0E}},
      {'D', {0x1C,0x12,0x11,0x11,0x11,0x12,0x1C}},
      {'E', {0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F}},
      {'F', {0x1F,0x10,0x10,0x1E,0x10,0x10,0x10}},
      {'G', {0x0E,0x11,0x10,0x17,0x11,0x11,0x0F}},
      {'H', {0x11,0x11,0x11,0x1F,0x11,0x11,0x11}},
      {'I', {0x0E,0x04,0x04,0x04,0x04,0x04,0x0E}},
      {'L', {0x10,0x10,0x10,0x10,0x10,0x10,0x1F}},
      {'M', {0x11,0x1B,0x15,0x15,0x11,0x11,0x11}},
      {'N', {0x11,0x19,0x15,0x13,0x11,0x11,0x11}},
      {'O', {0x0E,0x11,0x11,0x11,0x11,0x11,0x0E}},
      {'P', {0x1E,0x11,0x11,0x1E,0x10,0x10,0x10}},
      {'R', {0x1E,0x11,0x11,0x1E,0x14,0x12,0x11}},
      {'S', {0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E}},
      {'T', {0x1F,0x04,0x04,0x04,0x04,0x04,0x04}},
      {'U', {0x11,0x11,0x11,0x11,0x11,0x11,0x0E}},
      {'V', {0x11,0x11,0x11,0x11,0x11,0x0A,0x04}},
      {'X', {0x11,0x11,0x0A,0x04,0x0A,0x11,0x11}},
      {'3', {0x0E,0x11,0x01,0x06,0x01,0x11,0x0E}},
      {':', {0x00,0x04,0x04,0x00,0x04,0x04,0x00}},
      {'/', {0x01,0x02,0x02,0x04,0x08,0x08,0x10}},
      {'+', {0x00,0x04,0x04,0x1F,0x04,0x04,0x00}},
      {'>', {0x10,0x08,0x04,0x02,0x04,0x08,0x10}},
    };
    memset(out, 0, 7);
    if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    for (const auto &g : kFont) {
      if (g.ch == c) { memcpy(out, g.rows, 7); return; }
    }
  }

  static void buildCheatMenuOverlay(std::vector<GpuPrim> &out, uint32_t ox, uint32_t oy) {
    out.clear();
    const uint32_t sc0 = (ox & 0xFFFFu) | ((oy & 0xFFFFu) << 16);
    const uint32_t sc1 = std::min(ox + 639u, 639u) | (std::min(oy + 447u, 447u) << 16);
    auto pushRect = [&](float x, float y, float w, float h, uint32_t rgba, bool blend) {
      GpuPrim &gp = out.emplace_back();
      gp.fx0 = x + static_cast<float>(ox);
      gp.fy0 = y + static_cast<float>(oy);
      gp.fx1 = x + w + static_cast<float>(ox);
      gp.fy1 = y + h + static_cast<float>(oy);
      gp.rgba0 = rgba;
      gp.rgba1 = rgba;
      gp.rgba2 = rgba;
      gp.fogAndFlags = (1u | (blend ? 8u : 0u)) << 24;
      gp.clutAndPsm = (1u << 30);
      gp.testReg = (1u << 19);
      gp.alphaReg = 0x00000044u;
      gp.sc0 = sc0;
      gp.sc1 = sc1;
      gp.fbmsk = 0u;
    };
    auto drawText = [&](float x, float y, float scale, uint32_t rgba, const char *s) {
      float cx = x;
      for (; *s; ++s, cx += 6.0f * scale) {
        if (*s == ' ') continue;
        uint8_t rows[7];
        getGlyph5x7(*s, rows);
        for (int r = 0; r < 7; ++r) {
          uint8_t bits = rows[r];
          if (!bits) continue;
          int col = 0;
          while (col < 5) {
            if (!(bits & (1u << (4 - col)))) { ++col; continue; }
            int start = col;
            while (col < 5 && (bits & (1u << (4 - col)))) ++col;
            pushRect(cx + start * scale, y + r * scale,
                     (col - start) * scale, scale, rgba, false);
          }
        }
      }
    };

    const float px = 148.0f, py = 132.0f, pw = 344.0f, ph = 180.0f;
    const uint32_t colBg     = 0x80241008u; // dark navy, opaque (clean on static screens)
    const uint32_t colBorder = 0x80FFE040u; // bright cyan
    const uint32_t colHi     = 0x80703814u; // selection highlight
    const uint32_t colTitle  = 0x8040E8FFu; // gold/yellow
    const uint32_t colText   = 0x80FFFFFFu; // white
    const uint32_t colDim    = 0x80C0C0C0u; // light gray
    const uint32_t colOn     = 0x8060FF60u; // green
    const uint32_t colOff    = 0x806060FFu; // red

    // Panel background + 2px border + title divider
    pushRect(px, py, pw, ph, colBg, false);
    pushRect(px, py, pw, 2.0f, colBorder, false);
    pushRect(px, py + ph - 2.0f, pw, 2.0f, colBorder, false);
    pushRect(px, py, 2.0f, ph, colBorder, false);
    pushRect(px + pw - 2.0f, py, 2.0f, ph, colBorder, false);
    pushRect(px + 10.0f, py + 34.0f, pw - 20.0f, 1.0f, colBorder, false);

    drawText(px + 76.0f, py + 12.0f, 2.0f, colTitle, "GRADIUS V CHEATS");

    const int cur = g_cheatMenu.cursor.load(std::memory_order_relaxed);
    const bool noHits = g_cheatMenu.noHits.load(std::memory_order_relaxed);
    const bool infLives = g_cheatMenu.infLives.load(std::memory_order_relaxed);

    const float rowY[3] = {py + 48.0f, py + 80.0f, py + 112.0f};
    if (cur >= 0 && cur < 3)
      pushRect(px + 10.0f, rowY[cur] - 5.0f, pw - 20.0f, 24.0f, colHi, false);

    drawText(px + 20.0f, rowY[0], 2.0f, cur == 0 ? colTitle : colText,
             cur == 0 ? "> NO HITS / GOD" : "  NO HITS / GOD");
    drawText(px + 276.0f, rowY[0], 2.0f, noHits ? colOn : colOff, noHits ? "ON" : "OFF");

    drawText(px + 20.0f, rowY[1], 2.0f, cur == 1 ? colTitle : colText,
             cur == 1 ? "> INF LIVES" : "  INF LIVES");
    drawText(px + 276.0f, rowY[1], 2.0f, infLives ? colOn : colOff, infLives ? "ON" : "OFF");

    drawText(px + 20.0f, rowY[2], 2.0f, cur == 2 ? colTitle : colText,
             cur == 2 ? "> CLOSE MENU" : "  CLOSE MENU");

    drawText(px + 68.0f, py + 154.0f, 1.0f, colDim, "DPAD:MOVE  X:TOGGLE  O/L3+R3:CLOSE");
  }

  PresentationFrame Present(const GSPresentationRequest &req) override {
    PresentationFrame out{};
    uint64_t myOrder = 0;
    uint32_t seq = 0;
    unsigned fbSlot = 0;
    uint8_t *scene = nullptr;
    uint8_t *overlayScene = nullptr;
    const bool cheatOpen = g_cheatMenu.open.load(std::memory_order_relaxed);
    uint32_t *dcb = nullptr;
    uint32_t *scanLut = nullptr;
    uint32_t sourceFbp = 0;
    uint32_t rasterFbw = 10u;
    uint32_t rasterFpsm = GS_PSM_CT32;
    uint32_t rasterZbp = 0;
    int videoHandle = -1;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (!initialized_)
        return out;
      myOrder = nextSubmitOrder_++;
      seq = ++flipSequence_;
      fbSlot = (seq - 1u) % kFbCount;
      scene = sceneSlot_[(sceneCursor_++) % kSceneSlots];
      if (cheatOpen)
        overlayScene = sceneSlot_[(sceneCursor_++) % kSceneSlots];
      const unsigned dcbIdx = (dcbCursor_++) % kDcbSlots;
      dcb = dcbSlot_[dcbIdx];
      scanLut = ct32ScanoutLut_[dcbIdx];
      sourceFbp = lastFbp_;
      rasterFbw = lastFbw_;
      rasterFpsm = lastFpsm_;
      rasterZbp = lastZbp_;
      videoHandle = handle_;
      presentPrims_.clear();
      presentPrims_.swap(prims_);
      presentCluts_.clear();
      presentCluts_.swap(clutPool_);
      lastClutGen_ = 0;
      clutCacheCount_ = 0;
    }

    bool hasPrims = false;
    if (!presentPrims_.empty()) {
      const uint64_t tb0 = sceKernelGetProcessTime();
      hasPrims = binScene(scene, presentPrims_, presentCluts_, presentScratch_);
      g_perfBinUs.fetch_add(sceKernelGetProcessTime() - tb0, std::memory_order_relaxed);
      g_perfPrims.fetch_add(presentPrims_.size(), std::memory_order_relaxed);
    }

    Pm4Builder pm4{dcb, 0};
    pm4.computeBarrier();
    if (hasPrims) {
      emitRasterDispatch(pm4, scene, sourceFbp, rasterFbw, rasterFpsm, rasterZbp, presentScratch_.tileRows);
      pm4.computeBarrier();
    }

    // Dispatch 2: scanout_ct32_cs (80 x 56 workgroups of 8x8)
    const uint64_t scanAddr = reinterpret_cast<uint64_t>(scanoutShaderMem_);
    uint32_t sPgm[2] = {static_cast<uint32_t>(scanAddr >> 8),
                        static_cast<uint32_t>(scanAddr >> 40)};
    pm4.setShRegCompute(0x20Cu, sPgm, 2);
    uint32_t sRsrc[2] = {
        (5u << 0) | (4u << 6),
        (16u << 1) | (1u << 7) | (1u << 8) | (1u << 11),
    };
    pm4.setShRegCompute(0x212u, sRsrc, 2);
    pm4.setShRegCompute1(0x215u, 0u);
    uint32_t threads[3] = {8u, 8u, 1u};
    pm4.setShRegCompute(0x207u, threads, 3);

    const bool en1 = (req.pmode & 1ull) != 0ull;
    const bool en2 = (req.pmode & 2ull) != 0ull;
    const bool mmod = ((req.pmode >> 5) & 1ull) != 0ull;
    const uint32_t alp = static_cast<uint32_t>((req.pmode >> 8) & 0xFFull);
    const uint64_t dispfb1 = (en2 && !en1) ? req.dispfb2 : req.dispfb1;
    uint32_t fbp = static_cast<uint32_t>(dispfb1 & 0x1FFull);
    uint32_t fbw = static_cast<uint32_t>((dispfb1 >> 9) & 0x3Full);
    uint32_t originX = static_cast<uint32_t>((dispfb1 >> 32) & 0x7FFull);
    uint32_t originY1 = static_cast<uint32_t>((dispfb1 >> 43) & 0x7FFull);
    uint32_t originY2 = originY1;
    uint32_t blendAlp = 0u;
    if (en1 && en2 && mmod && (req.dispfb2 & 0x1FFull) == fbp) {
      originY2 = static_cast<uint32_t>((req.dispfb2 >> 43) & 0x7FFull);
      blendAlp = alp;
    }
    if (!fbw) fbw = 10u;

    if (cheatOpen && overlayScene) {
      buildCheatMenuOverlay(overlayPrims_, originX, originY1);
      if (binScene(overlayScene, overlayPrims_, emptyCluts_, presentScratch_)) {
        emitRasterDispatch(pm4, overlayScene, fbp, fbw, GS_PSM_CT32, 0u, presentScratch_.tileRows);
        pm4.computeBarrier();
        // Restore scanout_ct32_cs shader state after overlay raster dispatch
        pm4.setShRegCompute(0x20Cu, sPgm, 2);
        pm4.setShRegCompute(0x212u, sRsrc, 2);
        pm4.setShRegCompute1(0x215u, 0u);
        pm4.setShRegCompute(0x207u, threads, 3);
      }
    }

    const uint64_t fbAddr =
        reinterpret_cast<uint64_t>(static_cast<uint8_t *>(mapping_) + fbSlot * kFbStride);

    // Store the scanout parameters in this DCB's private LUT slot so async GPU frames never race.
    scanLut[2048u] = fbp * 8192u;
    scanLut[2049u] = fbw;
    scanLut[2050u] = originX;
    const uint64_t display = (en2 && !en1) ? req.display2 : req.display1;
    const uint32_t dw = (display >> 32) & 0xfffu;
    const uint32_t magh = (display >> 23) & 15u;
    const uint32_t visibleWidth = dw ? (dw + 1u) / (magh + 1u) : kGameW;
    scanLut[2052u] = ((visibleWidth << 16) + 480u) / 960u;
    scanLut[2051u] = (originY1 & 0x7FFu) | ((originY2 & 0x7FFu) << 11) | (blendAlp << 22);

    uint32_t sUser[16];
    makeDisplayTSharp(sUser + 0, fbAddr, kScreenW, kScreenH);
    makeBufferVSharp(sUser + 8, reinterpret_cast<uint64_t>(vramPtr_), kVramSize);
    makeBufferVSharp(sUser + 12, reinterpret_cast<uint64_t>(scanLut), 2064u * 4u);
    pm4.setShRegCompute(0x240u, sUser, 16);
    pm4.dispatchDirect(120u, 90u, 1u);
    pm4.computeBarrier();
    pm4.prepareFlip();

    void *dcbAddrs[1] = {dcb};
    uint32_t dcbSizes[1] = {pm4.count * 4u};
    bool submitOk = false;
    {
      std::unique_lock<std::mutex> slock(submitMutex_);
      submitCv_.wait(slock, [&] { return completedSubmitOrder_ == myOrder; });
      sceGnmFlushGarlic();
      submitOk = (sceGnmSubmitAndFlipCommandBuffers(1, dcbAddrs, dcbSizes, nullptr, nullptr,
                                                    videoHandle, fbSlot, 1, seq) >= 0);
      if (submitOk)
        sceGnmSubmitDone();
      ++completedSubmitOrder_;
      slock.unlock();
      submitCv_.notify_all();
    }
    if (!submitOk)
      return out;

    // Triple-buffered pipelined flip: only wait for flip (seq - 1) so the GPU
    // can stay 1 frame ahead without quantizing 17-18ms frames down to 30 FPS.
    if (seq > 1u) {
      const uint64_t tw0 = sceKernelGetProcessTime();
      const uint32_t waitSeq = seq - 1u;
      for (unsigned i = 0; i < 15000; ++i) {
        OrbisVideoOutFlipStatus st{};
        if (sceVideoOutGetFlipStatus(videoHandle, &st) == 0 && st.flipArg >= waitSeq) {
          break;
        }
        sceKernelUsleep(200);
      }
      g_perfWfUs.fetch_add(sceKernelGetProcessTime() - tw0, std::memory_order_relaxed);
    }
    out.width = kGameW;
    out.height = kGameH;
    out.displayFbp = fbp;
    out.sourceFbp = sourceFbp;
    return out;
  }

  bool presentMovieRgba(const uint8_t *rgba, uint32_t width, uint32_t height) {
    std::unique_lock<std::mutex> lock(mutex_);
    if (!initialized_ || !rgba || !width || !height)
      return false;
    const size_t bytes = size_t(width) * size_t(height) * 4u;
    if (bytes > kMovieBufBytes)
      return false;

    const uint64_t myOrder = nextSubmitOrder_++;
    const uint32_t seq = ++flipSequence_;
    const unsigned fbSlot = (seq - 1u) % kFbCount;
    memcpy(movieBuf_, rgba, bytes);

    const unsigned dcbIdx = (dcbCursor_++) % kDcbSlots;
    uint32_t *dcb = dcbSlot_[dcbIdx];
    uint32_t *scanLut = ct32ScanoutLut_[dcbIdx];
    Pm4Builder pm4{dcb, 0};
    pm4.computeBarrier();

    const uint64_t scanAddr = reinterpret_cast<uint64_t>(scanoutRgbaShaderMem_);
    uint32_t sPgm[2] = {static_cast<uint32_t>(scanAddr >> 8),
                        static_cast<uint32_t>(scanAddr >> 40)};
    pm4.setShRegCompute(0x20Cu, sPgm, 2);
    uint32_t sRsrc[2] = {
        (5u << 0) | (4u << 6),
        (16u << 1) | (1u << 7) | (1u << 8) | (1u << 11),
    };
    pm4.setShRegCompute(0x212u, sRsrc, 2);
    pm4.setShRegCompute1(0x215u, 0u);
    uint32_t threads[3] = {8u, 8u, 1u};
    pm4.setShRegCompute(0x207u, threads, 3);

    const uint64_t fbAddr =
        reinterpret_cast<uint64_t>(static_cast<uint8_t *>(mapping_) + fbSlot * kFbStride);
    scanLut[2048u] = (width << 16u) / 960u;
    scanLut[2049u] = 0u;
    scanLut[2050u] = width;
    scanLut[2051u] = (height << 16u) / 720u;

    uint32_t sUser[16];
    makeDisplayTSharp(sUser + 0, fbAddr, kScreenW, kScreenH);
    makeBufferVSharp(sUser + 8, reinterpret_cast<uint64_t>(movieBuf_), bytes);
    makeBufferVSharp(sUser + 12, reinterpret_cast<uint64_t>(scanLut), 2064u * 4u);
    pm4.setShRegCompute(0x240u, sUser, 16);
    pm4.dispatchDirect(120u, 90u, 1u);
    pm4.computeBarrier();
    pm4.prepareFlip();

    void *dcbAddrs[1] = {dcb};
    uint32_t dcbSizes[1] = {pm4.count * 4u};
    bool submitOk = false;
    {
      std::unique_lock<std::mutex> slock(submitMutex_);
      submitCv_.wait(slock, [&] { return completedSubmitOrder_ == myOrder; });
      sceGnmFlushGarlic();
      submitOk = (sceGnmSubmitAndFlipCommandBuffers(1, dcbAddrs, dcbSizes, nullptr, nullptr,
                                                    handle_, fbSlot, 1, seq) >= 0);
      if (submitOk)
        sceGnmSubmitDone();
      ++completedSubmitOrder_;
      slock.unlock();
      submitCv_.notify_all();
    }
    if (!submitOk)
      return false;

    const int videoHandle = handle_;
    lock.unlock();

    if (seq > 1u) {
      const uint32_t waitSeq = seq - 1u;
      for (unsigned i = 0; i < 15000; ++i) {
        OrbisVideoOutFlipStatus st{};
        if (sceVideoOutGetFlipStatus(videoHandle, &st) == 0 && st.flipArg >= waitSeq)
          return true;
        sceKernelUsleep(200);
      }
    }
    return true;
  }

  uint32_t ConsumeLocalToHostBytes(uint8_t *, uint32_t) override { return 0u; }

  uint32_t ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!initialized_)
      return 0u;
    return readVramPixel(vramPtr_, psm, base, bw ? bw : 1u, x, y);
  }

  void WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value) override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!initialized_)
      return;
    writeVramPixel(vramPtr_, psm, base, bw ? bw : 1u, x, y, value);
  }

  void SnapshotVram(std::vector<uint8_t> &out) const override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!initialized_) {
      out.clear();
      return;
    }
    out.assign(vramPtr_, vramPtr_ + kVramSize);
  }

  GSTransferSnapshot GetTransferSnapshot() const override {
    std::lock_guard<std::mutex> lock(mutex_);
    GSTransferSnapshot snap{};
    snap.x = xferX_;
    snap.y = xferY_;
    snap.totalPixels = uint32_t(xfer_.trxreg.rrw) * uint32_t(xfer_.trxreg.rrh);
    snap.copiedPixels = xferCopied_;
    snap.direction = xfer_.direction;
    return snap;
  }
};
} // namespace

std::unique_ptr<GSRasterBackend> createPs4GnmBackend() {
  return std::make_unique<GSPs4GnmBackend>();
}

bool ps4GnmPresentMovieRgba(const uint8_t *rgba, uint32_t width, uint32_t height) {
  return g_activeGnmBackend ? g_activeGnmBackend->presentMovieRgba(rgba, width, height) : false;
}

void ps4GnmTakePerfStats(uint64_t &binUs, uint64_t &wfUs, uint64_t &prims, uint64_t &flushes) {
  binUs = g_perfBinUs.exchange(0, std::memory_order_relaxed);
  wfUs = g_perfWfUs.exchange(0, std::memory_order_relaxed);
  prims = g_perfPrims.exchange(0, std::memory_order_relaxed);
  flushes = g_perfFlushes.exchange(0, std::memory_order_relaxed);
}
