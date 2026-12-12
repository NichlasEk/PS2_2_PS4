#!/usr/bin/env bash
# Package God of War II PS4 test PKG ready for FTP transfer and PS4 install.
# Place the game disc image once at /data/gow2/disc.iso on the PS4 (via FTP);
# eboot.bin automatically falls back from /app0/disc.iso to /data/gow2/disc.iso.
set -euo pipefail
cd "$(dirname "$0")/.."

sdk=${OO_PS4_TOOLCHAIN:-/opt/openorbis/OpenOrbis/PS4Toolchain}
export OO_PS4_TOOLCHAIN="$sdk" DOTNET_SYSTEM_GLOBALIZATION_INVARIANT=1
out="$PWD/build/gow2"
stage="$out/pkg-stage"
export DOTNET_BUNDLE_EXTRACT_BASE_DIR="${DOTNET_BUNDLE_EXTRACT_BASE_DIR:-$PWD/build/game-ps4/pkgtools}"

if [[ ! -f "$out/app0/eboot.bin" || ! -f "$out/app0/load.bin" ]]; then
    echo "Missing build/gow2/app0/{eboot.bin,load.bin}; run tools/build_gow2_ps4.sh first" >&2
    exit 1
fi

rm -rf "$stage"
mkdir -p "$stage/sce_sys/about" "$stage/sce_module"

sample="$sdk/samples/hello_world"
cp "$out/app0/eboot.bin" "$stage/eboot.bin"
cp "$out/app0/load.bin" "$stage/load.bin"
cp "$sample/sce_module/libc.prx" "$stage/sce_module/libc.prx"
cp "$sample/sce_module/libSceFios2.prx" "$stage/sce_module/libSceFios2.prx"
cp "$sample/sce_sys/about/right.sprx" "$stage/sce_sys/about/right.sprx"
icon="${GOW2_ICON:-$PWD/assets/ps4/gow2_icon0.png}"
if [[ ! -f "$icon" ]]; then icon="$sample/sce_sys/icon0.png"; fi
cp "$icon" "$stage/sce_sys/icon0.png"

files=(
    eboot.bin
    load.bin
    sce_sys/param.sfo
    sce_sys/icon0.png
    sce_sys/about/right.sprx
    sce_module/libc.prx
    sce_module/libSceFios2.prx
)

disc_orig=""
if [[ "${GOW2_PKG_INCLUDE_DISC:-0}" == 1 ]]; then
    disc_orig="$(realpath -e -- "${GOW2_DISC:-$out/godofwarii.track}")"
    ln -sfn "$disc_orig" "$stage/disc.iso"
    files+=(disc.iso)
fi

cd "$stage"
tools="$sdk/bin/linux"
title_id=GODW00002
content_id="IV0000-${title_id}_00-GODOFWAR2PS4PORT"
sfo="sce_sys/param.sfo"

"$tools/PkgTool.Core" sfo_new "$sfo"
entry() { "$tools/PkgTool.Core" sfo_setentry "$sfo" "$1" --type "$2" --maxsize "$3" --value "$4"; }
entry APP_TYPE Integer 4 1
entry APP_VER Utf8 8 01.03
entry ATTRIBUTE Integer 4 0
entry CATEGORY Utf8 4 gd
entry CONTENT_ID Utf8 48 "$content_id"
entry DOWNLOAD_DATA_SIZE Integer 4 0
entry SYSTEM_VER Integer 4 0
entry TITLE Utf8 128 "God of War II"
entry TITLE_ID Utf8 12 "$title_id"
entry VERSION Utf8 8 01.00

"$tools/create-gp4" -out gow2.gp4 --content-id="$content_id" --files "${files[*]}"

python3 - "$disc_orig" "${files[@]}" << 'PY'
import sys, xml.etree.ElementTree as ET
from pathlib import Path

disc_orig = sys.argv[1]
files = sys.argv[2:]
tree = ET.parse('gow2.gp4')
rootdir = tree.getroot().find('rootdir')
rootdir.clear()
for name in files:
    node = rootdir
    for part in Path(name).parts[:-1]:
        child = next((c for c in node if c.get('targ_name') == part), None)
        if child is None:
            child = ET.SubElement(node, 'dir', targ_name=part)
        node = child
if disc_orig:
    for fnode in tree.getroot().findall('./files/file'):
        if fnode.get('targ_path') == 'disc.iso':
            fnode.set('orig_path', disc_orig)
ET.indent(tree)
tree.write('gow2.gp4', encoding='utf-8', xml_declaration=True)
PY

"$tools/PkgTool.Core" pkg_build gow2.gp4 "$out"
pkg="$out/${content_id}.pkg"
"$tools/PkgTool.Core" pkg_validate "$pkg"
"$tools/PkgTool.Core" pkg_extract "$pkg" "$stage/extracted"
for f in eboot.bin load.bin sce_sys/about/right.sprx sce_module/libc.prx sce_module/libSceFios2.prx; do
    cmp "$stage/$f" "$stage/extracted/uroot/$f"
done
ls -lh "$pkg"
