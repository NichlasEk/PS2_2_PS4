#!/usr/bin/env bash
# Local, isolated Wayland smoke test. Logs and captures stay under build/.
set -euo pipefail
cd "$(dirname "$0")/.."
for tool in sway grim wtype rg timeout; do command -v "$tool" >/dev/null; done
if [[ ${GOW2_NVIDIA_STATS:-0} == 1 ]]; then command -v nvidia-smi >/dev/null; fi
test -x build/gow2/linux/gow2
test -f build/gow2/load.bin
umask 077
out=$(mktemp -d "$PWD/build/gow2/combat-XXXXXX")
echo "$out"
export XDG_RUNTIME_DIR=$(mktemp -d /tmp/gow2-sway-XXXXXX)
unset WAYLAND_DISPLAY DISPLAY SWAYSOCK
printf 'output * mode 640x480\noutput * bg #000000 solid_color\ndefault_border none\nfor_window [app_id=".*"] fullscreen enable\n' >"$out/sway.conf"
WLR_BACKENDS=headless WLR_LIBINPUT_NO_DEVICES=1 WLR_RENDERER=gles2 sway -c "$out/sway.conf" >"$out/sway.log" 2>&1 &
compositor=$!
gpu_monitor=
cleanup() {
    for pid in "${input:-}" "${game:-}" "${gpu_monitor:-}" "$compositor"; do
        if [[ -n "$pid" ]]; then kill "$pid" 2>/dev/null || true; fi
    done
    if [[ -n "$gpu_monitor" ]]; then wait "$gpu_monitor" 2>/dev/null || true; fi
    wait "$compositor" 2>/dev/null || true
    rmdir "$XDG_RUNTIME_DIR" 2>/dev/null || true
}
trap cleanup EXIT
for i in {1..100}; do
    for socket in "$XDG_RUNTIME_DIR"/wayland-*; do
        if [[ -S "$socket" ]]; then export WAYLAND_DISPLAY="${socket##*/}"; break 2; fi
    done
    sleep .05
done
test -n "${WAYLAND_DISPLAY:-}"
ulimit -c 0
export SDL_VIDEODRIVER=wayland SDL_AUDIODRIVER=dummy GOW2_AUDIO_STATS=1 GOW2_FRAME_STATS=1
timeout -k 3 "${GOW2_TEST_SECONDS:-210}" stdbuf -oL build/gow2/linux/gow2 build/gow2/load.bin >"$out/game.log" 2>"$out/video.log" &
game=$!
if [[ ${GOW2_NVIDIA_STATS:-0} == 1 ]]; then
    # Match each reading to the open sample. A boundary can be off by one
    # reading. On multi-GPU machines select the rendering device explicitly.
    nvidia-smi -i "${GOW2_GPU_INDEX:-0}" --query-gpu=clocks.gr --format=csv,noheader,nounits -l 1 \
        > >(while read -r mhz; do
            [[ $mhz =~ ^[0-9]+$ ]] || continue
            completed=$(rg -c '^Wayland sample ' "$out/video.log" || true)
            echo "$((completed + 1)) $mhz"
        done >"$out/gpu-mhz.log") 2>"$out/gpu-monitor.log" &
    gpu_monitor=$!
fi
(
    until rg -q 'First guest scanout requested' "$out/game.log"; do sleep .2; done
    until rg -q 'CD read sector=16169 ' "$out/game.log"; do
        wtype -s 150 -P x -s 600 -p x -s 450 -P x -s 600 -p x -s 450
    done
    until rg -q 'Leaving INTROHUD' "$out/game.log"; do
        wtype -s 200 -P Return -s 950 -p Return -s 850 -P Return -s 950 -p Return -s 850
    done
    while kill -0 "$game" 2>/dev/null; do
        wtype -s 150 -P a -s 500 -p a -s 300 -P w -s 500 -p w -s 300 \
            -P q -s 650 -p q -s 300 -P l -s 600 -p l -s 300 \
            -P d -s 400 -p d -s 200 -P j -s 500 -p j -s 200
    done
) 2>"$out/input.log" &
input=$!
i=0
while kill -0 "$game" 2>/dev/null; do
    grim -o HEADLESS-1 -t jpeg "$out/frame-$i.jpg" 2>>"$out/capture.log"
    i=$((i+1))
    sleep 4
done
status=0
wait "$game" || status=$?
game=
if [[ "$status" != 124 ]]; then echo "Game exited early ($status)" >&2; exit 1; fi
rg -q 'Leaving INTROHUD' "$out/game.log"
rg -q 'CD read sector=133135 ' "$out/game.log"
if rg 'Untranslated EE|Unsupported EE|Unexpected missing|Intro playback failed' "$out"/{game,video}.log; then exit 1; fi
rg 'Wayland sample|Intro |SPU rate=' "$out/video.log" | tail -12
