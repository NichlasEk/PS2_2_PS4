#!/usr/bin/env bash
set -eu
cd "$(dirname "$0")/.."
mkdir -p external
checkout() {
    local repo=$1 revision=$2 dir="external/${1##*/}"
    if [[ ! -e "$dir" ]]; then
        git clone --no-checkout "https://github.com/$repo.git" "$dir"
        git -C "$dir" checkout --detach "$revision"
    fi
    [[ "$(git -C "$dir" rev-parse HEAD)" == "$revision" ]] || {
        echo "Expected $revision in $dir. Existing checkout preserved." >&2
        return 1
    }
}
checkout danny199012/PS2-Recomp-Tool 71aaba36d61201c3b023f74333d2e0eaa469ffb1
checkout ran-j/PS2Recomp ccc1655f4fe015b1615eb1a5d63e15acf6d69561
