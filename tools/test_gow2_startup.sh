#!/usr/bin/env bash
# Uses the host runtime built for Gradius, without linking its game code.
set -eu
cd "$(dirname "$0")/.."
out=build/gow2
runtime=build/runtime
ps2=external/PS2Recomp
python3 tools/gow2_startup.py "${1:?pass the US God of War II ISO}"
export GOW2_DISC="$(realpath -- "$1")"
patch --silent -o "$out/gow2_ee_scheduler.h" "$ps2/ps2xRuntime/include/runtime/ee_scheduler.h" tools/gow2_ee_clock.patch
bash tools/build_gow2_pages.sh "$out/host-pages" cc -std=c11 -O2 -msse4.1
cc -std=c11 -O2 -msse4.1 -Isrc -I"$out" -c src/gow2_probe.c -o "$out/probe.o"
c++ -std=c++20 -march=native -I"$ps2/ps2xRuntime/include" -I"$ps2/ps2xRuntime/src/lib" \
    -I"$ps2/ps2xIOP/include" -I"$runtime/_deps/raylib-src/src" -I"$out" -c src/gow2_kernel.cpp -o "$out/kernel.o"
c++ @"$out/host-pages/objects.rsp" "$out/probe.o" "$out/kernel.o" "$runtime/CMakeFiles/gradius_kernel.dir/ps2xTest/src/test_function_table.cpp.o" \
    "$runtime/ps2xRuntime/libps2_runtime.a" "$runtime/ps2xIOP/libps2_iop.a" \
    "$runtime/_deps/raylib-build/raylib/libraylib.a" -lGL -lpthread -ldl -lavformat -lavcodec \
    -lswresample -lswscale -lavutil -o "$out/host"
timeout 75 "$out/host" "$out/load.bin"
timeout 75 "$out/host" "$out/load.bin" --timer-compare
bash tools/build_gow2_ps4.sh
