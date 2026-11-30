#include "ps2_runtime.h"
#include "ps2_iop_transport.h"
#include "ps2_runtime_macros.h"
#include "runtime/ee_scheduler.h"
#include "runtime/gs/gs_cpu_backend.h"
#ifdef GRADIUS_HAS_VULKAN_GS
#include "native/parallel_gs.h"
#endif
#ifdef __ORBIS__
#include "ps4/gs_gnm_backend.h"
#include "ps4/movie_player.h"
#endif
#include <raylib.h>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <deque>
#include <map>
#include <mutex>
#include <stdexcept>
#include <thread>

static PS2Runtime& kernel() {
    static PS2Runtime runtime;
    return runtime;
}

extern "C" unsigned char *allocate_guest_memory() {
    auto& mem = kernel().memory();
    return mem.initialize() && kernel().syncCoreSubsystems() ? mem.getRDRAM() : nullptr;
}
extern "C" float guest_fadd(float a, float b) { return FPU_ADD_S(a, b); }
extern "C" float guest_fsub(float a, float b) { return FPU_SUB_S(a, b); }
extern "C" float guest_fmul(float a, float b) { return FPU_MUL_S(a, b); }
extern "C" float guest_fdiv(float a, float b) { return FPU_DIV_S(a, b); }
extern "C" float guest_fsqrt(float a) { return FPU_SQRT_S(a); }
extern "C" int32_t guest_cvt_word(float value) {
    if (value >= 2147483648.0f) return INT32_MAX;
    if (value <= -2147483648.0f) return INT32_MIN;
    if (!std::isfinite(value)) return std::signbit(value) ? INT32_MIN : INT32_MAX;
    return static_cast<int32_t>(value);
}
static R5900Context& guest_context() {
    auto *ctx = kernel().eeScheduler().currentContext();
    return ctx ? *ctx : kernel().cpu();
}
extern "C" unsigned read_fbrst() { return guest_context().vu0_fbrst; }
extern "C" void write_fbrst(unsigned value) {
    if (value & 0x200) kernel().vu1().reset();
    if (value & 2) kernel().vu0().reset();
    guest_context().vu0_fbrst = value & 0xc0c;
}
extern "C" unsigned read_vclip() { return guest_context().vu0_clip_flags; }
extern "C" void write_vclip(unsigned value) { guest_context().vu0_clip_flags = value & 0x00ffffffu; }
extern "C" float read_vi_reg() { return guest_context().vu0_i; }
extern "C" void write_vi_reg(uint32_t bits) { std::memcpy(&guest_context().vu0_i, &bits, 4); }
extern "C" void write_guest_quad_slow(uint32_t addr, uint64_t low, uint64_t high) {
    kernel().memory().write128(addr, _mm_set_epi64x(high, low));
}
extern "C" void write_guest_quad(uint32_t addr, uint64_t low, uint64_t high) {
    write_guest_quad_slow(addr, low, high);
}
static bool iop_booted;
bool gradius_movie_active, gradius_audio_rt_active;
static std::atomic<uint64_t> presented_movie_gif{0};
std::atomic<uint64_t> gradius_pad_state{0x7f7f7f7fffffull};
static void advance_realtime_timers(PS2Memory& mem) {
    static auto last_tick = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    const auto us = std::chrono::duration_cast<std::chrono::microseconds>(now - last_tick).count();
    if (us >= 50) {
        last_tick = now;
        const uint64_t cycles = static_cast<uint64_t>(std::min<int64_t>(us, 20000)) * 295ull;
        const uint32_t mask = mem.advanceEeTimers(cycles);
        for (uint32_t i = 0; i < 4u; ++i) {
            if (mask & (1u << i))
                kernel().eeScheduler().dispatchIrq(false, 9u + i);
        }
    }
}
extern "C" uint64_t read_device(unsigned addr, unsigned width) {
    auto& mem = kernel().memory();
    if (addr == 0x10000000u ||
        (gradius_movie_active && ((addr >= 0x10002000u && addr < 0x10002040u) ||
                                  (addr >= 0x1000b000u && addr < 0x1000b800u)))) {
        advance_realtime_timers(mem);
    }
    switch (width) {
        case 1: return mem.read8(addr);
        case 2: return mem.read16(addr);
        case 4: return mem.read32(addr);
        case 8: return mem.read64(addr);
        default: throw std::runtime_error("Invalid device read width");
    }
}
extern "C" void write_device(unsigned addr, unsigned width, uint64_t value) {
    auto& mem = kernel().memory();
    if (addr == 0x12001000u && (width == 4 || width == 8)) {
        constexpr uint64_t w1c = 0x1full;
        constexpr uint64_t ro = 0x2000ull;
        auto& csr = mem.gs().csr;
        uint64_t expected = csr.load(std::memory_order_acquire);
        uint64_t desired;
        do {
            const uint64_t preserved = expected & (w1c | ro);
            if (width == 4) {
                desired = (expected & 0xffffffff00000000ull) | preserved |
                          (value & ~(w1c | ro) & 0xffffffffull);
            } else {
                desired = preserved | (value & ~(w1c | ro));
            }
            desired &= ~(value & w1c);
        } while (!csr.compare_exchange_weak(expected, desired, std::memory_order_acq_rel));
        return;
    }
    switch (width) {
        case 1: mem.write8(addr, value); break;
        case 2: mem.write16(addr, value); break;
        case 4:
            mem.write32(addr, value);
            if (addr != 0x1000a000u) kernel().drainCompletedDmacHandlers(mem.getRDRAM());
            break;
        case 8:
            mem.write64(addr, value);
            kernel().drainCompletedDmacHandlers(mem.getRDRAM());
            break;
        default: throw std::runtime_error("Invalid device write width");
    }
}

extern "C" void init_kernel_memory(unsigned char *memory) {
    kernel().initializeEeKernelState(memory);
}

extern "C" unsigned registered_handler(unsigned number) {
    uint32_t address = 0;
    if (!kernel().findEeSyscallOverride(number, address))
        throw std::runtime_error("Missing guest syscall handler");
    return address;
}

// The title manages its own allocations between SetupHeap and EndOfHeap.
static constexpr uint32_t main_stack_base = 0x01f00000;
static constexpr uint32_t callback_stack_floor = main_stack_base - 0x40000;
static uint32_t callback_stack_cursor = main_stack_base;

extern "C" void runtime_syscall(unsigned pc, void *registers, unsigned char *memory) {
    auto& runtime = kernel();
    auto& cpu = runtime.cpu();
    static_assert(sizeof(cpu.r) == 32 * 16);
    std::memcpy(cpu.r, registers, sizeof(cpu.r));
    cpu.pc = pc;
    runtime.handleSyscall(memory, &cpu);
    if (getRegU32(&cpu, 3) == 0x3d) {
        if (runtime.guestHeapBase() != 0x004bf780 || runtime.guestHeapLimit() != main_stack_base)
            throw std::runtime_error("Unexpected configured guest heap");
        runtime.configureGuestHeap(runtime.guestHeapBase(), callback_stack_floor);
    }
    std::memcpy(registers, cpu.r, sizeof(cpu.r));
}

extern "C" unsigned read_timer_mode() {
    return kernel().memory().read32(0x10001810u);
}

extern "C" void set_timer_compare_for_test() {
    kernel().memory().write32(0x10001810u, 1u << 8);
}


extern "C" unsigned guest_irq_status() { return guest_context().cop0_status; }
extern "C" void guest_write_cop0(unsigned reg, uint32_t value) {
    auto& ctx = guest_context();
    if (reg == 12) ctx.cop0_status = value;
    else if (reg == 30) ctx.cop0_errorepc = value;
}
extern "C" unsigned guest_eret() {
    auto& ctx = guest_context();
    const bool error_level = (ctx.cop0_status & 4) != 0;
    ctx.cop0_status &= ~(error_level ? 4u : 2u);
    return error_level ? ctx.cop0_errorepc : ctx.cop0_epc;
}
extern "C" void guest_set_eie(int enabled) {
    auto& status = guest_context().cop0_status;
    status = (status & ~0x10000u) | (enabled ? 0x10000u : 0u);
}
extern "C" unsigned timer2_read(unsigned addr) { return kernel().memory().read32(addr); }
extern "C" void timer2_write(unsigned addr, unsigned value) { kernel().memory().write32(addr, value); }

extern "C" unsigned run_guest_irq11(void *regs);
extern "C" unsigned resume_guest_main(void *regs);
static bool returned_irq, resumed_main;
static decltype(R5900Context::r) interrupted_regs;
static uint32_t callback_stack_top;
static void run_block(uint8_t *, R5900Context *, PS2Runtime *);
static void timer_callback(uint8_t *memory, R5900Context *ctx, PS2Runtime *runtime) {
    if (returned_irq) {
        run_block(memory, ctx, runtime);
        return;
    }
    if (ctx->pc != 0x10ac40 || getRegU32(ctx, 4) != 11 ||
        !callback_stack_top || getRegU32(ctx, 29) != callback_stack_top ||
        !(runtime->memory().read32(0x10001010) & 0x400))
        throw std::runtime_error("Unexpected timer callback context");
    ctx->pc = run_guest_irq11(ctx->r);
    if (ctx->pc != 0 || getRegU32(ctx, 29) != callback_stack_top || getRegU32(ctx, 2) != 0)
        throw std::runtime_error("IRQ handler did not return with restored stack");
    returned_irq = true;
}
extern "C" unsigned execute_guest_block(unsigned, void *, float *, float *, uint32_t *, uint64_t *, uint64_t *, uint64_t *, uint64_t *, uint32_t *, void *, void *, float *, unsigned, unsigned *, unsigned *, unsigned *);
extern "C" unsigned char *guest_ram();
static unsigned blocks_executed;
static bool windowed_mode() {
#ifdef __ORBIS__
    return true;
#else
    static const bool enabled = []() {
        const char *env = std::getenv("GRADIUS_WINDOW");
        return env && *env && *env != '0';
    }();
    return enabled;
#endif
}
static std::mutex movie_frame_mutex;
static std::vector<uint8_t> movie_rgba;
static uint32_t movie_width, movie_height;

extern "C" void present_movie_frame(unsigned stack) {
    static const bool capture = std::getenv("GRADIUS_FRAME_PPM") != nullptr;
    if (!windowed_mode() && !capture) return;
    auto& mem = kernel().memory();
    const auto w = mem.read32(stack + 0x160), h = mem.read32(stack + 0x164);
    if (!w || !h || w > 768 || h > 512) return;
    const uint8_t* tiles[6];
    for (unsigned i = 0; i < 6; ++i) {
        const uint32_t addr = mem.read32(stack + 0x210 + 4 * i) & 0x1fffffffu;
        if (!addr || addr > (32u << 20) - 256 * 256 * 4) return;
        tiles[i] = guest_ram() + addr;
    }
    // The movie converter stores the top and bottom tile of each column together.
    std::lock_guard lock(movie_frame_mutex);
    movie_rgba.resize(size_t(w) * h * 4);
    for (unsigned y = 0; y < h; ++y) {
        for (unsigned x = 0; x < w; x += 256) {
            const auto* row = tiles[2 * (x / 256) + y / 256] + (y % 256) * 256 * 4;
            std::memcpy(movie_rgba.data() + (size_t(y) * w + x) * 4, row, std::min(256u, w - x) * 4);
        }
    }
    movie_width = w;
    movie_height = h;
    presented_movie_gif.store(mem.gifCopyCount(), std::memory_order_release);
}
static bool copy_display(GS& gs, std::vector<uint8_t>& rgba, uint32_t& width, uint32_t& height) {
    if (presented_movie_gif.load(std::memory_order_acquire)) {
        std::lock_guard lock(movie_frame_mutex);
        rgba = movie_rgba;
        width = movie_width;
        height = movie_height;
        return true;
    }
    gs.latchHostPresentationFrame();
    return gs.copyLatchedHostPresentationFrame(rgba, width, height);
}
static bool quiet_mode() {
    static const bool enabled = []() {
        const char *env = std::getenv("GRADIUS_QUIET");
        return windowed_mode() || (env && *env && *env != '0');
    }();
    return enabled;
}
static unsigned block_limit() {
    static const unsigned limit = []() {
        const char *env = std::getenv("GRADIUS_BLOCK_LIMIT");
        return env && *env ? static_cast<unsigned>(std::strtoul(env, nullptr, 10)) : 30000000u;
    }();
    return limit;
}
static bool worker_ran, worker_waited, sif_dma_called, cd_initialized, reset_requested;
static FILE *disc_image;
static unsigned disc_stride, disc_offset;
static bool read_disc_sector(unsigned sector, unsigned char *out) {
    return disc_image && fseeko(disc_image, (off_t)sector * disc_stride + disc_offset, SEEK_SET) == 0 &&
           fread(out, 1, 2048, disc_image) == 2048;
}
extern "C" int mount_guest_disc(const char *path) {
    disc_image = fopen(path, "rb");
    if (!disc_image) return 0;
    unsigned char sector[2048];
    for (unsigned stride : {2048u, 2352u}) {
        disc_stride = stride;
        disc_offset = stride == 2352 ? 24 : 0;
        if (read_disc_sector(16, sector) && !memcmp(sector, "\1CD001\1", 7)) return 1;
    }
    return 0;
}
static uint32_t little_word(const uint8_t *data) {
    uint32_t result;
    std::memcpy(&result, data, sizeof(result));
    return result;
}
struct DiscExtent { uint32_t sector, size; };
static std::vector<uint8_t> read_extent(DiscExtent extent) {
    if (extent.size > 32u << 20) throw std::runtime_error("Oversized disc extent");
    std::vector<uint8_t> data(extent.size);
    for (size_t pos = 0; pos < data.size(); pos += 2048) {
        uint8_t sector[2048];
        if (!read_disc_sector(extent.sector++, sector)) throw std::runtime_error("Truncated disc extent");
        std::memcpy(data.data() + pos, sector, std::min(sizeof(sector), data.size() - pos));
    }
    return data;
}
static DiscExtent find_entry(DiscExtent dir, std::string_view name) {
    auto data = read_extent(dir);
    for (size_t pos = 0; pos < data.size();) {
        const auto *record = data.data() + pos;
        const unsigned len = record[0];
        if (!len) { pos += 2048 - pos % 2048; continue; }
        if (len > data.size() - pos || len < 34 || record[32] > len - 33)
            throw std::runtime_error("Invalid ISO directory");
        if (name == std::string_view(reinterpret_cast<const char *>(record + 33), record[32]))
            return {little_word(record + 2), little_word(record + 10)};
        pos += len;
    }
    throw std::runtime_error("Missing IOP reboot path");
}
// Verify the pinned startup's first asset in the EE buffers before waking its reader.
static std::vector<uint8_t> expected_font;
static size_t font_offset;
static uint32_t font_destination, font_count;
// sceCdSearchFile and sceCdRead must agree on physical disc sector numbers.
bool gradius_disc_lookup(std::string_view path, uint8_t (&record)[32]) {
    if (path.starts_with("cdrom0:")) path.remove_prefix(7);
    if (path.starts_with("cdrom:")) path.remove_prefix(6);
    try {
        auto pvd = read_extent({16, 2048});
        DiscExtent entry{little_word(pvd.data() + 158), little_word(pvd.data() + 166)};
        std::string_view leaf;
        while (!path.empty()) {
            auto start = path.find_first_not_of("/\\");
            if (start == path.npos) break;
            path.remove_prefix(start);
            auto end = path.find_first_of("/\\");
            leaf = path.substr(0, end);
            entry = find_entry(entry, leaf);
            path.remove_prefix(end == path.npos ? path.size() : end);
        }
        if (leaf.empty()) return false;
        if (leaf == "FONT16.IGB;1" && expected_font.empty())
            expected_font = read_extent(entry);
        std::memcpy(record, &entry.sector, 4);
        std::memcpy(record + 4, &entry.size, 4);
        std::memcpy(record + 8, leaf.data(), std::min<size_t>(16, leaf.size()));
        if (!quiet_mode()) fprintf(stderr, "CD search %.*s lsn=%u size=%u\n", (int)leaf.size(), leaf.data(), entry.sector, entry.size);
        return true;
    } catch (const std::runtime_error&) {
        return false;
    }
}
#ifdef __ORBIS__
bool openingMovieStartPressed() {
    return (gradius_pad_state.load(std::memory_order_acquire) & 8) == 0;
}

void publishOpeningMovieFrame(std::vector<uint8_t>& rgba) {
    std::lock_guard lock(movie_frame_mutex);
    movie_width = 640;
    movie_height = 448;
    movie_rgba.swap(rgba);
    presented_movie_gif.fetch_add(1, std::memory_order_release);
}

extern "C" int play_native_guest_movie() {
    // The caller passes this same guest filename to its CD open routine.
    const unsigned addr = little_word(guest_ram() + 0x4bb640);
    if (addr >= (32u << 20)) return 0;
    const char* name = reinterpret_cast<const char*>(guest_ram()+addr);
    const size_t bound = std::min<size_t>(256, (32u << 20)-addr);
    const size_t length = strnlen(name, bound);
    if (length == bound) return 0;
    std::string_view path(name,length);
    if (!path.ends_with("MOVIE0.PSS") && !path.ends_with("MOVIE0.PSS;1")) return 0;
    if (const char* renderer = std::getenv("GRADIUS_GS"); renderer && std::strcmp(renderer,"gnm")) return 0;
    if (const char* skip = std::getenv("GRADIUS_SKIP_MOVIES"); skip && *skip && *skip != '0') return 0;

    uint8_t record[32]{};
    if (!gradius_disc_lookup(path, record)) return 0;
    const unsigned size = little_word(record+4);
    if (!size || size > (128u<<20)) return 0;
    auto sector = little_word(record);
    if (fseeko(disc_image, off_t(sector)*disc_stride, SEEK_SET)) return 0;
    std::vector<uint8_t> stream(size);
    std::vector<uint8_t> chunk(128*disc_stride);
    for (size_t pos=0; pos<size;) {
        const size_t sectors = std::min<size_t>(128, (size-pos+2047)/2048);
        if (fread(chunk.data(), disc_stride, sectors, disc_image) != sectors) return 0;
        for (size_t i=0; i<sectors; ++i) {
            size_t n = std::min<size_t>(2048,size-pos);
            std::memcpy(stream.data()+pos,chunk.data()+i*disc_stride+disc_offset,n);
            pos += n;
        }
    }
    bool played = playOpeningMovie(stream);
    presented_movie_gif.store(0, std::memory_order_release);
    return played;
}
#endif
bool gradius_disc_read(uint32_t lsn, uint32_t count, uint8_t *data) {
    if (disc_stride == 2048u && disc_offset == 0u && disc_image && count > 0u) {
        if (fseeko(disc_image, (off_t)lsn * 2048, SEEK_SET) != 0 ||
            fread(data, 2048, count, disc_image) != count)
            return false;
    } else {
        for (uint32_t i = 0; i < count; ++i)
            if (!read_disc_sector(lsn + i, data + size_t(i) * 2048)) return false;
    }
    if (!quiet_mode()) fprintf(stderr, "CD read lsn=%u sectors=%u\n", lsn, count);
    return true;
}
// LOADFILE search uses the IRX internal name from PT_SCE_IOPMOD.
static std::map<std::string, int32_t, std::less<>> iop_module_ids;
static void remember_module(const uint8_t *image, size_t size, int32_t id) {
    if (id <= 0 || size < 52 || std::memcmp(image, "\x7f" "ELF", 4)) return;
    uint32_t pos = little_word(image + 28);
    const unsigned stride = image[42] | (image[43] << 8);
    const unsigned count = image[44] | (image[45] << 8);
    if (stride < 32 || pos > size || count > (size - pos) / stride) return;
    for (unsigned i = 0; i < count; ++i, pos += stride) {
        const auto *ph = image + pos;
        if (little_word(ph) != 0x70000080) continue;
        const auto offset = little_word(ph + 4), length = little_word(ph + 16);
        if (offset > size || length > size - offset || length <= 26) continue;
        const char *name = reinterpret_cast<const char *>(image + offset + 26);
        const auto bytes = strnlen(name, length - 26);
        if (bytes && bytes < length - 26) iop_module_ids.emplace(std::string(name, bytes), id);
    }
}
static bool post_boot_cd_call, game_file_service;
static void boot_iop(PS2Runtime& runtime) {
    auto pvd = read_extent({16, 2048});
    DiscExtent root{little_word(pvd.data() + 158), little_word(pvd.data() + 166)};
    auto image = read_extent(find_entry(find_entry(root, "MODULES"), "IOPRP280.IMG;1"));
    if (image.size() < 32 || memcmp(image.data() + 16, "ROMDIR", 6))
        throw std::runtime_error("Missing ROMDIR");
    const auto table_size = little_word(image.data() + 28);
    if (table_size > image.size() || table_size % 16) throw std::runtime_error("Invalid ROMDIR");
    PS2IopTransport::reset(&runtime);
    iop_module_ids.clear();
    size_t offset = 0;
    for (unsigned i = 0; i < table_size; i += 16) {
        const auto *ent = image.data() + i;
        if (!ent[0]) break;
        const std::string_view name(reinterpret_cast<const char *>(ent), strnlen(reinterpret_cast<const char *>(ent), 10));
        const auto size = little_word(ent + 12);
        if (offset > image.size() || size > image.size() - offset)
            throw std::runtime_error("Truncated IOP module");
        if (name == "EESYNC" || name == "LOADFILE" || name == "CDVDFSV" || name == "FILEIO") {
            auto stage = runtime.allocateIopMemory(size);
            if (!stage || !runtime.writeIopMemory(stage, image.data() + offset, size))
                throw std::runtime_error("Cannot stage IOP module");
            auto result = runtime.loadIopModuleBuffer(stage);
            runtime.freeIopMemory(stage);
            fprintf(stderr, "IOP %.*s module=%d start=%d\n", (int)name.size(), name.data(), result.moduleId, result.startResult);
            remember_module(image.data() + offset, size, result.moduleId);
            if (name == "EESYNC") iop_booted = result.moduleId > 0 && result.startResult == 0;
        }
        offset += (size + 15u) & ~15u;
    }
}
static uint32_t receive;
static bool sif_inbox_armed;
static std::deque<std::vector<uint8_t>> incoming_sif;
static void deliver_iop_command(PS2Runtime& runtime) {
    if (incoming_sif.empty() || !sif_inbox_armed || !receive || guest_ram()[receive]) return;
    sif_inbox_armed = false;
    const auto& packet = incoming_sif.front();
    std::memcpy(guest_ram() + receive, packet.data(), packet.size());
    incoming_sif.pop_front();
    if (!quiet_mode()) fprintf(stderr, "SIF inbox delivered at %08x\n", receive);
    runtime.eeScheduler().dispatchIrq(true, 5);
}
extern "C" bool __real__ZN9ps2_stubs18dispatchSifCommandEPhP10PS2RuntimejPKvm(
    uint8_t *, PS2Runtime *, uint32_t, const void *, size_t);
extern "C" bool __wrap__ZN9ps2_stubs18dispatchSifCommandEPhP10PS2RuntimejPKvm(
    uint8_t *ram, PS2Runtime *runtime, uint32_t id, const void *data, size_t size) {
    if ((id & 0x80000000u) || !receive || !data || size < 16 || size > 112 ||
        receive > (32u << 20) - 112)
        return __real__ZN9ps2_stubs18dispatchSifCommandEPhP10PS2RuntimejPKvm(ram, runtime, id, data, size);
    const auto *bytes = static_cast<const uint8_t *>(data);
    if (!quiet_mode()) fprintf(stderr, "IOP sends SIF command %08x bytes=%zu\n", id, size);
    incoming_sif.emplace_back(bytes, bytes + size);
    deliver_iop_command(*runtime);
    return true;
}
// Respond to the two INIT_CMD packets transferred to IOP RAM. The kernel
// queues DMA cause 5 on successful transfer; the EE ISR consumes the reply.
static void handle_sif_command(PS2Runtime& runtime, R5900Context *ctx, uint32_t first, unsigned count) {
    const uint32_t list = first + (count - 1) * 16;

    auto& mem = runtime.memory();
    const auto size = mem.read32(list + 8);
    static uint32_t cd_server, cd_buffer;
    if (size == 104) {
        uint32_t reset[26]{};
        if (runtime.readIopMemory(mem.read32(list + 4), reset, size) &&
            reset[2] == 0x80000003 && reset[4] <= 80) {
            constexpr char request[] = "rom0:UDNL cdrom0:\\MODULES\\IOPRP280.IMG;1";
            reset_requested = reset[4] == sizeof(request) - 1 &&
                              !std::memcmp(reset + 6, request, sizeof(request) - 1);
            fprintf(stderr, "SIF RESET arg=%.*s flags=%08x\n", (int)reset[4],
                    reinterpret_cast<const char*>(reset + 6), reset[5]);
            if (!reset_requested) throw std::runtime_error("Unexpected IOP reboot command");
            incoming_sif.clear();
            sif_inbox_armed = false;
            receive = cd_server = cd_buffer = 0;
            iop_booted = false;
            boot_iop(runtime);
            if (!iop_booted) throw std::runtime_error("IOP synchronization module failed");
            return;
        }
    }
    if (size < 16 || size > 64) return;
    uint32_t packet[16]{};
    if (!runtime.readIopMemory(mem.read32(list + 4), packet, size) ||
        (packet[0] & 255) != size) return;
    const uint32_t cid = packet[2];
    if (cid == 0x80000002 && size == 20 && packet[3] == 0) {
        if (packet[4] > (32u << 20) - 112) throw std::runtime_error("Invalid EE SIF inbox");
        receive = packet[4];
        sif_inbox_armed = true;
        return;
    }
    if (!receive || receive > (32u << 20) - 64) return;
    if (cid == 0x80000002 && size == 16 && packet[3] == 1) {
        const uint32_t reply[] = {24, 0, 0x80000001, 0, 0, 1};
        std::memcpy(guest_ram() + receive, reply, sizeof(reply));
        fprintf(stderr, "SIF INIT_CMD delivered SET_SREG(0,1) at %08x\n", receive);
    } else if (cid == 0x80000009 && size >= 36) {
        uint32_t server = 0, buffer = 0;
        if (packet[8] == 0x80000592 && disc_image) {
            if (!cd_server) {
                cd_server = runtime.allocateIopMemory(64);
                cd_buffer = runtime.allocateIopMemory(4096, 64);
                if (!cd_server || !cd_buffer) throw std::runtime_error("Cannot allocate CDVD init endpoint");
            }
            server = cd_server;
            buffer = cd_buffer;
        } else if (PS2IopTransport::canBindRpc(&runtime, packet[8])) {
            server = runtime.allocateIopMemory(64);
            buffer = runtime.allocateIopMemory(4096, 64);
            if (!server || !buffer) throw std::runtime_error("Cannot allocate IOP server buffers");
            runtime.writeIopMemory(server, &packet[8], sizeof(uint32_t));
        }
        const uint32_t reply[] = {48, 0, 0x80000008, packet[3], packet[4], packet[5], packet[6],
                                  packet[7], cid, server, buffer, 0};
        std::memcpy(guest_ram() + receive, reply, sizeof(reply));
        fprintf(stderr, "SIF BIND sid=%08x server=%08x\n", packet[8], server);
    } else if (cid == 0x8000000a && size >= 56 && cd_server && packet[13] == cd_server &&
               packet[8] == 0 && packet[9] == 4 && packet[11] == 16) {
        uint32_t mode;
        const uint32_t dest = packet[10] & 0x1fffffffu;
        if (dest > (32u << 20) - 16 || !runtime.readIopMemory(cd_buffer, &mode, 4))
            throw std::runtime_error("Invalid CDVD init transfer");
        const uint32_t init[] = {1, 0x0205, 0x0205, 0};
        std::memcpy(guest_ram() + dest, init, sizeof(init));
        const uint32_t reply[] = {48, 0, 0x80000008, packet[3], packet[4], packet[5], packet[6],
                                  packet[7], cid, 0, 0, 0};
        std::memcpy(guest_ram() + receive, reply, sizeof(reply));
        cd_initialized = true;
        fprintf(stderr, "CDVD init mode=%u delivered to %08x\n", mode, dest);
    } else if (cid == 0x8000000a && size == 64 && packet[13]) {
        ps2x::iop::RpcRequest request{};
        if (!runtime.readIopMemory(packet[13], &request.sid, 4) ||
            !PS2IopTransport::canBindRpc(&runtime, request.sid))
            throw std::runtime_error("Unbound RPC server");
        request.clientAddress = packet[7];
        request.serverAddress = packet[13];
        request.function = packet[8];
        if (packet[9]) {
            if (count != 2 || mem.read32(first + 8) < packet[9])
                throw std::runtime_error("Missing RPC payload transfer");
            request.send = {mem.read32(first), packet[9]};
        }
        request.receive = {packet[10], packet[11]};
        ps2x::iop::RpcResult result{};
        if (request.sid == 0x12114 && request.function == 6 && font_offset < expected_font.size()) {
            if (request.send.size != 32) throw std::runtime_error("Unexpected font read request");
            font_destination = mem.read32(request.send.address + 4);
            font_count = mem.read32(request.send.address + 8);
            if (font_count > expected_font.size() - font_offset ||
                font_destination > (32u << 20) - font_count)
                throw std::runtime_error("Font read exceeds guest buffers");
        }
        if (request.sid == 0x80000006 && request.function == 0) {
            // The pinned IOP lacks modload:7/15. Serve its LOADFILE request
            // from the mounted ISO and execute the requested IRX entry point.
            const auto src = request.send.address & 0x1fffffffu;
            const auto dst = request.receive.address & 0x1fffffffu;
            if (request.send.size != 512 || request.receive.size != 8 ||
                src > (32u << 20) - 512 || dst > (32u << 20) - 8)
                throw std::runtime_error("Invalid LOADFILE buffers");
            const auto *arg = guest_ram() + src;
            const auto arg_size = little_word(arg);
            const char *path = reinterpret_cast<const char *>(arg + 8);
            const std::string_view full(path, strnlen(path, 252));
            constexpr std::string_view prefix = "cdrom0:\\MODULES\\";
            if (!full.starts_with(prefix) || arg_size > 252)
                throw std::runtime_error("Unexpected LOADFILE module path or arguments");
            auto pvd = read_extent({16, 2048});
            DiscExtent root{little_word(pvd.data() + 158), little_word(pvd.data() + 166)};
            auto image = read_extent(find_entry(find_entry(root, "MODULES"), full.substr(prefix.size())));
            auto stage = runtime.allocateIopMemory(image.size());
            if (!stage || !runtime.writeIopMemory(stage, image.data(), image.size()))
                throw std::runtime_error("Cannot stage requested IRX");
            auto module = runtime.loadIopModuleBuffer(stage, arg + 260, arg_size);
            runtime.freeIopMemory(stage);
            remember_module(image.data(), image.size(), module.moduleId);
            const int32_t reply[] = {module.moduleId, module.startResult};
            std::memcpy(guest_ram() + dst, reply, sizeof(reply));
            fprintf(stderr, "LOADFILE %.*s id=%d start=%d\n", (int)full.size(), path,
                    module.moduleId, module.startResult);
            if (full.ends_with("CDVDSTM.IRX;1")) gradius_audio_rt_active = true;
            result.handled = true;
        } else if (request.sid == 0x80000006 && request.function == 9) {
            const auto src = request.send.address & 0x1fffffffu;
            const auto dst = request.receive.address & 0x1fffffffu;
            if (request.send.size != 512 || request.receive.size != 4 ||
                src > (32u << 20) - 512 || dst > (32u << 20) - 4)
                throw std::runtime_error("Invalid module search buffers");
            const char *name = reinterpret_cast<const char *>(guest_ram() + src + 8);
            const auto length = strnlen(name, 252);
            if (length == 252) throw std::runtime_error("Unterminated module name");
            const auto found = iop_module_ids.find(std::string_view(name, length));
            const int32_t id = found == iop_module_ids.end() ? -202 : found->second;
            std::memcpy(guest_ram() + dst, &id, sizeof(id));
            fprintf(stderr, "IOP module search %s -> %d\n", name, id);
            result.handled = true;
        } else if (request.sid == 0x80000595u && request.function == 9u && request.send.size >= 16) {
            static uint32_t st_lsn = 0, st_bufmax = 64, st_logs = 0;
            const auto src = request.send.address & 0x1fffffffu;
            const auto dst = request.receive.address & 0x1fffffffu;
            uint32_t w[5]{};
            std::memcpy(w, guest_ram() + src, std::min<size_t>(sizeof(w), request.send.size));
            uint32_t ret = 1;
            switch (w[3]) {
                case 1: st_lsn = w[0]; gradius_movie_active = true; ret = 1; break; // START
                case 2: { // READ
                    const uint32_t n = w[1];
                    const uint32_t ee_buf = w[2] & 0x1fffffffu;
                    const bool skip_movies = std::getenv("GRADIUS_SKIP_MOVIES") && *std::getenv("GRADIUS_SKIP_MOVIES") != '0';
                    if (n && ee_buf <= (32u << 20) && uint64_t(n) * 2048 <= (32u << 20) - ee_buf) {
                        if (skip_movies) {
                            std::memset(guest_ram() + ee_buf, 0, size_t(n) * 2048);
                            guest_ram()[ee_buf + 2] = 0x01;
                            guest_ram()[ee_buf + 3] = 0xb9; // MPEG2 Program End Code
                            st_lsn += n;
                            ret = n;
                        } else if (gradius_disc_read(st_lsn, n, guest_ram() + ee_buf)) {
                            st_lsn += n;
                            ret = n;
                        } else {
                            ret = 0;
                        }
                    } else {
                        ret = 0;
                    }
                    break;
                }
                case 3: // STOP
                    gradius_movie_active = false;
                    presented_movie_gif.store(0, std::memory_order_release);
                    ret = 1;
                    break;
                case 4: case 9: st_lsn = w[0]; ret = 1; break; // SEEK / SEEKF
                case 5: st_bufmax = w[0] ? w[0] : 64; ret = 1; break; // INIT
                case 6: ret = st_bufmax; break; // STAT
                case 7: case 8: ret = 1; break; // PAUSE / RESUME
                default: ret = 0; break;
            }
            if (request.receive.size >= 4 && dst <= (32u << 20) - 4)
                std::memcpy(guest_ram() + dst, &ret, 4);
            if (request.receive.size >= 8 && dst <= (32u << 20) - 8) {
                uint32_t zero = 0;
                std::memcpy(guest_ram() + dst + 4, &zero, 4);
            }
            if (st_logs < 20) {
                fprintf(stderr, "CD stream cmd=%u w0=%u w1=%u w2=%08x -> %u\n", w[3], w[0], w[1], w[2], ret);
                ++st_logs;
            }
            result.handled = true;
        } else {
            result = PS2IopTransport::handleRpc(&runtime, guest_ram(), ctx, request);
        }
        if (!quiet_mode())
            fprintf(stderr, "IOP RPC sid=%08x function=%x recv=%u handled=%d result=%x\n",
                    request.sid, request.function, packet[11], result.handled,
                    packet[11] >= 4 ? mem.read32(packet[10]) : 0);
        if (!result.handled) throw std::runtime_error("Unimplemented IOP RPC");
        if (iop_booted && request.sid == 0x80000593 && request.function == 0x22 &&
            request.receive.size == 4 && mem.read32(request.receive.address) == 1)
            post_boot_cd_call = true;
        if (iop_booted && request.sid == 0x12114 && request.function == 0x13) game_file_service = true;
        const uint32_t reply[] = {48, 0, 0x80000008, packet[3], packet[4], packet[5], packet[6],
                                  packet[7], cid, 0, 0, 0};
        std::memcpy(guest_ram() + receive, reply, sizeof(reply));
    } else {
        fprintf(stderr, "SIF pending cmd=%08x size=%u\n", cid, size);
        runtime.eeScheduler().requestStop();
    }
}
static void capture_display(GS& gs) {
    const char *path = std::getenv("GRADIUS_FRAME_PPM");
    if (!path || !*path) return;
    std::vector<uint8_t> rgba;
    uint32_t width = 0, height = 0;
    if (!copy_display(gs, rgba, width, height) ||
        !width || !height || rgba.size() != uint64_t(width) * height * 4) {
        fprintf(stderr, "GS has no display image at this stop\n");
        return;
    }
    std::ofstream output(path, std::ios::binary);
    output << "P6\n" << width << ' ' << height << "\n255\n";
    size_t changed = 0;
    for (size_t i = 0; i < rgba.size(); i += 4) {
        if (std::memcmp(rgba.data(), rgba.data() + i, 3)) ++changed;
        output.write(reinterpret_cast<const char *>(rgba.data() + i), 3);
    }
    output.close();
    if (!output) throw std::runtime_error("Could not save GS display image");
    fprintf(stderr, "Captured display %ux%u pixels differing from first=%zu\n", width, height, changed);
    const auto& gsr = kernel().memory().gs();
    fprintf(stderr, "GS regs pmode=%016llx dispfb1=%016llx dispfb2=%016llx display1=%016llx display2=%016llx\n",
            (unsigned long long)gsr.pmode, (unsigned long long)gsr.dispfb1, (unsigned long long)gsr.dispfb2,
            (unsigned long long)gsr.display1, (unsigned long long)gsr.display2);
}
static Texture2D window_tex{};
static uint32_t window_tex_w = 0, window_tex_h = 0;
static std::vector<uint8_t> window_rgba;
static void poll_pad_input() {
    uint16_t btns = 0xFFFFu;
    auto press = [&](unsigned bit, bool down) { if (down) btns &= static_cast<uint16_t>(~(1u << bit)); };
    const bool gp = IsGamepadAvailable(0);
    auto gbtn = [&](int b) { return gp && IsGamepadButtonDown(0, b); };
    press(0, IsKeyDown(KEY_RIGHT_SHIFT) || IsKeyDown(KEY_TAB) || gbtn(GAMEPAD_BUTTON_MIDDLE_LEFT));   // Select
    press(1, IsKeyDown(KEY_LEFT_CONTROL) || gbtn(GAMEPAD_BUTTON_LEFT_THUMB));                         // L3
    press(2, IsKeyDown(KEY_RIGHT_CONTROL) || gbtn(GAMEPAD_BUTTON_RIGHT_THUMB));                       // R3
    press(3, IsKeyDown(KEY_ENTER) || gbtn(GAMEPAD_BUTTON_MIDDLE_RIGHT));                              // Start
    press(4, IsKeyDown(KEY_UP) || IsKeyDown(KEY_W) || gbtn(GAMEPAD_BUTTON_LEFT_FACE_UP));             // Up
    press(5, IsKeyDown(KEY_RIGHT) || IsKeyDown(KEY_D) || gbtn(GAMEPAD_BUTTON_LEFT_FACE_RIGHT));       // Right
    press(6, IsKeyDown(KEY_DOWN) || IsKeyDown(KEY_S) || gbtn(GAMEPAD_BUTTON_LEFT_FACE_DOWN));         // Down
    press(7, IsKeyDown(KEY_LEFT) || IsKeyDown(KEY_A) || gbtn(GAMEPAD_BUTTON_LEFT_FACE_LEFT));         // Left
    press(8, IsKeyDown(KEY_ONE) || gbtn(GAMEPAD_BUTTON_LEFT_TRIGGER_2));                              // L2
    press(9, IsKeyDown(KEY_THREE) || gbtn(GAMEPAD_BUTTON_RIGHT_TRIGGER_2));                           // R2
    press(10, IsKeyDown(KEY_Q) || gbtn(GAMEPAD_BUTTON_LEFT_TRIGGER_1));                               // L1
    press(11, IsKeyDown(KEY_E) || gbtn(GAMEPAD_BUTTON_RIGHT_TRIGGER_1));                              // R1
    press(12, IsKeyDown(KEY_V) || IsKeyDown(KEY_I) || gbtn(GAMEPAD_BUTTON_RIGHT_FACE_UP));            // Triangle
    press(13, IsKeyDown(KEY_C) || IsKeyDown(KEY_L) || gbtn(GAMEPAD_BUTTON_RIGHT_FACE_RIGHT));         // Circle
    press(14, IsKeyDown(KEY_X) || IsKeyDown(KEY_K) || IsKeyDown(KEY_SPACE) || gbtn(GAMEPAD_BUTTON_RIGHT_FACE_DOWN)); // Cross
    press(15, IsKeyDown(KEY_Z) || IsKeyDown(KEY_J) || gbtn(GAMEPAD_BUTTON_RIGHT_FACE_LEFT));          // Square
    auto to_axis = [](float v) -> uint8_t {
        const float c = std::max(-1.0f, std::min(1.0f, v));
        return static_cast<uint8_t>(std::lround((c + 1.0f) * 127.5f));
    };
    uint8_t lx = 0x7Fu, ly = 0x7Fu, rx = 0x7Fu, ry = 0x7Fu;
    if (gp) {
        lx = to_axis(GetGamepadAxisMovement(0, GAMEPAD_AXIS_LEFT_X));
        ly = to_axis(GetGamepadAxisMovement(0, GAMEPAD_AXIS_LEFT_Y));
        rx = to_axis(GetGamepadAxisMovement(0, GAMEPAD_AXIS_RIGHT_X));
        ry = to_axis(GetGamepadAxisMovement(0, GAMEPAD_AXIS_RIGHT_Y));
    }
    if (IsKeyDown(KEY_LEFT) || IsKeyDown(KEY_A)) lx = 0x00u;
    else if (IsKeyDown(KEY_RIGHT) || IsKeyDown(KEY_D)) lx = 0xFFu;
    if (IsKeyDown(KEY_UP) || IsKeyDown(KEY_W)) ly = 0x00u;
    else if (IsKeyDown(KEY_DOWN) || IsKeyDown(KEY_S)) ly = 0xFFu;
    const uint64_t packed = static_cast<uint64_t>(btns) |
                            (static_cast<uint64_t>(rx) << 16) | (static_cast<uint64_t>(ry) << 24) |
                            (static_cast<uint64_t>(lx) << 32) | (static_cast<uint64_t>(ly) << 40);
    gradius_pad_state.store(packed, std::memory_order_release);
}
static void pump_window(PS2Runtime& runtime) {
    poll_pad_input();
    // During playback the EE publishes after all six tiles have been submitted.
    // During gameplay, only latch & upload when the game flips DISPFB or has new GS activity (throttled).
    const auto movie_gif = presented_movie_gif.load(std::memory_order_acquire);
    static uint64_t last_movie_gif = 0;
    static uint64_t last_dispfb = 0;
    static uint64_t last_gs_activity = 0;
    static uint64_t last_present_vblank = 0;
    static auto last_fallback_latch = std::chrono::steady_clock::now();
    static auto fps_window_start = std::chrono::steady_clock::now();
    static unsigned fps_frames = 0;
    static double display_fps = 0.0;
    static bool show_fps_overlay = true;
    if (IsKeyPressed(KEY_F3)) show_fps_overlay = !show_fps_overlay;
    const auto now = std::chrono::steady_clock::now();
    bool new_frame = false;
    if (movie_gif) {
        new_frame = (movie_gif != last_movie_gif);
        last_movie_gif = movie_gif;
    } else {
        last_movie_gif = 0;
        const auto& gsr = runtime.memory().gs();
        const uint64_t dispfb = gsr.dispfb1 ^ (gsr.dispfb2 * 0x9e3779b97f4a7c15ull);
        const uint64_t gs_activity = runtime.memory().gsWriteCount() +
                                     runtime.memory().gifCopyCount() +
                                     runtime.gs().nativePackedGIFPacketCount();
        const uint64_t vblank = gsr.vsyncTick.load(std::memory_order_acquire);
        // A game can redraw the same display buffer on consecutive fields.
        if (dispfb != last_dispfb || (gs_activity != last_gs_activity && vblank != last_present_vblank)) {
            last_present_vblank = vblank;
            last_dispfb = dispfb;
            last_gs_activity = gs_activity;
            last_fallback_latch = now;
            new_frame = true;
        } else if (gs_activity != last_gs_activity &&
                   (now - last_fallback_latch) >= std::chrono::milliseconds(33)) {
            last_gs_activity = gs_activity;
            last_fallback_latch = now;
            new_frame = true;
        }
    }
#ifdef __ORBIS__
    if (new_frame) {
        bool presented_movie = false;
        if (movie_gif) {
            std::lock_guard lock(movie_frame_mutex);
            if (movie_width && movie_height &&
                movie_rgba.size() == size_t(movie_width) * movie_height * 4) {
                presented_movie = ps4GnmPresentMovieRgba(movie_rgba.data(), movie_width, movie_height);
            }
        }
        if (!presented_movie) {
            runtime.gs().latchHostPresentationFrame();
        }
        ++fps_frames;
    } else {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    const auto fps_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - fps_window_start).count();
    if (fps_ms >= 2000) {
        display_fps = (static_cast<double>(fps_frames) * 1000.0) / static_cast<double>(fps_ms);
        static FILE *ps4_fps_log = nullptr;
        if (!ps4_fps_log) ps4_fps_log = std::fopen("/data/gradius-v-fps.log", "w");
        if (ps4_fps_log) {
            std::fprintf(ps4_fps_log, "fps=%.1f frames=%u ms=%lld\n", display_fps, fps_frames, (long long)fps_ms);
            std::fflush(ps4_fps_log);
        }
        fps_frames = 0;
        fps_window_start = now;
    }
    return;
#else
    uint32_t w = 0, h = 0;
    if (new_frame && copy_display(runtime.gs(), window_rgba, w, h) &&
        w && h && window_rgba.size() == uint64_t(w) * h * 4) {
        ++fps_frames;
        for (size_t i = 3; i < window_rgba.size(); i += 4) window_rgba[i] = 255;
        if (w != window_tex_w || h != window_tex_h) {
            if (window_tex.id) UnloadTexture(window_tex);
            Image img{window_rgba.data(), static_cast<int>(w), static_cast<int>(h), 1, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8};
            window_tex = LoadTextureFromImage(img);
            window_tex_w = w;
            window_tex_h = h;
        } else {
            UpdateTexture(window_tex, window_rgba.data());
        }
    }
    const auto fps_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - fps_window_start).count();
    if (fps_ms >= 500) {
        display_fps = (static_cast<double>(fps_frames) * 1000.0) / static_cast<double>(fps_ms);
        char title[64];
        std::snprintf(title, sizeof(title), "Gradius V - %.0f FPS", display_fps);
        SetWindowTitle(title);
        fps_frames = 0;
        fps_window_start = now;
    }
    BeginDrawing();
    ClearBackground(BLACK);
    if (window_tex.id) {
        const float sw = static_cast<float>(GetScreenWidth());
        const float sh = static_cast<float>(GetScreenHeight());
        const float scale = std::min(sw / static_cast<float>(window_tex_w), sh / static_cast<float>(window_tex_h));
        const float dw = static_cast<float>(window_tex_w) * scale;
        const float dh = static_cast<float>(window_tex_h) * scale;
        DrawTexturePro(window_tex, {0.0f, 0.0f, static_cast<float>(window_tex_w), static_cast<float>(window_tex_h)},
                       {(sw - dw) * 0.5f, (sh - dh) * 0.5f, dw, dh}, {0.0f, 0.0f}, 0.0f, WHITE);
    }
    if (show_fps_overlay) {
        char fps_text[32];
        std::snprintf(fps_text, sizeof(fps_text), "%2.0f FPS", display_fps);
        const Color fps_col = display_fps >= 55.0 ? GREEN : (display_fps >= 30.0 ? YELLOW : RED);
        DrawRectangle(10, 10, 96, 28, Color{0, 0, 0, 170});
        DrawText(fps_text, 18, 14, 20, fps_col);
    }
    EndDrawing();
    if (WindowShouldClose()) runtime.eeScheduler().requestStop();
#endif
}
static void run_block(uint8_t *, R5900Context *ctx, PS2Runtime *runtime) {
    const auto pc = ctx->pc;
    unsigned syscall_pc = 0, unknown = 0, executed = 0;
    if (pc == 0x101a60) worker_ran = runtime->eeScheduler().currentThreadId() == 2;
    const unsigned max_blocks = windowed_mode() ? 4096u :
        std::min(256u, blocks_executed < block_limit() ? block_limit() - blocks_executed : 1u);
    ctx->pc = execute_guest_block(pc, ctx->r, ctx->f, &ctx->f_acc, &ctx->fcr31, &ctx->hi, &ctx->lo, &ctx->hi1, &ctx->lo1, &ctx->sa, ctx->vu0_vf, &ctx->vu0_acc, &ctx->vu0_q, max_blocks, &executed, &syscall_pc, &unknown);
    const unsigned prev_blocks = blocks_executed;
    blocks_executed += executed;
    static auto last_main = std::chrono::steady_clock::now();
    static unsigned last_main_block;
    if (runtime->eeScheduler().currentThreadId() == 1) last_main_block = blocks_executed;
    bool inactive = false;
    if ((blocks_executed >> 14) != (prev_blocks >> 14)) {
        auto now = std::chrono::steady_clock::now();
        if (blocks_executed - last_main_block < 512) last_main = now;
        inactive = now - last_main >= std::chrono::seconds(5);
    }
    if ((blocks_executed / 1000000) != (prev_blocks / 1000000)) {
        auto& mem = runtime->memory();
        fprintf(stderr, "EE progress blocks=%u pc=%08x ra=%08x gif=%llu dma=%llu\n",
                blocks_executed, ctx->pc, getRegU32(ctx, 31),
                (unsigned long long)mem.gifCopyCount(),
                (unsigned long long)mem.dmaStartCount());
    }
    if (syscall_pc) {
        if (!quiet_mode())
            fprintf(stderr, "EE tid=%d syscall=%x at %08x\n", runtime->eeScheduler().currentThreadId(),
                    getRegU32(ctx, 3), syscall_pc);
        const auto number = getRegU32(ctx, 3);
        if (!quiet_mode() && blocks_executed > 23000000 && number == 0x44 && runtime->eeScheduler().currentThreadId() == 1)
            fprintf(stderr, "Main WaitSema id=%u caller=%08x\n", getRegU32(ctx,4),getRegU32(ctx,31));
        if (syscall_pc == 0x101c20 && font_count) {
            if (std::memcmp(guest_ram() + font_destination, expected_font.data() + font_offset, font_count))
                throw std::runtime_error("FONT16.IGB transfer differs from disc");
            font_offset += font_count;
            font_count = 0;
            if (font_offset == expected_font.size())
                fprintf(stderr, "Verified all %zu bytes of FONT16.IGB in EE RAM\n", font_offset);
        }
        // The EE clears the byte count before copying the packet to its stack.
        // Only SifSetDChain/iSifSetDChain rearms DMA for the next packet.
        if (number == 0x78 || number == 0xffffff88u) sif_inbox_armed = true;
        if (number == 0x44 && runtime->eeScheduler().currentThreadId() == 2) worker_waited = true;
        if (number == 0x77 && runtime->eeScheduler().currentThreadId() == 1) sif_dma_called = true;
        uint32_t handler;
        if (runtime->findEeSyscallOverride(getRegU32(ctx, 3), handler)) {
            if (handler != 0x1095f0 && handler != 0x80075000)
                throw std::runtime_error("Untranslated guest syscall override");
            if (handler == 0x80075000 && std::memcmp(guest_ram() + 0x75000, guest_ram() + 0x3e7468, 0x330))
                throw std::runtime_error("Relocated syscall differs from translated image");
            auto leaf = *ctx;
            SET_GPR_U32(&leaf, 31, 0);
            unsigned steps = 0;
            while (handler) {
                unsigned nested = 0, missing = 0, leaf_ran = 0;
                handler = execute_guest_block(handler, leaf.r, leaf.f, &leaf.f_acc, &leaf.fcr31, &leaf.hi, &leaf.lo, &leaf.hi1, &leaf.lo1, &leaf.sa, leaf.vu0_vf, &leaf.vu0_acc, &leaf.vu0_q, 1u, &leaf_ran, &nested, &missing);
                if (nested || missing || ++steps > 2048)
                    throw std::runtime_error("Unexpected flow in guest syscall leaf");
            }
            ctx->r[2] = leaf.r[2];
        } else {
            const uint32_t list = getRegU32(ctx, 4);
            if (number == 0x7c) {
                // No DECI2 debugger is attached to the Linux runner. A
                // successful send would require dispatching asynchronous events.
                SET_GPR_S32(ctx, 2, -1);
            } else {
                runtime->handleSyscall(guest_ram(), ctx);
            }
            if (number == 0x7a && list == 4 && iop_booted)
                SET_GPR_U32(ctx, 2, getRegU32(ctx, 2) | 0x40000u);
            if (number == 0x77 && getRegU32(ctx, 2)) {
                const auto count = getRegU32(ctx, 5);
                if (count && count <= 32) handle_sif_command(*runtime, ctx, list, count);
            }
        }
    }
    deliver_iop_command(*runtime);
    runtime->drainCompletedDmacHandlers(guest_ram());
    {
        static uint64_t last_gs_vsync_tick = 0;
        static uint64_t last_gs_irq_csr = 0;
        const uint64_t vsync_tick = runtime->eeScheduler().currentVSyncTick();
        if (vsync_tick != last_gs_vsync_tick) {
            last_gs_vsync_tick = vsync_tick;
            runtime->memory().gs().csr.fetch_or(0x8ull, std::memory_order_acq_rel);
        }
        const uint64_t csr = runtime->memory().gs().csr.load(std::memory_order_acquire);
        const uint64_t imr = runtime->memory().gs().imr;
        const uint64_t unmasked = csr & (((~imr) >> 8) & 0x1full);
        if (unmasked & ~last_gs_irq_csr)
            runtime->eeScheduler().dispatchIrq(false, 0u);
        last_gs_irq_csr = unmasked;
    }
    const bool hit_budget = !windowed_mode() && blocks_executed >= block_limit();
    const bool hit_idle = !windowed_mode() && inactive;
    if (hit_idle || unknown || (ctx->pc && !runtime->hasFunction(ctx->pc)) || hit_budget) {
        fprintf(stderr, "EE stopped tid=%d pc=%08x blocks=%u worker_ran=%d reason=%s\n",
                runtime->eeScheduler().currentThreadId(), ctx->pc, blocks_executed, worker_ran,
                hit_idle ? "main thread idle" : unknown ? "instruction" : hit_budget ? "block budget" : "indirect target");
        auto& mem = runtime->memory();
        fprintf(stderr, "GS writes=%llu GIF copies=%llu DMA starts=%llu\n",
                (unsigned long long)mem.gsWriteCount(), (unsigned long long)mem.gifCopyCount(),
                (unsigned long long)mem.dmaStartCount());
        fprintf(stderr, "GS packed packets=%llu image uploads=%llu\n",
                (unsigned long long)runtime->gs().nativePackedGIFPacketCount(),
                (unsigned long long)runtime->gs().nativeImageUploadCount());
        capture_display(runtime->gs());
        runtime->eeScheduler().requestStop();
    }
}
static void resume_main(uint8_t *, R5900Context *ctx, PS2Runtime *runtime) {
    auto& scheduler = runtime->eeScheduler();
    if (!returned_irq || ctx->pc != 0x10a070 || scheduler.currentThreadId() != EeScheduler::kMainThreadId ||
        !scheduler.currentThread()->invocations.empty() ||
        std::memcmp(ctx->r, interrupted_regs, sizeof(interrupted_regs)) != 0)
        throw std::runtime_error("Interrupted main-thread state was not restored");
    ctx->pc = resume_guest_main(ctx->r);
    resumed_main = true;
}
extern "C" unsigned long long deliver_timer2(void *regs) {
    auto& runtime = kernel();
    auto& scheduler = runtime.eeScheduler();
    if (!runtime.registerFunction(0x10ac40, timer_callback) ||
        !runtime.registerFunction(0x10a070, resume_main))
        throw std::runtime_error("Cannot bind timer probe functions");
    static constexpr unsigned entries[] = {
#include "dispatch_addresses.inc"
    };
    for (unsigned entry : entries)
        if (entry < 0x02000000 && !runtime.hasFunction(entry) && !runtime.registerFunction(entry, run_block))
            throw std::runtime_error("Cannot register translated block");
    std::memcpy(interrupted_regs, regs, sizeof(interrupted_regs));
    std::memcpy(scheduler.currentContext()->r, regs, sizeof(interrupted_regs));
    scheduler.currentContext()->pc = 0x10a070;
    const auto cycles = runtime.memory().cyclesUntilNextEeTimerInterrupt();
    if (!cycles || cycles > UINT32_MAX) throw std::runtime_error("No bounded timer event");
    if (cycles > 1) scheduler.accountCycles(static_cast<uint32_t>(cycles - 1));
    if (runtime.memory().read32(0x10001010) & 0x400)
        throw std::runtime_error("Timer compare fired early");
    scheduler.accountCycles(1);
    if (windowed_mode()) {
        SetConfigFlags(FLAG_WINDOW_RESIZABLE);
        InitWindow(960, 672, "Gradius V");
        InitAudioDevice();
        runtime.audioBackend().setAudioReady(IsAudioDeviceReady());
        SetTargetFPS(60);
        bool using_gpu = false;
        {
            std::unique_ptr<GSRasterBackend> gpu;
#ifdef __ORBIS__
            const char *renderer = std::getenv("GRADIUS_GS");
            if (!renderer || std::strcmp(renderer, "gnm") == 0) {
                gpu = createPs4GnmBackend();
            }
#elif defined(GRADIUS_HAS_VULKAN_GS)
            const char *renderer = std::getenv("GRADIUS_GS");
            if (!renderer || std::strcmp(renderer, "vulkan") == 0) {
                try {
                    gpu = createGradiusVulkanBackend(runtime.memory().gs());
                } catch (const std::exception& error) {
                    if (renderer) throw;
                    std::fprintf(stderr, "Vulkan GS unavailable (%s), using CPU rasterizer\n", error.what());
                }
            }
#endif
            const char *async_env = std::getenv("PS2X_GS_ASYNC");
            if (gpu) {
                runtime.gs().setRasterBackend(std::move(gpu));
                using_gpu = true;
            } else if (!async_env || async_env[0] != '0') {
                auto backend = std::make_unique<GSCpuBackend>();
                backend->SetAsync(true);
                backend->SetDisplayRegisters(&runtime.memory().gs());
                runtime.gs().setRasterBackend(std::move(backend));
            }
        }
        std::atomic<bool> done{false};
        std::thread game_thread([&]() {
            scheduler.run();
            done.store(true, std::memory_order_release);
        });
        while (!WindowShouldClose() && !done.load(std::memory_order_acquire)) {
            pump_window(runtime);
        }
        scheduler.requestStop();
        game_thread.join();
        // Drain GPU work and destroy its device while the graphics loaders are alive.
        if (using_gpu) runtime.gs().setRasterBackend(nullptr);
        if (window_tex.id) UnloadTexture(window_tex);
        CloseAudioDevice();
        CloseWindow();
        std::exit(0);
    } else {
        std::atomic<bool> wd_done{false};
        std::thread wd_thread;
        if (std::getenv("GRADIUS_WATCHDOG") && *std::getenv("GRADIUS_WATCHDOG") != '0') {
            wd_thread = std::thread([&]() {
                unsigned last_b = 0, stuck = 0;
                while (!wd_done.load(std::memory_order_acquire)) {
                    std::this_thread::sleep_for(std::chrono::seconds(1));
                    const unsigned cur = blocks_executed;
                    if (cur >= 58000000u && cur == last_b) {
                        if (++stuck >= 4) {
                            auto snap = scheduler.snapshot();
                            auto& mem = runtime.memory();
                            fprintf(stderr, "WATCHDOG STALL blocks=%u running=%d vsync=%llu ipu_ctrl=%08x d3=%08x/%u d4=%08x/%u d2=%08x/%u\n",
                                    cur, snap.runningThreadId, (unsigned long long)scheduler.currentVSyncTick(),
                                    mem.read32(0x10002010u), mem.read32(0x1000b000u), mem.read32(0x1000b020u),
                                    mem.read32(0x1000b400u), mem.read32(0x1000b420u),
                                    mem.read32(0x1000a000u), mem.read32(0x1000a020u));
                            for (const auto& t : snap.threads) {
                                fprintf(stderr, "  tid=%d prio=%d status=%d wait=%d waitId=%d pc=%08x ra=%08x inv=%u\n",
                                        t.id, t.currentPriority, (int)t.status, (int)t.waitReason, t.waitId, t.pc, t.ra, t.invocationDepth);
                            }
                            capture_display(runtime.gs());
                            scheduler.requestStop();
                            break;
                        }
                    } else {
                        last_b = cur;
                        stuck = 0;
                    }
                }
            });
        }
        scheduler.run();
        wd_done.store(true, std::memory_order_release);
        if (wd_thread.joinable()) wd_thread.join();
    }
    if (!resumed_main || !worker_ran || !worker_waited || !sif_dma_called || !cd_initialized || !reset_requested || !post_boot_cd_call || !game_file_service)
        throw std::runtime_error("Missing worker, disc init or post-reboot RPC service");
    if (expected_font.empty() || font_offset != expected_font.size())
        throw std::runtime_error("Startup ended before verified font upload to EE RAM");
    return cycles;
}

// The game reserves the full top MiB for its main stack. Keep the upstream
// allocation policy first, then carve stacks from the area excluded from EndOfHeap.
extern "C" uint32_t __real__ZN10PS2Runtime25reserveAsyncCallbackStackEjj(
    PS2Runtime *, uint32_t, uint32_t);
extern "C" uint32_t __wrap__ZN10PS2Runtime25reserveAsyncCallbackStackEjj(
    PS2Runtime *runtime, uint32_t size, uint32_t alignment) {
    auto top = __real__ZN10PS2Runtime25reserveAsyncCallbackStackEjj(runtime, size, alignment);
    if (top) { callback_stack_top = top; return top; }
    if (size != 0x4000 || alignment != 16) return top;
    if (runtime->guestHeapLimit() != callback_stack_floor ||
        callback_stack_cursor - callback_stack_floor < size) return 0;
    callback_stack_top = callback_stack_cursor - 16;
    callback_stack_cursor -= size;
    return callback_stack_top;
}
