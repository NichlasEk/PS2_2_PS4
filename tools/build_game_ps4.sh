#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."

iso=${1:-/home/nichlas/roms/ps2/GRADIUS_V.iso}
sdk=${OO_PS4_TOOLCHAIN:-/opt/openorbis/OpenOrbis/PS4Toolchain}
export OO_PS4_TOOLCHAIN="$sdk"

out="$PWD/build/game-ps4"
rt_build="$PWD/build/runtime"
rt="$PWD/external/PS2Recomp/ps2xRuntime"
iop="$PWD/external/PS2Recomp/ps2xIOP"
mkdir -p "$out/app0/sce_module" "$out/include" "$out/obj/iop" "$out/obj/rt" "$out/obj/game" "$out/gen"

# 1. Build PS4 GCN shaders (gs_raster_cs + scanout_img)
clang -x c -target amdgcn-- -mcpu=bonaire -O3 -fno-math-errno -fno-trapping-math -emit-llvm -S \
    src/ps4/gs_replay/gs_raster_cs.c -o "$out/gs_raster.ll"
python3 - "$out/gs_raster.ll" "$out/gs_raster_cs.ll" <<'PYIR'
import re, sys
from pathlib import Path
ir = Path(sys.argv[1]).read_text()
def fix_sig(m):
    args = [a.strip() for a in m.group(1).split(",")]
    new_args = [re.sub(r"^(<4 x i32>|i32)\s+", r"\1 inreg ", a) if i < len(args) - 2 else a for i, a in enumerate(args)]
    return "define amdgpu_cs void @cs_main(" + ", ".join(new_args) + ")"
ir = re.sub(r"define\s+\w+\s+void\s+@cs_main\(([^)]*)\)", fix_sig, ir)
Path(sys.argv[2]).write_text(ir)
PYIR
llc -mtriple=amdgcn-- -mcpu=bonaire -O3 "$out/gs_raster_cs.ll" -o "$out/gs_raster.s"
llc -mtriple=amdgcn-- -mcpu=bonaire -O3 -filetype=obj "$out/gs_raster_cs.ll" -o "$out/gs_raster.o"
llvm-objcopy -O binary --only-section=.text "$out/gs_raster.o" "$out/gs_raster.bin"
python3 - "$out/gs_raster.bin" "$out/gs_raster.s" "$out/include/gs_raster_bin.inc" <<'PYBIN'
import re, sys
from pathlib import Path
data = Path(sys.argv[1]).read_bytes()
asm = Path(sys.argv[2]).read_text()
vgpr_blocks = int(re.search(r"VGPRBlocks:\s*(\d+)", asm).group(1))
sgpr_blocks = int(re.search(r"SGPRBlocks:\s*(\d+)", asm).group(1))
scratch = int(re.search(r"ScratchSize:\s*(\d+)", asm).group(1))
assert scratch == 0, f"Unexpected GPU scratch size: {scratch}"
vals = ", ".join(f"0x{b:02x}" for b in data)
Path(sys.argv[3]).write_text(
    f"static constexpr uint32_t kGsRasterVgprBlocks = {vgpr_blocks}u;\n"
    f"static constexpr uint32_t kGsRasterSgprBlocks = {sgpr_blocks}u;\n"
    f"static const uint8_t kGsRasterCsBin[{len(data)}] = {{{vals}}};\n"
)
print(f"gs_raster_cs: {len(data)} bytes, VGPRBlocks={vgpr_blocks}, SGPRBlocks={sgpr_blocks}, Scratch={scratch}")
PYBIN

llvm-mc -arch=amdgcn -mcpu=bonaire -filetype=obj src/ps4/gs_replay/scanout_img.s -o "$out/scanout_ct32.o"
llvm-objcopy -O binary --only-section=.text "$out/scanout_ct32.o" "$out/scanout_ct32.bin"
python3 - "$out/scanout_ct32.bin" "$out/include/scanout_ct32_bin.inc" <<'PYSH'
from pathlib import Path
import sys
data = Path(sys.argv[1]).read_bytes()
vals = ", ".join(f"0x{b:02x}" for b in data)
Path(sys.argv[2]).write_text(f"static const uint8_t kScanoutCt32Bin[{len(data)}] = {{{vals}}};\n")
PYSH

llvm-mc -arch=amdgcn -mcpu=bonaire -filetype=obj src/ps4/gs_replay/scanout_rgba.s -o "$out/scanout_rgba.o"
llvm-objcopy -O binary --only-section=.text "$out/scanout_rgba.o" "$out/scanout_rgba.bin"
python3 - "$out/scanout_rgba.bin" "$out/include/scanout_rgba_bin.inc" <<'PYSH2'
from pathlib import Path
import sys
data = Path(sys.argv[1]).read_bytes()
vals = ", ".join(f"0x{b:02x}" for b in data)
Path(sys.argv[2]).write_text(f"static const uint8_t kScanoutRgbaBin[{len(data)}] = {{{vals}}};\n")
PYSH2

# 2. Compile known VU1 programs, specialize additional profiled pairs, and patch the GS CPU backend.
patch --silent --output "$out/gen/GradiusVu1Core.cpp" "$rt/src/lib/vu/ps2_vu1_core.cpp" tools/vu1_core_fast.patch
VU_PROFILE="${GRADIUS_VU_PROFILE:-$PWD/build/native/stage.profile}"
if [[ ! -f "$VU_PROFILE" && ( $# -gt 1 || -n ${GRADIUS_VU_PROFILE:-} ) ]]; then
    echo "Missing requested VU1 profile: $VU_PROFILE" >&2
    exit 1
fi
profile_args=(--recomp-kernel-image "$PWD/build/kernel-image.bin")
if [[ -f "$VU_PROFILE" ]]; then
    profile_args+=(--profile "$VU_PROFILE")
    for capture in "${@:2}"; do profile_args+=(--profile "$capture"); done
fi
# Reconstruct all 8 VU1 microprograms cleanly from build/kernel-image.bin via eutherport/vu1-ranges.tsv
mkdir -p "$out/gen/vu1_caps"
python3 - "$PWD/build/kernel-image.bin" "$PWD/eutherport/vu1-ranges.tsv" "$out/gen/vu1_caps" <<'PYVU1'
import pathlib, sys
img = pathlib.Path(sys.argv[1]).read_bytes()
out_dir = pathlib.Path(sys.argv[3])
for line in pathlib.Path(sys.argv[2]).read_text().splitlines():
    if not line.strip(): continue
    h_hex, span_str = line.split("\t")
    buf = bytearray()
    for span in span_str.split(","):
        off_s, len_s = span.split(":")
        buf.extend(img[int(off_s, 16):int(off_s, 16) + int(len_s, 16)])
    (out_dir / f"vu1_{h_hex}.vu1").write_bytes(bytes(buf).ljust(16384, b"\0"))
PYVU1
for rc_cap in "$out/gen/vu1_caps"/*.vu1 "$PWD/build/vu-ps4/native/app0/stage.bin" "$PWD/build/astra-perf/weapon-array.bin" "$PWD"/build/native/vu1_miss_*.vu1; do
    if [[ -f "$rc_cap" ]]; then
        profile_args+=(--recomp-capture "$rc_cap")
    fi
done
python3 "$PWD/tools/vu_native.py" "$out/gen/GradiusVu1Core.cpp" "$rt/src/lib/vu" "$out/gen/GradiusVu1Unity.cpp" "${profile_args[@]}" --limit "${GRADIUS_VU_LIMIT:-2048}"
patch --silent --output "$out/gen/GradiusGsCpuBackend.cpp" "$rt/src/lib/gs/gs_cpu_backend.cpp" tools/gs_cpu.patch
patch --silent --output "$out/gen/GradiusIpu.cpp" "$rt/src/lib/ps2_ipu.cpp" tools/ipu_idct.patch
# OpenOrbis libc++ condition_variable::wait_until throws on FreeBSD ETIMEDOUT (60).
# Replace the two timed waits in EeScheduler with a low-latency unlock/sleep/relock poll.
python3 - "$rt_build/GradiusEeScheduler.cpp" "$out/gen/GradiusEeScheduler.cpp" <<'PYES'
import sys
from pathlib import Path
s = Path(sys.argv[1]).read_text()
old1 = """                m_eventCv.wait_until(lock, pacingDeadline, [this]()
                                     { return !m_events.empty() ||
                                              m_stopRequested.load(std::memory_order_acquire); });"""
new1 = """                while (m_events.empty() && !m_stopRequested.load(std::memory_order_acquire)) {
                    auto cur = std::chrono::steady_clock::now();
                    if (cur >= pacingDeadline) break;
                    auto remUs = std::chrono::duration_cast<std::chrono::microseconds>(pacingDeadline - cur).count();
                    lock.unlock();
                    if (remUs > 25)
                        std::this_thread::sleep_for(std::chrono::microseconds(25));
                    else
                        std::this_thread::yield();
                    lock.lock();
                }"""
old2 = """    const bool signaled = m_eventCv.wait_until(lock, hostDeadline, [this]()
                                               { return !m_events.empty() ||
                                                        m_stopRequested.load(std::memory_order_acquire); });"""
new2 = """    bool signaled = !m_events.empty() || m_stopRequested.load(std::memory_order_acquire);
    while (!signaled) {
        auto cur = std::chrono::steady_clock::now();
        if (cur >= hostDeadline) break;
        auto remUs = std::chrono::duration_cast<std::chrono::microseconds>(hostDeadline - cur).count();
        lock.unlock();
        if (remUs > 25)
            std::this_thread::sleep_for(std::chrono::microseconds(25));
        else
            std::this_thread::yield();
        lock.lock();
        signaled = !m_events.empty() || m_stopRequested.load(std::memory_order_acquire);
    }"""
assert old1 in s and old2 in s, "EeScheduler wait_until blocks not found"
s = s.replace(old1, new1, 1).replace(old2, new2, 1)
Path(sys.argv[2]).write_text(s)
PYES

# Reuse DMA scratch vectors in GradiusPs2Memory.cpp to eliminate per-tile 272 KiB mmap/munmap syscalls on PS4 musl
python3 - "$rt_build/GradiusPs2Memory.cpp" "$out/gen/GradiusPs2Memory.cpp" <<'PYMEM'
import sys
from pathlib import Path
s = Path(sys.argv[1]).read_text()
old_chain = "                    std::vector<uint8_t> chainBuf;"
new_chain = "                    std::vector<uint8_t> chainBuf;\n                    if (!g_dmaChainPool.empty()) { chainBuf = std::move(g_dmaChainPool.back()); g_dmaChainPool.pop_back(); }\n                    chainBuf.clear();\n                    if (chainBuf.capacity() < (512u << 10)) chainBuf.reserve(512u << 10);"
old_tag = "        std::vector<uint8_t> tagBytes;"
new_tag = "        static std::vector<uint8_t> tagBytes;\n        tagBytes.clear();"
old_data = "        std::vector<uint8_t> data;"
new_data = "        static std::vector<uint8_t> data;\n        data.clear();"
assert old_chain in s and old_tag in s and old_data in s, "GradiusPs2Memory DMA vectors not found"
s = s.replace("#include <cstring>\n", "#include <cstring>\nstatic std::vector<std::vector<uint8_t>> g_dmaChainPool;\n", 1)
s = s.replace(old_chain, new_chain, 1).replace(old_tag, new_tag, 1).replace(old_data, new_data, 1)
s = s.replace(
    "    m_pendingGifTransfers.clear();",
    "    for (auto &p : m_pendingGifTransfers) { if (p.chainData.capacity() > 0 && g_dmaChainPool.size() < 8) { p.chainData.clear(); g_dmaChainPool.push_back(std::move(p.chainData)); } }\n    m_pendingGifTransfers.clear();",
    1,
)
s = s.replace(
    "    m_pendingVif1Transfers.clear();",
    "    for (auto &p : m_pendingVif1Transfers) { if (p.chainData.capacity() > 0 && g_dmaChainPool.size() < 8) { p.chainData.clear(); g_dmaChainPool.push_back(std::move(p.chainData)); } }\n    m_pendingVif1Transfers.clear();",
    1,
)
Path(sys.argv[2]).write_text(s)
PYMEM

# Redirect relative memory card paths (e.g. ./mc0.ps2) to writable /data/mc0.ps2 on PS4
python3 - "$rt_build/GradiusSio2.cpp" "$out/gen/GradiusSio2.cpp" <<'PYSIO'
import sys
from pathlib import Path
s = Path(sys.argv[1]).read_text()
old_att = """    void IopMemoryCard::attach(const std::string &path)
    {
        if (path == m_attachedPath)
            return;
        close();
        m_attachedPath = path;
        m_openFailed = false;
    }"""
new_att = """    void IopMemoryCard::attach(const std::string &path)
    {
        std::string resolved = path;
        if (!resolved.empty() && resolved[0] != '/')
            resolved = "/data/mc0.ps2";
        if (resolved == m_attachedPath)
            return;
        close();
        m_attachedPath = resolved;
        m_openFailed = false;
    }"""
assert old_att in s, "IopMemoryCard::attach not found"
s = s.replace(old_att, new_att, 1)
Path(sys.argv[2]).write_text(s)
PYSIO

# Pool packet buffers in GifArbiter to eliminate per-tile 272 KiB mmap/munmap syscalls on PS4 musl
python3 - "$rt/src/lib/gs/ps2_gif_arbiter.cpp" "$out/gen/GradiusGifArbiter.cpp" <<'PYGIF'
import sys
from pathlib import Path
s = Path(sys.argv[1]).read_text()
s = s.replace("#include <cstring>\n", "#include <cstring>\nstatic std::vector<std::vector<uint8_t>> g_gifBufPool;\n", 1)
s = s.replace(
    "    GifArbiterPacket pkt;\n    pkt.pathId = pathId;",
    "    GifArbiterPacket pkt;\n    if (!g_gifBufPool.empty()) { pkt.data = std::move(g_gifBufPool.back()); g_gifBufPool.pop_back(); }\n    pkt.pathId = pathId;",
    1
)
s = s.replace(
    "    m_queue.clear();",
    "    for (auto &pkt : m_queue) { if (pkt.data.capacity() > 0 && g_gifBufPool.size() < 16) { pkt.data.clear(); g_gifBufPool.push_back(std::move(pkt.data)); } }\n    m_queue.clear();",
    1
)
s = s.replace(
    "    if (!m_processFn)\n        return;\n\n    std::stable_sort(",
    "    if (!m_processFn || m_queue.empty())\n        return;\n\n    if (m_queue.size() > 1)\n    std::stable_sort(",
    1,
)
assert "g_gifBufPool" in s
Path(sys.argv[2]).write_text(s)
PYGIF

# Add SSE4.1 fast paths for common VIF1 UNPACK formats (V4-32, V3-32, V2-32, V4-16, V4-8)
python3 - "$rt_build/GradiusVif1.cpp" "$out/gen/GradiusVif1.cpp" <<'PYVIF'
import sys
from pathlib import Path
s = Path(sys.argv[1]).read_text()
anchor = """            if (m_vu1Data && totalBytes > 0 && pos + totalBytes <= sizeBytes)
            {
                const uint8_t *srcBase = data + pos;
                uint32_t srcIndex = 0u;
                for (uint32_t writeIndex = 0; writeIndex < writeVectorCount; ++writeIndex)"""
fast = """            if (m_vu1Data && totalBytes > 0 && pos + totalBytes <= sizeBytes)
            {
                const uint8_t *srcBase = data + pos;
                bool unpackedFast = false;
                if (cl == wl && maskEnable && vl == 0 && (vn == 1 || vn == 2) && (vif1_regs.mode & 3u) == 0u)
                {
                    if (vn == 1)
                        unpackMasked32<2>(m_vu1Data, vuAddr, srcBase, writeVectorCount, wl, vif1_regs.mask, vif1_regs.row, vif1_regs.col);
                    else
                        unpackMasked32<3>(m_vu1Data, vuAddr, srcBase, writeVectorCount, wl, vif1_regs.mask, vif1_regs.row, vif1_regs.col);
                    unpackedFast = true;
                }
                else if (cl >= wl && !maskEnable && (vif1_regs.mode & 3u) == 0u)
                {
                    const bool contig = (cl == wl);
                    if (vn == 3u && vl == 0u) // V4-32
                    {
                        if (contig)
                        {
                            if (vuAddr + writeVectorCount <= 1024u)
                                std::memcpy(m_vu1Data + vuAddr * 16u, srcBase, writeVectorCount * 16u);
                            else
                            {
                                const uint32_t first = 1024u - vuAddr;
                                std::memcpy(m_vu1Data + vuAddr * 16u, srcBase, first * 16u);
                                std::memcpy(m_vu1Data, srcBase + first * 16u, (writeVectorCount - first) * 16u);
                            }
                        }
                        else
                        {
                            for (uint32_t i = 0; i < writeVectorCount; ++i)
                            {
                                const uint32_t d = (vuAddr + (i / wl) * cl + (i % wl)) & 0x3FFu;
                                std::memcpy(m_vu1Data + d * 16u, srcBase + i * 16u, 16u);
                            }
                        }
                        unpackedFast = true;
                    }
                    else if (vn == 2u && vl == 0u) // V3-32
                    {
                        if (contig && vuAddr + writeVectorCount <= 1024u)
                        {
                            uint8_t *dst = m_vu1Data + vuAddr * 16u;
                            const uint8_t *src = srcBase;
                            for (uint32_t i = 0; i < writeVectorCount; ++i, dst += 16u, src += 12u)
                                std::memcpy(dst, src, 12u);
                        }
                        else if (contig)
                        {
                            for (uint32_t i = 0; i < writeVectorCount; ++i)
                                std::memcpy(m_vu1Data + ((vuAddr + i) & 0x3FFu) * 16u, srcBase + i * 12u, 12u);
                        }
                        else
                        {
                            uint32_t d = vuAddr, cyc = 0;
                            for (uint32_t i = 0; i < writeVectorCount; ++i)
                            {
                                std::memcpy(m_vu1Data + (d & 0x3FFu) * 16u, srcBase + i * 12u, 12u);
                                ++d; if (++cyc == wl) { cyc = 0; d += cl - wl; }
                            }
                        }
                        unpackedFast = true;
                    }
                    else if (vn == 1u && vl == 0u) // V2-32
                    {
                        if (contig && vuAddr + writeVectorCount <= 1024u)
                        {
                            uint8_t *dst = m_vu1Data + vuAddr * 16u;
                            const uint8_t *src = srcBase;
                            for (uint32_t i = 0; i < writeVectorCount; ++i, dst += 16u, src += 8u)
                                std::memcpy(dst, src, 8u);
                        }
                        else if (contig)
                        {
                            for (uint32_t i = 0; i < writeVectorCount; ++i)
                                std::memcpy(m_vu1Data + ((vuAddr + i) & 0x3FFu) * 16u, srcBase + i * 8u, 8u);
                        }
                        else
                        {
                            uint32_t d = vuAddr, cyc = 0;
                            for (uint32_t i = 0; i < writeVectorCount; ++i)
                            {
                                std::memcpy(m_vu1Data + (d & 0x3FFu) * 16u, srcBase + i * 8u, 8u);
                                ++d; if (++cyc == wl) { cyc = 0; d += cl - wl; }
                            }
                        }
                        unpackedFast = true;
                    }
                    else if (vn == 3u && vl == 1u) // V4-16 (SSE4.1)
                    {
                        if (contig && vuAddr + writeVectorCount <= 1024u)
                        {
                            uint8_t *dst = m_vu1Data + vuAddr * 16u;
                            const uint8_t *src = srcBase;
                            if (zeroExtend)
                            {
                                for (uint32_t i = 0; i < writeVectorCount; ++i, dst += 16u, src += 8u)
                                    _mm_storeu_si128(reinterpret_cast<__m128i *>(dst), _mm_cvtepu16_epi32(_mm_loadl_epi64(reinterpret_cast<const __m128i *>(src))));
                            }
                            else
                            {
                                for (uint32_t i = 0; i < writeVectorCount; ++i, dst += 16u, src += 8u)
                                    _mm_storeu_si128(reinterpret_cast<__m128i *>(dst), _mm_cvtepi16_epi32(_mm_loadl_epi64(reinterpret_cast<const __m128i *>(src))));
                            }
                        }
                        else
                        {
                            uint32_t d = vuAddr, cyc = 0;
                            for (uint32_t i = 0; i < writeVectorCount; ++i)
                            {
                                __m128i raw = _mm_loadl_epi64(reinterpret_cast<const __m128i *>(srcBase + i * 8u));
                                __m128i out = zeroExtend ? _mm_cvtepu16_epi32(raw) : _mm_cvtepi16_epi32(raw);
                                _mm_storeu_si128(reinterpret_cast<__m128i *>(m_vu1Data + (d & 0x3FFu) * 16u), out);
                                ++d; if (!contig && ++cyc == wl) { cyc = 0; d += cl - wl; }
                            }
                        }
                        unpackedFast = true;
                    }
                    else if (vn == 3u && vl == 2u) // V4-8 (SSE4.1)
                    {
                        if (contig && vuAddr + writeVectorCount <= 1024u)
                        {
                            uint8_t *dst = m_vu1Data + vuAddr * 16u;
                            const uint8_t *src = srcBase;
                            if (zeroExtend)
                            {
                                for (uint32_t i = 0; i < writeVectorCount; ++i, dst += 16u, src += 4u)
                                {
                                    uint32_t w4; std::memcpy(&w4, src, 4u);
                                    _mm_storeu_si128(reinterpret_cast<__m128i *>(dst), _mm_cvtepu8_epi32(_mm_cvtsi32_si128(static_cast<int>(w4))));
                                }
                            }
                            else
                            {
                                for (uint32_t i = 0; i < writeVectorCount; ++i, dst += 16u, src += 4u)
                                {
                                    uint32_t w4; std::memcpy(&w4, src, 4u);
                                    _mm_storeu_si128(reinterpret_cast<__m128i *>(dst), _mm_cvtepi8_epi32(_mm_cvtsi32_si128(static_cast<int>(w4))));
                                }
                            }
                        }
                        else
                        {
                            uint32_t d = vuAddr, cyc = 0;
                            for (uint32_t i = 0; i < writeVectorCount; ++i)
                            {
                                uint32_t w4; std::memcpy(&w4, srcBase + i * 4u, 4u);
                                __m128i raw = _mm_cvtsi32_si128(static_cast<int>(w4));
                                __m128i out = zeroExtend ? _mm_cvtepu8_epi32(raw) : _mm_cvtepi8_epi32(raw);
                                _mm_storeu_si128(reinterpret_cast<__m128i *>(m_vu1Data + (d & 0x3FFu) * 16u), out);
                                ++d; if (!contig && ++cyc == wl) { cyc = 0; d += cl - wl; }
                            }
                        }
                        unpackedFast = true;
                    }
                }
                uint32_t srcIndex = 0u;
                uint32_t nextCycle = 0, nextDest = vuAddr;
                for (uint32_t writeIndex = 0; !unpackedFast && writeIndex < writeVectorCount; ++writeIndex)"""
assert anchor in s, "VIF1 UNPACK anchor not found"
s = '#include "ps4/vif1_unpack.h"\n#include <smmintrin.h>\n' + s.replace(anchor, fast, 1)
start = s.index("                    const uint32_t cyclePos = writeIndex % wl;", s.index(fast))
end = s.index("                    uint32_t destOff", start)
s = s[:start] + """                    const uint32_t cyclePos = nextCycle;
                    const uint32_t destVec = nextDest & 0x3ffu;
                    const bool sourceAvailable = cyclePos < cl;
                    ++nextDest;
                    if (++nextCycle == wl)
                    {
                        nextCycle = 0;
                        if (cl > wl) nextDest += cl - wl;
                    }

""" + s[end:]
Path(sys.argv[2]).write_text(s)
PYVIF

cp "$rt/src/lib/ps2_runtime.cpp" "$out/gen/GradiusGraphicsRuntime.cpp"
cp "$rt/src/lib/gs/gs_frontend.cpp" "$out/gen/GradiusGraphicsFrontend.cpp"
patch --silent -d "$out/gen" -p1 < "$PWD/tools/ps4_graphics_worker.patch"

bash tools/build_movie_decoder.sh
cp build/movie-decoder/libmpeg2-0.5.1/COPYING "$out/app0/libmpeg2-COPYING"

# 3. Compile all sources in parallel using OpenOrbis clang/clang++
PS4_COMMON="--target=x86_64-pc-freebsd12-elf --sysroot=$sdk -D_GNU_SOURCE -D__ORBIS__ -fPIC -O3 -march=btver2 -ffp-contract=off -fno-math-errno -fno-trapping-math -ffunction-sections -fdata-sections"
PS4_CXX="$PS4_COMMON -std=c++20 -nostdinc++ -isystem $sdk/include/c++/v1 -isystem $sdk/include -include $PWD/src/ps4/include/ps4_cxx20_compat.h -DPS2X_ENABLE_IOP_RPC_TRACE=0 -DPS2X_HAS_FFMPEG=0 -DPS2_RUNTIME_LOGS=0"
PS4_C="$PS4_COMMON -std=c11 -isystem $sdk/include"

IOP_INC="-I$iop/include -I$iop/src -I$iop/src/emulator -I$iop/src/emulator/imports -I$iop/src/emulator/core"
RT_INC="-I$PWD/src/ps4/include -I$PWD/src -I$out/include -I$rt/include -I$rt/src/lib/Kernel -I$rt/src/lib -I$rt/src/lib/vu -I$rt/src/lib/gs -I$iop/include"
GAME_INC="$RT_INC -I$PWD/build -I$PWD/build/movie-decoder/libmpeg2-0.5.1/include"

# Build compile command list for xargs -P
JOBS="$out/compile_jobs.txt"
: > "$JOBS"

add_cxx() {
    local src="$1" obj="$2" inc="$3" extra="${4:-}"
    if [[ ! -f "$obj" || "$src" -nt "$obj" ]]; then
        printf 'clang++ %s %s %s -c "%s" -o "%s"\n' "$PS4_CXX" "$inc" "$extra" "$src" "$obj" >> "$JOBS"
    fi
}

add_c() {
    local src="$1" obj="$2" inc="$3" extra="${4:-}"
    if [[ ! -f "$obj" || "$src" -nt "$obj" ]]; then
        printf 'clang %s %s %s -c "%s" -o "%s"\n' "$PS4_C" "$inc" "$extra" "$src" "$obj" >> "$JOBS"
    fi
}

OBJS=()

# --- ps2_iop (27 files) ---
IOP_SRCS=(
    "$iop/src/ps2_path.cpp"
    "$iop/src/iop_module_manager.cpp"
    "$iop/src/iop_subsystem.cpp"
    "$iop/src/emulator/core/iop_cpu.cpp"
    "$iop/src/emulator/core/iop_kernel.cpp"
    "$iop/src/emulator/core/iop_memory.cpp"
    "$iop/src/emulator/core/iop_spu2.cpp"
    "$iop/src/emulator/services/iop_module_loader.cpp"
    "$iop/src/emulator/services/iop_rpc.cpp"
    "$iop/src/emulator/imports/iop_dmacman.cpp"
    "$iop/src/emulator/imports/iop_heaplib.cpp"
    "$iop/src/emulator/imports/iop_imports.cpp"
    "$iop/src/emulator/imports/iop_intrman.cpp"
    "$iop/src/emulator/imports/iop_loadcore.cpp"
    "$iop/src/emulator/imports/iop_stdio.cpp"
    "$iop/src/emulator/imports/iop_format.cpp"
    "$iop/src/emulator/imports/iop_sysclib.cpp"
    "$iop/src/emulator/imports/iop_sysmem.cpp"
    "$iop/src/emulator/imports/iop_timrman.cpp"
    "$iop/src/emulator/imports/iop_vblank.cpp"
    "$iop/src/modules/dbcman.cpp"
    "$iop/src/modules/libsd.cpp"
    "$iop/src/modules/mcserv.cpp"
    "$rt_build/GradiusCdvd.cpp"
    "$rt_build/GradiusIoman.cpp"
    "$rt_build/GradiusIopEmulator.cpp"
    "$out/gen/GradiusSio2.cpp"
)
for s in "${IOP_SRCS[@]}"; do
    o="$out/obj/iop/$(basename "$s" .cpp).o"
    OBJS+=("$o")
    add_cxx "$s" "$o" "$IOP_INC"
done

# --- ps2_runtime (46 files) ---
RT_SRCS=(
    "$rt/src/lib/game_overrides.cpp"
    "$out/gen/GradiusGifArbiter.cpp"
    "$rt/src/lib/gs/ps2_gs_memory.cpp"
    "$out/gen/GradiusGraphicsFrontend.cpp"
    "$rt/src/lib/ps2_audio.cpp"
    "$rt/src/lib/ps2_audio_vag.cpp"
    "$rt/src/lib/ps2_iop_host.cpp"
    "$out/gen/GradiusIpu.cpp"
    "$rt/src/lib/ps2_pad.cpp"
    "$rt/src/lib/ps2_rom_device.cpp"
    "$rt/src/lib/ps2_vfs.cpp"
    "$out/gen/GradiusGraphicsRuntime.cpp"
    "$rt/src/lib/games_database.cpp"
    "$rt/src/lib/Kernel/Stubs/Audio.cpp"
    "$rt/src/lib/Kernel/Stubs/CD.cpp"
    "$rt/src/lib/Kernel/Stubs/Compatibility.cpp"
    "$rt/src/lib/Kernel/Stubs/DMA.cpp"
    "$rt/src/lib/Kernel/Stubs/Deci2.cpp"
    "$rt/src/lib/Kernel/Stubs/FileIO.cpp"
    "$rt/src/lib/Kernel/Stubs/Font.cpp"
    "$rt/src/lib/Kernel/Stubs/GS.cpp"
    "$rt/src/lib/Kernel/Stubs/IPU.cpp"
    "$rt/src/lib/Kernel/Stubs/LibC.cpp"
    "$rt/src/lib/Kernel/Stubs/MPEG.cpp"
    "$rt/src/lib/Kernel/Stubs/MemoryCard.cpp"
    "$rt/src/lib/Kernel/Stubs/Pad.cpp"
    "$rt/src/lib/Kernel/Stubs/RPC.cpp"
    "$rt/src/lib/Kernel/Stubs/SIF.cpp"
    "$rt/src/lib/Kernel/Stubs/System.cpp"
    "$rt/src/lib/Kernel/Stubs/TTY.cpp"
    "$rt/src/lib/Kernel/Stubs/Unimplemented.cpp"
    "$rt/src/lib/Kernel/Stubs/VU.cpp"
    "$rt/src/lib/Kernel/Syscalls/Deci2.cpp"
    "$rt/src/lib/Kernel/Syscalls/Dispatcher.cpp"
    "$rt/src/lib/Kernel/Syscalls/FileIO.cpp"
    "$rt/src/lib/Kernel/Syscalls/Interrupt.cpp"
    "$rt/src/lib/Kernel/Syscalls/RPC.cpp"
    "$rt/src/lib/Kernel/Syscalls/Sync.cpp"
    "$rt/src/lib/Kernel/Syscalls/System.cpp"
    "$rt/src/lib/Kernel/Syscalls/Thread.cpp"
    "$out/gen/GradiusEeScheduler.cpp"
    "$out/gen/GradiusPs2Memory.cpp"
    "$out/gen/GradiusVif1.cpp"
    "$rt_build/GradiusAudioStream.cpp"
    "$out/gen/GradiusVu1Unity.cpp"
    "$out/gen/GradiusGsCpuBackend.cpp"
)
idx=0
for s in "${RT_SRCS[@]}"; do
    o="$out/obj/rt/${idx}_$(basename "$s" .cpp).o"
    idx=$((idx + 1))
    OBJS+=("$o")
    add_cxx "$s" "$o" "$RT_INC"
done

# --- PS4 platform + GNM GPU backend + Game bridge + EE pages ---
GAME_CXX_SRCS=(
    "$PWD/src/ps4/vif1_worker.cpp"
    "$PWD/src/ps4/gs_gnm_backend.cpp"
    "$PWD/src/ps4/ps4_platform.cpp"
    "$PWD/src/ps4/movie_player.cpp"
    "$PWD/src/kernel_bridge.cpp"
    "$PWD/external/PS2Recomp/ps2xTest/src/test_function_table.cpp"
)
for s in "${GAME_CXX_SRCS[@]}"; do
    o="$out/obj/game/$(basename "$s" .cpp).o"
    OBJS+=("$o")
    add_cxx "$s" "$o" "$GAME_INC" "-DPS2RECOMP_KERNEL"
done

o="$out/obj/game/monotonic_clock.o"
OBJS+=("$o")
add_c "$PWD/src/ps4/monotonic_clock.c" "$o" "$GAME_INC"

o="$out/obj/game/startup_probe.o"
OBJS+=("$o")
add_c "$PWD/src/startup_probe.c" "$o" "$GAME_INC" "-DPS2RECOMP_KERNEL"

for s in "$PWD"/build/dispatch/run_page_*.c; do
    o="$out/obj/game/$(basename "$s" .c).o"
    OBJS+=("$o")
    add_c "$s" "$o" "$GAME_INC" "-DPS2RECOMP_KERNEL"
done

NJOBS=$(wc -l < "$JOBS")
echo "Compiling $NJOBS PS4 translation units across $(nproc) cores..."
if [[ "$NJOBS" -gt 0 ]]; then
    xargs -P"$(nproc)" -d '\n' -I{} bash -c '{}' < "$JOBS"
fi

echo "Linking Gradius V PS4 ELF (${#OBJS[@]} objects)..."
python3 - "$sdk/link.x" "$out/link_ps4.x" <<'PYLINK'
import sys
from pathlib import Path
s = Path(sys.argv[1]).read_text()
# Catch -fdata-sections .tdata.*, .tbss.*, and .data.* so orphan .tdata.* never
# precedes .data.rel.ro : ALIGN(0x4000) and misaligns the RW LOAD segment.
s = s.replace("*(.tdata);", "*(.tdata .tdata.*);")
s = s.replace("*(.tbss);", "*(.tbss .tbss.*);")
s = s.replace("*(.data)", "*(.data .data.*)")
Path(sys.argv[2]).write_text(s)
PYLINK
printf '%s\n' "${OBJS[@]}" > "$out/objs.rsp"
ld.lld -m elf_x86_64 -pie -z now --gc-sections --script "$out/link_ps4.x" --eh-frame-hdr \
    -L"$sdk/lib" "$sdk/lib/crt1.o" @"$out/objs.rsp" "$PWD/build/movie-decoder/libmpeg2.a" \
    --wrap=clock_gettime \
    --wrap=_ZN9ps2_stubs18dispatchSifCommandEPhP10PS2RuntimejPKvm \
    --wrap=_ZN10PS2Runtime25reserveAsyncCallbackStackEjj \
    -lSceGnmDriver -lSceVideoOut -lScePad -lSceAudioOut -lSceUserService \
    -lc++ -lc++abi -lc -lkernel \
    -o "$out/gradius_v.elf"

"$sdk/bin/linux/create-fself" -in "$out/gradius_v.elf" -out "$out/gradius_v.oelf" \
    --eboot "$out/app0/eboot.bin" --paid 0x3800000000000011

# Guard against OpenOrbis create-fself emitting duplicate overlapping PT_LOAD segments
# (real PS4 kernel rejects overlapping PT_LOAD with "Cannot start the application").
load_count=$(llvm-readelf -l "$out/gradius_v.oelf" | awk '$1 == "LOAD" { n++ } END { print n+0 }')
if [[ "$load_count" -ne 2 ]]; then
    echo "ERROR: gradius_v.oelf has $load_count PT_LOAD segments (expected 2)!" >&2
    llvm-readelf -l "$out/gradius_v.oelf" | head -n 25 >&2
    exit 1
fi

cp "$sdk/samples/graphics/sce_module/libc.prx" "$out/app0/sce_module/"
cp "$PWD/build/kernel-image.bin" "$out/app0/kernel-image.bin"
if [[ -r "$iso" ]]; then
    ln -sf "$iso" "$out/app0/GRADIUS_V.iso"
fi
echo "Built $out/app0/eboot.bin"
