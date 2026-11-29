#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { uint64_t low, high; } Reg;
static Reg r[32];
static uint64_t hi[2], lo[2];
static unsigned sa, fcr_written;
static float f[32], acc;
static unsigned char ram[32u << 20];
static unsigned stored;

static uint64_t sx32(uint32_t value) { return (uint64_t)(int64_t)(int32_t)value; }

static void store_zero(uint32_t addr, unsigned size) {
    if (addr > sizeof(ram) - size || addr % size) abort();
    memset(ram + addr, 0, size);
    stored += size;
}

static unsigned startup(void) {
#include "startup.inc"
}

#ifdef PS2RECOMP_KERNEL
extern void runtime_syscall(unsigned pc, void *registers, unsigned char *memory);
static unsigned heap_setup(void) {
#include "startup_heap.inc"
}

static uint64_t read_guest(uint32_t addr, unsigned width) {
    uint64_t value = 0;
    if (addr > sizeof(ram) - width || addr % width) abort();
    memcpy(&value, ram + addr, width);
    return value;
}

static void write_guest(uint32_t addr, unsigned width, uint64_t value) {
    if (addr > sizeof(ram) - width || addr % width) abort();
    memcpy(ram + addr, &value, width);
}

static unsigned kernel_calls(void) {
#include "startup_calls.inc"
}
#endif

#ifdef PS2RECOMP_KERNEL
int main(int argc, char **argv) {
#else
int main(void) {
#endif
    // Seed guest state to distinguish initialization from a no-op.
    memset(ram, 0xa5, sizeof(ram));
    memset(r+1, 0xa5, sizeof(r) - sizeof(*r));
    memset(hi, 0xff, sizeof(hi));
    memset(lo, 0xff, sizeof(lo));
    sa = fcr_written = 1;
    acc = 1;
    for (unsigned i = 0; i < 32; ++i) f[i] = 1;
    unsigned pc = startup();
    const unsigned begin = 0x486400, end = 0x4bf780;
    if (pc != 0x1001c8 || r[3].low != 0x3c || stored != end-begin ||
        r[4].low != 0x48e270 || r[5].low != 0x1f00000 || r[6].low != 0x100000 ||
        r[7].low != 0x486700 || r[8].low != 0x100230 || r[28].low != r[4].low ||
        hi[0] || hi[1] || lo[0] || lo[1] || sa || acc || fcr_written) return 1;
    for (unsigned i = 0; i < 32; ++i) {
        if (f[i] != 0) return 1;
        const uint64_t expected = (i == 26 || i == 27) ? UINT64_C(0xa5a5a5a5a5a5a5a5) : 0;
        if (r[i].high != expected) return 1;
    }
    for (unsigned i = 0; i < sizeof(ram); ++i)
        if (ram[i] != ((i >= begin && i < end) ? 0 : 0xa5)) return 1;
    FILE *report = stdout;
#ifdef STARTUP_PS4
    report = fopen("/data/gradius-v-startup.log", "w");
    if (!report) return 1;
#endif
    fprintf(report, "Startup verified: PC=0x%08x syscall=0x%02x cleared=%u bytes\n",
           pc, (unsigned)r[3].low, stored);
#ifdef PS2RECOMP_KERNEL
    // The entry block only writes its clear range. Supply the initialized ELF
    // bytes now, preserving the marker-based control above and the cleared RAM.
    if (argc != 2) return 1;
    FILE *image = fopen(argv[1], "rb");
    size_t initialized = begin - 0x100000;
    if (!image || fread(ram + 0x100000, 1, initialized, image) != initialized ||
        fgetc(image) != EOF || ferror(image)) return 1;
    fclose(image);
    runtime_syscall(pc, r, ram);
    pc = heap_setup();
    if (pc != 0x1001e4 || r[29].low != 0x02000000 || r[3].low != 0x3d ||
        r[4].low != 0x4bf780 || (uint32_t)r[5].low != UINT32_MAX) return 1;
    runtime_syscall(pc, r, ram);
    if (r[2].low != 0x4bf780) return 1;
    fprintf(report, "Kernel startup verified: sp=0x%08x heap=0x%08x next_pc=0x%08x\n",
            (unsigned)r[29].low, (unsigned)r[2].low, pc + 4);
    pc = kernel_calls();
    uint32_t first = read_guest(0x3e7ad0, 4);
    uint32_t second = read_guest(0x3e7ad4, 4);
    if (pc != 0x109f84 || r[29].low != 0x1ffff70 || r[31].low != 0x109f84 ||
        (int32_t)first <= 0 || (int32_t)second <= 0 || first == second ||
        read_guest(0x11f80 + 4*0x83, 4) != 0x109eb0 ||
        read_guest(0x11f80 + 4*0x5a, 4) != 0x109e78) return 1;
    fprintf(report, "Kernel init verified: semaphore IDs=%u,%u registered=0x83,0x5a next_pc=0x%08x\n", first, second, pc);
#endif
    fflush(report);
#ifdef STARTUP_PS4
    fclose(report);
#endif
    return 0;
}
