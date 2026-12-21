#!/usr/bin/env bash
set -euo pipefail

if [[ $# -lt 1 ]]; then
  echo "Usage: $0 <sdk-root> [poco-archive] [libsodium-archive] [gst-perf-archive]" >&2
  exit 1
fi

sdk_root="$1"
shift || true

make_absolute_path() {
  local path="$1"
  if [[ "$path" == /* ]]; then
    printf '%s\n' "$path"
  else
    printf '%s/%s\n' "$(pwd)" "$path"
  fi
}

sdk_root="$(make_absolute_path "$sdk_root")"

output_archive="${1:-}"
if [[ -n "$output_archive" ]]; then
  shift || true
else
  output_archive="$sdk_root/poco-libraries.zip"
fi

output_archive="$(make_absolute_path "$output_archive")"

libsodium_archive="${1:-}"
if [[ -n "$libsodium_archive" ]]; then
  shift || true
else
  libsodium_archive="$sdk_root/libsodium-libraries.zip"
fi

libsodium_archive="$(make_absolute_path "$libsodium_archive")"

gst_perf_archive="${1:-}"
if [[ -n "$gst_perf_archive" ]]; then
  shift || true
else
  gst_perf_archive="$sdk_root/gst-perf-plugin.zip"
fi

gst_perf_archive="$(make_absolute_path "$gst_perf_archive")"

if [[ ! -d "$sdk_root" ]]; then
  echo "SDK root '$sdk_root' does not exist" >&2
  exit 1
fi

setup_script="$sdk_root/environment-setup-armv8a-poky-linux"
if [[ ! -f "$setup_script" ]]; then
  echo "Unable to find Yocto environment setup script at '$setup_script'" >&2
  exit 1
fi

# shellcheck source=/dev/null
source "$setup_script"

work_dir="$(mktemp -d)"
cleanup() {
  rm -rf "$work_dir"
}
trap cleanup EXIT

jobs="$(nproc)"

download() {
  local url="$1"
  local destination="$2"
  curl --fail --location --retry 5 --output "$destination" "$url"
}

ensure_zip_available() {
  local zip_cmd
  if ! zip_cmd="$(command -v zip 2>/dev/null)"; then
    echo "zip command not found; unable to package libraries" >&2
    exit 1
  fi

  if [[ ! -x "$zip_cmd" ]]; then
    echo "zip command is not executable" >&2
    exit 1
  fi
}

package_poco_libs() {
  ensure_zip_available

  local archive="$1"
  local lib_dir="$SDKTARGETSYSROOT/usr/lib"
  if [[ ! -d "$lib_dir" ]]; then
    echo "Poco library directory '$lib_dir' does not exist" >&2
    exit 1
  fi

  local libs=()
  while IFS= read -r -d '' lib; do
    libs+=("$lib")
  done < <(find "$lib_dir" -maxdepth 1 \
    \( -name 'libPoco*.so*' -o -name 'libPoco*.a' \) -print0)

  if [[ ${#libs[@]} -eq 0 ]]; then
    echo "No Poco libraries were found in '$lib_dir'" >&2
    exit 1
  fi

  local staging_dir="$work_dir/poco_libs"
  rm -rf "$staging_dir"
  mkdir -p "$staging_dir"

  for lib in "${libs[@]}"; do
    cp -a "$lib" "$staging_dir/"
  done

  mkdir -p "$(dirname "$archive")"
  rm -f "$archive"
  pushd "$staging_dir" >/dev/null
  zip -9 -r "$archive" ./* >/dev/null
  popd >/dev/null
  echo "Packaged Poco libraries into $archive"
}

package_libsodium_libs() {
  ensure_zip_available

  local archive="$1"
  local lib_dir="$SDKTARGETSYSROOT/usr/lib"
  if [[ ! -d "$lib_dir" ]]; then
    echo "libsodium library directory '$lib_dir' does not exist" >&2
    exit 1
  fi

  local libs=()
  while IFS= read -r -d '' lib; do
    libs+=("$lib")
  done < <(find "$lib_dir" -maxdepth 1 \
    \( -name 'libsodium*.so*' -o -name 'libsodium*.a' \) -print0)

  if [[ ${#libs[@]} -eq 0 ]]; then
    echo "No libsodium libraries were found in '$lib_dir'" >&2
    exit 1
  fi

  local staging_dir="$work_dir/libsodium_libs"
  rm -rf "$staging_dir"
  mkdir -p "$staging_dir"

  for lib in "${libs[@]}"; do
    cp -a "$lib" "$staging_dir/"
  done

  mkdir -p "$(dirname "$archive")"
  rm -f "$archive"
  pushd "$staging_dir" >/dev/null
  zip -9 -r "$archive" ./* >/dev/null
  popd >/dev/null
  echo "Packaged libsodium libraries into $archive"
}

package_gst_perf_plugin() {
  ensure_zip_available

  local archive="$1"
  local plugin="$SDKTARGETSYSROOT/usr/lib/gstreamer-1.0/libgstperf.so"
  if [[ ! -f "$plugin" ]]; then
    echo "gst-perf plugin '$plugin' does not exist" >&2
    exit 1
  fi

  local staging_dir="$work_dir/gst_perf_plugin"
  rm -rf "$staging_dir"
  mkdir -p "$staging_dir/usr/lib/gstreamer-1.0"
  cp -a "$plugin" "$staging_dir/usr/lib/gstreamer-1.0/"

  mkdir -p "$(dirname "$archive")"
  rm -f "$archive"
  pushd "$staging_dir" >/dev/null
  zip -9 -r "$archive" ./usr >/dev/null
  popd >/dev/null
  echo "Packaged gst-perf plugin into $archive"
}

build_libsodium() {
  local version="1.0.19"
  local tarball="libsodium-${version}.tar.gz"
  local url="https://github.com/jedisct1/libsodium/releases/download/${version}-RELEASE/${tarball}"
  local archive="$work_dir/$tarball"

  download "$url" "$archive"
  tar -xf "$archive" -C "$work_dir"
  local src_dir
  if [[ -d "$work_dir/libsodium-${version}" ]]; then
    src_dir="$work_dir/libsodium-${version}"
  else
    src_dir="$work_dir/libsodium-stable"
  fi
  pushd "$src_dir" >/dev/null
  ./configure --host="${OECORE_TARGET_ARCH}-poky-linux" --prefix="$SDKTARGETSYSROOT/usr"
  make -j"$jobs"
  make install
  popd >/dev/null
}

build_gst_perf() {
  # v0.3.1 provides the perf element, bitrate-interval property and
  # on-bitrate signal consumed by GStreamerStream.
  local version="0.3.1"
  local tarball="gst-perf-${version}.tar.gz"
  local url="https://github.com/RidgeRun/gst-perf/archive/refs/tags/v${version}.tar.gz"
  local archive="$work_dir/$tarball"

  download "$url" "$archive"
  tar -xf "$archive" -C "$work_dir"
  local src_dir="$work_dir/gst-perf-${version}"
  if [[ ! -d "$src_dir" ]]; then
    echo "Failed to locate extracted gst-perf sources" >&2
    exit 1
  fi

  pushd "$src_dir" >/dev/null
  ./autogen.sh
  ./configure \
    --host="${OECORE_TARGET_ARCH}-poky-linux" \
    --prefix=/usr \
    --libdir=/usr/lib
  make -j"$jobs"
  make DESTDIR="$SDKTARGETSYSROOT" install
  popd >/dev/null

  "$STRIP" --strip-unneeded \
    "$SDKTARGETSYSROOT/usr/lib/gstreamer-1.0/libgstperf.so"
}

build_librtlsdr() {
  local version="2.0.2"
  local tarball="rtl-sdr-${version}.tar.gz"
  local url="https://github.com/osmocom/rtl-sdr/archive/refs/tags/v${version}.tar.gz"
  local archive="$work_dir/$tarball"

  download "$url" "$archive"
  tar -xf "$archive" -C "$work_dir"
  local src_dir="$work_dir/rtl-sdr-${version}"
  if [[ ! -d "$src_dir" ]]; then
    echo "Failed to locate extracted rtl-sdr sources" >&2
    exit 1
  fi

  cmake -S "$src_dir" -B "$src_dir/build" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX=/usr \
    -DCMAKE_INSTALL_LIBDIR=lib \
    -DBUILD_SHARED_LIBS=ON \
    -DINSTALL_UDEV_RULES=OFF \
    -DDETACH_KERNEL_DRIVER=ON
  cmake --build "$src_dir/build" -j"$jobs"
  DESTDIR="$SDKTARGETSYSROOT" cmake --install "$src_dir/build"

  test -f "$SDKTARGETSYSROOT/usr/include/rtl-sdr.h"
  test -f "$SDKTARGETSYSROOT/usr/lib/pkgconfig/librtlsdr.pc"
  find "$SDKTARGETSYSROOT/usr/lib" -name 'librtlsdr.so*' -print -quit | grep -q .
}

build_poco() {
  # Match poco-dev on the ORQA 6.6-scarthgap image. This release provides
  # libPocoFoundation.so.95 and libPocoNet.so.95.
  local version="1.12.5p2-release"
  local tarball="poco-${version}.tar.gz"
  local url="https://github.com/pocoproject/poco/archive/refs/tags/${tarball}"
  local archive="$work_dir/$tarball"

  download "$url" "$archive"
  tar -xf "$archive" -C "$work_dir"
  local src_dir
  src_dir="$(find "$work_dir" -maxdepth 1 -type d -name 'poco-*' -print | head -n 1)"
  if [[ -z "$src_dir" ]]; then
    echo "Failed to locate extracted Poco sources" >&2
    exit 1
  fi
  pushd "$src_dir" >/dev/null
  cmake -B build -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX="$SDKTARGETSYSROOT/usr" \
    -DENABLE_APACHECONNECTOR=OFF \
    -DENABLE_DATA=OFF \
    -DENABLE_DATA_SQLITE=OFF \
    -DENABLE_DATA_MYSQL=OFF \
    -DENABLE_DATA_ODBC=OFF \
    -DENABLE_DATA_POSTGRESQL=OFF \
    -DENABLE_JSON=OFF \
    -DENABLE_JWT=OFF \
    -DENABLE_MONGODB=OFF \
    -DENABLE_NETSSL=OFF \
    -DENABLE_PDF=OFF \
    -DENABLE_PROMETHEUS=OFF \
    -DENABLE_REDIS=OFF \
    -DENABLE_SEVENZIP=OFF \
    -DENABLE_TESTS=OFF \
    -DENABLE_ZIP=OFF \
    -DENABLE_ENCODINGS=OFF \
    -DENABLE_ACTIVERECORD=OFF \
    -DENABLE_ACTIVERECORD_COMPILER=OFF
  cmake --build build -j"$jobs"
  cmake --install build
  popd >/dev/null
}

build_libsodium
build_gst_perf
build_librtlsdr
build_poco
package_poco_libs "$output_archive"
package_libsodium_libs "$libsodium_archive"
package_gst_perf_plugin "$gst_perf_archive"
