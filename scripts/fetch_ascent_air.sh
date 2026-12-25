#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
mkdir -p "${1:?input directory}"
dest=$(realpath "$1")
mav=OpenHD/ohd_telemetry/lib/mavlink-headers
git submodule update --init --depth 1 "$mav"
git rev-parse HEAD > "$dest/ohd.rev"
git -C "$mav" rev-parse HEAD > "$dest/mav.rev"
test "$(git rev-parse "HEAD:$mav")" = "$(cat "$dest/mav.rev")"
cd "$dest"
archive() {
  local repo=$1 rev=$2 name=$3
  git init -q "$name"
  git -C "$name" fetch -q --depth=1 "https://github.com/gehee/$repo.git" "$rev"
  git -C "$name" rev-parse FETCH_HEAD >"$name.rev"
  test "$(cat "$name.rev")" = "$rev"
  git -C "$name" archive FETCH_HEAD >"$name.tar"
}
archive kestrel-air c52e6667668bf34b63544130a9c67a11bc0b7df6 ka
archive ar_libre ff83411184dfbcbe6fae0231c9f13361fe4e97c2 ar
get() { curl --fail --location --retry 4 --silent --show-error -o "$1" "$2"; }
get musl.tar.gz https://deb.debian.org/debian/pool/main/m/musl/musl_1.2.5.orig.tar.gz
get mkascentimg.py https://raw.githubusercontent.com/gehee/fpvOS/9dc766d6a3146e9101f2d67fc2fa8bc0182cdce3/boot/mkascentimg.py
get fpvos.img https://github.com/gehee/fpvOS/releases/download/2026.12.beta1/Ascent_H_Sky_18_21_10.img
