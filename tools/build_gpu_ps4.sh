#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
sdk=${OO_PS4_TOOLCHAIN:-/opt/openorbis/OpenOrbis/PS4Toolchain}
export OO_PS4_TOOLCHAIN="$sdk"
out="$PWD/build/gpu-ps4"
mkdir -p "$out/app0/sce_module"

# Assemble PS4 GCN (bonaire / Sea Islands) compute shader to raw binary
llvm-mc -arch=amdgcn -mcpu=bonaire -filetype=obj src/ps4/gpu_probe/fill.s -o "$out/fill_cs.o"
llvm-objcopy -O binary --only-section=.text "$out/fill_cs.o" "$out/fill_cs.bin"
python3 - "$out/fill_cs.bin" "$out/fill_cs_bin.inc" <<'PY'
from pathlib import Path
import sys
data = Path(sys.argv[1]).read_bytes()
vals = ", ".join(f"0x{b:02x}" for b in data)
Path(sys.argv[2]).write_text(f"static const uint8_t kFillCsBin[{len(data)}] = {{{vals}}};\n")
PY

flags=(-std=c++20 -O2 -march=btver2 -I"$out" -ffunction-sections -fdata-sections)
ps4=(--target=x86_64-pc-freebsd12-elf --sysroot="$sdk" -nostdinc++ -isystem "$sdk/include/c++/v1" -isystem "$sdk/include" -D_GNU_SOURCE -D__ORBIS__ -fPIC)
clang++ "${flags[@]}" "${ps4[@]}" -c src/ps4/gpu_probe/main.cpp -o "$out/main.o"
ld.lld -m elf_x86_64 -pie --gc-sections --script "$sdk/link.x" --eh-frame-hdr -L"$sdk/lib" \
    "$sdk/lib/crt1.o" "$out/main.o" -lSceGnmDriver -lSceVideoOut -lc++ -lc++abi -lc -lkernel -o "$out/gpu_probe.elf"
"$sdk/bin/linux/create-fself" -in "$out/gpu_probe.elf" -out "$out/gpu_probe.oelf" --eboot "$out/app0/eboot.bin" --paid 0x3800000000000011
cp "$sdk/samples/graphics/sce_module/libc.prx" "$out/app0/sce_module/"
echo "Built $out/app0/eboot.bin"
