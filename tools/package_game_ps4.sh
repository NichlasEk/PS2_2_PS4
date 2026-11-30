#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."

sdk=${OO_PS4_TOOLCHAIN:-/opt/openorbis/OpenOrbis/PS4Toolchain}
export OO_PS4_TOOLCHAIN="$sdk" DOTNET_SYSTEM_GLOBALIZATION_INVARIANT=1
out="$PWD/build/game-ps4"
stage="$out/pkg-stage"
export DOTNET_BUNDLE_EXTRACT_BASE_DIR="${DOTNET_BUNDLE_EXTRACT_BASE_DIR:-$out/pkgtools}"

if [[ ! -f "$out/app0/eboot.bin" || ! -f "$out/app0/kernel-image.bin" ]]; then
    echo "Missing build/game-ps4/app0/{eboot.bin,kernel-image.bin}; run tools/build_game_ps4.sh first" >&2
    exit 1
fi

rm -rf "$stage"
mkdir -p "$stage/sce_sys/about" "$stage/sce_module"

sample="$sdk/samples/hello_world"
cp "$out/app0/eboot.bin" "$stage/eboot.bin"
cp "$out/app0/kernel-image.bin" "$stage/kernel-image.bin"
cp "$out/app0/libmpeg2-COPYING" "$stage/libmpeg2-COPYING"
cp "$sample/sce_module/libc.prx" "$stage/sce_module/libc.prx"
cp "$sample/sce_module/libSceFios2.prx" "$stage/sce_module/libSceFios2.prx"
cp "$sample/sce_sys/about/right.sprx" "$stage/sce_sys/about/right.sprx"
cp "$PWD/assets/ps4/icon0.png" "$stage/sce_sys/icon0.png"

cd "$stage"
tools="$sdk/bin/linux"
title_id=GRDV00005
content_id="IV0000-${title_id}_00-GRADIUSVPS4PORT0"
sfo="sce_sys/param.sfo"

"$tools/PkgTool.Core" sfo_new "$sfo"
entry() { "$tools/PkgTool.Core" sfo_setentry "$sfo" "$1" --type "$2" --maxsize "$3" --value "$4"; }
entry APP_TYPE Integer 4 1
entry APP_VER Utf8 8 01.00
entry ATTRIBUTE Integer 4 0
entry CATEGORY Utf8 4 gd
entry CONTENT_ID Utf8 48 "$content_id"
entry DOWNLOAD_DATA_SIZE Integer 4 0
entry SYSTEM_VER Integer 4 0
entry TITLE Utf8 128 "Gradius V"
entry TITLE_ID Utf8 12 "$title_id"
entry VERSION Utf8 8 01.00

files=(
    eboot.bin
    kernel-image.bin
    libmpeg2-COPYING
    sce_sys/param.sfo
    sce_sys/icon0.png
    sce_sys/about/right.sprx
    sce_module/libc.prx
    sce_module/libSceFios2.prx
)

"$tools/create-gp4" -out gradius-v.gp4 --content-id="$content_id" --files "${files[*]}"

# Clean <rootdir> to match only the packaged directories (remove create-gp4's phantom assets/ dirs).
python3 - "${files[@]}" << 'PY'
import sys, xml.etree.ElementTree as ET
from pathlib import Path

tree = ET.parse('gradius-v.gp4')
rootdir = tree.getroot().find('rootdir')
rootdir.clear()
for name in sys.argv[1:]:
    node = rootdir
    for part in Path(name).parts[:-1]:
        child = next((c for c in node if c.get('targ_name') == part), None)
        if child is None:
            child = ET.SubElement(node, 'dir', targ_name=part)
        node = child
ET.indent(tree)
tree.write('gradius-v.gp4', encoding='utf-8', xml_declaration=True)
PY

"$tools/PkgTool.Core" pkg_build gradius-v.gp4 "$out"
pkg="$out/${content_id}.pkg"
"$tools/PkgTool.Core" pkg_validate "$pkg"
"$tools/PkgTool.Core" pkg_extract "$pkg" "$stage/extracted"
for f in eboot.bin kernel-image.bin libmpeg2-COPYING sce_sys/about/right.sprx sce_module/libc.prx sce_module/libSceFios2.prx; do
    cmp "$stage/$f" "$stage/extracted/uroot/$f"
done

ls -lh "$pkg"
