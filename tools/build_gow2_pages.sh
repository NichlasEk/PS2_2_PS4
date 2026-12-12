#!/usr/bin/env bash
# Compile independently addressable groups of translated EE blocks.
set -eu
dest=$1
shift
pages=build/gow2/ee-pages
mkdir -p "$dest"
compiler=("$@")
if command -v ccache >/dev/null; then compiler=(ccache "${compiler[@]}"); fi
xargs -r -P "${GOW2_BUILD_JOBS:-6}" -I '{}' "${compiler[@]}" -DGOW2_DIRECT_GPR -DPS2RECOMP_KERNEL -Isrc \
    -c "$pages/{}.c" -o "$dest/{}.o" < "$pages/pages.list"
sed "s|^|$dest/|;s|$|.o|" "$pages/pages.list" > "$dest/objects.rsp"
