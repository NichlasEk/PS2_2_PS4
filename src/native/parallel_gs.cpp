#include "parallel_gs.h"
#include "gs_worker.h"
#include "thread_id.hpp"
#include "runtime/gs/gs_cpu_backend.h"
#include "gs_interface.hpp"
#include "context.hpp"
#include "device.hpp"
#include "command_buffer.hpp"
#include "runtime/ps2_memory.h"
#include <cstdio>
#include <cstring>
#include <mutex>
#include <stdexcept>

namespace {
class VulkanGS final : public GradiusGifBackend {
    Vulkan::Context context;
    Vulkan::Device device;
    mutable ParallelGS::GSInterface gs;
    GSCpuBackend host;
    mutable std::mutex hostMutex;
    uint8_t *memory{};
    uint32_t bytes{};
    const GSRegisters &display;
    Vulkan::BufferHandle readback;
    mutable GradiusGsWorker worker;

    void download() const {
        if (bytes)
            std::memcpy(memory, gs.map_vram_read(0, bytes), bytes);
    }
    void upload() {
        if (!bytes)
            return;
        std::memcpy(gs.map_vram_write(0, bytes), memory, bytes);
        gs.end_vram_write(0, bytes);
    }
    void write(uint8_t addr, uint64_t value) {
        if (addr < 128)
            gs.write_register(static_cast<ParallelGS::RegisterAddr>(addr), value);
    }

  public:
    explicit VulkanGS(const GSRegisters &regs) : display(regs) {
        Util::register_thread_index(0);
        worker.sync([] { Util::register_thread_index(0); });
        if (!Vulkan::Context::init_loader(nullptr))
            throw std::runtime_error("Vulkan loader unavailable");
        context.set_num_thread_indices(1);
        if (!context.init_instance_and_device(nullptr, 0, nullptr, 0,
                                              Vulkan::CONTEXT_CREATION_ENABLE_PUSH_DESCRIPTOR_BIT |
                                                  Vulkan::CONTEXT_CREATION_ENABLE_DESCRIPTOR_HEAP_BIT |
                                                  Vulkan::CONTEXT_CREATION_ENABLE_DESCRIPTOR_BUFFER_BIT))
            throw std::runtime_error("Vulkan device initialization failed");
        device.set_context(context);
        device.init_frame_contexts(3);
        if (!gs.init(&device, {}))
            throw std::runtime_error("paraLLEl-GS initialization failed");
        std::fprintf(stderr, "Gradius Vulkan GS: %s\n", context.get_gpu_props().deviceName);
    }
    void Initialize(uint8_t *ptr, uint32_t size) override {
        if (!ptr || size != 4 * 1024 * 1024)
            throw std::runtime_error("Invalid GS VRAM binding");
        memory = ptr;
        bytes = size;
        host.Initialize(ptr, size);
        upload();
    }
    void Reset() override {
        worker.sync([&] {
            gs.flush();
            gs.reset_context_state();
        });
        host.Reset();
    }
    void packet(const uint8_t *data, uint32_t size) override {
        worker.push(
            [this, payload = std::vector<uint8_t>(data, data + size)] {
                size_t offset = 0;
                while (payload.size() - offset >= 16) {
                    uint64_t tag[2];
                    std::memcpy(tag, payload.data() + offset, sizeof(tag));
                    const auto format = (tag[0] >> 58) & 3;
                    const unsigned encodedRegs = tag[0] >> 60;
                    const unsigned nreg = encodedRegs ? encodedRegs : 16;
                    const unsigned loops = tag[0] & 0x7fff;
                    const unsigned unit = format == 1 ? 8 : 16;
                    const unsigned perLoop = format < 2 ? nreg : 1;
                    const size_t needed = (size_t(loops) * perLoop * unit + 15) & ~size_t(15);
                    const size_t available = payload.size() - offset - sizeof(tag);
                    if (needed <= available) {
                        gs.gif_transfer(0, payload.data() + offset, sizeof(tag) + needed);
                        offset += sizeof(tag) + needed;
                        continue;
                    }

                    // The frontend accepts a short final tag. Submit only the complete
                    // register values it can decode, without carrying an unfinished tag
                    // into the next independent frontend call.
                    unsigned entries = std::min<size_t>(available / unit, size_t(loops) * perLoop);
                    uint32_t copied = 0;
                    auto shortened = [&](unsigned count, unsigned regs, unsigned nloop) {
                        std::vector<uint64_t> words(2 + ((size_t(count) * unit + 15) / 16) * 2);
                        words[0] =
                            (tag[0] & ~(0xf000000000007fffull)) | (uint64_t(regs % 16) << 60) | nloop;
                        words[1] = tag[1];
                        std::memcpy(words.data() + 2, payload.data() + offset + 16 + copied,
                                    size_t(count) * unit);
                        gs.gif_transfer(0, words.data(), words.size() * 8);
                        copied += count * unit;
                        tag[0] &= ~(1ull << 46);
                    };
                    const unsigned full = entries / perLoop;
                    if (full)
                        shortened(full * perLoop, nreg, full);
                    const unsigned partial = entries % perLoop;
                    if (partial)
                        shortened(partial, partial, 1);
                    if (format >= 2) {
                        while (copied < available) {
                            uint64_t word = 0;
                            const auto count = std::min<size_t>(8, available - copied);
                            std::memcpy(&word, payload.data() + offset + 16 + copied, count);
                            write(GS_REG_HWREG, word);
                            copied += count;
                        }
                    }
                    break;
                }
            },
            size);
    }
    void reg(uint8_t addr, uint64_t value) override {
        worker.push([=, this] { write(addr, value); });
    }
    void image(uint64_t blit, uint64_t pos, uint64_t region, uint64_t direction, const uint8_t *data,
               uint32_t size) override {
        worker.push(
            [=, this, payload = std::vector<uint8_t>(data, data + size)] {
                write(GS_REG_BITBLTBUF, blit);
                write(GS_REG_TRXPOS, pos);
                write(GS_REG_TRXREG, region);
                write(GS_REG_TRXDIR, direction);
                uint32_t copied = 0;
                while (size - copied >= 16) {
                    const auto qwords = std::min<uint32_t>((size - copied) / 16, 0x7fff);
                    const uint64_t tag[2] = {(2ull << 58) | (1ull << 15) | qwords, 0};
                    gs.gif_transfer(0, tag, sizeof(tag));
                    gs.gif_transfer(0, payload.data() + copied, qwords * 16);
                    copied += qwords * 16;
                }
                while (copied < size) {
                    uint64_t word = 0;
                    const auto count = std::min<uint32_t>(8, size - copied);
                    std::memcpy(&word, payload.data() + copied, count);
                    write(GS_REG_HWREG, word);
                    copied += count;
                }
            },
            size);
    }

    // Drawing and CLUT loads already reached the GPU in their original GIF stream.
    void Submit(const GSPrimitiveBatch &) override {}
    void LoadClut(const GSTex0Reg &, const GSTexClutReg &) override {}
    void TextureFlush() override {}
    void Flush() override {}
    void Sync(GSSyncReason reason) override {
        if (reason == GSSyncReason::Reset) {
            worker.sync([&] { gs.flush(); });
        }
    }
    void BeginTransfer(const GSTransferCommand &cmd) override {
        std::lock_guard lock(hostMutex);
        if (cmd.direction == 1)
            worker.sync([&] { download(); });
        host.BeginTransfer(cmd);
    }
    void UploadImage(const uint8_t *data, uint32_t size) override {
        std::lock_guard lock(hostMutex);
        host.UploadImage(data, size);
    }
    uint32_t ConsumeLocalToHostBytes(uint8_t *data, uint32_t size) override {
        return host.ConsumeLocalToHostBytes(data, size);
    }
    GSTransferSnapshot GetTransferSnapshot() const override { return host.GetTransferSnapshot(); }
    bool ClearFramebuffer(const GSContext &ctx, uint32_t rgba) override {
        std::lock_guard lock(hostMutex);
        worker.sync([&] { download(); });
        if (!host.ClearFramebuffer(ctx, rgba))
            return false;
        worker.sync([&] { upload(); });
        return true;
    }
    uint32_t ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const override {
        std::lock_guard lock(hostMutex);
        worker.sync([&] { download(); });
        return host.ReadVram(psm, base, bw, x, y);
    }
    void WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y,
                   uint32_t value) override {
        std::lock_guard lock(hostMutex);
        worker.sync([&] { download(); });
        host.WriteVram(psm, base, bw, x, y, value);
        worker.sync([&] { upload(); });
    }
    void SnapshotVram(std::vector<uint8_t> &out) const override {
        std::lock_guard lock(hostMutex);
        worker.sync([&] { download(); });
        host.SnapshotVram(out);
    }
    PresentationFrame Present(const GSPresentationRequest &req) override {
        const uint64_t smode1 = display.smode1;
        return worker.sync([&] {
            auto &priv = gs.get_priv_register_state();
            auto set = [](auto &reg, uint64_t bits) {
                static_assert(sizeof(reg) == sizeof(bits));
                std::memcpy(&reg, &bits, sizeof(bits));
            };
            set(priv.smode1, smode1);
            if (!smode1) {
                // The Linux HLE can set up the display without programming the NTSC PLL.
                priv.smode1.LC = ParallelGS::SMODE1Bits::LC_ANALOG;
                priv.smode1.CMOD = ParallelGS::SMODE1Bits::CMOD_NTSC;
            }
            priv.smode2.INT = req.smode2 & 1u;
            priv.smode2.FFMD = (req.smode2 >> 1) & 1u;
            priv.smode2.DPMS = (req.smode2 >> 2) & 3u;
            set(priv.pmode, req.pmode);
            set(priv.dispfb1, req.dispfb1);
            set(priv.dispfb2, req.dispfb2);
            set(priv.display1, req.display1);
            set(priv.display2, req.display2);
            set(priv.bgcolor, req.bgcolor);
            ParallelGS::VSyncInfo scan{};
            scan.phase = req.vsyncTick & 1u;
            scan.force_progressive = true;
            scan.anti_blur = true;
            scan.raw_circuit_scanout = true;
            scan.adapt_to_internal_horizontal_resolution = true;
            scan.dst_layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            scan.dst_stage = VK_PIPELINE_STAGE_2_COPY_BIT;
            scan.dst_access = VK_ACCESS_2_TRANSFER_READ_BIT;
            gs.flush();
            auto output = gs.vsync(scan);
            PresentationFrame frame;
            if (output.image) {
                frame.width = output.image->get_width();
                frame.height = output.image->get_height();
                const size_t length = size_t(frame.width) * frame.height * 4;
                if (!readback || readback->get_create_info().size < length) {
                    Vulkan::BufferCreateInfo desc{};
                    desc.domain = Vulkan::BufferDomain::CachedHost;
                    desc.size = length;
                    desc.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
                    readback = device.create_buffer(desc);
                }
                auto cmd = device.request_command_buffer();
                cmd->copy_image_to_buffer(*readback, *output.image, 0, {}, {frame.width, frame.height, 1},
                                          0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1});
                cmd->barrier(VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                             VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT);
                Vulkan::Fence fence;
                device.submit(cmd, &fence);
                fence->wait();
                const auto *src = static_cast<const uint8_t *>(
                    device.map_host_buffer(*readback, Vulkan::MEMORY_ACCESS_READ_BIT));
                frame.pixels.assign(src, src + length);
                device.unmap_host_buffer(*readback, Vulkan::MEMORY_ACCESS_READ_BIT);
                frame.displayFbp = frame.sourceFbp = (priv.pmode.EN1 ? priv.dispfb1.FBP : priv.dispfb2.FBP);
            }
            device.next_frame_context();
            return frame;
        });
    }
};
} // namespace

std::unique_ptr<GSRasterBackend> createGradiusVulkanBackend(const GSRegisters &regs) {
    return std::make_unique<VulkanGS>(regs);
}
