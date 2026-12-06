#!/usr/bin/env python3
"""Switch a Realtek driver-CD device before probing it as a radio."""

import fcntl
import json
from pathlib import Path
import re
import socket
import subprocess
import time

USB_DEVICES = Path("/sys/bus/usb/devices")
STATE = Path("/run/openhd-zerocd-switch")
SYSUTILS_SOCKET = "/run/openhd/openhd_sys.sock"
ZEROCD = {"1a2b", "a192"}
USB_PORT = re.compile(r"[0-9]+-[0-9]+(?:\.[0-9]+)*")


def read(path):
    try:
        return path.read_text().strip()
    except OSError:
        return ""


def device_at(port):
    vendor = read(port / "idVendor")
    product = read(port / "idProduct")
    bus = read(port / "busnum")
    device = read(port / "devnum")
    if vendor and product and bus.isdecimal() and device.isdecimal():
        return vendor, product, bus, device
    return None


def wait_for_port(port, sleep=time.sleep):
    # The old address can disappear before the same physical port comes back.
    for _ in range(8):
        sleep(0.25)
        device = device_at(port)
        if device and (device[0] != "0bda" or device[1] not in ZEROCD):
            return device
    return device_at(port)


def sysutils_listening():
    # A connection succeeds even while SysUtils is handling the switch.
    # Testing the path alone would also accept a socket left by a crash.
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as client:
        client.settimeout(0.1)
        try:
            client.connect(SYSUTILS_SOCKET)
        except OSError:
            return False
    return True


def switch(port, state, run=subprocess.run, sleep=time.sleep):
    current = device_at(port)
    if not current or current[0] != "0bda" or current[1] not in ZEROCD:
        return
    if current[1] == "1a2b" and sysutils_listening():
        return
    try:
        with (state / port.name).open("a+") as lock:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
            lock.seek(0)
            try:
                previous = json.load(lock)
            except ValueError:
                previous = []
            if current == tuple(previous):
                return

            # Give an already-running distribution udev handler first use of
            # the interface. usb_modeswitch also claims it exclusively.
            for _ in range(8):
                result = run(["systemctl", "is-active", "--quiet",
                              f"usb_modeswitch@{port.name}.service"],
                             timeout=1, check=False)
                if result.returncode:
                    break
                sleep(0.25)
            else:
                return

            attempts = ("-K", "-R", "-K")
            for action in attempts:
                current = device_at(port)
                if not current or current[0] != "0bda" or current[1] not in ZEROCD:
                    break
                _, product, bus, address = current
                try:
                    run(["usb_modeswitch", "-v", "0x0bda", "-p", "0x" + product,
                         "-b", bus, "-g", address, action],
                        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                        timeout=3, check=False)
                except subprocess.TimeoutExpired:
                    pass
                observed = wait_for_port(port, sleep)
                if observed and (observed[0] != "0bda" or observed[1] not in ZEROCD):
                    break
            else:
                # A fresh physical replug has a new device number and gets its
                # own recovery attempt. Record the address after USB reset.
                observed = device_at(port)
                if observed:
                    lock.seek(0)
                    lock.truncate()
                    json.dump(observed, lock)
    except BlockingIOError:
        pass


def main():
    if not USB_DEVICES.is_dir():
        return
    ports = [port for port in USB_DEVICES.iterdir() if USB_PORT.fullmatch(port.name)
             and read(port / "idVendor") == "0bda" and read(port / "idProduct") in ZEROCD]
    if not ports:
        return
    STATE.mkdir(mode=0o700, exist_ok=True)
    for port in ports:
        try:
            switch(port, STATE)
        except (OSError, subprocess.SubprocessError) as error:
            print(f"ZeroCD switch on {port.name} deferred: {error}", flush=True)


if __name__ == "__main__":
    main()
