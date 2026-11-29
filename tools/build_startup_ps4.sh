#!/usr/bin/env bash
# Generate from the user's disc, run the host check, then link the same probe for Orbis.
set -eu
cd "$(dirname "$0")/.."
python3 tools/startup.py "${1:?pass the path to your Gradius V image}"
sdk=${OO_PS4_TOOLCHAIN:-/opt/openorbis/OpenOrbis/PS4Toolchain}
export OO_PS4_TOOLCHAIN="$sdk"
out=build/startup-ps4
mkdir -p "$out/app0/sce_module"
clang --target=x86_64-pc-freebsd12-elf --sysroot="$sdk" -isystem "$sdk/include" \
    -std=c11 -O2 -fPIC -DSTARTUP_PS4 -Ibuild -c src/startup_probe.c -o "$out/probe.o"
ld.lld -m elf_x86_64 -pie --script "$sdk/link.x" --eh-frame-hdr \
    -L"$sdk/lib" "$sdk/lib/crt1.o" "$out/probe.o" -lc -lkernel -o "$out/probe.elf"
"$sdk/bin/linux/create-fself" -in "$out/probe.elf" -out "$out/probe.oelf" \
    --eboot "$out/app0/eboot.bin" --paid 0x3800000000000011
cp "$sdk/samples/graphics/sce_module/libc.prx" "$out/app0/sce_module/"
