#!/usr/bin/env python3
"""Tests for scripts/openhd-report: what goes into a report, what never does, and sending with a bad connection.

Run: python3 scripts/test_openhd_report.py
"""
import importlib.machinery
import importlib.util
import json
import os
import tarfile
import tempfile
import threading
import time
import unittest
from http.server import BaseHTTPRequestHandler, HTTPServer
from pathlib import Path
from unittest import mock

HERE = Path(__file__).resolve().parent


def load(config_dir):
    os.environ["OPENHD_CONFIG_DIR"] = str(config_dir)
    os.environ.pop("OPENHD_REPORT_DIR", None)
    loader = importlib.machinery.SourceFileLoader("openhd_report", str(HERE / "openhd-report"))
    spec = importlib.util.spec_from_loader("openhd_report", loader)
    module = importlib.util.module_from_spec(spec)
    loader.exec_module(module)
    return module


class FakeIgor(BaseHTTPRequestHandler):
    """The two steps of /api/reports, as Igor does them"""
    reports = {}
    fail_put = 0
    refuse_post = None
    forget_put = False
    small = False
    redirect = False

    def log_message(self, *args):
        pass

    def answer(self, code, body=None):
        data = json.dumps(body).encode() if body is not None else b""
        self.send_response(code)
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def do_POST(self):
        assert self.path == "/api/reports"
        assert "Python-urllib" not in self.headers.get("User-Agent", "")
        manifest = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        if FakeIgor.redirect:
            self.send_response(307)
            self.send_header("Location", "http://evil.example/api/reports")
            self.send_header("Content-Length", "0")
            self.end_headers()
            return
        if FakeIgor.refuse_post:
            return self.answer(FakeIgor.refuse_post)
        code = f"CODE{len(FakeIgor.reports)}"
        FakeIgor.reports[code] = {"manifest": manifest, "bundle": None, "tester": self.headers.get("X-Igor-Tester")}
        self.answer(200, {"code": code, "key": "k" + code, "maxSize": 10 if FakeIgor.small else 1_000_000, "status": f"/report/{code}", "similar": 0})

    def do_PUT(self):
        code = self.path.split("/")[3]
        body = self.rfile.read(int(self.headers["Content-Length"]))
        if FakeIgor.forget_put:
            FakeIgor.forget_put = False
            return self.answer(404)
        if FakeIgor.fail_put:
            FakeIgor.fail_put -= 1
            return self.answer(502)
        if self.headers.get("X-Igor-Report-Key") != "k" + code:
            return self.answer(403)
        if FakeIgor.reports[code]["bundle"] is not None:
            return self.answer(409)
        FakeIgor.reports[code]["bundle"] = body
        self.answer(204)

    def do_GET(self):
        code = self.path.split("/")[3]
        self.answer(200, {"code": code, "state": "NEW"}) if code in FakeIgor.reports else self.answer(404)


class ReportTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.server = HTTPServer(("127.0.0.1", 0), FakeIgor)
        threading.Thread(target=cls.server.serve_forever, daemon=True).start()
        cls.url = f"http://127.0.0.1:{cls.server.server_address[1]}"

    @classmethod
    def tearDownClass(cls):
        cls.server.shutdown()

    def setUp(self):
        self.dir = tempfile.TemporaryDirectory()
        self.config = Path(self.dir.name) / "openhd"
        (self.config / "logs").mkdir(parents=True)
        (self.config / "interface.json").write_text(json.dumps({"wb_frequency": 5180, "wifi_hotspot_password": "hunter22",
                                                                 "nested": {"api_token": "abc", "keep": 1, "enable_key_check": True}}))
        (self.config / "txrx.key").write_text("SECRET-LINK-KEY")
        (self.config / "logs" / "last_crash_20261210_openhd.log").write_text("boom\npsk=supersecret\nlat=47.123456 lon=8.654321\n")
        self.r = load(self.config)
        os.environ["OPENHD_IGOR_URL"] = self.url
        FakeIgor.reports.clear(); FakeIgor.fail_put = 0; FakeIgor.refuse_post = None
        FakeIgor.forget_put = False; FakeIgor.small = False; FakeIgor.redirect = False

    def tearDown(self):
        self.dir.cleanup()
        os.environ.pop("OPENHD_IGOR_URL", None)

    def contents(self, archive):
        with tarfile.open(archive) as tar:
            return {m.name.split("/", 1)[1]: tar.extractfile(m).read().decode() for m in tar.getmembers() if m.isfile()}

    def test_a_report_has_logs_and_settings_but_no_secrets(self):
        archive, manifest = self.r.collect(text="Picture froze", contact="pilot42", source="qopenhd", minutes=5)
        files = self.contents(archive)
        self.assertIn("manifest.json", files)
        self.assertIn("system.txt", files)
        self.assertIn("settings/interface.json", files)
        everything = "\n".join(files.values())
        for secret in ("SECRET-LINK-KEY", "hunter22", "supersecret", "47.123456", "8.654321", '"abc"'):
            self.assertNotIn(secret, everything)
        settings = json.loads(files["settings/interface.json"])
        self.assertEqual(5180, settings["wb_frequency"])
        self.assertEqual(1, settings["nested"]["keep"])
        self.assertTrue(settings["nested"]["enable_key_check"])  # switches stay readable
        self.assertNotIn("txrx.key", " ".join(files))
        self.assertIn("boom", files["earlier/last_crash_20261210_openhd.log"])
        self.assertEqual("qopenhd", manifest["source"])
        self.assertEqual(1, manifest["format"])
        self.assertIn(manifest["side"], ("", "air", "ground", "both"))
        self.assertEqual(json.loads(files["manifest.json"]), manifest)
        self.assertTrue(archive.with_suffix("").with_suffix(".json").exists())

    def test_sending_and_looking_up(self):
        (self.config / "report.json").write_text(json.dumps({"tester_token": "igor_t_x"}))
        archive, _ = self.r.collect(text="Hello")
        self.assertTrue(self.r.send_one(archive))
        self.assertEqual(1, len(FakeIgor.reports))
        sent = FakeIgor.reports["CODE0"]
        self.assertEqual("Hello", sent["manifest"]["text"])
        self.assertEqual("igor_t_x", sent["tester"])
        self.assertEqual(archive.read_bytes() if archive.exists() else None, None)  # gone from the outbox
        self.assertTrue(sent["bundle"].startswith(b"\x1f\x8b"))
        self.assertEqual([], list(self.r.OUTBOX.glob("*")))
        listed = json.loads(self.capture(lambda: self.r.main(["list"])))
        self.assertEqual("CODE0", listed["sent"][0]["code"])
        self.assertEqual("NEW", json.loads(self.capture(lambda: self.r.main(["status", "code0"])))["state"])

    def test_without_connection_it_waits_and_goes_later(self):
        archive, _ = self.r.collect(text="Offline on the field")
        os.environ["OPENHD_IGOR_URL"] = "http://127.0.0.1:9"  # nobody there
        self.assertFalse(self.r.send_one(archive))
        self.assertTrue(archive.exists())
        os.environ["OPENHD_IGOR_URL"] = self.url
        self.assertEqual(0, self.r.main(["send", "--all"]))
        self.assertEqual(1, len(FakeIgor.reports))

    def test_a_broken_upload_is_finished_without_a_second_report(self):
        archive, _ = self.r.collect(text="Bad link")
        FakeIgor.fail_put = 1
        self.assertFalse(self.r.send_one(archive))
        self.assertTrue(archive.exists())
        self.assertTrue(self.r.send_one(archive))
        self.assertEqual(1, len(FakeIgor.reports))
        self.assertIsNotNone(FakeIgor.reports["CODE0"]["bundle"])

    def test_refused_reports_do_not_block_the_outbox(self):
        archive, _ = self.r.collect(text="x")
        FakeIgor.refuse_post = 400
        self.assertFalse(self.r.send_one(archive))
        self.assertFalse(archive.exists())

    def test_crashes_are_kept_until_the_user_says_yes_and_not_in_a_loop(self):
        env = {"SERVICE_RESULT": "core-dump", "EXIT_STATUS": "SEGV"}
        with mock.patch.dict(os.environ, env), mock.patch.object(self.r, "crash_signature", return_value="openhd: SIGSEGV in foo (openhd)"):
            self.r.crash_hook(now=True)
            self.r.crash_hook(now=True)  # within the hour: nothing new
        pending = self.r.waiting(self.r.PENDING)
        self.assertEqual(1, len(pending))
        self.assertEqual(0, len(FakeIgor.reports))
        self.assertEqual("openhd: SIGSEGV in foo (openhd)", json.loads(self.capture(lambda: self.r.main(["list"])))["pending"][0]["signature"])
        # A normal restart is no crash
        with mock.patch.dict(os.environ, {"SERVICE_RESULT": "success", "EXIT_STATUS": "0"}):
            self.assertEqual(0, self.r.crash_hook(now=True))
        self.assertEqual(0, self.r.main(["send", "--pending"]))
        self.assertTrue(FakeIgor.reports["CODE0"]["manifest"]["crash"])

    def test_crash_signature_from_a_core_dump(self):
        info = """           PID: 1234 (openhd)
        Signal: 11 (SEGV)
                Stack trace of thread 1234:
                #0  0x0000007f8a1b2c3d raise (libc.so.6 + 0x2c3d)
                #1  0x0000005566aa1234 WBStreamTx::loop (/usr/local/bin/openhd + 0x1234)
                #2  0x0000005566aa5678 main (/usr/local/bin/openhd + 0x5678)"""
        with mock.patch.object(self.r, "run", return_value=info):
            self.assertEqual("openhd: SIGSEGV in WBStreamTx::loop (openhd)", self.r.crash_signature())
        with mock.patch.object(self.r, "run", return_value="No coredumps found."):
            self.assertEqual("openhd: signal ABRT", self.r.crash_signature("signal", "ABRT"))

    def test_scrubbing(self):
        self.assertEqual("password=<removed> rest", self.r.scrub("password=abc123 rest"))
        self.assertEqual('psk: <removed>', self.r.scrub('psk: "my wifi"'))
        self.assertEqual("home_position = <removed>", self.r.scrub("home_position = 47.1, 8.2, 400"))
        self.assertEqual("mcs=3 bitrate=8000", self.r.scrub("mcs=3 bitrate=8000"))
        self.assertEqual('nmcli dev wifi connect Home password <removed> ifname wlan0',
                         self.r.scrub('nmcli dev wifi connect Home password "my secret" ifname wlan0'))
        self.assertEqual("wifi-sec.psk <removed>", self.r.scrub("wifi-sec.psk hunter22"))

    def test_an_igor_without_reports_keeps_them_waiting(self):
        archive, _ = self.r.collect(text="x")
        FakeIgor.refuse_post = 404
        self.assertFalse(self.r.send_one(archive))
        self.assertTrue(archive.exists())

    def test_a_forgotten_report_is_sent_anew(self):
        archive, _ = self.r.collect(text="x")
        FakeIgor.forget_put = True
        self.assertFalse(self.r.send_one(archive))
        self.assertTrue(self.r.send_one(archive))
        self.assertEqual(2, len(FakeIgor.reports))
        self.assertIsNotNone(FakeIgor.reports["CODE1"]["bundle"])

    def test_broken_upload_state_does_not_block_the_queue(self):
        first, _ = self.r.collect(text="one")
        second, _ = self.r.collect(text="two")
        first.with_suffix("").with_suffix(".sending").write_text("")
        (self.r.OUTBOX / "zzz-broken.tar.gz").write_bytes(b"\x1f\x8b broken")
        self.r.main(["send", "--all"])
        self.assertEqual({"one", "two"}, {r["manifest"]["text"] for r in FakeIgor.reports.values()})
        self.assertEqual([], self.r.waiting(self.r.OUTBOX))

    def test_too_large_for_igor_stays_queued(self):
        archive, _ = self.r.collect(text="x")
        FakeIgor.small = True
        self.assertFalse(self.r.send_one(archive))
        self.assertTrue(archive.exists())

    def test_reports_made_in_the_same_second_stay_apart(self):
        with mock.patch.object(self.r.time, "strftime", return_value="20261210-120000"):
            a, _ = self.r.collect(text="a")
            b, _ = self.r.collect(text="b")
        self.assertNotEqual(a, b)
        self.assertEqual([], list(self.r.OUTBOX.glob(".*.part")))

    def test_never_over_plain_http_and_no_redirects(self):
        archive, _ = self.r.collect(text="x")
        self.assertFalse(self.r.send_one(archive, igor="http://igor.example"))
        FakeIgor.redirect = True
        self.assertFalse(self.r.send_one(archive))
        self.assertTrue(archive.exists())
        self.assertEqual(0, len(FakeIgor.reports))

    def test_persistent_logs_keep_their_end(self):
        log = Path(self.dir.name) / "big.log"
        log.write_text(("a" * 99 + "\n") * 30000 + "THE FAULT\n")
        self.assertTrue(self.r.read_tail(log).rstrip().endswith("THE FAULT"))

    def test_a_cut_line_does_not_leak_its_secret(self):
        log = Path(self.dir.name) / "cut.log"
        line = 'run_command nmcli dev wifi connect Home password "hunter22"\n'
        log.write_text(line + "x" * 100 + "\n")
        cut = self.r.read_tail(log, limit=len("hunter22\"\n") + 101)
        self.assertNotIn("hunter22", cut)
        self.assertNotIn("hunter22", self.r.tail(self.r.scrub("a" * 50 + "\npsk=hunter22 and more\n" + "b" * 30), limit=45))

    def test_parallel_senders_keep_every_entry(self):
        import concurrent.futures
        made = [self.r.collect(text=f"r{i}")[0] for i in range(4)]
        with concurrent.futures.ThreadPoolExecutor(4) as pool:
            list(pool.map(self.r.send_one, made))
        listed = json.loads(self.capture(lambda: self.r.main(["list"])))
        self.assertEqual(4, len(listed["sent"]))
        self.assertEqual(4, len(FakeIgor.reports))

    def test_killed_collections_are_cleaned_up(self):
        self.r.OUTBOX.mkdir(parents=True, exist_ok=True)
        old = self.r.OUTBOX / ".openhd-report-x.tar.gz.part"
        old.write_bytes(b"half")
        os.utime(old, (time.time() - 7200, time.time() - 7200))
        fresh = self.r.OUTBOX / ".openhd-report-y.tar.gz.part"
        fresh.write_bytes(b"busy")
        self.r.collect(text="x")
        self.assertFalse(old.exists())
        self.assertTrue(fresh.exists())

    @staticmethod
    def capture(job):
        import contextlib
        import io
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            job()
        return out.getvalue().strip().splitlines()[-1]


if __name__ == "__main__":
    unittest.main()
