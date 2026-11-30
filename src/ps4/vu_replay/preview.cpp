#include "preview.h"
#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#ifdef __ORBIS__
#include <orbis/VideoOut.h>
#include <orbis/libkernel.h>
#endif

namespace {
constexpr int width = 640, height = 448;
constexpr uint32_t background = 0xff101820, ink = 0xff9ce8ff;
using Frame = std::array<uint32_t, width * height>;
Frame frame, best;
unsigned coverage, bestCoverage, sample, bestSample;

struct Point { int x, y; };
void line(Point a, Point b) {
    const int dx = std::abs(b.x - a.x), dy = -std::abs(b.y - a.y);
    const int sx = a.x < b.x ? 1 : -1, sy = a.y < b.y ? 1 : -1;
    int error = dx + dy;
    for (;;) {
        if (unsigned(a.x) < width && unsigned(a.y) < height) {
            auto &pixel = frame[a.y * width + a.x];
            if (pixel == background) ++coverage;
            pixel = ink;
        }
        if (a.x == b.x && a.y == b.y) return;
        const int twice = 2 * error;
        if (twice >= dy) { error += dy; a.x += sx; }
        if (twice <= dx) { error += dx; a.y += sy; }
    }
}

template<class T> T read(const uint8_t *p) {
    T v;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

void finish_sample() {
    if (coverage > bestCoverage) { best = frame; bestCoverage = coverage; bestSample = sample; }
}
}

void preview_begin_sample() {
    finish_sample();
    ++sample;
    coverage = 0;
    frame.fill(background);
}

void preview_packet(const uint8_t *p, uint32_t bytes) {
    while (bytes >= 16) {
        const auto tag = read<uint64_t>(p), regs = read<uint64_t>(p + 8);
        const unsigned loops = tag & 0x7fff, fmt = (tag >> 58) & 3;
        const unsigned nr = (tag >> 60) ? tag >> 60 : 16;
        const unsigned payload = fmt == 0 ? loops * nr * 16 :
                                 fmt == 1 ? ((loops * nr + 1) / 2) * 16 : loops * 16;
        if (payload > bytes - 16) return;
        const unsigned prim = (tag >> 47) & 7;
        // Stage 1 uses packed ST, RGBAQ, XYZF2. Draw the original triangle
        // edges in emission order, respecting the XYZF2 drawing kick mask.
        if ((tag & (1ull << 46)) && fmt == 0 && nr == 3 && (regs & 0xfff) == 0x412 &&
            prim >= 3 && prim <= 5) {
            Point first{}, previous{}, beforePrevious{};
            for (unsigned j = 0; j < loops; ++j) {
                const auto *xyz = p + 48 + j * 48;
                const Point v{int(read<uint32_t>(xyz) & 65535) / 16 - 2048 + width / 2,
                              int(read<uint32_t>(xyz + 4) & 65535) / 16 - 2048 + height / 2};
                if (!j) first = v;
                if (j >= 2 && (prim != 3 || j % 3 == 2) && !(read<uint32_t>(xyz + 12) & 0x8000)) {
                    const Point a = prim == 5 ? first : beforePrevious;
                    line(a, previous); line(previous, v); line(v, a);
                }
                beforePrevious = previous;
                previous = v;
            }
        }
        p += payload + 16;
        bytes -= payload + 16;
    }
}

bool preview_present(FILE *log) {
    finish_sample();
    fprintf(log, "Wireframe sample=%u covered=%u\n", bestSample, bestCoverage);
    if (!bestCoverage) return false;
#ifdef __ORBIS__
    constexpr int w = 1280, h = 720;
    constexpr size_t align = 0x200000, size = (w*h*4 + align-1) & ~(align-1);
    const int video = sceVideoOutOpen(0xff, 0, 0, nullptr);
    if (video < 0) return false;
    off_t off = 0;
    if (sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), size, align, 3, &off) < 0) return false;
    void *buffer = nullptr;
    if (sceKernelMapDirectMemory(&buffer, size, 0x33, 0, off, align) < 0) return false;
    auto pixels = static_cast<uint32_t *>(buffer);
    std::fill_n(pixels, w*h, background);
    for (int y = 0; y < height; ++y)
        std::copy_n(best.data() + y*width, width, pixels + (y+(h-height)/2)*w + (w-width)/2);
    OrbisVideoOutBufferAttribute attr{};
    sceVideoOutSetBufferAttribute(&attr, 0x80000000, 1, 0, w, h, w);
    if (sceVideoOutRegisterBuffers(video, 0, &buffer, 1, &attr) < 0 ||
        sceVideoOutSubmitFlip(video, 0, 1, 1) < 0) return false;
    bool shown = false;
    for (int i=0; i<120 && !shown; ++i) {
        OrbisVideoOutFlipStatus status{};
        shown = sceVideoOutGetFlipStatus(video, &status) == 0 && status.flipArg == 1;
        if (!shown) sceKernelUsleep(16667);
    }
    fprintf(log, "VideoOut flip acknowledged=%d\n", int(shown));
    fflush(log);
    if (shown) sceKernelUsleep(5000000);
    sceVideoOutClose(video);
    sceKernelMunmap(buffer, size);
    sceKernelReleaseDirectMemory(off, size);
    return shown;
#else
    // The red/green/blue channels in the VideoOut A8R8G8B8 surface.
    if (const char *path = std::getenv("GRADIUS_PREVIEW_PPM")) {
        FILE *f = fopen(path, "wb");
        if (!f) return false;
        fprintf(f,"P6\n%d %d\n255\n",width,height);
        for (auto v : best) { fputc(v >> 16, f); fputc(v >> 8, f); fputc(v, f); }
        if (fclose(f)) return false;
    }
    return true;
#endif
}
