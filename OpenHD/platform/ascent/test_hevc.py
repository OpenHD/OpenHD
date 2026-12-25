"""Round-trip a real x265 access unit through the air packetizer and FFmpeg."""
import ctypes as c
from pathlib import Path
import re
import struct
import subprocess as sp
import tempfile

here = Path(__file__).resolve().parent
ff = ["ffmpeg", "-v", "error", "-threads", "1"]
raw = sp.check_output(ff + [
    "-f", "lavfi", "-i", "testsrc2=size=1280x720:rate=30", "-frames:v", "1",
    "-c:v", "libx265", "-preset", "ultrafast", "-x265-params",
    "pools=1:frame-threads=1:log-level=error", "-f", "hevc", "-"])
with tempfile.TemporaryDirectory() as d:
    so = str(Path(d) / "rtp.so")
    sp.run(["cc", "-Wall", "-Wextra", "-Werror", "-shared", "-fPIC",
            str(here / "hevc.c"), "-o", so], check=True)
    lib = c.CDLL(so)

batches = []
writer = c.CFUNCTYPE(c.c_int, c.c_void_p, c.c_size_t)
@writer
def collect(addr, size):
    batches.append(c.string_at(addr, size))
    return 0

lib.hevc_slice.argtypes = [c.c_char_p, c.c_size_t, c.c_uint64, c.c_int, writer]
def send(buf, last):
    return lib.hevc_slice(buf, len(buf), 1000000, last, collect)

assert send(b"\x00\x00\x01", 1) == -1
nals = re.split(b"\x00\x00\x00?\x01", raw)[1:]
assert len(nals) > 2
assert send(b"\x00\x00\x01" + nals[0], 0) == 0
assert send(b"".join(b"\x00\x00\x00\x01" + nal for nal in nals[1:]), 1) == 0
decoded = []
markers = []
frag = None
for batch in batches:
    assert len(batch) <= 16384 and batch[0] == 171 and batch[-1] == 188
    assert int.from_bytes(batch[1:5], "little") == len(batch) - 7
    assert batch[5] == 255 ^ batch[0] ^ batch[1] ^ batch[2] ^ batch[3] ^ batch[4]
    data = batch[6:-1]
    while data:
        assert data[:5] == b"P401\x02"
        size = int.from_bytes(data[5:7], "big")
        packet, data = data[7:7+size], data[7+size:]
        assert len(packet) == size <= 1212
        ver, pt, seq, ts, ssrc = struct.unpack("!BBHII", packet[:12])
        assert (ver, pt & 127, seq, ts) == (128, 96, len(markers), 90000)
        markers.append(pt >> 7)
        p = packet[12:]
        if (p[0] >> 1) & 63 != 49:
            assert frag is None
            decoded.append(p)
            continue
        if p[2] & 128:
            assert frag is None
            frag = bytes([(p[0] & 129) | ((p[2] & 63) << 1), p[1]])
        frag += p[3:]
        if p[2] & 64:
            decoded.append(frag)
            frag = None
assert frag is None and decoded == nals and len(batches) > 2
assert sum(markers) == markers[-1] == 1
def pixels(data):
    return sp.check_output(ff + ["-f", "hevc", "-i", "-", "-f", "rawvideo", "-"], input=data)
original = pixels(raw)
assert original and pixels(b"".join(b"\x00\x00\x00\x01" + n for n in decoded)) == original
print(f"PASS H.265: {len(nals)} NAL units, {len(markers)} RTP packets, {len(batches)} batches, identical pixels")
