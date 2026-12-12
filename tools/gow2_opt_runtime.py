"""Generate Linux-optimized runtime overrides for God of War II without altering
external/PS2Recomp or PS2Memory ABI layout.

Optimizations:
  1. ps2_memory.cpp: Replace std::unordered_map<uint32_t, uint32_t> m_ioRegisters
     hot lookups with a direct-mapped 64 KiB flat array for 0x10000000..0x1000FFFF,
     and fast-path eeCycles < kEeClockHz in advanceEeTimers().
  2. gs_frontend.cpp: Skip redundant CPU GSCpuBackend::UploadImage when paraLLEl-GS
     (GradiusGifBackend) already received the GIF packet / image transfer.
  3. iop_imports.cpp & iop_emulator.cpp: Replace glibc locale std::tolower in
     equalsIgnoreCase with branchless ASCII lowercase.
"""
import argparse
from pathlib import Path


FAST_IO_REGS = """
namespace {
struct FastIoRegs {
    const PS2Memory *owner = nullptr;
    std::array<uint32_t, 16384> vals{};
    std::array<uint8_t, 16384> present{};
    std::unordered_map<uint32_t, uint32_t> *overflow = nullptr;

    static inline bool inRange(uint32_t addr) noexcept {
        return ((addr & 0xFFFF0003u) == 0x10000000u);
    }
    static inline uint32_t slot(uint32_t addr) noexcept {
        return (addr & 0xFFFFu) >> 2;
    }

    struct Iter {
        uint32_t *ptr;
        struct Proxy {
            uint32_t &second;
            Proxy *operator->() noexcept { return this; }
        };
        Proxy operator->() const noexcept { return Proxy{*ptr}; }
        bool operator==(const Iter &o) const noexcept { return ptr == o.ptr; }
        bool operator!=(const Iter &o) const noexcept { return ptr != o.ptr; }
    };

    void clear() {
        vals.fill(0u);
        present.fill(0u);
        if (overflow) overflow->clear();
    }
    size_t count(uint32_t addr) const noexcept {
        if (__builtin_expect(inRange(addr), 1))
            return present[slot(addr)];
        return overflow ? overflow->count(addr) : 0u;
    }
    uint32_t &operator[](uint32_t addr) {
        if (__builtin_expect(inRange(addr), 1)) {
            const uint32_t s = slot(addr);
            present[s] = 1u;
            return vals[s];
        }
        return (*overflow)[addr];
    }
    Iter find(uint32_t addr) noexcept {
        if (__builtin_expect(inRange(addr), 1)) {
            const uint32_t s = slot(addr);
            return present[s] ? Iter{&vals[s]} : Iter{nullptr};
        }
        if (overflow) {
            auto it = overflow->find(addr);
            if (it != overflow->end()) return Iter{&it->second};
        }
        return Iter{nullptr};
    }
    static constexpr Iter end() noexcept { return Iter{nullptr}; }
};

FastIoRegs &fastIoRegs(const PS2Memory *self, std::unordered_map<uint32_t, uint32_t> &fallback) {
    static FastIoRegs g_io[2]{};
    if (__builtin_expect(g_io[0].owner == self, 1)) {
        g_io[0].overflow = &fallback;
        return g_io[0];
    }
    for (int i = 0; i < 2; ++i) {
        if (g_io[i].owner == nullptr || g_io[i].owner == self) {
            g_io[i].owner = self;
            g_io[i].overflow = &fallback;
            return g_io[i];
        }
    }
    g_io[1] = {};
    g_io[1].owner = self;
    g_io[1].overflow = &fallback;
    return g_io[1];
}
} // namespace
"""


def write_if_changed(path: Path, text: str) -> None:
    if path.exists() and path.read_text() == text:
        return
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text)


def optimize_ps2_memory(src: Path, dst: Path) -> None:
    text = src.read_text()
    # Insert FastIoRegs right after #include lines (before first namespace or PS2Memory::)
    anchor = 'PS2Memory::PS2Memory()'
    pos = text.index(anchor)
    # Replace m_ioRegisters with fastIoRegs(this, m_ioRegisters) after constructor
    head = text[:pos]
    tail = text[pos:]
    # Don't touch constructor initializer if any; replace in method bodies
    tail = tail.replace('m_ioRegisters.', 'fastIoRegs(this, m_ioRegisters).')
    tail = tail.replace('m_ioRegisters[', 'fastIoRegs(this, m_ioRegisters)[')

    # Keep IPU progress and the CHCR access (including first-insertion
    # semantics) on every dispatch. Only enter the transfer loop when STR
    # is set. Assert that the runtime's idle exit still has no side effects.
    idle = """    static constexpr uint32_t kFromIpu = 0x1000B000u;
    uint32_t &chcr = fastIoRegs(this, m_ioRegisters)[kFromIpu];
    if ((chcr & 0x100u) == 0u)
        return;"""
    assert 'void PS2Memory::serviceIpuDma()\n{\n' + idle in tail
    advance = '        m_ipu.advance(eeCycles);\n        serviceIpuDma();'
    assert tail.count(advance) == 1
    tail = tail.replace(advance, """        m_ipu.advance(eeCycles);
#if defined(GOW2_WAYLAND) || defined(__ORBIS__)
        if (__builtin_expect((fastIoRegs(this, m_ioRegisters)[0x1000B000u] & 0x100u) != 0u, 0))
#endif
            serviceIpuDma();""")

    # Pose matrices are emitted by the EE through channel 8 destination chains.
    spr = '    if (mode == 1u && channelBase == kSprToChannel)'
    assert tail.count(spr) == 1
    head = '#if defined(GOW2_WAYLAND) || defined(__ORBIS__)\n#include "gow2_spr.h"\n#endif\n' + head
    tail = tail.replace(spr, """#if defined(GOW2_WAYLAND) || defined(__ORBIS__)
    if (channelBase == kSprFromChannel && (chcr & 0xffffu) == 0x104u && m_rdram)
    {
        auto &regs = fastIoRegs(this, m_ioRegisters);
        uint32_t next, madr, tagBits;
        if (gow2_spr_chain(m_scratchpad, regs[channelBase + 0x80u] & 0x3ff0u, PS2_RAM_SIZE,
            [&](uint32_t dst, const uint8_t *src, uint32_t bytes) {
                std::memcpy(m_rdram + dst, src, bytes);
                markModified(dst, bytes);
            }, next, madr, tagBits))
        {
            regs[channelBase + 0x80u] = next;
            regs[channelBase + 0x10u] = madr;
            regs[channelBase + 0x20u] = 0;
            regs[channelBase] = tagBits | (chcr & 0xffffu);
            completeDmacChannel(channelBase, 8u);
            return true;
        }
    }
#endif
""" + spr)

    # Rhodes sends over 4500 tags in one VIF1 chain. Cutting the list at
    # 4096 can discard geometry and FINISH. Keep malformed lists bounded
    # by both tag count and accumulated payload when extending the walk.
    walk = 'while (tagsProcessed < kMaxChainTags)'
    assert tail.count(walk) == 1
    tail = tail.replace(walk, """while (tagsProcessed < kMaxChainTags ||
                           (channelBase == 0x10009000u && tagsProcessed < 16384 &&
                            chainBuf.size() < PS2_RAM_SIZE))""")

    # Fast-path eeCycles < kEeClockHz in advanceEeTimers
    old_div = '''        const uint64_t clockHz = kEeTimerClockHz[timer.mode & kEeTimerModeClksMask];
        const uint64_t wholeSeconds = eeCycles / kEeClockHz;
        const uint64_t remainingCycles = eeCycles % kEeClockHz;
        const uint64_t scaled = remainingCycles * clockHz + timer.clockRemainder;
        const uint64_t ticks = wholeSeconds * clockHz + scaled / kEeClockHz;
        timer.clockRemainder = scaled % kEeClockHz;'''
    new_div = '''        const uint64_t clockHz = kEeTimerClockHz[timer.mode & kEeTimerModeClksMask];
        uint64_t wholeSeconds = 0u;
        uint64_t remainingCycles = eeCycles;
        if (__builtin_expect(eeCycles >= kEeClockHz, 0))
        {
            wholeSeconds = eeCycles / kEeClockHz;
            remainingCycles = eeCycles % kEeClockHz;
        }
        const uint64_t scaled = remainingCycles * clockHz + timer.clockRemainder;
        const uint64_t ticks = wholeSeconds * clockHz + scaled / kEeClockHz;
        timer.clockRemainder = scaled % kEeClockHz;'''
    # Fractional ticks are very common during an eight-cycle dispatch.
    # Preserve the full interrupt and zero-return logic whenever a tick lands.
    anchor = '        const uint64_t ticks = wholeSeconds * clockHz + scaled / kEeClockHz;'
    new_div = new_div.replace(anchor, """#if defined(GOW2_WAYLAND) || defined(__ORBIS__)
        if (!wholeSeconds && scaled < kEeClockHz)
        {
            timer.clockRemainder = scaled;
            continue;
        }
#endif
""" + anchor)
    assert old_div in tail, 'Expected advanceEeTimers division block not found'
    tail = tail.replace(old_div, new_div, 1)

    # There are exactly four timers. Keep the fractional accumulator above
    # and bypass compare/overflow distances only for free-running counters
    # with both interrupt sources disabled.
    loop = '    for (size_t index = 0; index < m_eeTimers.size(); ++index)'
    assert tail.count(loop) == 1
    tail = tail.replace(loop, '#pragma GCC unroll 4\n' + loop)
    count = '        const uint32_t oldCount = timer.count & 0xFFFFu;'
    assert tail.count(count) == 1
    tail = tail.replace(count, """        if (!(timer.mode & (kEeTimerModeCmpe | kEeTimerModeOvfe | kEeTimerModeZret)))
        {
            timer.count = (timer.count + ticks) & 65535u;
            continue;
        }
""" + count)

    write_if_changed(dst, head + FAST_IO_REGS + '\n' + tail)


def optimize_gs_frontend(src: Path, dst: Path) -> None:
    text = '#include "gow2_gif.h"\n' + src.read_text()
    # Vulkan has already consumed the GIF stream and Submit is empty.
    # Keep the display-source invalidation and vertex queue transitions.
    # Sprites still need the complete display-copy recognition logic.
    draw = """        GSPrimitiveBatch batch = buildDrawBatch(needed);
        updatePreferredDisplaySourceForDraw(batch);
        m_backend->Submit(batch);"""
    assert text.count(draw) == 1
    text = text.replace(draw, """        if (m_prim.type != GS_PRIM_SPRITE && dynamic_cast<GradiusGifBackend*>(m_backend.get()))
        {
            if (m_hasPreferredDisplaySource &&
                m_ctx[m_prim.ctxt ? 1 : 0].frame.fbp == m_preferredDisplayDestFbp)
                m_hasPreferredDisplaySource = false;
        }
        else
        {
            GSPrimitiveBatch batch = buildDrawBatch(needed);
            updatePreferredDisplaySourceForDraw(batch);
            m_backend->Submit(batch);
        }""")
    packet = 'if (auto* gpu = dynamic_cast<GradiusGifBackend*>(m_backend.get())) gpu->packet(data, sizeBytes);'
    assert text.index("void GS::processGIFPacket(") < text.index(packet) < text.index("bool GS::processNativePackedGIFPacket(")
    text = text.replace(packet, 'if (auto* gpu = dynamic_cast<GradiusGifBackend*>(m_backend.get())) { if (gow2_vulkan_packet(*gpu, data, sizeBytes)) return; }', 1)
    old = '''void GS::processImageData(const uint8_t *data, uint32_t sizeBytes)
{
    if (m_backend)
        m_backend->UploadImage(data, sizeBytes);
}'''
    new = '''void GS::processImageData(const uint8_t *data, uint32_t sizeBytes)
{
    if (m_backend && !dynamic_cast<GradiusGifBackend*>(m_backend.get()))
        m_backend->UploadImage(data, sizeBytes);
}'''
    assert old in text, 'Expected GS::processImageData not found'
    write_if_changed(dst, text.replace(old, new, 1))


def optimize_iop_tolower(src: Path, dst: Path) -> None:
    text = src.read_text()
    text = text.replace('#include "../core/iop_memory.h"', '#include "core/iop_memory.h"')
    old = '''                if (std::tolower(static_cast<unsigned char>(lhs[i])) !=
                    std::tolower(static_cast<unsigned char>(rhs[i])))'''
    new = '''                unsigned char a = static_cast<unsigned char>(lhs[i]);
                unsigned char b = static_cast<unsigned char>(rhs[i]);
                if (a >= 'A' && a <= 'Z') a |= 0x20u;
                if (b >= 'A' && b <= 'Z') b |= 0x20u;
                if (a != b)'''
    if dst.name == 'iop_emulator.cpp':
        sink = '                    host.audioOutput(spu2Output.data(), spu2Output.size() / 2u);'
        assert text.count(sink) == 1
        text = ('#ifdef GOW2_WAYLAND\n#include <cstddef>\n#include <cstdint>\n'
                'void gow2_linux_spu(int16_t *, size_t);\n#endif\n' +
                text.replace(sink, sink + '\n#ifdef GOW2_WAYLAND\n'
                             '                    ::gow2_linux_spu(spu2Output.data(), spu2Output.size() / 2u);\n#endif'))
        # Blocking RPCs and callback handlers can run IOP instructions on
        # their own. Advance only the remaining budget to avoid double billing.
        s = '        const uint64_t total = m_impl->eeCycleCarry + eeCycles;'
        assert text.count(s) == 1
        text = "#include <chrono>\nextern bool gow2_gameplay_clock;\n" + text
        text = text.replace('        uint64_t eeCycleCarry = 0;', """        uint64_t eeCycleCarry = 0;
#ifdef GOW2_WAYLAND
        std::chrono::steady_clock::time_point lastHostTick{};
        uint64_t hostTarget = 0;
#endif""")
        text = text.replace('            eeCycleCarry = 0;', """            eeCycleCarry = 0;
#ifdef GOW2_WAYLAND
            lastHostTick = {};
#endif""")
        text = text.replace(s, """#ifdef GOW2_WAYLAND
        if (::gow2_gameplay_clock)
        {
            using Clock = std::chrono::steady_clock;
            const auto now = Clock::now();
            auto &last = m_impl->lastHostTick;
            auto &target = m_impl->hostTarget;
            if (last == Clock::time_point{})
            {
                last = now;
                target = m_impl->totalCycles;
                return;
            }
            const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(now - last);
            if (elapsed.count() >= 250)
            {
                last += elapsed;
                // Bound catch-up following long stalls such as shader builds.
                const auto us = std::min<int64_t>(elapsed.count(), 50000);
                target += uint64_t(us) * kIopClockHz / 1000000u;
                if (target > m_impl->totalCycles)
                    m_impl->runCycles(target - m_impl->totalCycles);
                // A blocking RPC may advance much farther than the output
                // queue can retain. Bound the following gap in SPU production.
                constexpr uint64_t maxLead = kIopClockHz / 20;
                if (m_impl->totalCycles > target + maxLead)
                    target = m_impl->totalCycles - maxLead;
            }
            return;
        }
#endif
""" + s)
        anchor = '            if (iequals(call.library, "ioman") && ioman.dispatchImport(call.ordinal, cpu, *this))'
        assert text.count(anchor) == 1
        # The disc-change thread asks devctl for the shared CDVD event ID.
        # Returning success without filling its buffer causes a permanent poll.
        devctl = '''            if (call.ordinal == 31u && cpu.gpr[5] == 0x4391u && iequals(call.library, "ioman"))
            {
                const uint32_t out = memory.read32(cpu.gpr[29] + 16u);
                const uint32_t size = memory.read32(cpu.gpr[29] + 20u);
                const auto device = memory.readString(a0, 16u);
                if (iequals(device, "cdrom:") || iequals(device, "cdrom0:"))
                {
                    if (size < 4u || !out || !memory.ownsRamRange(out, 4u))
                    {
                        setV0(-1);
                        return ImportDisposition::Handled;
                    }
                    CpuState query{};
                    query.gpr[4] = static_cast<uint32_t>(-11);
                    if (!cdvd.dispatchImport(50u, query) || static_cast<int32_t>(query.gpr[2]) <= 0)
                    {
                        setV0(-1);
                        return ImportDisposition::Handled;
                    }
                    memory.write32(out, query.gpr[2]);
                    setV0(0);
                    return ImportDisposition::Handled;
                }
            }
'''
        text = text.replace(anchor, devctl + anchor)
    assert old in text, f'Expected tolower loop not found in {src}'
    write_if_changed(dst, text.replace(old, new, 1))


def optimize_scheduler(src: Path, dst: Path) -> None:
    text = src.read_text()
    anchor = '    std::deque<EeEvent> pending;'
    assert text.count(anchor) == 1
    # postEvent publishes the queue under the mutex with a release store.
    # Preserve deadline and timer processing above, and preemption below.
    fast = '''    if (!m_checkpointPending.load(std::memory_order_acquire))
    {
        applyPendingPreemption();
        return;
    }
'''
    text = text.replace(anchor, fast + anchor)
    dispatch = '            function(m_rdram, &context, &m_runtime);'
    assert text.count(dispatch) == 1
    # Stay on the same invocation for ordinary straight-through guest dispatch.
    # Return to the regular path for every thread change, callback, timer,
    # debug snapshot, missing function, or requested preemption.
    chain = """            const int dispatchThread = m_currentThreadId;
            for (unsigned block = 0; ; ++block)
            {
                function(m_rdram, &context, &m_runtime);
                if (block == 63u || m_currentThreadId != dispatchThread ||
                    m_rescheduleRequested || !m_pendingInvocations.empty() ||
                    m_checkpointPending.load(std::memory_order_acquire) ||
                    m_pendingEeTimerInterrupts || !m_debugPublishCountdown ||
                    running->resumeCompletion || &running->activeContext() != &context ||
                    !context.pc || gradius_audio_rt_active)
                    break;
                const uint32_t offset = context.pc - g_ps2RecompiledFunctionTableBase;
                if ((offset & 3u) || context.pc < g_ps2RecompiledFunctionTableBase ||
                    context.pc >= g_ps2RecompiledFunctionTableEnd ||
                    (offset >> 2) >= g_ps2RecompiledFunctionTableSlotCount ||
                    g_ps2RecompiledFunctionTable[offset >> 2] != function)
                    break;
                --m_debugPublishCountdown;
                publishDebugContext(context);
                if (checkpointDue(kGuestDispatchCycles)) break;
            }"""
    write_if_changed(dst, text.replace(dispatch, chain))


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--linux-dir', type=Path, required=True)
    ap.add_argument('--runtime-dir', type=Path, required=True)
    ap.add_argument('--iop-dir', type=Path, required=True)
    ap.add_argument('--iop-emu-src', type=Path, default=None)
    ap.add_argument('--memory-src', type=Path, default=None)
    ap.add_argument('--skip-gs', action='store_true')
    args = ap.parse_args()

    optimize_scheduler(args.runtime_dir / "GradiusEeScheduler.cpp", args.linux_dir / "scheduler.cpp")
    optimize_ps2_memory(args.memory_src or args.runtime_dir / 'GradiusPs2Memory.cpp', args.linux_dir / 'ps2_memory.cpp')
    if not args.skip_gs:
        optimize_gs_frontend(args.linux_dir / 'gs_frontend.cpp', args.linux_dir / 'gs_frontend.cpp')
    optimize_iop_tolower(args.iop_dir / 'src/emulator/imports/iop_imports.cpp', args.linux_dir / 'iop_imports.cpp')
    iop_emu = args.iop_emu_src or (args.runtime_dir / 'GradiusIopEmulator.cpp')
    optimize_iop_tolower(iop_emu, args.linux_dir / 'iop_emulator.cpp')


if __name__ == '__main__':
    main()
