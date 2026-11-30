#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
trace=${1:?pass the local 256-call Stage 1 capture}
profile=${2:-}
sdk=${OO_PS4_TOOLCHAIN:-/opt/openorbis/OpenOrbis/PS4Toolchain}
export OO_PS4_TOOLCHAIN="$sdk"
vu="$PWD/external/PS2Recomp/ps2xRuntime/src/lib/vu"
inc="$PWD/external/PS2Recomp/ps2xRuntime/include"
port="$PWD/src/ps4/vu_replay"
variant=interpreter
limit=${GRADIUS_VU_LIMIT:-256}
if [[ -n "$profile" ]]; then
    variant=native
    [[ $limit == 256 ]] || variant+="-$limit"
fi
video_sources=() video_objects=() video_libs=() video_flags=()
if [[ ${GRADIUS_VU_VIDEO:-0} == 1 ]]; then
    variant+=-video
    video_sources=("$port/preview.cpp")
    video_flags=(-DGRADIUS_VU_VIDEO)
    video_libs=(-lSceVideoOut)
fi
out="$PWD/build/vu-ps4/$variant"
mkdir -p "$out/app0/sce_module"
patch --silent --output "$out/core.cpp" "$vu/ps2_vu1_core.cpp" tools/vu1_core_fast.patch
if [[ -n "$profile" ]]; then
    profile_args=()
    for capture in "${@:2}"; do profile_args+=(--profile "$capture"); done
    python3 tools/vu_native.py "$out/core.cpp" "$vu" "$out/unity.cpp" "${profile_args[@]}" --limit "$limit"
else
    cat "$out/core.cpp" > "$out/unity.cpp"
    printf '#include "%s/ps2_vu1_upper.cpp"\n#include "%s/ps2_vu1_lower.cpp"\n' "$vu" "$vu" >> "$out/unity.cpp"
fi
# Keep the vendor VU source intact. Its memory and GIF interfaces are supplied
# by the replay adapter in both the generic and specialized decoder.
mkdir -p "$out/include/runtime/gs"
for header in runtime/gs/ps2_gif_arbiter.h runtime/gs/gs_frontend.h runtime/ps2_memory.h ps2_log.h; do
    printf '#include "replay_io.h"\n' > "$out/include/$header"
done
sed -i '/^#include <filesystem>/d' "$out/unity.cpp"
python3 - "$out/unity.cpp" <<'PYROUND'
import sys
from pathlib import Path
p = Path(sys.argv[1])
s = p.read_text()
start = s.index('    const int previousRoundingMode =')
end = s.index('    const bool canUseCache', start)
restore = '    if (useVuRounding && previousRoundingMode != -1)\n        std::fesetround(previousRoundingMode);'
assert s.count(restore) == 1
p.write_text('#include "rounding.h"\n' + (s[:start] + '    ReplayRounding rounding;\n' + s[end:]).replace(restore, ''))
PYROUND
flags=("${video_flags[@]}" -std=c++20 -O3 -march=btver2 -ffp-contract=off -I"$out/include" -I"$inc" -I"$vu" -I"$port")
ps4=(--target=x86_64-pc-freebsd12-elf --sysroot="$sdk" -nostdinc++ -isystem "$sdk/include/c++/v1" -isystem "$sdk/include" -D_GNU_SOURCE -D__ORBIS__ -fPIC -fno-exceptions -fno-rtti)
clang++ "${flags[@]}" "${ps4[@]}" -c "$out/unity.cpp" -o "$out/vu.o"
clang++ "${flags[@]}" "${ps4[@]}" -c "$port/main.cpp" -o "$out/main.o"
if (( ${#video_sources[@]} )); then
    clang++ "${flags[@]}" "${ps4[@]}" -c "${video_sources[0]}" -o "$out/preview.o"
    video_objects=("$out/preview.o")
fi
clang "${ps4[@]}" -isystem "$sdk/include" -c src/ps4/monotonic_clock.c -o "$out/clock.o"
ld.lld --wrap=clock_gettime -m elf_x86_64 -pie --script "$sdk/link.x" --eh-frame-hdr -L"$sdk/lib" \
    "$sdk/lib/crt1.o" "$out/main.o" "$out/vu.o" "$out/clock.o" "${video_objects[@]}" "${video_libs[@]}" -lc++ -lc++abi -lc -lkernel -o "$out/replay.elf"
"$sdk/bin/linux/create-fself" -in "$out/replay.elf" -out "$out/replay.oelf" --eboot "$out/app0/eboot.bin" --paid 0x3800000000000011
cp "$sdk/samples/graphics/sce_module/libc.prx" "$out/app0/sce_module/"
cp "$trace" "$out/app0/stage.bin"
clang++ "${flags[@]}" "$out/unity.cpp" "$port/main.cpp" "${video_sources[@]}" -o "$out/host-replay"
"$out/host-replay" "$trace" | tee "$out/app0/host-reference.txt"
