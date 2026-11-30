#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
sdk=${OO_PS4_TOOLCHAIN:-/opt/openorbis/OpenOrbis/PS4Toolchain}
export OO_PS4_TOOLCHAIN="$sdk" DOTNET_SYSTEM_GLOBALIZATION_INVARIANT=1
out="$PWD/build/vu-ps4/native"
export DOTNET_BUNDLE_EXTRACT_BASE_DIR="${DOTNET_BUNDLE_EXTRACT_BASE_DIR:-$PWD/build/vu-ps4/pkgtools}"
cd "$out/app0"
tools="$sdk/bin/linux"
title_id=GRDV20712
content_id=IV0000-${title_id}_00-GRADIUSVUREPLAY1
mkdir -p sce_sys/about
cp "$sdk/samples/graphics/sce_sys/icon0.png" sce_sys/
cp "$sdk/samples/graphics/sce_sys/about/right.sprx" sce_sys/about/
sfo=sce_sys/param.sfo
"$tools/PkgTool.Core" sfo_new "$sfo"
entry() { "$tools/PkgTool.Core" sfo_setentry "$sfo" "$1" --type "$2" --maxsize "$3" --value "$4"; }
entry APP_TYPE Integer 4 1
entry APP_VER Utf8 8 0.01
entry ATTRIBUTE Integer 4 0
entry CATEGORY Utf8 4 gd
entry CONTENT_ID Utf8 48 "$content_id"
entry DOWNLOAD_DATA_SIZE Integer 4 0
entry SYSTEM_VER Integer 4 0
entry TITLE Utf8 128 "Gradius V - VU1 benchmark"
entry TITLE_ID Utf8 12 "$title_id"
entry VERSION Utf8 8 0.01
"$tools/create-gp4" -out replay.gp4 --content-id="$content_id" --files "eboot.bin sce_sys/about/right.sprx sce_sys/param.sfo sce_sys/icon0.png sce_module/libc.prx stage.bin host-reference.txt"
"$tools/PkgTool.Core" pkg_build replay.gp4 "$out"
