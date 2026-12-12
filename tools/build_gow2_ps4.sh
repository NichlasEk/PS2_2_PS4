#!/usr/bin/env bash
# Build the optimized God of War II OpenOrbis PS4 eboot.bin with static SSE4.1
# VU1 base+bank recompilation and runtime hot-path optimizations.
set -euo pipefail
cd "$(dirname "$0")/.."
out=build/gow2
ps4="$out/ps4"
shared=build/game-ps4
sdk=${OO_PS4_TOOLCHAIN:-/opt/openorbis/OpenOrbis/PS4Toolchain}
export OO_PS4_TOOLCHAIN="$sdk"
rt=external/PS2Recomp/ps2xRuntime
vu="$rt/src/lib/vu"
jobs="${GOW2_BUILD_JOBS:-14}"
mkdir -p "$ps4"

common=(--target=x86_64-pc-freebsd12-elf --sysroot="$sdk" -D_GNU_SOURCE -D__ORBIS__ -DNDEBUG
        -fPIC -O3 -march=btver2 -ffp-contract=off -ffunction-sections -fdata-sections)
cxx_flags=("${common[@]}" -std=c++20 -nostdinc++ -isystem "$sdk/include/c++/v1" -isystem "$sdk/include"
           -include src/ps4/include/ps4_cxx20_compat.h -DPS2X_HAS_FFMPEG=0 -DPS2_RUNTIME_LOGS=0
           -Isrc/ps4/include -Isrc -I"$out" -I"$out/include" -I"$shared/include"
           -I"$rt/include" -I"$rt/src/lib" -I"$vu"
           -Iexternal/PS2Recomp/ps2xIOP/include -Iexternal/PS2Recomp/ps2xIOP/src
           -Iexternal/PS2Recomp/ps2xIOP/src/emulator -Iexternal/PS2Recomp/ps2xIOP/src/emulator/imports)

cc_c=(clang)
cc_cxx=(clang++)
if command -v ccache >/dev/null; then
    cc_c=(ccache clang)
    cc_cxx=(ccache clang++)
fi

patch --silent -o "$out/gow2_ee_scheduler.h" "$rt/include/runtime/ee_scheduler.h" tools/gow2_ee_clock.patch
GOW2_BUILD_JOBS="$jobs" bash tools/build_gow2_pages.sh "$out/orbis-pages" clang "${common[@]}" -std=c11 -isystem "$sdk/include"
"${cc_c[@]}" "${common[@]}" -std=c11 -isystem "$sdk/include" -Isrc -I"$out" -c src/gow2_probe.c -o "$out/orbis.o"
bash tools/build_gs_raster.sh "$out"
llvm-mc -arch=amdgcn -mcpu=bonaire -filetype=obj src/ps4/gs_replay/scanout_img.s -o "$out/scanout.o"
llvm-objcopy -O binary --only-section=.text "$out/scanout.o" "$out/scanout.bin"
xxd -i -n kScanoutCt32Bin "$out/scanout.bin" > "$out/scanout_ct32_bin.inc"

# 1. Generate static SSE4.1 VU1 base (10 KiB) + overlay banks (24x 256 bytes)
recomp="$ps4/vu_recomp"
recomp_args=(--vu-dir "$vu" --include-dir "$rt/include" --out "$recomp" --limit 64 --no-full --batch-drain --fuse-events)
if [[ -f "$out/linux/throne.profile" ]]; then
    recomp_args+=(--profile "$out/linux/throne.profile")
fi
if [[ -f "$out/vu-speed-vTp6fh/throne.trace" ]]; then
    recomp_args+=(--capture "$out/vu-speed-vTp6fh/throne.trace")
fi
if [[ -d "$out/linux/vu1_cache" ]]; then
    recomp_args+=(--base-capture "$out/linux/vu1_cache")
fi
python3 tools/gow2_vu_recomp.py "${recomp_args[@]}"

# 2. Generate optimized PS4 runtime overrides (FastIoRegs, advanceEeTimers, ASCII IOP tolower)
python3 tools/gow2_opt_runtime.py \
    --linux-dir "$ps4" \
    --runtime-dir "$shared/gen" \
    --iop-dir external/PS2Recomp/ps2xIOP \
    --iop-emu-src build/runtime/GradiusIopEmulator.cpp \
    --skip-gs

# 3. Compile core C++ units and all VU1 TUs in parallel
vu_cxx_flags=("${common[@]}" -std=c++20 -nostdinc++ -isystem "$sdk/include/c++/v1" -isystem "$sdk/include"
              -include src/ps4/include/ps4_cxx20_compat.h -DPS2X_HAS_FFMPEG=0 -DPS2_RUNTIME_LOGS=0
              -I"$recomp" -Isrc/ps4/include -Isrc -I"$out" -I"$out/include" -I"$shared/include"
              -I"$rt/include" -I"$rt/src/lib" -I"$vu" -Iexternal/PS2Recomp/ps2xIOP/include)

# Channel 8 supplies the pose matrices. Keep the original triangle strips.
cp "$shared/gen/GradiusGraphicsFrontend.cpp" "$ps4/gs_frontend.cpp"
compile_pids=()
"${cc_cxx[@]}" "${cxx_flags[@]}" -c "$ps4/gs_frontend.cpp" -o "$ps4/gs_frontend.o" &
compile_pids+=("$!")
"${cc_cxx[@]}" "${cxx_flags[@]}" -c src/gow2_kernel.cpp -o "$out/gow2_kernel.o" &
compile_pids+=("$!")
"${cc_cxx[@]}" "${cxx_flags[@]}" -c src/ps4/gs_gnm_backend.cpp -o "$out/gs_gnm_backend.o" &
compile_pids+=("$!")
"${cc_cxx[@]}" "${cxx_flags[@]}" -c "$ps4/scheduler.cpp" -o "$ps4/scheduler.o" &
compile_pids+=("$!")
"${cc_cxx[@]}" "${cxx_flags[@]}" -c "$ps4/ps2_memory.cpp" -o "$ps4/ps2_memory.o" &
compile_pids+=("$!")
"${cc_cxx[@]}" "${cxx_flags[@]}" -c "$ps4/iop_imports.cpp" -o "$ps4/iop_imports.o" &
compile_pids+=("$!")
"${cc_cxx[@]}" "${cxx_flags[@]}" -c "$ps4/iop_emulator.cpp" -o "$ps4/iop_emulator.o" &
compile_pids+=("$!")
"${cc_cxx[@]}" "${vu_cxx_flags[@]}" -c "$recomp/vu_core.cpp" -o "$recomp/vu_core.o" &
compile_pids+=("$!")
if [[ -s "$recomp/progs.list" ]]; then
    xargs -r -P "$jobs" -I '{}' "${cc_cxx[@]}" "${vu_cxx_flags[@]}" -c "$recomp/{}.cpp" -o "$recomp/{}.o" < "$recomp/progs.list"
    sed "s|^|$recomp/|;s|$|.o|" "$recomp/progs.list" > "$recomp/progs.rsp"
fi
for pid in "${compile_pids[@]}"; do wait "$pid"; done

rg '/obj/(iop|rt)/|/(ps4_platform|test_function_table|monotonic_clock|vif1_worker)\.o$' "$shared/objs.rsp" \
    | rg -v '/([0-9]+_GradiusVu1Unity|[0-9]+_GradiusEeScheduler|[0-9]+_GradiusGraphicsFrontend|41_GradiusPs2Memory|iop_imports|GradiusIopEmulator)\.o$' > "$out/orbis-runtime.rsp"

vu_objs=("$recomp/vu_core.o")
if [[ -s "$recomp/progs.rsp" ]]; then
    vu_objs+=("@$recomp/progs.rsp")
fi

ld.lld -m elf_x86_64 -pie -z now --gc-sections --script "$shared/link_ps4.x" --eh-frame-hdr \
    -L"$sdk/lib" "$sdk/lib/crt1.o" "$out/orbis.o" @"$out/orbis-pages/objects.rsp" \
    "$out/gow2_kernel.o" "$out/gs_gnm_backend.o" "$ps4/gs_frontend.o" \
    "$ps4/scheduler.o" "$ps4/ps2_memory.o" "$ps4/iop_imports.o" "$ps4/iop_emulator.o" \
    "${vu_objs[@]}" @"$out/orbis-runtime.rsp" \
    --wrap=clock_gettime -lSceGnmDriver -lSceVideoOut -lScePad -lSceAudioOut -lSceUserService \
    -lc++ -lc++abi -lc -lkernel -o "$out/probe.elf"

mkdir -p "$out/app0/sce_module"
"$sdk/bin/linux/create-fself" -in "$out/probe.elf" -out "$out/probe.oelf" --eboot "$out/app0/eboot.bin" --paid 0x3800000000000011
cp "$sdk/samples/graphics/sce_module/libc.prx" "$out/app0/sce_module/"
cp "$out/load.bin" "$out/app0/load.bin"
ln -sfn "$(realpath -e -- "${GOW2_DISC:-$out/godofwarii.track}")" "$out/app0/disc.iso"
ls -lh "$out/app0/eboot.bin"
