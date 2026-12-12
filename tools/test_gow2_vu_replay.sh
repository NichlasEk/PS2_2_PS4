#!/usr/bin/env bash
# Replay local 256-call captures against the current Linux VU compiler output.
set -euo pipefail
cd "$(dirname "$0")/.."
v=build/gow2/linux/vu_recomp
rt=external/PS2Recomp/ps2xRuntime
tmp=$(mktemp -d build/gow2/replay-XXXXXX)
trap 'rm -rf -- "$tmp"' EXIT
mkdir -p "$tmp/runtime/gs"
for f in runtime/gs/ps2_gif_arbiter.h runtime/gs/gs_frontend.h runtime/ps2_memory.h ps2_log.h; do
    echo '#include "replay_io.h"' > "$tmp/$f"
done
core="$v/vu_core.cpp"
# Exercise the fallback for every instruction in the two captures. Its
# historical digests differ from the optimized kernels, so check against
# the corresponding pre-change interpreter results.
if [[ ${GOW2_TEST_INTERPRETER:-0} == 1 ]]; then
    [[ $(grep -c 'rcBaseMatch = s_rcBaseMatch;' "$core") == 1 ]]
    sed 's/rcBaseMatch = s_rcBaseMatch;/rcBaseMatch = 0;/' "$core" > "$tmp/interpreter.cpp"
    core="$tmp/interpreter.cpp"
fi
clang++ -std=c++20 -O3 -march=native -ffp-contract=off -I"$v" -I"$tmp" \
    -I"$rt/include" -I"$rt/src/lib/vu" -Isrc/ps4/vu_replay \
    src/ps4/vu_replay/main.cpp "$core" @"$v/progs.rsp" -o "$tmp/replay"
if (( $# == 0 )); then
    set -- build/gow2/vu-speed-vTp6fh/throne.trace build/gow2/opt/battle.trace
fi
for trace in "$@"; do
    digest=$(sha256sum -- "$trace")
    case "${digest%% *}" in
        a7965283a397aca2604f7f5722dd9cf3eddf2aba28ff5e801c4f81e728665ad8)
            expected='calls=256 packets=523 hash=9bff12d67409192e'
            fallback='92f4e76381fb91f0' ;;
        d2baa1c1b7ae463fb39a4eeb1043c0b6f9a74bfd0345cf47298c3a318b05a95d)
            expected='calls=256 packets=1021 hash=6e0bbe98c8e2d77f'
            fallback='9cc8d51e28717111' ;;
        *) echo "No reference digest for $trace" >&2; exit 1 ;;
    esac
    if [[ ${GOW2_TEST_INTERPRETER:-0} == 1 ]]; then
        expected="${expected%hash=*}hash=$fallback"
    fi
    result=$("$tmp/replay" "$trace")
    printf '%s  %s\n' "$trace" "$result"
    if [[ "$result" != "$expected "* ]]; then
        echo "Replay mismatch. Expected $expected" >&2
        exit 1
    fi
done
