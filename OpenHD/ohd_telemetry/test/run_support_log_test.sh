#!/usr/bin/env bash
set -euo pipefail
test_binary=${1:?Usage: run_support_log_test.sh TEST_BINARY}

fixture=$(mktemp -d)
trap 'rm -rf "$fixture"' EXIT
mkdir -p "$fixture/bin" "$fixture/logs" "$fixture/control" \
  "$fixture/usb/usb1" "$fixture/usb/usb2" "$fixture/usb/1-2" "$fixture/usb/1-2.3"
printf '480\n' >"$fixture/usb/usb1/speed"
printf '5000\n' >"$fixture/usb/usb2/speed"
printf '09\n' >"$fixture/usb/1-2/bDeviceClass"
printf '1234\n' >"$fixture/usb/1-2/idVendor"
printf '5678\n' >"$fixture/usb/1-2/idProduct"
printf 'Test hub\n' >"$fixture/usb/1-2/product"
printf '480\n' >"$fixture/usb/1-2/speed"
printf '0bda\n' >"$fixture/usb/1-2.3/idVendor"
printf 'a81a\n' >"$fixture/usb/1-2.3/idProduct"
printf 'Test radio\n' >"$fixture/usb/1-2.3/product"
printf '12\n' >"$fixture/usb/1-2.3/speed"
cat >"$fixture/bin/journalctl" <<'SH'
#!/bin/sh
awk 'BEGIN { for (i = 0; i < 7000; ++i) print "journal line for testing the collection size limit" }'
printf 'Recent journal message\npassword=do-not-export\n'
SH
cat >"$fixture/bin/dmesg" <<'SH'
#!/bin/sh
printf 'Kernel diagnostic message\n'
exit 1
SH
cat >"$fixture/bin/logread" <<'SH'
#!/bin/sh
printf 'BusyBox diagnostic message\n'
SH
chmod +x "$fixture"/bin/*
awk 'BEGIN { for (i = 0; i < 700; ++i) print "old camera log entry for testing the file tail limit" }' \
  > "$fixture/logs/camera.1.log"
printf 'Recent rotated camera message\n' >> "$fixture/logs/camera.1.log"
printf 'Symlink target must stay private\n' > "$fixture/private"
ln -s "$fixture/private" "$fixture/logs/other.1.log"
PATH="$fixture/bin:$PATH" OPENHD_PERSISTENT_LOG_DIR="$fixture/logs" \
  OPENHD_LOG_CONTROL_DIR="$fixture/control" timeout 120s "$test_binary" "$fixture"
python3 - "$fixture" <<'PY'
import pathlib
import sys
import zlib

for system in (100, 101):
    payload = (pathlib.Path(sys.argv[1]) / f"support-{system}.bin").read_bytes()
    if not payload.startswith(b"OpenHD support diagnostics\n"):
        decoded = zlib.decompress(payload[4:])
        assert len(decoded) == int.from_bytes(payload[:4], "big")
        payload = decoded
    assert b"Recent journal message" in payload
    assert b"Kernel diagnostic message" in payload
    assert b"Output may be incomplete" in payload
    assert b"BusyBox diagnostic message" in payload
    assert b"Older entries omitted to fit the support bundle" in payload
    assert b"do-not-export" not in payload
    assert b"Symlink target must stay private" not in payload
    assert f"Support snapshot fixture for system {system}".encode() in payload
    assert (b"Recent rotated camera message" in payload) == (system == 100)
PY
