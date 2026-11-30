#!/usr/bin/env bash
set -eu
cd "$(dirname "$0")/.."
revision=cc6184af7e0c03da603045ca371ffa5dae9b0655
checkout=build/native/parallel-gs
if [[ ! -d "$checkout/.git" ]]; then
    mkdir -p "$(dirname "$checkout")"
    git clone --no-checkout https://github.com/Arntzen-Software/parallel-gs.git "$checkout"
fi
if [[ "$(git -C "$checkout" rev-parse HEAD)" != "$revision" ]]; then
    git -C "$checkout" checkout --detach "$revision"
elif [[ ! -f "$checkout/CMakeLists.txt" ]]; then
    git -C "$checkout" checkout --detach "$revision"
fi
git -C "$checkout" submodule update --init --depth 1 Granite
git -C "$checkout/Granite" submodule update --init --depth 1 third_party/volk third_party/khronos/vulkan-headers
