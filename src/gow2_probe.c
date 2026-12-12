#define GOW2_DIRECT_GPR 1
#include "dispatch_state.h"
#include <stdio.h>
#include <stdlib.h>

static Reg boot_regs[32];
Reg *r = boot_regs;
uint64_t hi[2], lo[2];
unsigned sa, fcr_written;
float f[32], acc;
float vf[32][4] = {[0] = {0, 0, 0, 1}}, vacc[4], vq = 1.0f;
unsigned char *guest_ram_base;
#define ram guest_ram_base
static unsigned calls, current_block_pc;
#ifdef GOW2_ENTRY_ONLY
// Startup only adds two cleared FP registers. Fail on any other slow-path input.
float guest_fadd_slow(float a, float b) {
    if (a != 0.0f || b != 0.0f) abort();
    return a + b;
}
#endif
enum { RAM_SIZE = 32u << 20, CLEAR_START = 0x2fbe00, CLEAR_END = 0x37f4e0 };

static void fail(const char *condition, int line) {
    fprintf(stderr, "God of War II probe failed at line %d: %s\n", line, condition);
    abort();
}
#define check(condition) do { if (!(condition)) fail(#condition, __LINE__); } while (0)

#ifndef GOW2_ENTRY_ONLY
extern unsigned gow2_mmio_read(unsigned);
extern void gow2_mmio_write(unsigned, unsigned);
extern uint64_t gow2_mmio_read64(unsigned);
extern void gow2_mmio_write64(unsigned, uint64_t);
extern void gow2_fifo_write(unsigned, uint64_t, uint64_t);
extern uint64_t gow2_dma_starts(void);
extern int gow2_vu0_upload_matches(void);
extern unsigned gow2_timer_mode(void);
extern void gow2_set_timer_compare(void);
extern unsigned char *gow2_scratchpad(void);
static unsigned timer_reads, timer_mode;
#endif

uint64_t read_guest(uint32_t addr, unsigned width) {
#ifndef GOW2_ENTRY_ONLY
    if (addr - 0x70000000u < 16384u) {
        uint64_t value = 0;
        check(width <= sizeof(value) && addr - 0x70000000u <= 16384u - width);
        memcpy(&value, gow2_scratchpad() + (addr - 0x70000000u), width);
        return value;
    }
    if ((addr >= 0x12000000u && addr <= 0x12001080u && !(addr & 15u)) && width == 8) return gow2_mmio_read64(addr);
    if (width == 8 && addr >= 0x10002000u && addr < 0x10002040u) return gow2_mmio_read64(addr);
    if (addr == 0x10001810u && width == 4) {
        ++timer_reads;
        timer_mode = gow2_timer_mode();
        return timer_mode;
    }
    if (width == 4 && ((addr >= 0x10000000u && addr < 0x10002040u) ||
                       addr == 0x10003020u || addr == 0x10003c00u ||
                       (addr >= 0x10008000u && addr <= 0x1000f000u) || addr == 0x1000f520u))
        return gow2_mmio_read(addr);
#endif
    if (addr - 0x20000000u < RAM_SIZE) addr -= 0x20000000u;
    if (addr >= 0x80000000u && addr < 0x80000000u + RAM_SIZE)
        addr -= 0x80000000u;
    uint64_t value = 0;
    if (width > sizeof(value) || addr > RAM_SIZE - width) {
        fprintf(stderr, "Unmapped EE read block=%08x addr=%08x width=%u\n",
                current_block_pc, addr, width);
        abort();
    }
    memcpy(&value, ram + addr, width);
    return value;
}

void write_guest(uint32_t addr, unsigned width, uint64_t value) {
#ifndef GOW2_ENTRY_ONLY
    if (addr - 0x70000000u < 16384u) {
        check(width <= sizeof(value) && addr - 0x70000000u <= 16384u - width);
        memcpy(gow2_scratchpad() + (addr - 0x70000000u), &value, width);
        return;
    }
    if (width == 8 && (addr >= 0x12000000u && addr <= 0x12001080u && !(addr & 15u))) {
        gow2_mmio_write64(addr, value);
        return;
    }
    if (width == 4 && ((addr >= 0x10000000u && addr < 0x10002040u) ||
                       addr == 0x1000f590u || addr == 0x10003c10u || addr == 0x10003c20u || addr == 0x10003000u ||
                       (addr >= 0x10008000u && addr <= 0x1000f000u))) {
        gow2_mmio_write(addr, (uint32_t)value);
        return;
    }
    if (width == 4 && (addr == 0xb0001000u || addr == 0xb0001010u || addr == 0xb0001020u)) {
        gow2_mmio_write(addr & 0x1fffffffu, (uint32_t)value);
        return;
    }
#endif
    if (addr - 0x20000000u < RAM_SIZE) addr -= 0x20000000u;
    if (addr >= 0x80000000u && addr < 0x80000000u + RAM_SIZE)
        addr -= 0x80000000u;
    if (width > sizeof(value) || addr > RAM_SIZE - width) {
        fprintf(stderr, "Unmapped EE write block=%08x addr=%08x width=%u\n",
                current_block_pc, addr, width);
        abort();
    }
    memcpy(ram + addr, &value, width);
}

void write_guest_quad(uint32_t addr, uint64_t low, uint64_t high) {
#ifndef GOW2_ENTRY_ONLY
    if (addr == 0x10005000u || addr == 0x10007010u) {
        gow2_fifo_write(addr, low, high);
        return;
    }
#endif
    write_guest(addr, 8, low);
    write_guest(addr + 8, 8, high);
}

// Generated pages inline aligned RAM access using dispatch_state.h.
uint64_t read_guest_slow(uint32_t addr, unsigned width) {
    return read_guest(addr, width);
}
void write_guest_slow(uint32_t addr, unsigned width, uint64_t value) {
    write_guest(addr, width, value);
}
void write_guest_quad_slow(uint32_t addr, uint64_t low, uint64_t high) {
    write_guest_quad(addr, low, high);
}

#ifndef GOW2_ENTRY_ONLY
extern unsigned char *gow2_init_kernel(void);
extern void gow2_dispatch(unsigned, void *);
extern unsigned gow2_handler(unsigned);
#endif

#ifndef GOW2_ENTRY_ONLY
static unsigned search_handler(void);
static unsigned copy_handler(void);
static unsigned lookup_handler(void);
static unsigned late_lookup_handler(void), late_copy_handler(void);
static unsigned late_copies, late_lookups;
static unsigned matches[2], searches, copies, lookups;

static void run_leaf(unsigned (*handler)(void)) {
    Reg saved[32];
    memcpy(saved, r, sizeof(saved));
    r[31].low = 0;
    check(handler() == 0);
    Reg result = r[2];
    memcpy(r, saved, sizeof(saved));
    r[2] = result;
}
#endif

#ifndef GOW2_ENTRY_ONLY
static void check_pool(unsigned base, unsigned count, unsigned stride) {
    for (unsigned i = 0; i < count; ++i) {
        unsigned expected = i + 1 == count ? 0 : base + (i + 1) * stride;
        check(read_guest(base + i * stride, 4) == expected);
    }
}
#endif

static void runtime_syscall(unsigned pc, Reg *regs, unsigned char *memory) {
    check(memory == ram && regs == r);
    unsigned id = (unsigned)r[3].low;
    printf("pc=%08x syscall=%02x a0=%08x a1=%08x\n", pc, id,
           (unsigned)r[4].low, (unsigned)r[5].low);
    if (++calls == 1) {
        check(id == 0x3c && r[4].low == 0x303df0 && r[5].low == 0x1ff8000 &&
              r[6].low == 0x8000 && r[7].low == CLEAR_START && r[8].low == 0x1001d8);
        check(ram[CLEAR_START-1] == 0xa5 && ram[CLEAR_END] == 0xa5);
        for (unsigned i = CLEAR_START; i < CLEAR_END; ++i) check(ram[i] == 0);
#ifdef GOW2_ENTRY_ONLY
        puts("God of War II entry reached SetupThread");
        exit(0);
#endif
    }
#ifndef GOW2_ENTRY_ONLY
    if (id == 0x83) {
        check(pc == 0x2d4ee4);
        check(searches < 2 && gow2_handler(id) == 0x2d4ea0);
        run_leaf(search_handler);
        matches[searches++] = (uint32_t)r[2].low;
    } else if (id == 0x5a && pc == 0x2d6474) {
        check(!late_copies && gow2_handler(id) == 0x2d6480);
        check((uint32_t)r[4].low == 0x80075000 && r[5].low == 0x2dda60 && r[6].low == 0x330);
        run_leaf(late_copy_handler);
        check(memcmp(ram + 0x75000, ram + 0x2dda60, 0x330) == 0);
        ++late_copies;
    } else if (id == 0x5b && pc == 0x2d64bc) {
        check(late_copies == 1 && late_lookups < 6 && gow2_handler(id) == 0x80075000);
        unsigned pair = 0x2ddd60 + 8 * late_lookups;
        check(r[4].low == read_guest(pair, 4));
        run_leaf(late_lookup_handler);
        check(r[2].low == sx32((uint32_t)read_guest(pair + 4, 4)));
        ++late_lookups;
    } else if (id == 0x5a) {
        check(pc == 0x2d525c && gow2_handler(id) == 0x2d5268 && copies < 2);
        run_leaf(copy_handler);
        ++copies;
    } else if (id == 0x5b) {
        check(pc == 0x2d52a4 && gow2_handler(id) == 0x80076000 && lookups < 6);
        check(copies == 2 && memcmp(ram + 0x76000, ram + 0x2dd290, 0x740) == 0);
        unsigned pair = 0x2dd9a0 + 8 * lookups;
        check(r[4].low == read_guest(pair, 4));
        run_leaf(lookup_handler);
        check(r[2].low == sx32((uint32_t)read_guest(pair + 4, 4)));
        ++lookups;
    } else {
        gow2_dispatch(pc, regs);
        if (id == 0x3c) {
            // crt0 gives SetupThread its argc/argv area in a3.
            const uint32_t args = (uint32_t)r[7].low;
            static const char boot_path[] = "cdrom0:\\SCUS_974.81;1";
            write_guest(args, 4, 1);
            write_guest(args + 4, 4, args + 12);
            write_guest(args + 8, 4, 0);
            memcpy(ram + args + 12, boot_path, sizeof(boot_path));
        }
    }
    printf("v0=%08x\n", (unsigned)r[2].low);
#endif
}

#include "blocks.inc"

#ifndef GOW2_ENTRY_ONLY
const unsigned *gow2_constructor_addresses(void) {
    static const unsigned addresses[] = {
#include "constructor_addresses.inc"
        0
    };
    return addresses;
}

#include "constructor.inc"

static unsigned unsupported_instruction_pc;
unsigned gow2_unsupported_instruction(void) { return unsupported_instruction_pc; }

extern void gow2_schedule_worker(void *regs, int worker, int sema);

#if defined(GOW2_WAYLAND) || defined(__ORBIS__)
// The 0x17xxxx range contains ordinary generated EE pages only. Keep the
// syscall and unknown-instruction outputs identical to constructor_block.
unsigned gow2_geometry_step(unsigned pc, void *regs) {
    unsigned syscall_pc = 0, unknown_pc = 0;
    current_block_pc = pc;
    r = (Reg *)regs;
    unsigned next;
    switch (pc >> 13) {
    case 0xb8: next = page_b8(pc, &syscall_pc, &unknown_pc); break;
    case 0xb9: next = page_b9(pc, &syscall_pc, &unknown_pc); break;
    case 0xba: next = page_ba(pc, &syscall_pc, &unknown_pc); break;
    case 0xbb: next = page_bb(pc, &syscall_pc, &unknown_pc); break;
    case 0xbc: next = page_bc(pc, &syscall_pc, &unknown_pc); break;
    case 0xbd: next = page_bd(pc, &syscall_pc, &unknown_pc); break;
    case 0xbe: next = page_be(pc, &syscall_pc, &unknown_pc); break;
    case 0xbf: next = page_bf(pc, &syscall_pc, &unknown_pc); break;
    default: abort();
    }
    if (unknown_pc) unsupported_instruction_pc = unknown_pc;
    r[0] = (Reg){0, 0};
    if (syscall_pc) runtime_syscall(syscall_pc, r, ram);
    r = boot_regs;
    return next;
}
#endif

unsigned gow2_scheduled_block(unsigned pc, void *regs, int tid, int worker, int sema) {
    current_block_pc = pc;
    // Every dispatch rebinds the shared helpers to the active EE context.
    // The startup register file is only used before the scheduler takes over.
    r = (Reg *)regs;
    static unsigned allocations, completed_vblank_waits, checked_formatted_name;
    static int initial_handoff_complete;
    unsigned next;
    // The syscall stubs are shared by all threads after bootstrap. Dispatch
    // them normally once the initial worker and main have reached the game.
    const int verify_first_vif = pc == 0x18ae28 && !gow2_dma_starts();
#if defined(GOW2_WAYLAND) || defined(__ORBIS__)
    // Jump straight to the normal path after handoff. Switching on a
    // synthetic zero still walks the bootstrap decision tree on Clang.
    if (__builtin_expect(initial_handoff_complete && !verify_first_vif, 1))
        goto generated;
    switch (pc) {
#else
    switch (initial_handoff_complete && !verify_first_vif ? 0u : pc) {
#endif
    case 0x18ae28:
        check(tid == 1 && gow2_dma_starts() == 0);
        next = start_vif0_dma();
        check(next == 0x18ae88 && gow2_dma_starts() == 1);
        check(gow2_vu0_upload_matches());
        printf("VIF0 upload verified: code=912 data=64, CHCR=%08x D_STAT=%08x\n",
               gow2_mmio_read(0x10008000), gow2_mmio_read(0x1000e010));
        break;
    case 0x2cf740:
        check(tid == 1 && (r[4].low == (unsigned)worker || r[4].low == read_guest(0x344ca0, 4)));
        next = start_thread();
        break;
    case 0x2d0438:
        check(tid == worker && r[4].low == 0x35b348 && r[29].low == 0x35b340);
        next = worker_entry();
        check(next == 0x2cf960 && r[4].low == (unsigned)sema && r[31].low == 0x2d0480);
        break;
    case 0x2cf960:
        check(tid == 1 || (tid > worker && (unsigned)tid == read_guest(0x344ca0, 4)) || (tid == worker && r[4].low == (unsigned)sema));
        next = wait_sema();
        break;
    case 0x2cf748:
        check(tid == 1 && r[2].low == 0);
        next = start_return();
        break;
    case 0x2d08c8:
        check(tid == 1);
        next = start_epilogue();
        if (next == 0x2d05cc) next = worker_init_return();
        break;
    case 0x2cf7b8:
        check(tid == 1 && priority_return() == 0x2d05e0);
        next = worker_init_epilogue();
        break;
    case 0x2d5040:
        check(tid == 1 && r[2].low == (unsigned)worker);
        next = after_worker();
        check(next == 0x2d5130 && r[29].low == RAM_SIZE - 16);
        break;
    case 0x2d5130:
        check(tid == 1 && osd_init() == 0x2d51c4);
        check(osd_return() == 0x2d5048);
        next = after_osd();
        check(next == 0x2d64d8 && r[29].low == RAM_SIZE - 16);
        break;
    case 0x2d64d8:
        check(tid == 1 && late_init() == 0x2d5050);
        check(late_lookups == 6 && read_guest(0x2dddd8, 4) == 0x80075330);
        for (unsigned i = 0; i < 5; ++i) {
            unsigned pair = 0x2ddd60 + i * 8;
            check(gow2_handler(read_guest(pair, 4)) == read_guest(pair + 4, 4));
        }
        check(finish_kernel_init() == 0x1001a0 && r[29].low == RAM_SIZE);
        for (unsigned i = 0; i < 512; ++i) check(ram[0x3617c8 + i] == 0);
        next = start_game_init();
        check(next == 0x146318);
        break;
    case 0x146318: {
        check(tid == 1 && game_heap_entry() == 0x14ab80 && heap_prepare() == 0x2c7570);
        check(heap_name_entry() == 0x2c76e8 && heap_name_bytes() == 0x14abb8);
        check(heap_finish() == 0x14637c && game_heap_return() == 0x1001b0);
        unsigned base = read_guest(0x337010, 4), end = read_guest(0x337014, 4);
        check(base == 0x37f4d0 && end == 0x1ff7ff8 && read_guest(base, 4) == 0xc0de1111);
        check(read_guest(0x363858, 4) == base && read_guest(0x1ff7ffc, 4) == 0x0badc0de);
        check(read_guest(base + 0x30, 4) == read_guest(end - 8, 4));
        printf("game heap=%08x..%08x bytes=%u\n", base, end, end - base);
        check(start_main() == 0x1463b8 && main_entry() == 0x2bf810);
        check(constructor_once() == 0x2d76f8);
        check(frame_constructor() == 0x2bf7f4 && read_guest(0x35ad90, 4) == 0x362c30);
        check(constructor_next() == 0x2bf7e8 && constructor_call() == 0x2a7728);
        check(global_constructor() == 0x278100);
        next = global_init();
        check(next == 0x14bc20);
        check(read_guest(0x2fd2c8, 4) == 0x7901dd00 && read_guest(0x2fd2cc, 4) == 164);
        check(read_guest(0x36a598, 4) == 0x2fd2c8);
        check(gow2_mmio_read(0x10000010) == 0x82 && gow2_mmio_read(0x10000810) == 0x83);
        printf("descriptor hash=%08x timer0=82 timer1=83\n", (unsigned)read_guest(0x2fd2c8, 4));
        check(read_guest(0x2fd098, 4) == 0x2f7968);
        for (unsigned lane = 0; lane < 4; ++lane)
            check(read_guest(0x2fd1a0 + 4 * lane, 4) == 0xbf800000);
        check(read_guest(0x2fd1b0 + 0x18, 4) == 3000 && read_guest(0x2fd2c0, 4) == 0x2f7440);
        initial_handoff_complete = 1;
        printf("constructors=002d76f8,002a7728 next=%08x\n", next);
        break;
    }
    default:
#if defined(GOW2_WAYLAND) || defined(__ORBIS__)
    generated:
#endif
    {
        unsigned syscall_pc = 0, unknown_pc = 0;
        check(tid > 0);
        if (pc == 0x2b5b5c) ++completed_vblank_waits;
        if (pc == 0x18a4b8) {
            check(completed_vblank_waits == 2);
            puts("both vertical blank waits returned");
        }
        if (pc == 0x14ab24) {
            unsigned ptr = (unsigned)r[2].low;
            check(ptr >= 0x37f4d0 && ptr < 0x1ff7ff8 && (ptr & 7u) == 0);
            check(read_guest(ptr - 4, 4) & 0x80000000u);
            ++allocations;
            printf("allocated=%08x bytes=%u\n", ptr, (unsigned)r[16].low);
        }
        if (pc == 0x1463d4) {
            check(allocations == 6 && read_guest(0x2de0ac, 4) == 2);
            puts("both static constructors returned to main");
        }
        if (pc == 0x2786c8) {
            uint32_t hash = 2166136261u;
            for (unsigned index = 0; index < 97; ++index)
                hash = (hash ^ (uint32_t)read_guest(0x2fd358 + index * 4, 4)) * 16777619u;
            printf("random state hash=%08x indices=%u,%u\n", hash,
                   (unsigned)read_guest(0x2fd340, 4), (unsigned)read_guest(0x2fd344, 4));
            check(hash == 0xb1896373 && read_guest(0x2fd340, 4) == 97 && read_guest(0x2fd344, 4) == 33);
        }
        if (pc == 0x27dd50 && !checked_formatted_name) {
            checked_formatted_name = 1;
            check(memcmp(ram + 0x2fd554, "RCM_NULL", sizeof("RCM_NULL")) == 0);
            puts("guest formatted name verified");
        }
        next = constructor_block(pc, &syscall_pc, &unknown_pc);
        if (unknown_pc) unsupported_instruction_pc = unknown_pc;
        r[0] = (Reg){0, 0};
        if (syscall_pc) runtime_syscall(syscall_pc, r, ram);
        break;
    }
    }
    r = boot_regs;
    return next;
}
#endif

int main(int argc, char **argv) {
#ifdef GOW2_ENTRY_ONLY
    (void)argc; (void)argv;
    ram = calloc(1, RAM_SIZE);
    check(ram != NULL);
#else
#ifdef __ORBIS__
    (void)argc; (void)argv;
    int compare = 0;
    const char *image = "/app0/load.bin";
#else
    int compare = argc == 3 && strcmp(argv[2], "--timer-compare") == 0;
    check(argc == 2 || compare);
    const char *image = argv[1];
#endif
    ram = gow2_init_kernel();
    check(ram != NULL);
    FILE *input = fopen(image, "rb");
    check(input && fread(ram + 0x100000, 1, 0x1fbda8, input) == 0x1fbda8);
    fclose(input);
#endif
    memset(ram + CLEAR_START - 1, 0xa5, CLEAR_END - CLEAR_START + 2);
    check(entry() == 0x2d5008 && r[29].low == RAM_SIZE && r[2].low == 0x37f4d0);
    check(init() == 0x2d4ef8 && calls == 4);
    unsigned first = read_guest(0x2dcac0, 4), second = read_guest(0x2dcac4, 4);
    check((int32_t)first > 0 && (int32_t)second > 0 && first != second);
    check(install_handlers() == 0x2d5020 && calls == 8);
#ifndef GOW2_ENTRY_ONLY
    unsigned handler = gow2_handler(0x83);
    check(handler != 0 && handler == read_guest(0x2dcab4, 4));
    check(gow2_handler(0x5a) == 0x2d4e68);
    unsigned table = read_guest(0x2dcaa8, 4);
    check(searches == 2 && table == 0x80011f80);
    check(matches[0] == table + 4 * 0x83 && matches[1] == table + 4 * 0x5a);
    check(r[29].low == RAM_SIZE - 16 && after_search() == 0x2d52b0);
    printf("semaphores=%u,%u matches=%08x,%08x table=%08x\n",
           first, second, matches[0], matches[1], table);
    if (compare) gow2_set_timer_compare();
    unsigned next = timer_init();
    check(timer_reads == 1 && timer_mode == (compare ? 0x100u : 0));
    check(next == 0x2d5028 && r[29].low == RAM_SIZE - 16);
    if (compare) {
        check(!copies && !lookups && gow2_handler(0x5a) == 0x2d4e68);
    } else {
        check(copies == 2 && lookups == 6);
        check(memcmp(ram + 0x82000, ram + 0x2dd9d0, 0x28) == 0);
        for (unsigned i = 0; i < lookups; ++i) {
            unsigned pair = 0x2dd9a0 + 8 * i;
            unsigned id = read_guest(pair, 4), addr = read_guest(pair + 4, 4);
            check(gow2_handler(id) == addr && read_guest(table + 4 * id, 4) == addr);
        }
    }
    next = next_timer();
    check(next == 0x2d5428 && r[4].low == 2);
    printf("timer mode=%08x reads=%u copies=%u lookups=%u next=%08x\n",
           timer_mode, timer_reads, copies, lookups, next);
    next = timer2_init();
    check(next == 0x2d4d98 && r[31].low == 0x2d54f8);
    check(read_guest(0x2dda4c, 4) == 0x35f3c0 && read_guest(0x3617c0, 4) == 0x3613c0);
    check_pool(0x35f3c0, 128, 64);
    check_pool(0x3613c0, 64, 16);
    int irq_id = (int32_t)read_guest(0x2dda40, 4);
    check(irq_id >= 0);
    unsigned initial_eie = guest_irq_status() & 0x10000u;
    check(irq_disable() == 0x2d54f8 && program_timer2() == 0x2d5030);
    check(r[2].low == 0 && r[29].low == RAM_SIZE - 16);
    check((guest_irq_status() & 0x10000u) == initial_eie);
    unsigned mode2 = gow2_mmio_read(0x10001010), compare2 = gow2_mmio_read(0x10001020);
    check(mode2 == 0x382 && compare2 == 0xffff);
    next = after_timer2();
    check(next == 0x2d5588);
    printf("timer2 pools=128,64 irq11_id=%d mode=%03x compare=%04x next=%08x\n",
           irq_id, mode2, compare2, next);
    check(check_timer() == 0x2d5608 && check_timer_return() == 0x2d5038);
    check(r[2].low == 1 && r[29].low == RAM_SIZE - 16);
    check(call_worker() == 0x2d0510);
    next = prepare_worker();
    int worker = (int32_t)read_guest(0x2dc9f0, 4);
    int worker_sema = (int32_t)read_guest(0x35b340, 4);
    check(next == 0x2d0768 && worker > 0 && worker_sema > 0);
    check(r[4].low == (unsigned)worker && r[5].low == 0x35b348);
    check(start_worker() == 0x2cf740 && r[4].low == (unsigned)worker && r[5].low == 0x35b348);
    gow2_schedule_worker(r, worker, worker_sema);
#endif
    return 0;
}
