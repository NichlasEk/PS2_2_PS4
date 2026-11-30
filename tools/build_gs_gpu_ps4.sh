#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
trace=${1:-build/check-throughput/textured-live/frame.gs}
[[ -r "$trace" ]]
sdk=${OO_PS4_TOOLCHAIN:-/opt/openorbis/OpenOrbis/PS4Toolchain}
export OO_PS4_TOOLCHAIN="$sdk"
out="$PWD/build/gs-gpu-ps4"
runtime="$PWD/external/PS2Recomp/ps2xRuntime"
mkdir -p "$out/app0/sce_module" "$out/include"

# 1. Compile PS2 GS Tile Rasterizer C -> LLVM IR (amdgpu_cs) -> PS4 GCN (bonaire) binary
clang -x c -target amdgcn-- -mcpu=bonaire -O3 -fno-math-errno -fno-trapping-math -emit-llvm -S src/ps4/gs_replay/gs_raster_cs.c -o "$out/gs_raster.ll"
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

# 2. Assemble PS4 GCN CT32 2D image_store scanout compute shader
llvm-mc -arch=amdgcn -mcpu=bonaire -filetype=obj src/ps4/gs_replay/scanout_img.s -o "$out/scanout_ct32.o"
llvm-objcopy -O binary --only-section=.text "$out/scanout_ct32.o" "$out/scanout_ct32.bin"
python3 - "$out/scanout_ct32.bin" "$out/include/scanout_ct32_bin.inc" <<'PYSH'
from pathlib import Path
import sys
data = Path(sys.argv[1]).read_bytes()
vals = ", ".join(f"0x{b:02x}" for b in data)
Path(sys.argv[2]).write_text(f"static const uint8_t kScanoutCt32Bin[{len(data)}] = {{{vals}}};\n")
PYSH

# 3. Build PS4 eboot using GSPs4GnmBackend (GSRasterBackend)
flags=(-std=c++20 -O3 -march=btver2 -ffp-contract=off -fno-math-errno -I"$PWD/src" -I"$out/include" -I"$runtime/include" -I"$runtime/src/lib" -ffunction-sections -fdata-sections)
ps4=(--target=x86_64-pc-freebsd12-elf --sysroot="$sdk" -nostdinc++ -isystem "$sdk/include/c++/v1" -isystem "$sdk/include" -D_GNU_SOURCE -D__ORBIS__ -fPIC)
for source in "$runtime/src/lib/gs/ps2_gs_memory.cpp" src/ps4/gs_gnm_backend.cpp src/ps4/gs_replay/gpu_main.cpp; do
    clang++ "${flags[@]}" "${ps4[@]}" -c "$source" -o "$out/$(basename "$source" .cpp).o"
done
ld.lld -m elf_x86_64 -pie --gc-sections --script "$sdk/link.x" --eh-frame-hdr -L"$sdk/lib" \
    "$sdk/lib/crt1.o" "$out/gpu_main.o" "$out/gs_gnm_backend.o" "$out/ps2_gs_memory.o" -lSceGnmDriver -lSceVideoOut -lc++ -lc++abi -lc -lkernel -o "$out/replay_gpu.elf"
"$sdk/bin/linux/create-fself" -in "$out/replay_gpu.elf" -out "$out/replay_gpu.oelf" --eboot "$out/app0/eboot.bin" --paid 0x3800000000000011
cp "$sdk/samples/graphics/sce_module/libc.prx" "$out/app0/sce_module/"
cp "$trace" "$out/app0/frame.gs"
echo "Built $out/app0/eboot.bin"
