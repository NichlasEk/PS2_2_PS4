#include "ps2_runtime.h"
#include "ps2_iop_transport.h"
#include "ps2_runtime_macros.h"
#include "gow2_ee_scheduler.h"
#include <cstdio>
#include <vector>
#include "disc_layout.h"
#include <stdexcept>
#include <atomic>
#include <cstdlib>
#include <string_view>
#include <cstring>

#if defined(__ORBIS__) || defined(GOW2_THREADED_GS)
#include "ps4/vif1_worker.h"
bool GradiusGraphics::canQueueVu() { return GradiusGraphics::active(); }
#endif

#ifdef __ORBIS__
#include "cheat_menu.h"
#include "raylib.h"
#include "ps4/movie_player.h"
#include "ps4/gs_gnm_backend.h"
// The shared PS4 backend references these hooks even before game presentation.
GradiusCheatMenuState g_cheatMenu{};
bool readOpeningMovieAudio(int16_t *, unsigned) { return false; }
#include <orbis/libkernel.h>
static void log_ps4_perf(bool latched) {
    static uint64_t lastUs = 0;
    static unsigned frames = 0, vblanks = 0;
    static FILE *logf = nullptr;
    const uint64_t now = sceKernelGetProcessTime();
    if (!lastUs) {
        lastUs = now;
        logf = std::fopen("/data/gow2/perf.log", "w");
        if (logf) {
            std::fprintf(logf, "gow2 ps4 perf 01.03 started (multi-core=%d)\n", int(GradiusGraphics::active()));
            std::fflush(logf);
        }
    }
    ++vblanks;
    if (latched) ++frames;
    const uint64_t dt = now - lastUs;
    if (dt >= 2000000ull) {
        uint64_t vifUs = 0, gsUs = 0, eeWaitUs = 0;
        uint64_t binUs = 0, wfUs = 0, prims = 0, flushes = 0;
        GradiusGraphics::takePerfUs(vifUs, gsUs, eeWaitUs);
        ps4GnmTakePerfStats(binUs, wfUs, prims, flushes);
        const double sec = double(dt) * 1e-6;
        if (logf) {
            std::fprintf(logf,
                "dt=%.2fs fps=%.2f frames=%u vbl=%u vif_ms=%.1f gs_ms=%.1f ee_wait_ms=%.1f "
                "bin_ms=%.1f wf_ms=%.1f prims=%llu flushes=%llu\n",
                sec, double(frames) / sec, frames, vblanks,
                double(vifUs) * 1e-3, double(gsUs) * 1e-3, double(eeWaitUs) * 1e-3,
                double(binUs) * 1e-3, double(wfUs) * 1e-3,
                (unsigned long long)prims, (unsigned long long)flushes);
            std::fflush(logf);
        }
        frames = 0;
        vblanks = 0;
        lastUs = now;
    }
}
#endif

extern "C" float guest_fadd_slow(float a, float b) { return FPU_ADD_S(a, b); }
extern "C" float guest_fsub_slow(float a, float b) { return FPU_SUB_S(a, b); }
extern "C" float guest_fmul_slow(float a, float b) { return FPU_MUL_S(a, b); }
extern "C" float guest_fdiv_slow(float a, float b) { return FPU_DIV_S(a, b); }
extern "C" float guest_fsqrt_slow(float a) { return FPU_SQRT_S(a); }
extern "C" float gow2_frsqrt(float a, float b) { return FPU_RSQRT_S(a, b); }

#ifdef __ORBIS__
static bool after_intro;
// The US disc starts the menu stream before the intro assets are ready.
// Do not let an early confirmation interrupt that first set of reads.
static std::atomic_bool menu_ready;
#endif
#ifdef GOW2_WAYLAND
void gow2_linux_init(PS2Runtime &);
void gow2_linux_input(PS2Runtime &);
void gow2_linux_begin_wait();
void gow2_linux_end_wait();
uint32_t gow2_linux_delta_ticks(uint32_t);
void gow2_linux_update(uint32_t);
void gow2_linux_flip();
bool gow2_gameplay_clock;
void gow2_linux_intro(PS2Runtime &, std::vector<uint8_t> &);
void gow2_linux_vblank(PS2Runtime &, bool);
#endif
static PS2Runtime runtime;
// Use the same EE timeline as IRQs and the IOP when the guest budgets its work.
extern "C" uint32_t gow2_read_count() {
    return static_cast<uint32_t>(runtime.eeScheduler().guestCycles());
}
static bool scheduling;
static R5900Context &guest_cpu() {
    return scheduling ? *runtime.eeScheduler().currentContext() : runtime.cpu();
}
extern "C" unsigned gow2_vpu_stat() { return guest_cpu().vu0_vpu_stat; }
extern "C" unsigned read_fbrst() { return guest_cpu().vu0_fbrst; }
extern "C" void write_fbrst(unsigned value) {
    if (value & 0x200u) runtime.vu1().reset();
    if (value & 2u) runtime.vu0().reset();
    guest_cpu().vu0_fbrst = value & 0xc0cu;
}
static unsigned vif1_fifo_writes;
extern "C" void gow2_fifo_write(unsigned addr, uint64_t low, uint64_t high) {
    runtime.memory().write128(addr, _mm_set_epi64x(high, low));
    if (addr == 0x10005000u) ++vif1_fifo_writes;
}
extern "C" float read_vi_reg() { return guest_cpu().vu0_i; }
static int worker_id, worker_sema;


extern "C" unsigned char *gow2_scratchpad() {
    return runtime.memory().getScratchpad();
}

extern "C" unsigned char *gow2_init_kernel() {
    auto &memory = runtime.memory();
    if (!memory.initialize() || !runtime.syncCoreSubsystems()) return nullptr;
    auto *ram = memory.getRDRAM();
    runtime.initializeEeKernelState(ram);
#ifdef __ORBIS__
    runtime.gs().setRasterBackend(createPs4GnmBackend());
    GradiusGraphics::start();
#elif defined(GOW2_WAYLAND)
    gow2_linux_init(runtime);
#ifdef GOW2_THREADED_GS
    GradiusGraphics::start();
#endif
#endif
    return ram;
}

static uint32_t sif_inbox, cd_server, cd_buffer, scmd_server, scmd_buffer;
static bool cd_initialized;

static bool iop_ready;
static unsigned module_rpc_calls, loaded_disc_modules;
static int embedded_module_id;
static bool read_game_toc;
static constexpr uint32_t iop_heap_sid = 0x80000003;

static void read_disc_extent(uint32_t sector, void *data, size_t size) {
#ifdef __ORBIS__
    static const char *path = nullptr;
    if (!path) {
        if (FILE *probe = std::fopen("/app0/disc.iso", "rb")) {
            std::fclose(probe);
            path = "/app0/disc.iso";
        } else {
            path = "/data/gow2/disc.iso";
        }
    }
#else
    const char *path = std::getenv("GOW2_DISC");
    if (!path) path = "build/gow2/godofwarii.track";
#endif
    static FILE *disc = nullptr;
    if (!disc) disc = std::fopen(path, "rb");
    const bool ok = disc && !fseeko(disc, static_cast<off_t>(sector) * 2048, SEEK_SET) &&
                    std::fread(data, 1, size, disc) == size;
    if (!ok) throw std::runtime_error("DVD extent read failed");
}

static uint32_t disc_word(const uint8_t *bytes) {
    uint32_t value;
    std::memcpy(&value, bytes, sizeof(value));
    return value;
}

static void boot_iop_image() {
    std::vector<uint8_t> image(IOP_IMAGE_SIZE);
    read_disc_extent(IOP_IMAGE_SECTOR, image.data(), image.size());
    if (image.size() < 32 || std::memcmp(image.data() + 16, "ROMDIR", 6))
        throw std::runtime_error("Missing IOP ROMDIR");
    const auto table_size = disc_word(image.data() + 28);
    if (table_size > image.size() || table_size % 16)
        throw std::runtime_error("Invalid IOP ROMDIR size");
    PS2IopTransport::reset(&runtime);
    sif_inbox = cd_server = cd_buffer = scmd_server = scmd_buffer = 0;
    iop_ready = false;
    size_t offset = 0;
    for (size_t pos = 0; pos < table_size && image[pos]; pos += 16) {
        auto *entry = image.data() + pos;
        const auto size = disc_word(entry + 12);
        const char *name = reinterpret_cast<const char *>(entry);
        std::string_view module(name, strnlen(name, 10));
        if (offset > image.size() || size > image.size() - offset)
            throw std::runtime_error("Truncated IOP image");
        if (module == "FILEIO" || module == "CDVDFSV" || module == "LOADFILE" || module == "EESYNC") {
            auto staging = runtime.allocateIopMemory(size);
            if (!staging || !runtime.writeIopMemory(staging, image.data() + offset, size))
                throw std::runtime_error("IOP module staging failed");
            auto result = runtime.loadIopModuleBuffer(staging);
            runtime.freeIopMemory(staging);
            std::printf("IOP module=%.*s id=%d start=%d\n", int(module.size()), name,
                        result.moduleId, result.startResult);
            if (result.moduleId <= 0 || result.startResult != 0)
                throw std::runtime_error("IOP module startup failed");
            if (module == "EESYNC") iop_ready = true;
        }
        offset += (size + size_t(15)) & ~size_t(15);
    }
    if (!iop_ready) throw std::runtime_error("IOP synchronization module missing");
}

bool gradius_disc_lookup(std::string_view path, uint8_t (&record)[32]);

static void load_disc_module(const ps2x::iop::RpcRequest &request) {
    auto &mem = runtime.memory();
    auto src = request.send.address & 0x1fffffffu;
    auto dst = request.receive.address & 0x1fffffffu;
    if (request.send.size != 512 || request.receive.size != 8 ||
        src > (32u << 20) - 512 || dst > (32u << 20) - 8)
        throw std::runtime_error("Invalid LOADFILE buffers");
    const auto *args = mem.getRDRAM() + src;
    auto arg_size = disc_word(args);
    const char *path = reinterpret_cast<const char *>(args + 8);
    std::string_view name(path, strnlen(path, 252));
    uint8_t record[32];
    if (name.size() == 252 || arg_size > 252 || !gradius_disc_lookup(name, record))
        throw std::runtime_error("Missing or invalid DVD module");
    std::vector<uint8_t> image(disc_word(record + 4));
    read_disc_extent(disc_word(record), image.data(), image.size());
    auto stage = runtime.allocateIopMemory(image.size());
    if (!stage || !runtime.writeIopMemory(stage, image.data(), image.size()))
        throw std::runtime_error("Cannot stage DVD module");
    auto module = runtime.loadIopModuleBuffer(stage, args + 260, arg_size);
    runtime.freeIopMemory(stage);
    if (module.moduleId > 0) ++loaded_disc_modules;
    mem.write32(dst, module.moduleId);
    mem.write32(dst + 4, module.startResult);
    std::printf("DVD module=%.*s id=%d start=%d\n", int(name.size()), path,
                module.moduleId, module.startResult);
}

static void receive_sif_dma(uint32_t list, uint32_t count) {
    auto &mem = runtime.memory();
    const auto last = list + (count - 1) * 16;
    const auto size = mem.read32(last + 8);
    uint32_t packet[16]{};
    if (size == 104) {
        uint32_t reset[26];
        if (!runtime.readIopMemory(mem.read32(last + 4), reset, sizeof(reset)) ||
            reset[2] != 0x80000003 || reset[4] > 80) throw std::runtime_error("Invalid IOP reset");
        constexpr char command[] = "rom0:UDNL cdrom0:\\IOPRP300.IMG;1";
        if (reset[4] != sizeof(command) - 1 || std::memcmp(reset + 6, command, sizeof(command) - 1))
            throw std::runtime_error("Unexpected IOP reboot path");
        boot_iop_image();
        std::printf("IOP reboot arg=%.*s flags=%x\n", int(reset[4]),
                    reinterpret_cast<const char *>(reset + 6), reset[5]);
        return;
    }
    if (size < 16 || size > sizeof(packet) ||
        !runtime.readIopMemory(mem.read32(last + 4), packet, size) ||
        (packet[0] & 255) != size) return;
    if (packet[2] == 0x80000002 && size == 20 && packet[3] == 0) {
        sif_inbox = packet[4] & 0x1fffffffu;
        if (!sif_inbox || sif_inbox > (32u << 20) - 112)
            throw std::runtime_error("Invalid SIF inbox");
        return;
    }
    if (!sif_inbox || mem.getRDRAM()[sif_inbox])
        throw std::runtime_error("SIF inbox unavailable");
    auto *dest = mem.getRDRAM() + sif_inbox;
    if (packet[2] == 0x80000002 && size == 16 && packet[3] == 1) {
        const uint32_t reply[] = {24, 0, 0x80000001, 0, 0, 1};
        std::memcpy(dest, reply, sizeof(reply));
        return;
    }
    uint32_t reply[] = {48, 0, 0x80000008, packet[3], packet[4], packet[5],
                        packet[6], packet[7], packet[2], 0, 0, 0};
    if (iop_ready && packet[2] == 0x80000009 && size >= 36 &&
        (packet[8] == iop_heap_sid || PS2IopTransport::canBindRpc(&runtime, packet[8]))) {
        uint32_t server = runtime.allocateIopMemory(64);
        uint32_t buffer = runtime.allocateIopMemory(4096, 64);
        if (!server || !buffer || !runtime.writeIopMemory(server, packet + 8, 4))
            throw std::runtime_error("Cannot allocate IOP RPC buffers");
        reply[9] = server;
        reply[10] = buffer;
    } else if (iop_ready && packet[2] == 0x8000000a && size >= 56 &&
               packet[13] != cd_server && packet[13] != scmd_server) {
        ps2x::iop::RpcRequest request{};
        if (!runtime.readIopMemory(packet[13], &request.sid, 4) ||
            (request.sid != iop_heap_sid && !PS2IopTransport::canBindRpc(&runtime, request.sid)))
            throw std::runtime_error("Invalid IOP RPC server");
        request.clientAddress = packet[7];
        request.serverAddress = packet[13];
        request.function = packet[8];
        if (packet[9]) {
            if (count != 2 || mem.read32(list + 8) < packet[9])
                throw std::runtime_error("Missing IOP RPC payload");
            request.send = {mem.read32(list), packet[9]};
        }
        request.receive = {packet[10], packet[11]};
        ps2x::iop::RpcResult result{};
        if (request.sid == iop_heap_sid && request.send.size == 4 && request.receive.size == 4 &&
            (request.function == 1 || request.function == 2)) {
            auto arg = mem.read32(request.send.address);
            uint32_t value = request.function == 1 ? runtime.allocateIopMemory(arg) :
                             (runtime.freeIopMemory(arg) ? 0u : ~0u);
            mem.write32(request.receive.address, value);
            result.handled = true;
        } else if (request.sid == 0x80000006 && request.function == 6 &&
                   request.send.size == 512 && request.receive.size == 8) {
            uint32_t src = request.send.address & 0x1fffffffu;
            if (src > (32u << 20) - 512 || mem.read32(src + 4) > 252)
                throw std::runtime_error("Invalid buffer module arguments");
            auto module = runtime.loadIopModuleBuffer(mem.read32(src), mem.getRDRAM() + src + 260,
                                                      mem.read32(src + 4));
            embedded_module_id = module.moduleId;
            mem.write32(request.receive.address, module.moduleId);
            mem.write32(request.receive.address + 4, module.startResult);
            std::printf("Embedded IOP module id=%d start=%d\n", module.moduleId, module.startResult);
            result.handled = true;
        } else if (request.sid == 0x80000006 && request.function == 0) {
            load_disc_module(request);
            result.handled = true;
        } else {
            result = PS2IopTransport::handleRpc(&runtime, mem.getRDRAM(), &guest_cpu(), request);
        }
        // CDVDFSV forwards this query to cdvdman import 83. Supply the
        // physical drive geometry from the mounted image on older runtimes.
        if (result.handled && request.sid == 0x80000593 && request.function == 0x27 &&
            request.receive.size >= 12 && !mem.read32(request.receive.address)) {
            uint8_t pvd[2048];
            read_disc_extent(DVD_LAYER1_BASE + 16, pvd, sizeof(pvd));
            if (std::memcmp(pvd, "\1CD001\1", 7))
                throw std::runtime_error("Missing second DVD volume at runtime");
            mem.write32(request.receive.address + 4, 1);
            mem.write32(request.receive.address + 8, DVD_LAYER1_BASE);
            mem.write32(request.receive.address, 1);
        }
        std::printf("IOP RPC sid=%08x fn=%x handled=%d result=%08x\n",
                    request.sid, request.function, result.handled,
                    request.receive.size >= 4 ? mem.read32(request.receive.address) : 0u);
        if (!result.handled) throw std::runtime_error("IOP RPC call failed");
        ++module_rpc_calls;
    } else if (packet[2] == 0x80000009 && size >= 36 && (packet[8] == 0x80000592 || packet[8] == 0x80000593)) {
        auto &server = packet[8] == 0x80000592 ? cd_server : scmd_server;
        auto &buffer = packet[8] == 0x80000592 ? cd_buffer : scmd_buffer;
        if (!server) {
            server = runtime.allocateIopMemory(64);
            buffer = runtime.allocateIopMemory(4096, 64);
            if (!server || !buffer) throw std::runtime_error("CDVD allocation failed");
        }
        reply[9] = server;
        reply[10] = buffer;
    } else if (packet[2] == 0x8000000a && size >= 56 && cd_server && packet[13] == cd_server &&
               packet[8] == 0 && packet[9] == 4 && packet[11] == 16) {
        const auto result = packet[10] & 0x1fffffffu;
        uint32_t mode;
        if (result > (32u << 20) - 16 || !runtime.readIopMemory(cd_buffer, &mode, sizeof(mode)))
            throw std::runtime_error("Invalid CDVD init buffers");
        uint8_t sector[2048];
        read_disc_extent(16, sector, sizeof(sector));
        if (sector[0] != 1 || std::memcmp(sector + 1, "CD001", 5) ||
            std::memcmp(sector + 40, "GODOFWAR2", 9))
            throw std::runtime_error("God of War II DVD volume unavailable");
        const uint32_t init[] = {1, 0x0205, 0x0205, 0};
        std::memcpy(mem.getRDRAM() + result, init, sizeof(init));
        cd_initialized = true;
        std::printf("CDVD init mode=%u volume=GODOFWAR2 dest=%08x\n", mode, result);
    } else if (packet[2] == 0x8000000a && size >= 56 && scmd_server &&
               packet[13] == scmd_server && packet[8] == 0x22 && packet[9] == 4 &&
               packet[11] >= 4 && cd_initialized) {
        uint32_t media_mode;
        auto result = packet[10] & 0x1fffffffu;
        if (!runtime.readIopMemory(scmd_buffer, &media_mode, 4) || media_mode != 2 ||
            result > (32u << 20) - 4)
            throw std::runtime_error("Invalid CDVD media mode request");
        mem.write32(result, 1);
        std::puts("CDVD selected DVD media");
    } else {
        std::fprintf(stderr, "Unhandled SIF packet cid=%08x argument=%08x\n", packet[2], packet[8]);
        throw std::runtime_error("Missing SIF service");
    }
    std::memcpy(dest, reply, sizeof(reply));
}

extern "C" void gow2_dispatch(unsigned pc, void *registers) {
    auto &cpu = guest_cpu();
    static_assert(sizeof(cpu.r) == 32 * 16);
    if (registers != cpu.r) std::memcpy(cpu.r, registers, sizeof(cpu.r));
    auto number = getRegU32(&cpu, 3);
    auto list = getRegU32(&cpu, 4), count = getRegU32(&cpu, 5);
    cpu.pc = scheduling ? pc + 4 : pc;
    runtime.handleSyscall(runtime.memory().getRDRAM(), &cpu);
    if (number == 0x7a && list == 4 && iop_ready)
        SET_GPR_U32(&cpu, 2, getRegU32(&cpu, 2) | 0x40000u);
    if (number == 0x77 && getRegU32(&cpu, 2) && count && count <= 32) {
        receive_sif_dma(list, count);
        runtime.drainCompletedDmacHandlers(runtime.memory().getRDRAM());
    }
    if (registers != cpu.r) std::memcpy(registers, cpu.r, sizeof(cpu.r));
}

// The shared IOP runtime calls these hooks for cdrom file and sector reads.
bool gradius_movie_active = false, gradius_audio_rt_active = false;
std::atomic<uint64_t> gradius_pad_state{0x7f7f7f7fffffull};

#ifdef __ORBIS__
static void poll_player_one() {
    static constexpr int buttons[] = {
        GAMEPAD_BUTTON_MIDDLE_LEFT, GAMEPAD_BUTTON_LEFT_THUMB, GAMEPAD_BUTTON_RIGHT_THUMB,
        GAMEPAD_BUTTON_MIDDLE_RIGHT, GAMEPAD_BUTTON_LEFT_FACE_UP, GAMEPAD_BUTTON_LEFT_FACE_RIGHT,
        GAMEPAD_BUTTON_LEFT_FACE_DOWN, GAMEPAD_BUTTON_LEFT_FACE_LEFT, GAMEPAD_BUTTON_LEFT_TRIGGER_2,
        GAMEPAD_BUTTON_RIGHT_TRIGGER_2, GAMEPAD_BUTTON_LEFT_TRIGGER_1, GAMEPAD_BUTTON_RIGHT_TRIGGER_1,
        GAMEPAD_BUTTON_RIGHT_FACE_UP, GAMEPAD_BUTTON_RIGHT_FACE_RIGHT, GAMEPAD_BUTTON_RIGHT_FACE_DOWN,
        GAMEPAD_BUTTON_RIGHT_FACE_LEFT
    };
    static constexpr int axes[] = {GAMEPAD_AXIS_RIGHT_X, GAMEPAD_AXIS_RIGHT_Y,
                                   GAMEPAD_AXIS_LEFT_X, GAMEPAD_AXIS_LEFT_Y};
    uint64_t state = 0x7f7f7f7fffffull;
    if (IsGamepadAvailable(0)) {
        state = 0xffffu;
        for (unsigned i = 0; i < 16; ++i)
            if (IsGamepadButtonDown(0, buttons[i])) state &= ~(1ull << i);
        for (unsigned i = 0; i < 4; ++i) {
            const auto v = GetGamepadAxisMovement(0, axes[i]);
            state |= uint64_t(uint8_t((v + 1.0f) * 127.5f + 0.5f)) << (16 + 8*i);
        }
    }
    static unsigned loading_polls;
    static uint64_t pending;
    constexpr uint64_t confirm = (1ull << 14) | (1ull << 3);
    if (!after_intro && !menu_ready.load() && loading_polls < 600) {
        ++loading_polls;
        if ((~state & confirm) && (!pending || (~state & (1ull << 14))))
            pending = (~state & (1ull << 14)) ? (1ull << 14) : (1ull << 3);
        state |= confirm;
    } else if (pending) {
        state &= ~pending;
        pending = 0;
    }
    const auto previous = gradius_pad_state.exchange(state, std::memory_order_acq_rel);
    if ((state ^ previous) & 0xffffu)
        std::printf("Player 1 DS2 buttons=%04x\n", unsigned(state & 0xffffu));
}
#endif

static std::string_view iso_name(std::string_view path) {
    return path.substr(0, path.find(';'));
}

bool gradius_disc_lookup(std::string_view path, uint8_t (&record)[32]) {
    if (path.starts_with("cdrom0:")) path.remove_prefix(7);
    else if (path.starts_with("cdrom:")) path.remove_prefix(6);
    auto first = path.find_first_not_of("/\\");
    if (first == path.npos) return false;
    path.remove_prefix(first);
    // Both layers of this title have flat root directories.
    if (path.find_first_of(":/\\") != path.npos) return false;
    for (uint32_t layer : {0u, DVD_LAYER1_BASE}) {
        uint8_t pvd[2048];
        read_disc_extent(layer + 16, pvd, sizeof(pvd));
        if (std::memcmp(pvd, "\1CD001\1", 7)) return false;
        uint32_t length = disc_word(pvd + 166);
        if (!length || length > 65536) return false;
        std::vector<uint8_t> dir(length);
        read_disc_extent(layer + disc_word(pvd + 158), dir.data(), length);
        for (size_t pos = 0; pos < length;) {
            const auto *entry = dir.data() + pos;
            size_t n = entry[0];
            if (!n) { pos += 2048 - pos % 2048; continue; }
            if (n > length - pos || n < 34 || entry[32] > n - 33) return false;
            std::string_view name(reinterpret_cast<const char *>(entry + 33), entry[32]);
            if (iso_name(name) == iso_name(path) && !(entry[25] & 2)) {
                const uint32_t sector = layer + disc_word(entry + 2);
                std::memset(record, 0, sizeof(record));
                std::memcpy(record, &sector, 4);
                std::memcpy(record + 4, entry + 10, 4);
                std::memcpy(record + 8, name.data(), std::min<size_t>(16, name.size()));
                std::printf("CD lookup %.*s sector=%u\n", int(name.size()), name.data(), sector);
                return true;
            }
            pos += n;
        }
    }
    return false;
}

static std::atomic_bool intro_stream;
bool gradius_disc_read(uint32_t sector, uint32_t count, uint8_t *data) {
    if (!data || !count || uint64_t(sector) + count > DVD_SECTORS) return false;
    read_disc_extent(sector, data, size_t(count) * 2048);
    if (sector == TOC_SECTOR && uint64_t(count) * 2048 >= TOC_SIZE)
        read_game_toc = true;
#ifdef __ORBIS__
    if (sector == 8508) menu_ready.store(true);
#endif
    // INTROHUD.PSS on the checked US disc.
    if (sector == 16169) intro_stream.store(true, std::memory_order_release);
    std::printf("CD read sector=%u sectors=%u\n", sector, count);
    return true;
}

extern "C" unsigned gow2_handler(unsigned number) {
    uint32_t address = 0;
    return runtime.findEeSyscallOverride(number, address) ? address : 0;
}

extern "C" unsigned gow2_timer_mode() {
    return runtime.memory().read32(0x10001810u);
}

extern "C" void gow2_set_timer_compare() {
    runtime.memory().write32(0x10001810u, 1u << 8);
}

extern "C" unsigned guest_irq_status() { return guest_cpu().cop0_status; }

extern "C" void guest_set_eie(int enabled) {
    auto &status = guest_cpu().cop0_status;
    status = (status & ~0x10000u) | (enabled ? 0x10000u : 0u);
}

extern "C" void guest_write_cop0(unsigned reg, uint32_t value) {
    auto &cpu = guest_cpu();
    if (reg == 12) cpu.cop0_status = value;
    else if (reg == 30) cpu.cop0_errorepc = value;
    else std::abort();
}

extern "C" unsigned guest_eret() {
    auto &cpu = guest_cpu();
    bool error = (cpu.cop0_status & 4u) != 0;
    cpu.cop0_status &= ~(error ? 4u : 2u);
    return error ? cpu.cop0_errorepc : cpu.cop0_epc;
}

extern "C" int gow2_vu0_upload_matches() {
    auto &memory = runtime.memory();
    const auto *ram = memory.getRDRAM();
    // The guest chain contains MPG (114 instruction pairs), then UNPACK V4-32.
    return std::memcmp(memory.getVU0Code(), ram + 0x2e8b10, 114 * 8) == 0 &&
           std::memcmp(memory.getVU0Data(), ram + 0x2e8eb0, 4 * 16) == 0;
}

extern "C" void gow2_mmio_write64(unsigned addr, uint64_t value) { runtime.memory().write64(addr, value); }
extern "C" uint64_t gow2_mmio_read64(unsigned addr) { return runtime.memory().read64(addr); }

extern "C" uint64_t gow2_dma_starts() { return runtime.memory().dmaStartCount(); }

// INTC_STAT bit 2 latches VBlankStart until the guest acknowledges it.
static uint64_t acknowledged_vblank;
static uint64_t vblank_tick() { return runtime.memory().gs().vsyncTick.load(); }

// The guest suspends DMA while reprogramming channel control registers.
static unsigned dma_enable = 0x1201;
struct DmaChannelStart { unsigned addr, pending; };
static DmaChannelStart dma_channels[] = {
    {0x10008000}, {0x10009000}, {0x1000a000}, {0x1000b000}, {0x1000b400},
    {0x1000c000}, {0x1000c400}, {0x1000c800}, {0x1000d000}, {0x1000d400},
};

extern "C" unsigned gow2_mmio_read(unsigned addr) {
    if (addr == 0x10003c00u) return runtime.memory().vif1_regs.stat;
    if (addr == 0x1000f520u) return dma_enable;
    if (dma_enable & 0x10000u)
        for (const auto &channel : dma_channels)
            if (channel.addr == addr && channel.pending) return channel.pending;
    unsigned value = runtime.memory().read32(addr);
    if (addr == 0x1000f000)
        value = (value & ~4u) | (vblank_tick() != acknowledged_vblank ? 4u : 0u);
    return value;
}

extern "C" void gow2_mmio_write(unsigned addr, unsigned value) {
    if (addr == 0x1000f590u) {
        const auto previous = dma_enable;
        dma_enable = value;
        if ((previous & 0x10000u) && !(value & 0x10000u)) {
            for (auto &channel : dma_channels) {
                if (channel.pending) runtime.memory().write32(channel.addr, channel.pending);
                channel.pending = 0;
            }
        }
        return;
    }
    if (dma_enable & 0x10000u) {
        for (auto &channel : dma_channels) {
            if (channel.addr != addr) continue;
            channel.pending = value & 0x100u ? value : 0u;
            if (channel.pending) return;
            break;
        }
    }
    if (addr == 0x1000f000 && (value & 4u)) {
        auto tick = vblank_tick();
        if (tick != acknowledged_vblank)
            std::printf("VBlankStart acknowledged tick=%llu\n", (unsigned long long)tick);
        acknowledged_vblank = tick;
        value &= ~4u;
        if (!value) return;
    }
    runtime.memory().write32(addr, value);
}

extern "C" const unsigned *gow2_constructor_addresses();
extern "C" unsigned gow2_unsupported_instruction();
extern "C" unsigned gow2_scheduled_block(unsigned pc, void *regs, int tid, int worker, int sema);

static unsigned first_untranslated_pc;
static unsigned vblank_callbacks, startup_vblank_waits, finish_interrupts, scanout_requests;
static unsigned resource_handlers, completed_resource_handlers;
struct ResourceCall {
    int thread;
    uint32_t stack, return_pc;
};
static std::vector<ResourceCall> resource_calls;

static inline void service_guest_irqs(PS2Runtime *rt, EeScheduler &scheduler) {
    // IPU output DMA can finish during a guest RAM poll with no MMIO store.
    // Deliver completed channels on the EE thread even while it stays runnable.
    static unsigned blocks_since_dma_poll;
    if (++blocks_since_dma_poll == 256) {
        blocks_since_dma_poll = 0;
        rt->drainCompletedDmacHandlers(rt->memory().getRDRAM());
    }
    // FINISH and SIGNAL are raised by GIF processing and acknowledged by the
    // guest in CSR. Deliver enabled edges through its registered INTC handler.
    static uint64_t previous_gs_irq;
    auto &gs_regs = rt->memory().gs();
    const uint64_t gs_irq = gs_regs.csr.load() & (~gs_regs.imr >> 8) & 3u;
    if (gs_irq & ~previous_gs_irq) scheduler.dispatchIrq(false, 0);
    previous_gs_irq = gs_irq;
}

#if defined(GOW2_WAYLAND) || defined(__ORBIS__)
extern "C" unsigned gow2_geometry_step(unsigned pc, void *regs);
#endif

static void validate_continuation(R5900Context *cpu, PS2Runtime *rt, EeScheduler &scheduler) {
    const auto unsupported = gow2_unsupported_instruction();
    if (unsupported || !rt->hasFunction(cpu->pc)) {
        if (cpu->pc < 0x100000 || cpu->pc >= 0x2d7724 || (cpu->pc & 3) ||
            !resource_handlers || scheduler.currentThreadId() != EeScheduler::kMainThreadId)
            throw std::runtime_error("Unexpected missing EE continuation");
        first_untranslated_pc = cpu->pc;
        if (unsupported)
            std::printf("Unsupported EE instruction pc=%08x opcode=%08x\n",
                        unsupported, rt->memory().read32(unsupported));
        std::printf("Untranslated EE block=%08x caller return=%08x resource records=%u returned=%u\n",
                    cpu->pc, getRegU32(cpu, 31), resource_handlers, completed_resource_handlers);
        if (rt->memory().read32(0x2d7a3c) != 1 ||
            rt->memory().read32(0x2d7a40) != DVD_LAYER1_BASE)
            throw std::runtime_error("Guest DVD layer geometry mismatch");
        std::printf("Guest GS FINISH handlers=%u scanout requests=%u\n", finish_interrupts, scanout_requests);
        std::printf("Guest graphics counters: GS writes=%llu GIF copies=%llu VIF writes=%llu\n",
                    (unsigned long long)rt->memory().gsWriteCount(),
                    (unsigned long long)rt->memory().gifCopyCount(),
                    (unsigned long long)rt->memory().vifWriteCount());
        std::printf("Guest DVD layer 1 base=%u\n", DVD_LAYER1_BASE);
        auto table = rt->memory().read32(0x336f30);
        if (!table || table > (32u << 20) - 16384)
            throw std::runtime_error("Invalid guest lookup table pointer");
        std::printf("Guest math table samples=%08x,%08x,%08x,%08x\n",
                    rt->memory().read32(table), rt->memory().read32(table + 4096),
                    rt->memory().read32(table + 8192), rt->memory().read32(table + 16380));
        uint32_t hash = 2166136261u;
        for (unsigned i = 0; i < 4096; ++i)
            hash = (hash ^ rt->memory().read32(table + 4 * i)) * 16777619u;
        std::printf("Guest sine table hash=%08x completed VBlank waits=%u callbacks=%u\n",
                    hash, startup_vblank_waits, vblank_callbacks);
        if (hash != 0xf7667e1b || startup_vblank_waits != 60 || !read_game_toc)
            throw std::runtime_error("Game table, VBlank waits or DVD index mismatch");
        scheduler.requestStop();
    }
}

static void run_scheduled_block(uint8_t *, R5900Context *cpu, PS2Runtime *rt) {
    auto &scheduler = rt->eeScheduler();
    const auto entry = cpu->pc;
#ifdef GOW2_WAYLAND
    // The title converts elapsed timer ticks to a bounded delta here.
    // Keep its pause, fixed-step and speed scaling paths intact.
    if (entry == 0x18a1b4 && gow2_gameplay_clock) {
        const auto ticks = gow2_linux_delta_ticks(getRegU32(cpu, 6));
        SET_GPR_U32(cpu, 6, ticks);
    }
#elif defined(__ORBIS__)
    if (entry == 0x18a1b4 && after_intro) {
        static uint64_t lastUpdate;
        const uint64_t now = sceKernelGetProcessTime();
        if (lastUpdate && now > lastUpdate) {
            // Same title timer scale and four-field maximum as Linux.
            const uint64_t us = std::min<uint64_t>(now - lastUpdate, 66667);
            const uint32_t ticks = (us * 576600 + 500000) / 1000000;
            SET_GPR_U32(cpu, 6, ticks);
        }
        lastUpdate = now;
    }
#endif
#if defined(GOW2_WAYLAND) || defined(__ORBIS__)
    // Only group pages without syscalls or kernel hooks. Each block still
    // advances the scheduler and can leave the group for a pending event.
#ifdef __ORBIS__
    const bool batch = after_intro;
#else
    const bool batch = gow2_gameplay_clock;
#endif
    auto ordinary = [](unsigned pc) {
        const auto page = pc >> 16;
        return page > 0x10 && page < 0x2c && page != 0x18 && page != 0x19 &&
               page != 0x25 && page != 0x2a;
    };
    if ((batch ? ordinary(entry) : (entry >> 16) == 0x17) && resource_calls.empty()) {
        const auto tid = scheduler.currentThreadId();
        for (unsigned n = 1; ; ++n) {
            cpu->pc = (cpu->pc >> 16) == 0x17
                ? gow2_geometry_step(cpu->pc, cpu->r)
                : gow2_scheduled_block(cpu->pc, cpu->r, tid, worker_id, worker_sema);
            if (!batch || n == 16 || !ordinary(cpu->pc) ||
                gow2_unsupported_instruction() ||
                scheduler.checkpointDue(EeScheduler::kGuestDispatchCycles)) break;
        }
        service_guest_irqs(rt, scheduler);
        if (!cpu->pc && scheduler.hasInvocation(GuestInvocationKind::Interrupt, 0)) return;
        validate_continuation(cpu, rt, scheduler);
        return;
    }
#endif
    const auto before = entry == 0x18a3c8 ? rt->memory().read32(0x2d8108) : 0u;
    if (entry == 0x185748) {
        auto record = getRegU32(cpu, 4);
        if (record > (32u << 20) - 32) throw std::runtime_error("Invalid resource record");
        std::printf("Resource handler type=%u name=%.24s\n", rt->memory().read16(record),
                    reinterpret_cast<const char *>(rt->memory().getRDRAM() + record + 8));
        ++resource_handlers;
        resource_calls.push_back({scheduler.currentThreadId(), getRegU32(cpu, 29), getRegU32(cpu, 31)});
    }
    cpu->pc = gow2_scheduled_block(cpu->pc, cpu->r, scheduler.currentThreadId(), worker_id, worker_sema);
#ifdef GOW2_WAYLAND
    if (entry == 0x186ef4) gow2_linux_flip();
    if (entry == 0x18a238 || entry == 0x18a224 || entry == 0x18a220 || entry == 0x18a21c)
        gow2_linux_update(rt->memory().read32(0x2d80d8));
#endif
    // Allow a fresh Start press during the movie loop. Take the normal
    // loop exit so the title shuts down MPEG, DMA and streaming itself.
    static bool movie_start_armed, movie_playing;
    if (entry == 0x1915fc) movie_playing = true;
    if (entry == 0x191828 && cpu->pc == 0x191620) {
        const bool start = !(gradius_pad_state.load(std::memory_order_acquire) & 8u);
        // The MPEG path can stall before a second poll. Use the
        // normal movie exit at the first opportunity for this stream.
        bool skip_intro = intro_stream.exchange(false, std::memory_order_acq_rel);
#ifdef GOW2_WAYLAND
        if (skip_intro && !std::getenv("GOW2_SKIP_INTRO")) {
#ifdef GOW2_THREADED_GS
            GradiusGraphics::wait();
#endif
            std::vector<uint8_t> pss(102301700);
            read_disc_extent(16169, pss.data(), pss.size());
            gow2_linux_intro(*rt, pss);
        }
#endif
        if (skip_intro || (start && movie_start_armed)) {
            cpu->pc = 0x191830;
#ifdef GOW2_WAYLAND
            gow2_gameplay_clock = !std::getenv("GOW2_GUEST_CLOCK");
#elif defined(__ORBIS__)
            after_intro = true;
#endif
            std::puts(skip_intro ? "Leaving INTROHUD.PSS" : "Start requested movie exit");
        }
        movie_start_armed = !start;
    }
    if (entry == 0x191858) movie_start_armed = movie_playing = false;
    // These translated loops decrement v0 then branch back until zero.
    // Charge all iterations and yield within 2048 EE cycles for pending IRQs.
    if (cpu->pc == entry && (entry == 0x186d6c || entry == 0x186dc4 ||
                             entry == 0x186e94 || entry == 0x18adec || entry == 0x25f9ac)) {
        const uint32_t remaining = getRegU32(cpu, 2);
        const uint32_t batch = remaining < 255u ? remaining : 255u;
        scheduler.accountCycles(batch * EeScheduler::kGuestDispatchCycles);
        SET_GPR_S32(cpu, 2, remaining - batch);
        if (remaining == batch) cpu->pc = entry + 0x1c;
    }
    // 0x2c6b58 copies one byte forward and decrements a2 until it equals a0.
    // Keep forward overlap semantics and each guest checkpoint. Leave aliases,
    // scratchpad, MMIO and the end of RAM to the generated block.
    if (entry == 0x2c6b58 && cpu->pc == entry) {
        auto src = getRegU32(cpu, 5), dst = getRegU32(cpu, 3);
        auto count = getRegU32(cpu, 6);
        auto *ram = rt->memory().getRDRAM();
        for (unsigned i = 1; i < 64 && src < (32u << 20) && dst < (32u << 20); ++i) {
            if (scheduler.checkpointDue(EeScheduler::kGuestDispatchCycles)) break;
            const uint8_t byte = ram[src++];
            ram[dst++] = byte;
            --count;
            SET_GPR_S32(cpu, 2, byte);
            SET_GPR_S32(cpu, 3, dst);
            SET_GPR_S32(cpu, 5, src);
            SET_GPR_S32(cpu, 6, count);
            if (_mm_cvtsi128_si64(cpu->r[6]) == _mm_cvtsi128_si64(cpu->r[4])) {
                cpu->pc = 0x2c6b70;
                break;
            }
        }
    }
    for (size_t i = resource_calls.size(); i > 0; --i) {
        const auto &call = resource_calls[i - 1];
        if (call.thread != scheduler.currentThreadId()) continue;
        if (cpu->pc == call.return_pc && getRegU32(cpu, 29) == call.stack) {
            ++completed_resource_handlers;
            resource_calls.erase(resource_calls.begin() + (i - 1));
        }
        break;
    }
    static bool waiting_for_finish;
    if (entry == 0x186eb0 || entry == 0x186eb8)
        waiting_for_finish = cpu->pc == 0x186e90;
    if (entry == 0x18a290) waiting_for_finish = false;
    if (entry == 0x18a290) ++finish_interrupts;
    service_guest_irqs(rt, scheduler);
    // This backward branch polls a word written only by the VBlank ISR.
    // Batch idle cycles while the scheduler enforces the real VBlank deadline.
    if (entry == 0x25a234) ++startup_vblank_waits;
    // The second wait polls INTC_STAT bit 2, supplied by vblank_tick().
    if (cpu->pc == entry && (entry == 0x25a218 ||
        (entry == 0x2cfdf0 && getRegU32(cpu, 3) == 0x1000f000)))
        scheduler.accountCycles(32768);
    const bool game_vblank = entry == 0x18a3c8;
    // The movie callback dispatcher stays installed after playback.
    // Only poll and present from it while the movie owns the display.
    const bool movie_vblank = movie_playing && entry == 0x2aa598 && !cpu->pc &&
                              scheduler.hasInvocation(GuestInvocationKind::Interrupt, 0);
    if (game_vblank || movie_vblank) {
#ifdef GOW2_WAYLAND
        // Poll while the VIF worker finishes the frame. Only the EE consumes
        // the pad state, after this callback returns.
        if (gow2_gameplay_clock) gow2_linux_input(*rt);
        gow2_linux_begin_wait();
#endif
#if defined(__ORBIS__) || defined(GOW2_THREADED_GS)
        // Complete all submitted VIF and GIF work before reading the scanout.
        GradiusGraphics::wait();
#endif
#ifdef GOW2_WAYLAND
        gow2_linux_end_wait();
#endif
        if (game_vblank && (cpu->pc || rt->memory().read32(0x2d8108) != before + 1))
            throw std::runtime_error("VBlank callback did not increment its guest counter and return");
        static uint64_t last_gs_writes, last_gif_copies, last_display1, last_display2;
        static unsigned last_finish;
        const auto &memory = rt->memory();
        const auto writes = memory.gsWriteCount(), copies = memory.gifCopyCount();
        const auto display1 = memory.gs().dispfb1, display2 = memory.gs().dispfb2;
        const bool latched = (writes || copies || finish_interrupts) && (finish_interrupts != last_finish ||
                                  writes != last_gs_writes || copies != last_gif_copies ||
                                  display1 != last_display1 || display2 != last_display2);
        // In the first battle a dropped FINISH can leave the EE polling
        // 0x2d8104 forever. Only recover after a full idle field in that
        // specific loop, with FINISH enabled and both graphics queues drained.
        // The presentation barrier synchronizes the backend before raising
        // CSR.FINISH. The guest interrupt handler still owns the wait word.
        auto &gs_regs = rt->memory().gs();
        static bool idle_wait;
        const bool blocked = game_vblank && !latched && waiting_for_finish &&
                             rt->memory().read32(0x2d8104) == 1 &&
                             !(gs_regs.imr & 0x200u) && !(gs_regs.csr.load() & 2u);
        if (idle_wait && blocked) {
            rt->gs().latchHostPresentationFrame();
            gs_regs.csr.fetch_or(2u);
            static unsigned recovered;
            if (++recovered == 1 || recovered % 120 == 0)
                std::printf("GS FINISH recovery count=%u field=%u\n", recovered, vblank_callbacks);
        }
        if (game_vblank) idle_wait = blocked;
        if (latched) {
            rt->gs().latchHostPresentationFrame();
            if (++scanout_requests == 1)
                std::printf("First guest scanout requested: DISPLAY1=%016llx DISPFB1=%016llx "
                            "DISPLAY2=%016llx DISPFB2=%016llx\n",
                            (unsigned long long)memory.gs().display1, (unsigned long long)display1,
                            (unsigned long long)memory.gs().display2, (unsigned long long)display2);
            last_finish = finish_interrupts;
            last_gs_writes = writes;
            last_gif_copies = copies;
            last_display1 = display1;
            last_display2 = display2;
        }
#ifdef __ORBIS__
        poll_player_one();
        log_ps4_perf(latched);
#elif defined(GOW2_WAYLAND)
        if (!gow2_gameplay_clock) gow2_linux_input(*rt);
        gow2_linux_vblank(*rt, latched);
#endif
        ++vblank_callbacks;
        if (vblank_callbacks == 1) std::puts("VBlank callback executed and returned");
        return;
    }
    if (!cpu->pc && scheduler.hasInvocation(GuestInvocationKind::Interrupt, 0)) return;
    // Only the startup caller installs the original game VBlank handler.
    if (entry == 0x18a430 && cpu->pc == 0x2d0300) {
        if (vif1_fifo_writes != 2 || getRegU32(cpu, 4) != 2)
            throw std::runtime_error("VIF1 setup or IRQ registration mismatch");
        auto handler_id = rt->memory().read32(0x2d80f8);
        if (!handler_id || static_cast<int32_t>(handler_id) < 0)
            throw std::runtime_error("VBlank handler registration failed");
        std::printf("VIF1 FIFO writes=%u IRQ=%u registered_id=%u\n",
                    vif1_fifo_writes, getRegU32(cpu, 4), handler_id);
        const auto &gs = rt->memory().gs();
        if (gs.smode2 != 1 || !(gs.pmode & 1u))
            throw std::runtime_error("GS display configuration mismatch");
        std::printf("GS display verified: SMODE2=%llx PMODE=%llx\n",
                    (unsigned long long)gs.smode2, (unsigned long long)gs.pmode);
    }
    validate_continuation(cpu, rt, scheduler);
}

extern "C" void gow2_schedule_worker(void *regs, int worker, int sema) {
    auto &scheduler = runtime.eeScheduler();
    worker_id = worker;
    worker_sema = sema;
    for (unsigned pc : {0x2cf740u, 0x2cf748u, 0x2d0438u, 0x2cf960u, 0x2d08c8u, 0x2cf7b8u, 0x2d5040u, 0x2d5130u, 0x2d64d8u, 0x146318u, 0x18ae28u}) {
        if (!runtime.registerFunction(pc, run_scheduled_block))
            throw std::runtime_error("Worker block registration failed");
    }
    for (const unsigned *pc = gow2_constructor_addresses(); *pc; ++pc) {
        if (!runtime.registerFunction(*pc, run_scheduled_block))
            throw std::runtime_error("Constructor block registration failed");
    }
    auto &main = *scheduler.currentContext();
    main = runtime.cpu();
    std::memcpy(main.r, regs, sizeof(main.r));
    main.pc = 0x2cf740;
    scheduling = true;
    scheduler.run();
    scheduling = false;
    auto *thread = scheduler.thread(worker);
    auto *gate = scheduler.semaphore(sema);
    if (!thread || !gate || thread->status != EeThreadStatus::Waiting ||
        thread->wait.reason != EeWaitReason::Semaphore || thread->context.pc != 0x2cf968 ||
        gate->count != 0 || gate->waiters.size() != 1 || gate->waiters.front() != worker ||
        !cd_initialized || !iop_ready || module_rpc_calls < 3 || loaded_disc_modules != 8 ||
        embedded_module_id <= 0 || !first_untranslated_pc || main.pc != first_untranslated_pc)
        throw std::runtime_error("Worker wait or main continuation mismatch");
    std::printf("worker=%d entry=%08x waiting_sema=%d resume_pc=%08x main_next=%08x\n",
                worker, thread->entry, sema, thread->context.pc, main.pc);
}
