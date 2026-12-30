#!/bin/sh
# Use identical MPP sources on a native Radxa build and in the X21 SDK.
set -eu
dest=${1:?Usage: prepare-mpp.sh NEW_SOURCE_DIRECTORY [LOCAL_TARBALL]}
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
ref=20959ec3dabb313b8c33ca0b7b09c06ffd2a9caa
sha=345148b74b8a5e5dd329d58163113756581102685fe9d3d657621960d04172f4
archive=${2:-}
if [ -z "$archive" ]; then
    archive=$(mktemp)
    trap 'rm -f "$archive"' EXIT
    curl -fsSL --retry 5 "https://codeload.github.com/HermanChen/mpp/tar.gz/$ref" -o "$archive"
fi
if command -v sha256sum >/dev/null; then
    printf '%s  %s\n' "$sha" "$archive" | sha256sum -c -
else
    printf '%s  %s\n' "$sha" "$archive" | shasum -a 256 -c -
fi
mkdir "$dest"
tar -xzf "$archive" --strip-components=1 -C "$dest"
patch -d "$dest" -f -p1 < "$here/../rockchip-mpp-intra-refresh.patch"
"$here/apply.sh" mpp "$dest"
