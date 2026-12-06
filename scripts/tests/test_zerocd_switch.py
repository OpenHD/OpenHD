import importlib.util
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest.mock import patch

spec = importlib.util.spec_from_file_location(
    "zerocd", Path(__file__).resolve().parents[1] / "openhd-zerocd-switch.py"
)
zerocd = importlib.util.module_from_spec(spec)
spec.loader.exec_module(zerocd)


class ZeroCdSwitchTest(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        root = Path(temporary.name)
        self.port = root / "1-1.3"
        self.state = root / "state"
        self.port.mkdir()
        self.state.mkdir()
        self.enumerate("1a2b", "7")
        self.commands = []
        sysutils = patch.object(zerocd, "SYSUTILS_SOCKET", str(root / "sysutils.sock"))
        sysutils.start()
        self.addCleanup(sysutils.stop)

    def enumerate(self, product, address):
        for name, value in (("idVendor", "0bda"), ("idProduct", product),
                            ("busnum", "1"), ("devnum", address)):
            (self.port / name).write_text(value)

    def fake_run(self, command, **kwargs):
        self.commands.append(command)
        return subprocess.CompletedProcess(command, 3 if command[0] == "systemctl" else 0)

    def switch(self, run=None):
        zerocd.switch(self.port, self.state, run or self.fake_run, lambda _: None)

    def actions(self):
        return [command[-1] for command in self.commands if command[0] == "usb_modeswitch"]

    def test_radio_ready_skips_reset(self):
        def run(command, **kwargs):
            result = self.fake_run(command, **kwargs)
            if command[-1] == "-K":
                self.enumerate("c812", "8")
            return result

        self.switch(run)
        self.assertEqual(self.actions(), ["-K"])

    def test_failed_eject_resets_and_retries_current_address(self):
        def run(command, **kwargs):
            result = self.fake_run(command, **kwargs)
            if command[-1] == "-R":
                self.enumerate("1a2b", "8")
            if command[-1] == "-K" and command[-2] == "7":
                raise subprocess.TimeoutExpired(command, 3)
            return result

        self.switch(run)
        self.assertEqual(self.actions(), ["-K", "-R", "-K"])
        self.assertEqual(self.commands[-1][-2], "8")
        self.commands.clear()
        self.switch()
        self.assertFalse(self.commands)
        self.enumerate("a192", "9")
        self.switch()
        self.assertEqual(self.actions(), ["-K", "-R", "-K"])

    def test_defers_to_active_udev_service(self):
        self.switch(lambda args, **_: subprocess.CompletedProcess(args, 0))
        self.assertFalse((self.state / self.port.name).read_text())

    def test_defers_standard_zerocd_to_active_sysutils(self):
        with zerocd.socket.socket(zerocd.socket.AF_UNIX) as server:
            server.bind(zerocd.SYSUTILS_SOCKET)
            server.listen()
            self.switch()
            self.assertFalse(self.commands)
            self.enumerate("a192", "8")
            self.switch()
            self.assertEqual(self.actions(), ["-K", "-R", "-K"])

    def test_stale_sysutils_socket_does_not_block_recovery(self):
        with zerocd.socket.socket(zerocd.socket.AF_UNIX) as server:
            server.bind(zerocd.SYSUTILS_SOCKET)
        self.switch()
        self.assertEqual(self.actions(), ["-K", "-R", "-K"])


if __name__ == "__main__":
    unittest.main()
