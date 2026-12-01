#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dispatch_state.h"
Reg r[32];
uint64_t hi[2], lo[2];
unsigned sa, fcr_written;
float f[32], acc;
float vf[32][4], vacc[4], vq;
enum { RAM_SIZE = 32u << 20 };
#ifdef PS2RECOMP_KERNEL
extern unsigned char *allocate_guest_memory(void);
extern int mount_guest_disc(const char *path);
extern void present_movie_frame(unsigned stack);
extern uint64_t read_device(unsigned addr, unsigned width);
extern void write_device(unsigned addr, unsigned width, uint64_t value);
static unsigned char *ram;
unsigned char *guest_ram_base;
#else
static unsigned char ram[RAM_SIZE];
#endif
static unsigned stored;

void store_zero(uint32_t addr, unsigned size) {
    if (addr > RAM_SIZE - size || addr % size) abort();
    memset(ram + addr, 0, size);
    stored += size;
}

static unsigned startup(void) {
#include "startup.inc"
}

#ifdef PS2RECOMP_KERNEL
extern void init_kernel_memory(unsigned char *memory);
extern unsigned registered_handler(unsigned number);
extern void runtime_syscall(unsigned pc, void *registers, unsigned char *memory);
static unsigned heap_setup(void) {
#include "startup_heap.inc"
}

extern unsigned read_timer_mode(void);
extern void set_timer_compare_for_test(void);
extern unsigned guest_irq_status(void);
extern void guest_set_eie(int enabled);
extern unsigned timer2_read(unsigned addr);
extern void timer2_write(unsigned addr, unsigned value);
extern unsigned long long deliver_timer2(void *regs);
static unsigned timer_reads, timer_mode, active_block;
unsigned device_touched;
volatile unsigned gradius_cheat_invincible;
volatile unsigned gradius_cheat_inf_lives;

uint64_t read_guest_slow(uint32_t addr, unsigned width) {
    uint64_t value = 0;
    if ((addr & 0xe0000000u) == 0xa0000000u) addr &= 0x1fffffffu;
    if (addr == 0x10001810 && width == 4) {
        ++timer_reads;
        timer_mode = read_timer_mode();
        return timer_mode;
    }
    if ((addr == 0x10001000 || addr == 0x10001010 || addr == 0x10001020) && width == 4)
        return timer2_read(addr);
    if ((addr >= 0x10000000u && addr < 0x14000000u) ||
        (addr >= 0x70000000u && addr < 0x70004000u)) return read_device(addr, width);
    if (addr >= 0x20000000u && addr < 0x40000000u) addr &= RAM_SIZE - 1;
    if (addr >= 0x80000000u && addr < 0x82000000u) addr -= 0x80000000u;
    if (addr > RAM_SIZE - width || addr % width) {
        fprintf(stderr, "Guest %s at %08x width=%u block=%08x\n", __func__, addr, width, active_block);
        fprintf(stderr, "Guest caller=%08x a0=%08x a1=%08x\n",
                (unsigned)r[31].low, (unsigned)r[4].low, (unsigned)r[5].low);
        abort();
    }
    memcpy(&value, ram + addr, width);
    return value;
}

void write_guest_slow(uint32_t addr, unsigned width, uint64_t value) {
    if ((addr & 0xe0000000u) == 0xa0000000u) addr &= 0x1fffffffu;
    if ((addr >= 0x10000000u && addr < 0x14000000u) ||
        (addr >= 0x70000000u && addr < 0x70004000u)) {
        device_touched = 1;
        write_device(addr, width, value);
        return;
    }
    if (addr >= 0x20000000u && addr < 0x40000000u) addr &= RAM_SIZE - 1;
    if (addr >= 0x80000000u && addr < 0x82000000u) addr -= 0x80000000u;
    if (addr > RAM_SIZE - width || addr % width) {
        fprintf(stderr, "Guest %s at %08x width=%u block=%08x sp=%08x ra=%08x\n",
                __func__, addr, width, active_block, (unsigned)r[29].low, (unsigned)r[31].low);
        fflush(stderr);
        abort();
    }
    memcpy(ram + addr, &value, width);
}

// Little-endian LDL/LDR/SDL/SDR merge bytes up to the aligned boundary.
void merge_unaligned(uint32_t addr, unsigned reg, unsigned width, int left, int store) {
    unsigned offset = addr & (width - 1);
    unsigned count = left ? offset + 1 : width - offset;
    uint32_t first = left ? addr - offset : addr;
    unsigned reg_offset = left ? width - count : 0;
    for (unsigned i = 0; i < count; ++i) {
        unsigned shift = 8 * (reg_offset + i);
        if (store) write_guest(first + i, 1, r[reg].low >> shift);
        else {
            uint64_t byte = read_guest(first + i, 1);
            r[reg].low = (r[reg].low & ~(UINT64_C(255) << shift)) | (byte << shift);
        }
    }
    if (!store && width == 4) r[reg].low = sx32(r[reg].low);
}
static unsigned kernel_calls(void) {
#include "startup_calls.inc"
}

static unsigned search_handler(void) {
#include "search_handler.inc"
}

static unsigned matches[2], searches;

// These bounded leaf callbacks return only v0 to their caller.
static void run_leaf(unsigned (*handler)(void)) {
    Reg saved[32];
    memcpy(saved, r, sizeof(r));
    r[31].low = 0;
    if (handler() != 0) abort();
    Reg result = r[2];
    memcpy(r, saved, sizeof(r));
    r[2] = result;
}

static void search_syscall(unsigned pc, void *regs, unsigned char *memory) {
    if (pc != 0x109ef4 || regs != r || memory != ram || searches >= 2 ||
        registered_handler((unsigned)r[3].low) != 0x109eb0) abort();
    run_leaf(search_handler);
    matches[searches++] = (unsigned)r[2].low;
}

static unsigned search_wrapper(void) {
#include "search_wrapper.inc"
}

static unsigned discover_table(void) {
#include "search_caller.inc"
}

// libc memset is a host binding for this pinned guest ELF.
static unsigned guest_memset(void) {
    uint32_t dst = (uint32_t)r[4].low, size = (uint32_t)r[6].low;
    if (dst > RAM_SIZE || size > RAM_SIZE - dst) abort();
    memset(ram + dst, (unsigned char)r[5].low, size);
    r[2].low = r[4].low;
    return (unsigned)r[31].low;
}
static unsigned init_small_pool(void) {
#include "init_small_pool.inc"
}
static unsigned add_irq(void) {
    if (r[4].low != 11 || r[5].low != 0x10ac40 || r[6].low || r[7].low) abort();
#include "add_irq.inc"
}
static unsigned call_timer2(void) {
#include "call_timer2.inc"
}
static unsigned timer2_entry(void) {
#include "timer2_entry.inc"
}

static void verify_pool(unsigned head, unsigned base, unsigned count, unsigned stride) {
    if (read_guest(head, 4) != base) abort();
    for (unsigned i = 0; i < count; ++i) {
        unsigned expected = i + 1 == count ? 0 : base + (i + 1) * stride;
        if (read_guest(base + i * stride, 4) != expected) abort();
    }
}

static unsigned irq_disable(void) {
#include "irq_disable.inc"
}
static unsigned irq_restore(void) {
#include "irq_restore.inc"
}
static unsigned intc_enable(void) {
#include "intc_enable.inc"
}
static unsigned enable_cause(void) {
#include "enable_cause.inc"
}
// Bind the three guest register-write wrappers directly to the EE MMIO model.
static unsigned timer2_count(void) {
    timer2_write(0x10001000, (unsigned)r[4].low);
    return (unsigned)r[31].low;
}
static unsigned timer2_mode(void) {
    timer2_write(0x10001010, (unsigned)r[4].low);
    return (unsigned)r[31].low;
}
static unsigned timer2_compare(void) {
    timer2_write(0x10001020, (unsigned)r[4].low);
    return (unsigned)r[31].low;
}
static unsigned timer2_program(void) {
#include "timer2_program.inc"
}
static unsigned irq_enter(void) {
#include "irq_enter.inc"
}
static unsigned update_alarm(void) {
#include "update_alarm.inc"
}

static unsigned resume_call(void) {
#include "resume_call.inc"
}
static unsigned timer_running(void) {
#include "timer_running.inc"
}
static unsigned running_return(void) {
#include "running_return.inc"
}

static unsigned call_worker_init(void) {
#include "call_worker_init.inc"
}
static unsigned create_sema(void) {
#include "create_sema.inc"
}
static unsigned delete_sema(void) {
#include "delete_sema.inc"
}
static unsigned create_thread(void) {
    unsigned desc = (uint32_t)r[4].low;
    if (read_guest(desc + 4, 4) != 0x101a60 ||
        read_guest(desc + 8, 4) != 0x486850 ||
        read_guest(desc + 12, 4) != 0x400 || read_guest(desc + 20, 4) != 0) abort();
#include "create_thread.inc"
}
static unsigned worker_init(void) {
#include "worker_init.inc"
}
static unsigned translated_block(unsigned pc, unsigned *rem, unsigned *syscall_pc, unsigned *unknown_pc) {
#ifdef __ORBIS__
    if (pc == 0x3cf430 && r[31].low == 0x3ce810) {
        extern int play_native_guest_movie(void);
        if (play_native_guest_movie()) { --(*rem); return (unsigned)r[31].low; }
    }
#endif
    if (pc == 0x1196a4 && r[4].low <= RAM_SIZE && r[6].low <= RAM_SIZE - r[4].low) {
        --(*rem);
        return guest_memset();
    }
    switch (pc >> 16) {
#include "dispatch.inc"
    default: *unknown_pc = pc; --(*rem); return pc;
    }
}

// The three byte-copy loops in the pinned EE image execute one block per byte.
// Stop at the caller's ordinary scheduling boundary and expose the same registers.
static unsigned copy_ram_iterations(unsigned pc, unsigned budget, unsigned *next) {
    if (r[4].low != UINT64_MAX || r[6].low >= RAM_SIZE) return 0;
    unsigned remaining = (unsigned)r[6].low + 1u;
    unsigned n = remaining < budget ? remaining : budget;
    unsigned src = (unsigned)r[5].low, dst = (unsigned)r[3].low;
    int reverse = pc == 0x1195d4;
    if (reverse) {
        if (src < n || dst < n) return 0;
        src -= n;
        dst -= n;
    }
    if (src > RAM_SIZE - n || dst > RAM_SIZE - n) return 0;
    // Wrong-direction overlap propagates newly written bytes in the guest.
    if ((!reverse && dst > src && dst - src < n) ||
        (reverse && src > dst && src - dst < n)) return 0;
    r[2].low = ram[src + (reverse ? 0 : n - 1)];
    memmove(ram + dst, ram + src, n);
    r[3].low = reverse ? dst : dst + n;
    r[5].low = reverse ? src : src + n;
    r[6].low = sx32((uint32_t)r[6].low - n);
    if (n == remaining)
        *next = reverse ? 0x1195f0 : (pc == 0x119680 ? 0x11969c : 0x119598);
    return n;
}

unsigned execute_guest_block(unsigned pc, void *regs, float *fpr, float *facc, uint32_t *fcr31, uint64_t *hi0, uint64_t *lo0, uint64_t *hi1, uint64_t *lo1, uint32_t *sa_reg, void *vu_vf, void *vu_acc, float *vu_q, unsigned max_blocks, unsigned *executed, unsigned *syscall_pc, unsigned *unknown_pc) {
    memcpy(r, regs, sizeof(r));
    memcpy(f, fpr, sizeof(f));
    acc = *facc;
    fcr_written = *fcr31;
    hi[0] = *hi0;
    lo[0] = *lo0;
    hi[1] = *hi1;
    lo[1] = *lo1;
    sa = *sa_reg;
    memcpy(vf, vu_vf, sizeof(vf));
    vf[0][0] = 0.0f; vf[0][1] = 0.0f; vf[0][2] = 0.0f; vf[0][3] = 1.0f;
    memcpy(vacc, vu_acc, sizeof(vacc));
    vq = *vu_q;
    unsigned next = pc;
    unsigned count = 0;
    if (max_blocks == 0) max_blocks = 1;
    while (count < max_blocks) {
        // The PCM callback's failure epilogue returns zero so demux retries the packet.
        if (next == 0x3d00d4) r[2].low = 0;
        active_block = next;
        device_touched = 0;
        if (next == 0x11957c || next == 0x1195d4 || next == 0x119680) {
            unsigned copied = copy_ram_iterations(next, max_blocks - count, &next);
            if (copied) {
                count += copied;
                continue;
            }
        }
        unsigned rem = max_blocks - count;
        next = translated_block(next, &rem, syscall_pc, unknown_pc);
        // The movie normally services SPU2 after drawing. While libmpeg is asking
        // for more input, a full PCM ring must also service the guest audio consumer.
        if (next == 0x3d00d4 && active_block == 0x3d0050) {
            r[4].low = 0x4bb6c0;
            r[31].low = next;
            next = 0x3d0860;
        }
        if (next == 0x3cf8f4) present_movie_frame((unsigned)r[29].low);
        r[0] = (Reg){0, 0};
        count = max_blocks - rem;
        if (*syscall_pc || *unknown_pc || !next || next == 0x101a60 || device_touched) break;
    }
    vf[0][0] = 0.0f; vf[0][1] = 0.0f; vf[0][2] = 0.0f; vf[0][3] = 1.0f;
    memcpy(regs, r, sizeof(r));
    memcpy(fpr, f, sizeof(f));
    *facc = acc;
    *fcr31 = fcr_written;
    *hi0 = hi[0];
    *lo0 = lo[0];
    *hi1 = hi[1];
    *lo1 = lo[1];
    *sa_reg = sa;
    memcpy(vu_vf, vf, sizeof(vf));
    memcpy(vu_acc, vacc, sizeof(vacc));
    *vu_q = vq;
    *executed = count;
    return next;
}

unsigned char *guest_ram(void) { return ram; }

unsigned resume_guest_main(void *regs) {
    memcpy(r, regs, sizeof(r));
    if (resume_call() != 0x10a8e0 || timer_running() != 0x10a960) abort();
    unsigned pc = running_return();
    if (pc != 0x10a078 || r[2].low != 1 || r[29].low != 0x1fffff0) abort();
    if (call_worker_init() != 0x101b38) abort();
    pc = worker_init();
    if (pc != 0x100b80 || (int32_t)read_guest(0x486c50, 4) <= 0 ||
        read_guest(0x3e7398, 4) != 2 || r[4].low != 2 || r[5].low != 0x486c58) abort();
    memcpy(regs, r, sizeof(r));
    return pc;
}

static unsigned irq_no_alarm(void) {
#include "irq_no_alarm.inc"
}
unsigned run_guest_irq11(void *regs) {
    memcpy(r, regs, sizeof(r));
    if (r[4].low != 11 || irq_enter() != 0x10ade4) abort();
    unsigned pc = irq_no_alarm();
    memcpy(regs, r, sizeof(r));
    return pc;
}

static unsigned call_timer(void) {
#include "call_timer.inc"
}
static unsigned set_handler(void) {
#include "set_handler.inc"
}
static unsigned copy_handler(void) {
#include "copy_handler.inc"
}
static unsigned copies;
static void copy_syscall(unsigned pc, void *regs, unsigned char *memory) {
    if (pc != 0x10a4d4 || regs != r || memory != ram || copies >= 2 ||
        (unsigned)r[3].low != 0x5a || registered_handler(0x5a) != 0x10a4e0) abort();
    ++copies;
    run_leaf(copy_handler);
}
static unsigned copy_wrapper(void) {
#include "copy_wrapper.inc"
}
static unsigned flush_cache(void) {
#include "flush_cache.inc"
}
static unsigned lookup_handler(void) {
#include "lookup_handler.inc"
}

static unsigned lookups;
static void lookup_syscall(unsigned pc, void *regs, unsigned char *memory) {
    if (pc != 0x10a51c || regs != r || memory != ram || copies != 2 || lookups >= 6 ||
        (unsigned)r[3].low != 0x5b || registered_handler(0x5b) != 0x80076000 ||
        memcmp(ram + 0x76000, ram + 0x3e82a0, 0x740)) abort();
    // Check each lookup against the original ELF table, before SetSyscall consumes v0.
    unsigned source = 0x3e82a0 + 0x710 + 8*lookups;
    if ((uint32_t)r[4].low != read_guest(source, 4)) abort();
    run_leaf(lookup_handler);
    if (r[2].low != sx32((uint32_t)read_guest(source + 4, 4))) abort();
    ++lookups;
}

static unsigned lookup_wrapper(void) {
#include "lookup_wrapper.inc"
}
static unsigned timer_entry(void) {
#include "timer_entry.inc"
}
#endif

#ifdef PS2RECOMP_KERNEL
int main(int argc, char **argv) {
#else
int main(void) {
#endif
#ifdef PS2RECOMP_KERNEL
    ram = allocate_guest_memory();
    guest_ram_base = ram;
    if (!ram) return 1;
#endif
    // Seed guest state to distinguish initialization from a no-op.
    memset(ram, 0xa5, RAM_SIZE);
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
    for (unsigned i = 0; i < RAM_SIZE; ++i)
        if (ram[i] != ((i >= begin && i < end) ? 0 : 0xa5)) return 1;
    FILE *report = stdout;
#if defined(STARTUP_PS4) || defined(__ORBIS__)
    report = fopen("/data/gradius-v-startup.log", "w");
    if (!report) report = stdout;
#endif
    fprintf(report, "Startup verified: PC=0x%08x syscall=0x%02x cleared=%u bytes\n",
           pc, (unsigned)r[3].low, stored);
    fflush(report);
#ifdef PS2RECOMP_KERNEL
    // The marker belongs to the entry-block test. Restore the runtime's
    // zero-filled RAM before loading the ELF and entering the EE kernel.
    memset(ram, 0, RAM_SIZE);
    int compare_test = argc == 4 && strcmp(argv[3], "--timer-compare") == 0;
#ifdef __ORBIS__
    const char *disc_candidates[] = {
        (argc >= 3 && argv[2] && argv[2][0]) ? argv[2] : NULL,
        "/app0/GRADIUS_V.iso",
        "/data/gradius-v/GRADIUS_V.iso",
        "/data/GRADIUS_V.iso",
    };
    const char *disc_path = NULL;
    for (unsigned i = 0; i < sizeof(disc_candidates) / sizeof(disc_candidates[0]); ++i) {
        if (disc_candidates[i] && mount_guest_disc(disc_candidates[i])) {
            disc_path = disc_candidates[i];
            break;
        }
    }
    if (!disc_path) {
        fprintf(report, "PS4: failed to mount GRADIUS_V.iso (/app0, /data/gradius-v, /data)\n");
        fflush(report);
        return 1;
    }
    fprintf(report, "PS4: mounted disc at %s\n", disc_path);
    const char *image_candidates[] = {
        (argc >= 2 && argv[1] && argv[1][0]) ? argv[1] : NULL,
        "/app0/kernel-image.bin",
        "/data/gradius-v/kernel-image.bin",
        "/data/kernel-image.bin",
    };
    FILE *image = NULL;
    for (unsigned i = 0; i < sizeof(image_candidates) / sizeof(image_candidates[0]); ++i) {
        if (image_candidates[i]) {
            image = fopen(image_candidates[i], "rb");
            if (image) {
                fprintf(report, "PS4: loaded kernel image at %s\n", image_candidates[i]);
                break;
            }
        }
    }
    fflush(report);
#else
    if ((argc != 3 && !compare_test) || !mount_guest_disc(argv[2])) return 1;
    FILE *image = fopen(argv[1], "rb");
#endif
    size_t initialized = begin - 0x100000;
    if (!image || fread(ram + 0x100000, 1, initialized, image) != initialized ||
        fgetc(image) != EOF || ferror(image)) return 1;
    fclose(image);
    init_kernel_memory(ram);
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
    pc = discover_table();
    uint32_t table = read_guest(0x3e7ab8, 4);
    if (pc != 0x10a060 || r[29].low != 0x1fffff0 || searches != 2 ||
        table != 0x80011f80 || matches[0] != table + 4*0x83 ||
        matches[1] != table + 4*0x5a) return 1;
    fprintf(report, "Guest search verified: matches=%08x,%08x table=%08x return=%08x\n",
            matches[0], matches[1], table, pc);
    if (compare_test) set_timer_compare_for_test();
    if (call_timer() != 0x10a528) return 1;
    pc = timer_entry();
    if (timer_reads != 1 || timer_mode != (compare_test ? 0x100u : 0u)) return 1;
    if (pc != 0x10a068 || r[29].low != 0x1fffff0 || r[31].low != pc) return 1;
    if (compare_test) {
        if (copies || lookups || registered_handler(0x5a) != 0x109e78) return 1;
    } else {
        if (copies != 2 || lookups != 6 || registered_handler(0x5a) != 0x10a4e0 ||
            memcmp(ram + 0x76000, ram + 0x3e82a0, 0x740) ||
            memcmp(ram + 0x82000, ram + 0x3e89e0, 0x28)) return 1;
        for (unsigned i = 0; i < lookups; ++i) {
            unsigned entry = 0x3e89b0 + 8*i;
            uint32_t id = read_guest(entry, 4), handler = read_guest(entry + 4, 4);
            if (registered_handler(id) != handler || read_guest(table + 4*id, 4) != handler)
                return 1;
            fprintf(report, "Guest lookup 0x%x -> 0x%08x verified\n", id, handler);
        }
    }
    fprintf(report, "Timer 3 mode=%03x copies=%u lookups=%u next_pc=%08x\n",
            timer_mode, copies, lookups, pc);
    if (call_timer2() != 0x10a6a0 || r[4].low != 2) return 1;
    pc = timer2_entry();
    uint32_t irq = read_guest(0x3e8a50, 4);
    if (pc != 0x109da0 || (int32_t)irq < 0 || irq != r[3].low ||
        r[31].low != 0x10a770 || r[29].low != 0x1ffff90) return 1;
    verify_pool(0x3e8a5c, 0x48bf40, 128, 64);
    verify_pool(0x48e340, 0x48df40, 64, 16);
    fprintf(report, "Timer 2 pools verified: entries=128+64 IRQ11 id=%u next_pc=%08x\n", irq, pc);
    if (irq_disable() != 0x10a770 || timer2_program() != 0x10a070 ||
        r[2].low != 0 || r[29].low != 0x1fffff0 ||
        timer2_read(0x10001010) != 0x382 || timer2_read(0x10001020) != 0xffff) return 1;
    unsigned long long elapsed = deliver_timer2(r);
    if (timer2_read(0x10001020) != 0 || (timer2_read(0x10001010) & 0x400) ||
        read_guest(0x3e8a64, 4) != UINT32_MAX) return 1;
    fprintf(report, "IRQ11 delivered after %llu EE cycles; handler returned, main resumed; CreateThread(priority=0) returned worker ID 2\n", elapsed);
#endif
    fflush(report);
#ifdef STARTUP_PS4
    fclose(report);
#endif
    return 0;
}
