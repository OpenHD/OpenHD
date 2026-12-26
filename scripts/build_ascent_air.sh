#!/usr/bin/env bash
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
src=$root/OpenHD/platform/ascent
inputs=$(realpath "${1:?input directory}")
out=$(realpath -m "${2:?output directory}")
build=$(mktemp -d)
trap 'rm -rf "$build"' EXIT
cd "$build"
verify() { echo "$1  $inputs/$2" | sha256sum -c -; }
verify a9a118bbe84d8764da0ea0d28b3ab3fae8477fc7e4085d90102b8596fc7c75e4 musl.tar.gz
verify b4990cbd1b00b04420f7872ec27b834c377f7e3cfe960b19d4ceaaf497d71e16 fpvos.img
verify e20d2daf00dffd70c3d29d63ce0a0f6d436387407b67c00dddcd13f63c3db10b mkascentimg.py
python3 "$inputs/mkascentimg.py" extract "$inputs/fpvos.img" sky
air=$build/sky/fpv/fpv/air
test "$(cat "$air/VERSION")" = 2026.12.beta1
test "$(cat "$air/ar-libre.version")" = "$(cat "$inputs/ar.rev")"
test "$(cat "$air/kestrel-air.version")" = "$(cut -c1-8 "$inputs/ka.rev")"
mkdir ar ka
tar xf "$inputs/ar.tar" -C ar
tar xf "$inputs/ka.tar" -C ka
patch -d ka -p1 --fuzz=0 < "$src/kestrel.patch"
gcc -std=gnu11 -Wall -Wextra -Werror -Ika/src "$src/test_air_bandwidth.c" \
  ka/src/radio/bandwidth.c -o test_air_bandwidth
./test_air_bandwidth
mav=$root/OpenHD/ohd_telemetry/lib/mavlink-headers/mavlink/v2.0
g++ -std=c++17 -Wno-address-of-packed-member -I"$mav" -I"$root/OpenHD/ohd_common/inc" \
    -I"$root/OpenHD/ohd_telemetry/src" "$src/release.cpp" -o release
./release >ka/src/app/release.h
version=$(cut -d'"' -f2 < <(grep '^#define OHD_RELEASE ' ka/src/app/release.h))
test -n "$version"
cp "$root/OpenHD/ohd_telemetry/src/ohd_wire.h" "$src"/hevc.{c,h} "$src"/status.inc "$src"/refresh.h "$src"/endpoint.c "$src"/endpoint_test.inc ka/src/app/
tar xf "$inputs/musl.tar.gz"
export REALGCC=arm-linux-gnueabi-gcc
flags="-mcpu=cortex-a7 -mfloat-abi=softfp -mfpu=neon-vfpv4"
jobs=${JOBS:-4}
(
  cd musl-1.2.5
  CC=$REALGCC CROSS_COMPILE=arm-linux-gnueabi- CFLAGS="$flags" ./configure \
    --target=arm-linux-musleabi --prefix="$build/sdk" --syslibdir="$build/sdk/lib"
  make -s -j"$jobs"
  make -s install
)
sed -i "s|$build/sdk/lib/ld-musl|/lib/ld-musl|" sdk/lib/musl-gcc.specs
for d in linux asm asm-generic mtd; do ln -s "/usr/arm-linux-gnueabi/include/$d" sdk/include/; done
cc="$build/sdk/bin/musl-gcc $flags -mthumb"
make -s -C ar/lib CC="$cc"
make -s -j"$jobs" -C ka ARLIBRE="$build/ar" CC="$cc -I$mav -Wno-address-of-packed-member" KA_VERSION="OpenHD-$version"
mkdir -p overlay/fpv/air/lib
cp ka/kestrel-air overlay/fpv/air/
cp ar/lib/libar8030_client.so overlay/fpv/air/lib/
app=overlay/fpv/air/kestrel-air
lib=overlay/fpv/air/lib/libar8030_client.so
arm-linux-gnueabi-strip "$app" "$lib"
for elf in "$app" "$lib"; do
  readelf -h "$elf" | grep 'soft-float ABI'
  readelf -A "$elf" | grep 'Tag_CPU_arch: v7$'
done
readelf -l "$app" | grep '/lib/ld-musl-arm.so.1'
qemu-arm-static -L "$build/sky/rootfs" -E LD_LIBRARY_PATH="$build/overlay/fpv/air/lib:$air/lib" "$app" --openhd-test
mkdir -p "$out"
name="openhd-$version-ascent-lite-plus-artlink"
tar czf "$out/$name.tar.gz" -C overlay fpv
{
  echo "openhd=$version"
  for repo in ohd mav ka ar; do echo "$repo=$(cat "$inputs/$repo.rev")"; done
  echo "fpvos=$(cat "$air/VERSION")"
  echo "musl=1.2.5"
  "$REALGCC" --version | head -1
  sha256sum "$app" "$lib"
} > "$out/$name.manifest"
(cd "$out"; sha256sum "$name.tar.gz" > "$name.tar.gz.sha256")

# Leave the boot chain, version fields, USB updater and factory data intact.
# The H_Sky updater requires this exact basename.
install -m755 "$app" "$air/kestrel-air"
install -m755 "$lib" "$air/lib/libar8030_client.so"
rm "$air/open8030/always" "$air/ssh/root.hash"
test ! -e "$air/ssh/authorized_keys"
test -s sky/fpv/fpv/boot_ar8030/bb_demo_sky_cx472.img
test -s sky/fpv/fpv/boot_ar8030/bb_config_sky_cx472_v11.json
echo "$version" >"$air/openhd.version"
image=Ascent_H_Sky_18_21_10.img
python3 "$inputs/mkascentimg.py" pack --base "$inputs/fpvos.img" --fpv sky/fpv -o "$image"
python3 - "$inputs" "$image" <<'PY'
from pathlib import Path
import sys
sys.path.insert(0,sys.argv[1])
import mkascentimg as asw
h, before = asw.read_asw(Path(sys.argv[1]) / 'fpvos.img')
k, after = asw.read_asw(sys.argv[2])
assert h[:0x70] == k[:0x70] and h[0x78:] == k[0x78:]
assert [s['id'] for s in after] == [0,1,2,4,5]
assert before[:-1] == after[:-1] and before[-1]['data'] != after[-1]['data']
print('Verified unchanged H_Sky descriptors, boot, env, kernel and rootfs')
PY
cp "$image" "$out/"
(cd "$out"; sha256sum "$image" > "$image.sha256")
