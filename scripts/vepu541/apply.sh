#!/bin/sh
# Apply once to a clean tree. Check every touched source before any change.
set -eu
if [ "$#" != 2 ]; then
    echo "Usage: $0 mpp|rk3566|rv1126b SOURCE_TREE" >&2
    exit 2
fi
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
cd "$2"
check() {
    if command -v sha256sum >/dev/null; then
        printf '%s  %s\n' "$1" "$2" | sha256sum -c -
    else
        printf '%s  %s\n' "$1" "$2" | shasum -a 256 -c -
    fi
}
driver=drivers/video/rockchip/mpp
hal=mpp/hal/rkenc
case "$1" in
    mpp)
        # HermanChen/mpp 20959ec3, after the OpenHD refresh patch.
        check b88b0de30a93b54d2e6527901512685a894ea7b240492a82744905f0e858bf5d "$hal/h264e/hal_h264e_vepu541.c"
        check c9f7cae8d9b3ace3478f650aaeb1e50c3c53d67653f4cfa5b4184d8b4ef38d8c "$hal/h264e/hal_h264e_vepu511.c"
        check 655eb2e69af07929212072a9838c7814e459f42e8c9a7d2eaac6b73bea622e2d "$hal/h265e/hal_h265e_vepu511.c"
        set -- mpp-avc.patch mpp-vepu511.patch
        ;;
    rk3566)
        check adcfa90382395a257dc08b816626604d7adaf24fc8f8dd0b2d94d80e2d5aa3db "$driver/mpp_common.c"
        check 91aa5a76ac74f3d65c1d0152ac57831866ebeffec903465f61a7138cc0e49229 "$driver/mpp_common.h"
        check 1bd6d70fe2f83fb8a850910e6a990d12e3cd9e1d90a0daf0169def8935d1b905 "$driver/mpp_rkvenc.c"
        set -- rk3566-5.10.patch
        ;;
    rv1126b)
        check 6ce1e238c5f9033e25e863a45ebdfd1d33b43b7ad92ae286f73152b5c224316b "$driver/mpp_rkvenc2.c"
        set -- rv1126b-6.1.patch
        ;;
    *) echo "Unsupported target $1" >&2; exit 2 ;;
esac
for file do
    patch --dry-run -f -F 0 -p1 < "$here/$file"
done
case "$1" in
    rk3566-*) cp "$here"/mpp_vepu541_*.h "$driver/" ;;
    rv1126b-*) cp "$here"/mpp_vepu511_slice.h "$driver/" ;;
esac
for file do
    patch -f -F 0 -p1 < "$here/$file"
done
