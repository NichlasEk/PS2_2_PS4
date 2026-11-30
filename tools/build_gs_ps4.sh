#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
trace=${1:?pass the path to the local GRGS0001 GS command capture}
[[ -r "$trace" ]]
sdk=${OO_PS4_TOOLCHAIN:-/opt/openorbis/OpenOrbis/PS4Toolchain}
export OO_PS4_TOOLCHAIN="$sdk"
out="$PWD/build/gs-ps4"
runtime="$PWD/external/PS2Recomp/ps2xRuntime"
mkdir -p "$out/app0/sce_module" "$out/include/runtime"
patch --silent --output "$out/gs.cpp" "$runtime/src/lib/gs/gs_cpu_backend.cpp" tools/gs_cpu.patch
# Enable multi-threaded band rasterization on PS4 (6 application cores).
# Avoid PT_TLS segments (which OpenOrbis link.x does not lay out for shadPS4):
# - DrawSprite's columns buffer lives on the stack (thread-safe, zero heap for <=1024px)
# - ExpandedClut is only used on serial paths when raster.clut == nullptr
# - snapshot/snapshotBackend are Present-only on the calling thread
python3 - "$out/gs.cpp" "${PS4_GS_THREADS:-6}" <<'PYMT'
from pathlib import Path
import sys
p = Path(sys.argv[1])
threads = int(sys.argv[2])
s = p.read_text()
i = s.index('    uint32_t defaultRasterParticipants()')
j = s.index('\n    }', i)
s = s[:i] + f'    uint32_t defaultRasterParticipants() {{ return {threads}u; }}' + s[j+6:]
old_cols = '        thread_local std::vector<TextureAxis> columns;\n        columns.resize(static_cast<size_t>(drawX1 - drawX0 + 1));'
new_cols = (
    '        const size_t colCount = static_cast<size_t>(drawX1 - drawX0 + 1);\n'
    '        TextureAxis stackCols[1024];\n'
    '        std::vector<TextureAxis> dynCols;\n'
    '        TextureAxis *columns = stackCols;\n'
    '        if (colCount > 1024u) { dynCols.resize(colCount); columns = dynCols.data(); }'
)
assert old_cols in s, 'columns pattern not found'
s = s.replace(old_cols, new_cols, 1)
s = s.replace('thread_local ', 'static ')
old_tf = '''void GSCpuBackend::TextureFlushNow()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const_cast<GSCpuBackend *>(this)->FlushPendingUnlocked(FlushReason::TextureFlush);
    m_texturePageCache.Invalidate();
}'''
new_tf = '''void GSCpuBackend::TextureFlushNow()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    uint32_t cachedPage = 0u;
    const bool hasCached = m_texturePageCache.CachedPage(cachedPage);
    const bool dirty = hasCached && (!m_texturePageCache.MatchesVram(m_vram) ||
                       m_pendingWritePages.test((cachedPage / GSMem::TexturePageCache::kPageSize) % 512u));
    if (!dirty)
    {
        if (!m_inflight.active)
            m_texturePageCache.Invalidate();
        return;
    }
    const_cast<GSCpuBackend *>(this)->FlushPendingUnlocked(FlushReason::TextureFlush);
    m_texturePageCache.Invalidate();
}'''
assert old_tf in s, 'TextureFlushNow pattern not found'
s = s.replace(old_tf, new_tf, 1)
s = s.replace('constexpr uint64_t kMinParallelPixels = 16384u;', 'constexpr uint64_t kMinParallelPixels = 4096u;', 1)
old_clut_wait = '''void GSCpuBackend::LoadClutNow(const GSTex0Reg &tex0, const GSTexClutReg &texclut)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    // The load reads VRAM through the texture cache, which a batch in flight still draws and settles.
    WaitInFlightUnlocked();'''
new_clut_wait = '''void GSCpuBackend::LoadClutNow(const GSTex0Reg &tex0, const GSTexClutReg &texclut)
{
    if (!m_vram || (!isFourBitIndexedPsm(tex0.psm) && !isEightBitIndexedPsm(tex0.psm)))
        return;
    if (tex0.cld == 0u || tex0.cld == 6u || tex0.cld == 7u)
        return;
    std::lock_guard<std::mutex> lock(m_mutex);
    if ((tex0.cld == 4u && m_clutCbp[0] == tex0.cbp) || (tex0.cld == 5u && m_clutCbp[1] == tex0.cbp))
        return;
    // The load reads VRAM through the texture cache, which a batch in flight still draws and settles.
    WaitInFlightUnlocked();'''
assert old_clut_wait in s, 'LoadClutNow pattern not found'
s = s.replace(old_clut_wait, new_clut_wait, 1)
p.write_text(s)
PYMT
# Only the asynchronous Linux producer needs the complete EE memory header.
python3 - "$runtime/include/runtime/ps2_memory.h" "$out/include/runtime/ps2_memory.h" <<'PY'
from pathlib import Path
import sys
s=Path(sys.argv[1]).read_text()
i=s.index('struct GSRegisters\n')
Path(sys.argv[2]).write_text('#pragma once\n#include <atomic>\n#include <cstdint>\n'+s[i:s.index('\n};',i)+3]+'\n')
PY
echo '#define PS2_IF_AGRESSIVE_LOGS(...)' > "$out/include/ps2_log.h"
echo 'namespace ThreadNaming { inline void SetCurrentThreadName(const char *) {} }' > "$out/include/ThreadNaming.h"
flags=(-std=c++20 -O3 -march=btver2 -ffp-contract=off -fno-math-errno -fno-trapping-math -I"$out/include" -I"$runtime/include" -I"$runtime/src/lib" -ffunction-sections -fdata-sections)
ps4=(--target=x86_64-pc-freebsd12-elf --sysroot="$sdk" -nostdinc++ -isystem "$sdk/include/c++/v1" -isystem "$sdk/include" -D_GNU_SOURCE -D__ORBIS__ -fPIC)
for source in "$out/gs.cpp" "$runtime/src/lib/gs/ps2_gs_memory.cpp" src/ps4/gs_replay/main.cpp; do
    clang++ "${flags[@]}" "${ps4[@]}" -c "$source" -o "$out/$(basename "$source" .cpp).o"
done
ld.lld -m elf_x86_64 -pie --gc-sections --script "$sdk/link.x" --eh-frame-hdr -L"$sdk/lib" \
    "$sdk/lib/crt1.o" "$out/main.o" "$out/gs.o" "$out/ps2_gs_memory.o" -lSceVideoOut -lc++ -lc++abi -lc -lkernel -o "$out/replay.elf"
"$sdk/bin/linux/create-fself" -in "$out/replay.elf" -out "$out/replay.oelf" --eboot "$out/app0/eboot.bin" --paid 0x3800000000000011
cp "$sdk/samples/graphics/sce_module/libc.prx" "$out/app0/sce_module/"
cp "$trace" "$out/app0/frame.gs"
