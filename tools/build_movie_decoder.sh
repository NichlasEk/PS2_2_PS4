#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
sdk=${OO_PS4_TOOLCHAIN:-/opt/openorbis/OpenOrbis/PS4Toolchain}
out="$PWD/build/movie-decoder"
archive="$out/libmpeg2-0.5.1.tar.gz"
src="$out/libmpeg2-0.5.1"
mkdir -p "$out"
if [[ ! -e "$archive" ]]; then
    curl -fsSL --retry 3 https://download.videolan.org/pub/contrib/libmpeg2/libmpeg2-0.5.1.tar.gz -o "$archive.tmp"
    mv "$archive.tmp" "$archive"
fi
echo "dee22e893cb5fc2b2b6ebd60b88478ab8556cb3b93f9a0d7ce8f3b61851871d4  $archive" | sha256sum -c -
if [[ ! -d "$src" ]]; then tar -xf "$archive" -C "$out"; fi
cat >"$out/config.h" <<'CONFIG'
#define HAVE_INTTYPES_H 1
#define HAVE_STDINT_H 1
#define HAVE_STDLIB_H 1
#define HAVE_STRING_H 1
#define HAVE_BUILTIN_EXPECT 1
#define ATTRIBUTE_ALIGNED_MAX 64
CONFIG
objects=()
for unit in alloc header decode slice motion_comp idct cpu_accel cpu_state; do
    obj="$out/$unit.o"
    clang --target=x86_64-pc-freebsd12-elf --sysroot="$sdk" -isystem "$sdk/include" \
        -O3 -march=btver2 -fPIC -mno-red-zone -fno-stack-protector -I"$out" -I"$src/include" \
        -c "$src/libmpeg2/$unit.c" -o "$obj"
    objects+=("$obj")
done
llvm-ar rcs "$out/libmpeg2.a" "${objects[@]}"
