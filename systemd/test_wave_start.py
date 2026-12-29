import os
from pathlib import Path
import runpy
import socket
import unittest

start = runpy.run_path(str(Path(__file__).with_name("openhd-wave-start")))
command = start["command"]


class Startup(unittest.TestCase):
    def setUp(self):
        self.env = dict(WAVE_ROLE="ground", WAVE_PRIMARY="c812@1-1.3",
                        WAVE_RX="0586:3428@1-1.4", WAVE_CHANNEL="149",
                        WAVE_OFFSET="1", WAVE_POWER_INDEX="10",
                        OPENHD_WAVE_MCS="5", OPENHD_WAVE_FEC="1",
                        WAVE_PROVIDER=str(Path(__file__).resolve()),
                        OPENHD_PREMIUM_CERT=str(Path(__file__).resolve()))

    def test_chain(self):
        radio = command("devourer", self.env, 123)[1]
        self.assertEqual(radio, ["devourerd", "openhd-devourer", "ground",
                                 "c812@1-1.3", "149", "1", "10", "123", "0586:3428@1-1.4"])
        wait, wave = command("wave", self.env, 123)
        self.assertEqual(wait, radio[1])
        self.assertEqual(wave[-1], wait)
        wait, app = command("openhd", self.env, 123)
        self.assertEqual(wait, wave[2])
        self.assertEqual(app, ["openhd", "--ground"])
        self.assertEqual(self.env["OPENHD_WAVE_SOCKET"], wait)
        self.assertEqual(self.env["OPENHD_WAVE_BW"], "40")

    def test_modes(self):
        self.env.update(WAVE_ROLE="passive", WAVE_OFFSET="0")
        self.assertEqual(command("wave", self.env, 0)[1][3], "passive")
        self.assertEqual(command("openhd", self.env, 0)[1][-1], "--ground")
        self.assertEqual(self.env["OPENHD_WAVE_BW"], "20")
        self.env.update(WAVE_ROLE="air", WAVE_PRIMARY="a81a", WAVE_RX="",
                        WAVE_OFFSET="2", OPENHD_WAVE_MAX_KBITS="30000")
        self.assertEqual(command("openhd", self.env, 0)[1][-1], "--air")
        self.assertEqual(len(command("devourer", self.env, 0)[1]), 8)

    def test_fail_closed(self):
        for key, value in [("WAVE_ROLE", "air"), ("WAVE_ROLE", "invalid"),
                           ("WAVE_RX", self.env["WAVE_PRIMARY"]), ("WAVE_OFFSET", "3"),
                           ("OPENHD_WAVE_MCS", "6"), ("OPENHD_WAVE_FEC", "-1"),
                           ("OPENHD_WAVE_MAX_KBITS", "30000"), ("WAVE_PROVIDER", "relative")]:
            with self.subTest(key=key), self.assertRaises(ValueError):
                command("wave", {**self.env, key: value}, 0)

    @unittest.skipUnless(os.path.exists("/proc/net/unix"), "Linux only")
    def test_wait_does_not_consume_session(self):
        name = f"openhd-start-test-{os.getpid()}"
        with socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET) as sock:
            sock.bind("\0" + name)
            with self.assertRaises(TimeoutError):
                start["wait_listener"](name, .02)
            sock.listen(1)
            start["wait_listener"](name, 1)
            sock.setblocking(False)
            with self.assertRaises(BlockingIOError):
                sock.accept()


if __name__ == "__main__":
    unittest.main()
