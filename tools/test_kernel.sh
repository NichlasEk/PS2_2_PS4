#!/usr/bin/env bash
set -eu
cd "$(dirname "$0")/.."
bash tools/fetch_external.sh
python3 tools/startup.py --kernel "${1:?pass the Gradius V disc image}"
# CMake uses this environment default only when initializing a fresh build tree.
CMAKE_BUILD_TYPE="${CMAKE_BUILD_TYPE:-Release}" cmake -S external/PS2Recomp -B build/runtime -G Ninja \
    -DCMAKE_PROJECT_PS2RetroX_INCLUDE="$PWD/tools/kernel_target.cmake" \
    -DPS2X_BUILD_RECOMP=OFF -DPS2X_BUILD_ANALYZER=OFF -DPS2X_BUILD_TEST=OFF \
    -DPS2X_BUILD_STUDIO=OFF -DPS2X_ENABLE_DEBUG_UI=OFF -DPS2X_ENABLE_FFMPEG=OFF \
    -DPS2X_ENABLE_AGRESSIVE_LOGS=OFF
cmake --build build/runtime --target gradius_kernel -j4
build/runtime/gradius_kernel build/kernel-image.bin "$1"
build/runtime/gradius_kernel build/kernel-image.bin "$1" --timer-compare
