#!/usr/bin/env python3
#
# Minimal build+flash web UI for the OVMS V3 firmware.
# Runs INSIDE the ovms-buildflash image (espressif/idf:release-v3.3 with the IDF
# swapped for OVMS's own fork, see Dockerfile), so make + toolchain are set up
# by the image entrypoint and this server's subprocesses inherit that env.
#
# /project is the SOVS-firmware repo. The official OVMS tree is the UNMODIFIED
# git submodule /project/ovms; it is built through /project/make.sh, which adds
# SOVS's sdkconfig, partition table and extra components from the outside.
#
#   GET /                     -> the UI (Build + Flash buttons)
#   GET /api/build/stream     -> Server-Sent Events: runs `make`, streams output
#   GET /api/sync/stream      -> SSE: git fetch + reset --hard origin/<branch> + submodules (no build)
#   GET /manifest.json        -> ESP Web Tools manifest (points at the built bins)
#   GET /firmware/<name>      -> serves a flash artifact from build/
#
import os, json, glob, signal, subprocess, queue, threading
from http.server import BaseHTTPRequestHandler, HTTPServer
from socketserver import ThreadingMixIn

class ThreadingHTTPServer(ThreadingMixIn, HTTPServer):
    daemon_threads = True

PROJECT_DIR = "/project/ovms/vehicle/OVMS.V3"
# Branch of SOVS-firmware the build server follows (Sync / Build).
BRANCH      = os.environ.get("BUILDFLASH_BRANCH", "main")
BUILD_DIR   = os.path.join(PROJECT_DIR, "build")
WEB_DIR     = os.path.join(os.path.dirname(os.path.abspath(__file__)), "web")
PORT        = 8000

# (served name, candidate paths under build/, flash offset)
# The partition-table binary is named after the CSV in IDF v3.3 make builds
# (e.g. partitions4M.bin), NOT partitions.bin — so we glob partitions*.bin as a
# catch-all. partition_table/partition-table.bin is the IDF4+/CMake layout.
PARTS = [
    ("bootloader.bin", ["bootloader/bootloader.bin"],                          0x1000),
    ("partitions.bin", ["partitions*.bin", "partition_table/partition-table.bin"], 0x8000),
    ("ovms3.bin",      ["ovms3.bin"],                                          0x10000),
]

# Archive of successful builds (newest first), so the page can show the
# current/previous build and flash any of the last ARCHIVE_KEEP builds.
ARCHIVE_DIR   = os.path.join(BUILD_DIR, "archive")
ARCHIVE_INDEX = os.path.join(ARCHIVE_DIR, "index.json")
ARCHIVE_KEEP  = 10
BUILDING_FILE = os.path.join(BUILD_DIR, ".building")     # "<commit> <utc>" while a build runs
LAST_RESULT   = os.path.join(BUILD_DIR, ".last_result")  # "<commit> <rc> <utc>"

# Build and sync work in the same checkout: only one of them at a time.
JOB_LOCK = threading.Lock()

def clear_stale_building():
    # At server start nothing can be building: a file left by a container that
    # was stopped in the middle of a build would show a build that never ends.
    try: os.remove(BUILDING_FILE)
    except OSError: pass

def git_out(*args, timeout=20):
    try:
        r = subprocess.run(["git", "-C", "/project"] + list(args),
                           stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                           universal_newlines=True, timeout=timeout,
                           encoding="utf-8", errors="replace")
        return r.stdout.strip() if r.returncode == 0 else ""
    except Exception:
        return ""

def load_archive():
    try:
        with open(ARCHIVE_INDEX) as f:
            return json.load(f)
    except (OSError, ValueError):
        return []

def archive_build():
    # Called (as `server.py --archive`) at the end of a successful build.
    import shutil, datetime
    src = os.path.join(BUILD_DIR, "ovms3.bin")
    commit = git_out("rev-parse", "HEAD")
    if not commit or not os.path.isfile(src):
        return 1
    os.makedirs(ARCHIVE_DIR, exist_ok=True)
    shutil.copyfile(src, os.path.join(ARCHIVE_DIR, commit + ".bin"))
    entry = {"commit": commit,
             "subject": git_out("log", "-1", "--format=%s", commit),
             "built_at": datetime.datetime.utcnow().strftime("%Y-%m-%dT%H:%M:%SZ"),
             "size": os.path.getsize(src)}
    idx = [e for e in load_archive() if e.get("commit") != commit]
    idx.insert(0, entry)
    for old in idx[ARCHIVE_KEEP:]:
        try: os.remove(os.path.join(ARCHIVE_DIR, old["commit"] + ".bin"))
        except OSError: pass
    idx = idx[:ARCHIVE_KEEP]
    tmp = ARCHIVE_INDEX + ".tmp"
    with open(tmp, "w") as f:
        json.dump(idx, f, indent=1)
    os.replace(tmp, ARCHIVE_INDEX)
    print("Arkiveret build %s (%s)" % (commit[:9], entry["subject"]), flush=True)
    return 0

def find_build_file(candidates):
    for rel in candidates:
        p = os.path.join(BUILD_DIR, rel)
        if "*" in rel:  # glob pattern (e.g. partitions*.bin)
            matches = sorted(glob.glob(p))
            if matches:
                return matches[0]
        elif os.path.isfile(p):
            return p
    return None

class Handler(BaseHTTPRequestHandler):
    # Cloudflare (and most reverse proxies) require HTTP/1.1; the stdlib
    # default of HTTP/1.0 makes the proxy reject the upstream (502/520).
    protocol_version = "HTTP/1.1"

    def _send(self, code, ctype, body=b"", headers=None):
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        for k, v in (headers or {}).items():
            self.send_header(k, v)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        if body:
            self.wfile.write(body)

    def do_GET(self):
        path = self.path.split("?")[0]
        if path in ("/", "/index.html"):
            with open(os.path.join(WEB_DIR, "index.html"), "rb") as f:
                self._send(200, "text/html; charset=utf-8", f.read())
        elif path == "/manifest.json":
            # ESP Web Tools manifest — used ONLY by the "Full flash" button
            # (bootloader + partition table + app). The "Opdatér firmware"
            # (keep-config) button does NOT use a manifest: it drives esptool-js
            # directly in web/index.html with eraseAll:false. See README for why
            # an app-only ESP Web Tools manifest force-wiped config on non-Improv
            # devices (new_install_prompt_erase:false -> default full erase).
            self._send(200, "application/json", json.dumps(self._manifest()).encode())
        elif path.startswith("/firmware/"):
            self._serve_firmware(path[len("/firmware/"):])
        elif path == "/api/build/stream":
            self._build_stream()
        elif path == "/api/sync/stream":
            self._sync_stream()
        elif path == "/api/builds":
            self._send(200, "application/json", json.dumps(self._builds()).encode(),
                       {"Cache-Control": "no-store"})
        elif path == "/api/flash/check":
            self._send(200, "application/json", json.dumps(self._flash_check()).encode())
        elif path == "/api/flash/done":
            self._flash_done()
        elif path == "/api/build/check":
            self._send(200, "application/json", json.dumps(self._build_check()).encode())
        else:
            self._send(404, "text/plain", b"not found")

    def _manifest(self):
        # Full-flash manifest: bootloader + partition table + app. This is a
        # first-install / blank-module path, so a full erase here is intended
        # (new_install_prompt_erase:false => ESP Web Tools full-erases a
        # non-Improv device before writing — exactly what a clean install wants).
        parts = [{"path": f"firmware/{n}", "offset": off}
                 for (n, cands, off) in PARTS if find_build_file(cands)]
        return {
            "name": "OVMS e-Golf (SOVS-firmware)",
            "version": "3.3.x-dev",
            "new_install_prompt_erase": False,
            "builds": [{"chipFamily": "ESP32", "parts": parts}],
        }

    def _serve_firmware(self, name):
        # /firmware/ovms3.bin?commit=<sha> -> that archived build
        q = self.path.split("?", 1)[1] if "?" in self.path else ""
        want = ""
        for kv in q.split("&"):
            if kv.startswith("commit="):
                want = "".join(c for c in kv[7:] if c in "0123456789abcdef")[:40]
        if name == "ovms3.bin" and want:
            p = os.path.join(ARCHIVE_DIR, want + ".bin")
            if os.path.isfile(p):
                with open(p, "rb") as f:
                    self._send(200, "application/octet-stream", f.read(),
                               {"X-Built-Commit": want, "Cache-Control": "no-store"})
            else:
                self._send(404, "text/plain", b"build not in archive")
            return
        for (n, cands, _off) in PARTS:
            if n == name and find_build_file(cands):
                with open(find_build_file(cands), "rb") as f:
                    self._send(200, "application/octet-stream", f.read(),
                               {"X-Built-Commit": self._read_first(self.BUILT_COMMIT_FILE),
                                "Cache-Control": "no-store"})
                return
        self._send(404, "text/plain", b"artifact missing - run Build first")

    def _sse_exec(self, cmd, intro):
        # Shared Server-Sent-Events plumbing: stream a shell command's combined
        # stdout/stderr line-by-line, then a final "__DONE__ exit=N" marker.
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Cache-Control", "no-cache")
        self.send_header("X-Accel-Buffering", "no")  # discourage proxy buffering
        # No Content-Length on a stream: under HTTP/1.1 we must signal the body
        # ends at connection close, else the client waits forever for more.
        self.send_header("Connection", "close")
        self.end_headers()
        self.close_connection = True

        def emit(line):
            self.wfile.write(f"data: {line}\n\n".encode("utf-8", "replace"))
            self.wfile.flush()

        if not JOB_LOCK.acquire(blocking=False):
            try: emit("__ERROR__ Et build eller en sync kører allerede. Vent, til det er færdigt.")
            except OSError: pass
            return

        proc = None
        try:
            emit(intro)
            proc = subprocess.Popen(
                cmd,
                cwd=PROJECT_DIR, shell=True, stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT, universal_newlines=True, bufsize=1,
                # The IDF image has no UTF-8 locale (Python 3.6 defaults to ASCII),
                # so any non-ASCII byte in the output (e.g. the unit tests' "°C"
                # / "—") crashed the stream. Decode as UTF-8, never fail.
                encoding="utf-8", errors="replace",
                start_new_session=True,   # own process group, see killpg below
            )
            # Read the build output on a thread so we can send an SSE keepalive
            # comment while a long compile (e.g. duktape) prints nothing — the
            # reverse proxy otherwise drops the idle stream after ~100 s, which
            # shows "forbindelse tabt" and kills the build.
            q = queue.Queue()
            def _reader():
                for ln in proc.stdout:
                    q.put(ln)
                q.put(None)
            threading.Thread(target=_reader, daemon=True).start()
            while True:
                try:
                    ln = q.get(timeout=15)
                except queue.Empty:
                    self.wfile.write(b": keepalive\n\n")
                    self.wfile.flush()
                    continue
                if ln is None:
                    break
                emit(ln.rstrip("\n"))
            emit("__DONE__ exit=%d" % proc.wait())
        except BrokenPipeError:
            pass
        except Exception as e:  # noqa
            try: emit("__ERROR__ %s" % e)
            except Exception: pass
        finally:
            # Browser gone (tab closed, laptop asleep, proxy timeout): the build
            # would die on SIGPIPE anyway — stop it cleanly and reap it, so it
            # doesn't linger as a zombie. The whole group: killing only the shell
            # leaves make and the compilers running.
            if proc is not None and proc.poll() is None:
                try:
                    os.killpg(proc.pid, signal.SIGKILL)
                    proc.wait(timeout=10)
                except Exception:
                    pass
                if BUILDING_FILE in cmd:   # killed build: not running any more
                    try: os.remove(BUILDING_FILE)
                    except OSError: pass
            JOB_LOCK.release()

    # Refresh the checkout to the latest pushed commit. `git -C /project` runs at
    # the repo root, and `origin` (http://gitea:3000/...) resolves from INSIDE the
    # container even though it doesn't from the Docker host shell.
    # The OVMS submodule is then moved to the commit SOVS-firmware pins.
    _GIT_PULL = ("git -C /project fetch origin && "
                 "git -C /project reset --hard origin/" + BRANCH + " && "
                 "git -C /project submodule sync --recursive && "
                 "git -C /project submodule update --init --recursive --force")

    # File in build/ holding the commit the current ovms3.bin was built from
    # (written only after a successful build).
    BUILT_COMMIT_FILE = os.path.join(BUILD_DIR, ".built_commit")

    @staticmethod
    def _git(*args, timeout=20):
        try:
            r = subprocess.run(["git", "-C", "/project"] + list(args),
                               stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                               universal_newlines=True, timeout=timeout,
                           encoding="utf-8", errors="replace")
            return r.stdout.strip() if r.returncode == 0 else ""
        except Exception:
            return ""

    # Commit last flashed from this page ("Opdatér firmware"), with UTC time.
    FLASHED_FILE = os.path.join(BUILD_DIR, ".flashed_commit")

    @staticmethod
    def _read_first(path):
        try:
            with open(path) as f:
                return f.read().split("\n")[0].strip()
        except OSError:
            return ""

    def _builds(self):
        def parts(path, n):
            return (self._read_first(path).split() + [""] * n)[:n]
        b_commit, b_at = parts(BUILDING_FILE, 2)
        r_commit, r_rc, r_at = parts(LAST_RESULT, 3)
        f_commit, f_at = parts(self.FLASHED_FILE, 2)
        head = git_out("rev-parse", "HEAD")
        return {
            "head": head, "head_subject": git_out("log", "-1", "--format=%s") if head else "",
            "building": ({"commit": b_commit, "started": b_at,
                          "subject": git_out("log", "-1", "--format=%s", b_commit)}
                         if b_commit else None),
            "last_result": ({"commit": r_commit, "ok": r_rc == "0", "at": r_at}
                            if r_commit else None),
            "builds": load_archive(),
            "flashed": {"commit": f_commit, "at": f_at} if f_commit else None,
        }

    def _flash_check(self):
        # Asked by the UI before flashing. The rules (enforced in the page):
        #  - no valid build (last build failed/aborted, or none)  -> refuse
        #  - built commit != synced checkout                      -> refuse
        #  - built commit == last flashed commit                  -> ask first
        head  = self._git("rev-parse", "HEAD")
        built = self._read_first(self.BUILT_COMMIT_FILE) if find_build_file(["ovms3.bin"]) else ""
        fl = self._read_first(self.FLASHED_FILE).split()
        flashed, flashed_at = (fl + ["", ""])[:2]
        subject = self._git("log", "-1", "--format=%s", built) if built else ""
        return {"head": head, "built": built, "subject": subject,
                "flashed": flashed, "flashed_at": flashed_at,
                "valid_build": bool(built),
                "build_matches_head": bool(built) and built == head,
                "already_flashed": bool(built) and built == flashed}

    def _flash_done(self):
        q = self.path.split("?", 1)[1] if "?" in self.path else ""
        commit = ""
        for kv in q.split("&"):
            if kv.startswith("commit="):
                commit = "".join(c for c in kv[7:] if c in "0123456789abcdef")[:40]
        if commit:
            import datetime
            with open(self.FLASHED_FILE, "w") as f:
                f.write("%s %s\n" % (commit,
                        datetime.datetime.utcnow().strftime("%Y-%m-%dT%H:%M:%SZ")))
        self._send(200, "application/json", json.dumps({"ok": bool(commit)}).encode())

    def _build_check(self):
        # Asked by the UI before a build: which commit would be built, and was
        # exactly that commit already built? Also flags a checkout that is
        # behind Gitea (the "built an old version" trap).
        will_pull = os.environ.get("BUILDFLASH_GIT_PULL") == "1"
        self._git("fetch", "-q", "origin")          # best effort, read-only
        head   = self._git("rev-parse", "HEAD")
        remote = self._git("rev-parse", "origin/" + BRANCH)
        target = remote if (will_pull and remote) else head
        built = ""
        try:
            if find_build_file(["ovms3.bin"]):
                with open(self.BUILT_COMMIT_FILE) as f:
                    built = f.read().strip()
        except OSError:
            pass
        subject = self._git("log", "-1", "--format=%s", target) if target else ""
        return {"head": head, "remote": remote, "target": target, "built": built,
                "will_pull": will_pull, "subject": subject,
                "already_built": bool(target) and target == built}

    def _build_stream(self):
        # Parallel jobs: each cc1plus can take ~0.5-1 GB, so too many jobs on a
        # memory-tight LXC swaps hard or gets compilers OOM-killed. Default caps
        # at 4; override with BUILDFLASH_JOBS.
        try:
            n = int(os.environ.get("BUILDFLASH_JOBS", "0"))
        except ValueError:
            n = 0
        if n <= 0:
            n = min(os.cpu_count() or 4, 4)
        # `make defconfig` non-interactively fills in any (NEW) Kconfig symbols
        # with their defaults — without it the build tries to open menuconfig,
        # sees no TTY, and aborts before producing auto.conf.
        # .built_commit exists ONLY after a fully successful build: it is removed
        # when a build starts, so a failed or aborted build leaves "no valid
        # build" and the flash button refuses the stale/half-written ovms3.bin.
        makecmd = ("/project/make.sh defconfig && /project/make.sh -j%d && "
                   "git -C /project rev-parse HEAD > %s" % (n, self.BUILT_COMMIT_FILE))
        # Run the e-Golf unit tests (host g++, a few seconds) BEFORE building, so
        # a change that breaks the CAN decode / OCU logic never reaches the module.
        # A failing test aborts the build (non-zero exit). Escape hatch:
        # BUILDFLASH_SKIP_TESTS=1 in the container environment.
        if os.environ.get("BUILDFLASH_SKIP_TESTS") != "1":
            makecmd = ("echo '== e-Golf unit tests ==' && "
                       "/project/test.sh && "
                       "echo '== tests OK, building ==' && " + makecmd)
        # On the build server (BUILDFLASH_GIT_PULL=1) refresh to the latest pushed
        # commit before building, so "Build" always builds whatever was last
        # pushed to Gitea. Skipped elsewhere (e.g. a laptop) so it never discards
        # uncommitted local work.
        makecmd = "rm -f %s && %s" % (self.BUILT_COMMIT_FILE, makecmd)
        # Track the running build (.building) and the result (.last_result), and
        # archive a successful build so it can be shown/flashed later.
        utc = "$(date -u +%Y-%m-%dT%H:%M:%SZ)"
        makecmd = ('echo "$(git -C /project rev-parse HEAD) ' + utc + '" > ' + BUILDING_FILE +
                   " && " + makecmd +
                   " && python3 /project/tools/buildflash/server.py --archive"
                   "; rc=$?; echo \"$(git -C /project rev-parse HEAD) $rc " + utc + '" > ' +
                   LAST_RESULT + "; rm -f " + BUILDING_FILE + "; exit $rc")
        if os.environ.get("BUILDFLASH_GIT_PULL") == "1":
            self._sse_exec(self._GIT_PULL + " && " + makecmd,
                           "Updating from Gitea, then building (%s)..." % makecmd)
        else:
            self._sse_exec(makecmd, "Starting build (%s)..." % makecmd)

    def _sync_stream(self):
        # Sync ONLY: pull the latest code from Gitea, no build. Lets you update
        # the server checkout (code + web UI) after a push without recompiling
        # the firmware — and without host-side git (the host can't resolve the
        # `gitea` service name; the container can).
        if os.environ.get("BUILDFLASH_GIT_PULL") == "1":
            self._sse_exec(self._GIT_PULL,
                           "Henter seneste kode fra Gitea (%s)..." % self._GIT_PULL)
        else:
            # Safety: only the build server may hard-reset the tree; on a laptop
            # this would discard uncommitted local work.
            self._sse_exec(
                "echo 'Sync er slaaet fra her (BUILDFLASH_GIT_PULL != 1) - "
                "ville kassere lokale aendringer; kun build-serveren synker.'",
                "Sync...")

    def log_message(self, *_a):
        pass

if __name__ == "__main__":
    import sys
    if "--archive" in sys.argv:
        sys.exit(archive_build())
    clear_stale_building()
    print(f"OVMS build/flash UI listening on :{PORT}", flush=True)
    ThreadingHTTPServer(("0.0.0.0", PORT), Handler).serve_forever()
