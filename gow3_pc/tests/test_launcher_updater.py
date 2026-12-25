"""The launcher's own updates (launcher/updater.py, tools/apply_update.py): the cleanup of update\\ at
the launcher's start leaves an update under way alone."""
from paths import ROOT
import hashlib
import http.server
import io
import os
import shutil
import subprocess
import sys
import tempfile
import threading
import unittest
import zipfile
from pathlib import Path
from unittest import mock

for folder in ("launcher", "tools"):
    sys.path.insert(0, str(ROOT.parent / folder))
import apply_update  # noqa: E402
import updater  # noqa: E402


def _package():
    data = io.BytesIO()
    with zipfile.ZipFile(data, "w") as package:
        for name in updater.REQUIRED:
            package.writestr(f"TLOU-Remastered/{name}", "9.9.9" if name == "VERSION" else name * 20000)
    return data.getvalue()


class UpdateFolderTests(unittest.TestCase):
    def setUp(self):
        self.root = Path(tempfile.mkdtemp(prefix="tlou-updater-test-"))
        self.addCleanup(shutil.rmtree, self.root, True)
        self.folder = self.root / "update"
        self.note = self.folder / updater.BUSY

    def serve(self):
        """The release, as latest_release() gives it, from a server on this PC."""
        data = _package()

        class Handler(http.server.BaseHTTPRequestHandler):
            def do_GET(self):
                self.send_response(200)
                self.end_headers()
                self.wfile.write(data)

            def log_message(self, *args):
                pass

        server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.addCleanup(server.server_close)
        self.addCleanup(server.shutdown)
        threading.Thread(target=server.serve_forever, daemon=True).start()
        environment = mock.patch.dict(os.environ, {"TLOU_UPDATE_API": "http://127.0.0.1"})
        environment.start()
        self.addCleanup(environment.stop)
        return {"version": (9, 9, 9), "url": f"http://127.0.0.1:{server.server_port}/", "size": len(data),
                "sha256": hashlib.sha256(data).hexdigest()}

    def leftovers(self):
        (self.folder / "old/launcher").mkdir(parents=True)
        (self.folder / "old/launcher/updater.py").write_text("old")
        (self.folder / updater.ASSET).write_text("zip")

    def ended_process(self):
        process = subprocess.Popen([sys.executable, "-c", ""])
        process.wait()
        return process.pid

    def test_cleanup_during_the_download_and_the_unpacking(self):
        release = self.serve()
        archive = updater.download(release, self.root, lambda done, total: updater.cleanup(self.root))
        updater.cleanup(self.root)
        self.assertTrue(archive.is_file())
        staged = updater.stage(archive, self.root, release["version"])
        updater.cleanup(self.root)
        self.assertEqual([name for name in updater.REQUIRED if not (staged / name).is_file()], [])

    def test_download_waits_for_a_cleanup_that_has_begun(self):
        release = self.serve()
        self.leftovers()
        began, go_on = threading.Event(), threading.Event()
        rmtree = shutil.rmtree

        def slow(*args, **kwargs):
            began.set()
            go_on.wait(20)
            rmtree(*args, **kwargs)

        results = []
        with mock.patch.object(updater.shutil, "rmtree", slow):
            cleaning = threading.Thread(target=updater.cleanup, args=(self.root,))
            cleaning.start()
            self.assertTrue(began.wait(20))
            updating = threading.Thread(target=lambda: results.append(updater.download(release, self.root)))
            updating.start()
            updating.join(0.3)
            self.assertEqual((results, self.note.exists()), ([], False))
            go_on.set()
            cleaning.join(20)
            updating.join(20)
        self.assertTrue(results and results[0].is_file())
        self.assertFalse((self.folder / "old").exists())

    def test_what_a_closed_launcher_left_is_removed(self):
        for text in (str(self.ended_process()), "", "not a number", "0", "-1", None):
            with self.subTest(note=text):
                self.leftovers()
                if text is not None:
                    self.note.write_text(text)
                updater.cleanup(self.root)
                self.assertFalse(self.folder.exists())

    def test_installer_keeps_other_launchers_out_until_it_ends(self):
        self.leftovers()
        self.note.write_text(str(self.ended_process()))   # the launcher that downloaded it has closed
        seen = []

        def install(root, staged, status):
            updater.cleanup(self.root)
            seen.append((self.note.read_text(), (self.folder / "old/launcher/updater.py").is_file()))

        for error in (None, OSError("a file is in use")):
            with mock.patch.object(apply_update, "apply", side_effect=error or install), \
                    mock.patch.object(sys, "argv", ["apply_update.py", "--root", str(self.root), "--no-restart", "--quiet"]), \
                    mock.patch("sys.stdout", io.StringIO()), mock.patch("sys.stderr", io.StringIO()):
                self.assertEqual(apply_update.main(), 1 if error else 0)
            self.assertFalse(self.note.exists())
        self.assertEqual(seen, [(str(os.getpid()), True)])
        self.assertEqual(updater.BUSY, apply_update.BUSY)
        updater.cleanup(self.root)
        self.assertFalse(self.folder.exists())


if __name__ == "__main__":
    unittest.main()
