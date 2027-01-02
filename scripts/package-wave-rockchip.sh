#!/bin/bash
# Native Debian 11/12 lab package for a Rockchip Air or Ground station.
# The separate USB, transport and license packages are never copied here.
set -euo pipefail
cd "$(dirname "$0")/.."
test "$(dpkg --print-architecture)" = arm64
. /etc/os-release
case "$ID:$VERSION_CODENAME" in
  debian:bullseye|debian:bookworm) ;;
  *) exit 2 ;;
esac
export OPENHD_WAVE_ONLY=1
source ./package.sh standard arm64 debian "$VERSION_CODENAME"
VERSION+=".deb$VERSION_ID"
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
PKGDIR="$work/root/"
create_package_directory
scripts/vepu541/prepare-mpp.sh "$work/mpp"
cmake -G Ninja -S "$work/mpp" -B "$work/mpp-build" \
  -DCMAKE_BUILD_TYPE=Release -DBUILD_TEST=OFF -DBUILD_SHARED_LIBS=ON \
  -DCMAKE_INSTALL_PREFIX="$work/mpp-prefix"
cmake --build "$work/mpp-build" --parallel 3
cmake --install "$work/mpp-build"
mpp=$(find "$work/mpp-prefix" -name librockchip_mpp.so -print -quit)
test -s "$mpp"
inc=$(find "$work/mpp-prefix" -name rk_mpi.h -printf '%h' -quit)
test -n "$inc"
cmake -G Ninja -S OpenHD -B "$work/app" -DCMAKE_BUILD_TYPE=Release \
  -DENABLE_AIR=ON -DENABLE_LIBCAMERA=OFF -DOPENHD_REQUIRE_NATIVE_MPP=ON \
  -DROCKCHIP_MPP_INCLUDE_DIR="$inc" -DROCKCHIP_MPP_LIBRARY="$mpp" \
  -DCMAKE_BUILD_WITH_INSTALL_RPATH=ON '-DCMAKE_INSTALL_RPATH=$ORIGIN/../lib/openhd/mpp'
cmake --build "$work/app" --parallel 3 --target openhd
bin="${PKGDIR}usr/local/bin/openhd"
install -s -m755 "$work/app/openhd" "$bin"
install -Ds -m644 "$mpp" "${PKGDIR}usr/local/lib/openhd/mpp/librockchip_mpp.so.1"
install -Dm644 LICENSE "${PKGDIR}usr/share/doc/openhd/copyright"
install -Dm644 OpenHD/ohd_video/assets/example.mp3 "${PKGDIR}usr/local/share/openhd/audio/example.mp3"
find "$work/mpp" -maxdepth 1 -iname 'license*' -type f -exec cp {} "${PKGDIR}usr/share/doc/openhd/" \;
readelf -d "$bin" > "$work/needed"
grep -F '[librockchip_mpp.so.1]' "$work/needed"
grep -F '[libgstapp-1.0.so.0]' "$work/needed"
if grep -Ei 'wifibroadcast|libdevourer|libopenhd_wave' "$work/needed"; then exit 1; fi
ldd "$bin" > "$work/ldd"
grep 'librockchip_mpp.so.1 => .*/lib/openhd/mpp/' "$work/ldd"
packages=(gstreamer1.0-plugins-{base,good,bad,ugly} gstreamer1.0-libav
  gstreamer1.0-tools gstreamer1.0-alsa alsa-utils iw i2c-tools usb-modeswitch)
append_service_dependencies packages
append_staged_elf_runtime_dependencies "$PKGDIR" packages
deduplicate_dependencies packages
build_deb_package openhd arm64 "${packages[@]}"
deb="openhd_${VERSION}_arm64.deb"
dpkg-deb -f "$deb" Package Version Depends
sha256sum "$deb" > "$deb.sha256"
