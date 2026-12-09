# Building OpenHD with make

The top-level `Makefile` is a convenience entry point. It does not replace the
CMake project in `OpenHD/`: `cmake -S OpenHD -B OpenHD/build` keeps working
with the `option()` defaults, and Buildroot, Yocto and the CI scripts use that
path unchanged.

## Sources

All submodules a native build needs are public:

```bash
git clone https://github.com/OpenHD/OpenHD.git && cd OpenHD
git submodule update --init
# Devourer is marked update=none; fetch it explicitly, without --recursive,
# which would also pull its large reference-driver submodules.
git submodule update --init --checkout OpenHD/ohd_interface/lib/devourer
```

Two parts are private and skipped by default:

- `OpenHD/ohd_interface/video_crypto_private` (`update=none`); the build does
  not need it.
- The Artosyn SDK, resolved only with `CONFIG_MAKE_ARTOSYN=y`, which only
  `ci_defconfig` sets. Without access, use `default_defconfig` or
  `ground_defconfig`: the binary then lacks the Artosyn link backend, and all
  unit tests still run. `make ci_defconfig && make` needs the `ARTLINK_*` /
  `OPENHD_SUBMODULE_TOKEN` credentials.

So without access to the private repositories, this runs everything CI
checks apart from the Artosyn backend:

```bash
sudo ./install_build_dep.sh ubuntu-x86
make setup check
make default_defconfig test
```

## Native builds

```bash
sudo ./install_build_dep.sh ubuntu-x86
make setup          # .venv with kconfiglib and the check dependencies (uses uv when installed)
make air            # full binary (air and ground at runtime)
make ground         # ground-only binary without the camera stack
make menuconfig     # adjust .config, then: make
make test           # build all test programs, run the unit tests with ctest
make check          # fast checks without a build (settings, MAVLink, fleet, OTA)
```

## Tests

`make test` builds the `openhd_tests` target, which contains every `test_*`
program, including manual and hardware tests, so none of them stops compiling
unnoticed. CTest then runs the self-contained ones (label `unit`); pass extra
options with `CTEST_ARGS`, e.g. `make test CTEST_ARGS="-R rtp"`. Register a new
unit test next to its `add_executable` with `openhd_add_test(<target>)` from
`OpenHD/cmake/OpenHDTests.cmake`; it keeps `assert()` active in Release builds.
Tests that need hardware, root, the network or arguments stay unregistered.

`make check` needs only Python and runs in `checks.yml`; `make test` runs in
`openhd_3_0_build_test.yml` and, with coverage, in `sonar.yml`.

`make` writes `.config` (Kconfig) and turns it into
`OpenHD/build/openhd-config.cmake`, which is passed to CMake with `-C`. Kconfig
symbols carry the CMake option names (`ENABLE_AIR`, `ENABLE_USB_CAMERAS`,
`ENABLE_GSTREAMER`, …), so a new CMake option only needs a matching entry in
`Kconfig` to become configurable.

Enabling *Resolve and build Artosyn SDK support* runs
`OpenHD/scripts/resolve_artosyn_sdk.sh` first, like `OpenHD/build_cmake.sh`.

Useful variables: `BUILD_DIR`, `NPROC`, `GENERATOR`, `CMAKE_ARGS`
(for example `make CMAKE_ARGS=-DCMAKE_EXPORT_COMPILE_COMMANDS=ON`).

## Cross and platform builds

These targets call the existing scripts and ignore `.config`:

| Target | Script |
| --- | --- |
| `make orqa SDK=<sdk> [OUT=<dir>]` | `scripts/build_orqa_cross.sh` |
| `make portable ARCH=arm64\|armhf SYSROOT=<dir> [OUT=<dir>]` | `scripts/build_portable_cross.sh` (see `cross_compiling.md`) |
| `make rk3588` | `OpenHD/build_rk3588_cross.sh` |
| `make x21 SDK=<sdk> OUT=<dir>` | `scripts/build_x21_component.sh` |
| `make luckfox SDK=<sdk> OUT=<dir>` | `scripts/build_luckfox_component.sh` |
| `make lyra SDK=<sdk> OUT=<dir>` | `scripts/build_lyra_ground_component.sh` |
