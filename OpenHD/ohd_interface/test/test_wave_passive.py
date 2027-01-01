"""Linux CI only. No plugin, credentials or hardware are needed."""
import array
import fcntl
import mmap
import os
import select
import socket
import struct
import subprocess
import sys
import time
from contextlib import ExitStack

STRIDE = 98432
VIDEO = 3 * STRIDE
GEN = struct.pack("<Q", 42)


def packet(mem, index, sequence, value):
    start = time.monotonic_ns()
    at = VIDEO + 128 + index * 1536
    struct.pack_into("<IIQQ", mem, at, 1400, sequence, start, start + 2_000_000_000)
    mem[at + 40:at + 1440] = bytes([value]) * 1400
    struct.pack_into("<I", mem, VIDEO, index + 1)


def notify(mem, out, head):
    os.eventfd_write(out, 1)
    deadline = time.monotonic() + 2
    while struct.unpack_from("<I", mem, VIDEO + 64)[0] != head:
        assert time.monotonic() < deadline, "client did not consume RX slots"
        time.sleep(.001)


def exercise(stack, fault, reason):
    ctl = stack.enter_context(socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET))
    ctl.settimeout(3)
    ctl.bind("\0openhd-devourer.ctl")
    ctl.listen(1)
    name = f"passive-{os.getpid()}"
    server = stack.enter_context(socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET))
    server.settimeout(3)
    server.bind("\0" + name)
    server.listen(1)
    fd = os.memfd_create(name, os.MFD_ALLOW_SEALING)
    stack.callback(os.close, fd)
    os.ftruncate(fd, 12 * STRIDE)
    fcntl.fcntl(fd, fcntl.F_ADD_SEALS,
                fcntl.F_SEAL_SHRINK | fcntl.F_SEAL_GROW | fcntl.F_SEAL_SEAL)
    mem = stack.enter_context(mmap.mmap(fd, 0))
    tx, rx = (os.eventfd(0, os.EFD_NONBLOCK) for _ in range(2))
    stack.callback(os.close, tx)
    stack.callback(os.close, rx)
    client = stack.enter_context(subprocess.Popen(
        [sys.argv[1], name, reason], env=dict(os.environ, WAVE_ROLE="passive"),
        stdout=subprocess.PIPE))
    stack.callback(client.kill)
    peer = stack.enter_context(server.accept()[0])
    peer.settimeout(3)
    assert peer.recv(64) == b"WAVE/2"
    meta = b"WAVE/2" + GEN + struct.pack("<4I", len(mem), 64, 1536, 40)
    peer.sendmsg([meta], [(socket.SOL_SOCKET, socket.SCM_RIGHTS,
                           array.array("i", [fd, tx, rx]))])
    assert peer.recv(64) == b"START" + GEN
    assert peer.recv(64) == b"CAPS/2"
    peer.sendall(b"WCAPS/2\0" + GEN + bytes([2, 6, 1, 2, 3, 4, 5, 6])
                 + struct.pack("<I", 1400))
    assert peer.recv(64) == b"CARDS/1"
    peer.sendall(b"NONE")
    radio = stack.enter_context(ctl.accept()[0])
    radio.settimeout(3)
    assert radio.recv(64) == b"RDC1\0\0"
    radio.sendall(b"RDC1\1\x95\x0a")
    assert radio.recv(64) == b"RDC1\3\0"
    counters = struct.pack("<4s4BHH8I", b"WVD1", 149, 10, 1, 0,
                           4095, 1, 0, 0, 0, 0, 0, 256, 3, 0)
    if fault == "legacy":
        radio.sendall(b"RDC1\0\x95\x0a")
    else:
        radio.sendall(counters)
    assert select.select([client.stdout], [], [], 2)[0]
    assert client.stdout.readline().strip() == b"waiting"
    if fault == "ipc":
        # Stay idle beyond the headless supervisor interval. Local radio
        # reports must work while Air is absent and cannot activate media.
        for _ in range(3):
            assert radio.recv(64) == b"RDC1\3\0"
            radio.sendall(counters)
        assert select.select([client.stdout], [], [], 2)[0]
        assert client.stdout.readline().strip() == b"still waiting"
        assert not select.select([tx], [], [], 0)[0]
    packet(mem, 0, 0, 10)
    notify(mem, rx, 1)
    # One unread packet precedes a new peer. Only the consumer moves tail.
    packet(mem, 1, 1, 99)
    for slot in range(1, 12, 2):
        struct.pack_into("<II", mem, slot * STRIDE + 8, 2 if slot == 3 else 0, 1)
    packet(mem, 2, 0, 11)
    notify(mem, rx, 3)
    packet(mem, 3, 1, 12)
    notify(mem, rx, 4)
    assert select.select([client.stdout], [], [], 2)[0]
    assert client.stdout.readline().strip() == b"received"
    if fault == "ipc":
        peer.shutdown(socket.SHUT_RDWR)
    elif fault == "legacy":
        assert radio.recv(64) == b"RDC1\0\0"
        radio.shutdown(socket.SHUT_RDWR)
    else:
        assert radio.recv(64) == b"RDC1\3\0"
        if fault == "radio":
            radio.shutdown(socket.SHUT_RDWR)
        elif fault == "primary":
            radio.sendall(counters[:10] + b"\2" + counters[11:])
        else:
            radio.sendall(counters[:-1])
    assert client.wait(timeout=3) == 0
    assert not select.select([tx], [], [], 0)[0]
    assert all(mem[i * STRIDE:i * STRIDE + 4] == bytes(4) for i in range(0, 12, 2))
    print("PASS passive startup, no TX, generation change, fault:", fault)


for case, expected in (
    ("ipc", "Wave IPC disconnected"),
    ("radio", "Devourer diagnostics disconnected or invalid"),
    ("primary", "Devourer primary RX worker stopped"),
    ("truncated", "Devourer diagnostics disconnected or invalid"),
    ("legacy", "Devourer control connection lost or invalid reply"),
):
    with ExitStack() as resources:
        exercise(resources, case, expected)
