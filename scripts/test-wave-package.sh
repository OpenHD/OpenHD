#!/bin/bash
# Test installation layout without touching the host filesystem or starting units.
set -euo pipefail
cd "$(dirname "$0")/.."
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
for arch in arm64 aarch64 armhf; do
  (
    unset OPENHD_WAVE_ONLY
    source ./package.sh standard "$arch" linux bookworm
    PKGDIR="$work/$arch/"
    create_package_directory
    packages=()
    append_service_dependencies packages
    deps=$(join_by ', ' "${packages[@]}")
    system="${PKGDIR}etc/systemd/system"
    test -f "$system/openhd.service"
    grep -qx 'ExecStart=/usr/local/bin/openhd --wave-profile' "$system/openhd.service.d/40-wave.conf"
    test ! -e "${PKGDIR}etc/openhd/wave.conf"
    test ! -e "${PKGDIR}usr/local/bin/openhd-fleet-setup"
    if [[ "$arch" == armhf ]]; then
      test -f "$system/openhd-wave.service"
      test -f "$system/openhd-devourer.service"
      test "$deps" = systemd
    else
      test "$PACKAGE_ARCH" = arm64
      test ! -e "$system/openhd-wave.service"
      test ! -e "$system/openhd-devourer.service"
      test "$deps" = 'systemd,openhd-wave (>= 0.1.0~alpha1),openhd-wave-group (>= 3.0.0)'
      (
        cd "$work"
        build_deb_package openhd arm64 "${packages[@]}"
        deb="openhd_${VERSION}_arm64.deb"
        test "$(dpkg-deb -f "$deb" Architecture)" = arm64
        test "$(dpkg-deb -f "$deb" Depends | tr -d ' ')" = "${deps// /}"
      )
      dpkg --validate-version "$VERSION"
    fi
  )
done
(
  export OPENHD_WAVE_ONLY=0
  source ./package.sh standard arm64 linux bookworm
  packages=()
  append_service_dependencies packages
  [[ "${packages[*]}" != *openhd-wave* ]]
  if split_wave_services; then exit 1; fi
)
