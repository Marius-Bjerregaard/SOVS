#!/usr/bin/env python3
# Tests for the build server's job handling (plain python3, no container).
import os, sys, tempfile, threading, time, unittest, urllib.request

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import server


class Handler(server.Handler):
    # The two streams run a harmless command instead of git and make.
    job = "echo built"

    def _build_stream(self):
        self._sse_exec(self.job, "build")

    def _sync_stream(self):
        self._sse_exec("echo synced", "sync")


class ServerTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.saved = server.PROJECT_DIR, server.BUILDING_FILE
        server.PROJECT_DIR = self.tmp.name
        server.BUILDING_FILE = os.path.join(self.tmp.name, ".building")
        self.httpd = server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        threading.Thread(target=self.httpd.serve_forever, daemon=True).start()

    def tearDown(self):
        self.httpd.shutdown()
        self.httpd.server_close()
        server.PROJECT_DIR, server.BUILDING_FILE = self.saved
        Handler.job = "echo built"
        self.tmp.cleanup()

    def open(self, path):
        opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))
        return opener.open("http://127.0.0.1:%d%s" % (self.httpd.server_port, path), timeout=20)

    def get(self, path):
        with self.open(path) as r:
            return r.read().decode("utf-8")

    def read_until(self, stream, text):
        seen = b""
        for line in stream:
            seen += line
            if text in line:
                return
        self.fail("stream ended: %r" % seen)

    def wait_for(self, what, message):
        end = time.time() + 10
        while not what():
            self.assertLess(time.time(), end, message)
            time.sleep(0.05)

    def test_one_job_at_a_time(self):
        go = os.path.join(self.tmp.name, "go")
        Handler.job = "echo running; while [ ! -e '%s' ]; do sleep 0.05; done" % go
        build = self.open("/api/build/stream")
        self.read_until(build, b"running")
        self.assertIn("__ERROR__", self.get("/api/sync/stream"))
        self.assertIn("__ERROR__", self.get("/api/build/stream"))
        open(go, "w").close()
        self.assertIn(b"__DONE__ exit=0", build.read())
        build.close()
        self.wait_for(lambda: not server.JOB_LOCK.locked(), "lock not released")
        self.assertIn("synced", self.get("/api/sync/stream"))

    def test_closed_page_stops_the_whole_build(self):
        # A child of the shell, as make is. The output makes the server notice
        # that the page is gone.
        pidfile = os.path.join(self.tmp.name, "pid")
        Handler.job = ("sh -c 'echo $$ > \"%s\"; while :; do echo line; sleep 0.05; done'; "
                           "echo after" % pidfile)
        build = self.open("/api/build/stream")
        self.read_until(build, b"data: line")
        with open(pidfile) as f:
            child = int(f.read())
        build.close()
        self.wait_for(lambda: not server.JOB_LOCK.locked(), "job still running")

        def gone():
            try:
                os.kill(child, 0)
            except ProcessLookupError:
                return True
            try:   # a killed child may wait for init to reap it
                with open("/proc/%d/stat" % child) as f:
                    return f.read().rsplit(")", 1)[1].split()[0] == "Z"
            except OSError:
                return False
        self.wait_for(gone, "the shell's child still runs")

    def test_stale_building_file_is_removed_at_start(self):
        with open(server.BUILDING_FILE, "w") as f:
            f.write("abc 2026-01-01T00:00:00Z\n")
        server.clear_stale_building()
        self.assertFalse(os.path.exists(server.BUILDING_FILE))
        server.clear_stale_building()   # nothing there: fine too


if __name__ == "__main__":
    unittest.main()
