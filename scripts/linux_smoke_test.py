#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Linux packaging smoke test: start platformd in a scratch home and check /api/health.

Used by CI after building, and by appimage_smoke.py after extracting an AppImage.
The GUI is covered separately by gui_selftest/ui_harness; this test intentionally
uses platformd so it does not need a display or an interactive onboarding dialog.

Exit codes: 0 = healthy and version matches; 1 = startup/health/version failure;
2 = bad arguments / missing binary.
"""
import argparse
import json
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import time
import urllib.request

if hasattr(sys.stdout, "reconfigure"):
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")


def free_port() -> int:
    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


def health(port: int, timeout: float = 2.0):
    opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))
    with opener.open(f"http://127.0.0.1:{port}/api/health", timeout=timeout) as r:
        return json.loads(r.read().decode("utf-8"))


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--platformd", default="build/linux-release/src/cli/platformd")
    ap.add_argument("--version", default="1.7.0-rc1")
    ap.add_argument("--timeout", type=int, default=30)
    ap.add_argument("--keep", action="store_true")
    args = ap.parse_args()

    exe = os.path.abspath(args.platformd)
    if not os.path.isfile(exe) or not os.access(exe, os.X_OK):
        print(f"platformd not found or not executable: {exe}")
        return 2

    home = tempfile.mkdtemp(prefix="miderhive-linux-smoke-")
    port = free_port()
    env = os.environ.copy()
    env["MIDERHIVE_HOME"] = home
    env["MIDERHIVE_PORT"] = str(port)
    env["MIDERHIVE_MASTER_KEY"] = "linux-smoke-master-key-not-a-secret"
    log_path = os.path.join(home, "platformd.log")
    log = open(log_path, "wb")
    proc = subprocess.Popen([exe], env=env, stdout=log, stderr=subprocess.STDOUT)
    try:
        deadline = time.time() + args.timeout
        last = None
        while time.time() < deadline:
            if proc.poll() is not None:
                print(f"platformd exited early with code {proc.returncode}; log:")
                print(open(log_path, encoding="utf-8", errors="replace").read())
                return 1
            try:
                data = health(port)
                # Health responses use the platform envelope: {code, data:{service,version}}.
                version = str(data.get("data", {}).get("version", data.get("version", "")))
                if version != args.version:
                    print(f"health version mismatch: expected {args.version}, got {version!r}")
                    return 1
                print(f"PASS: platformd healthy on 127.0.0.1:{port}, version {version}")
                return 0
            except Exception as e:  # noqa: BLE001 - startup polling
                last = e
                time.sleep(0.5)
        print(f"platformd did not become healthy within {args.timeout}s: {last}")
        print(open(log_path, encoding="utf-8", errors="replace").read())
        return 1
    finally:
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
        log.close()
        if args.keep:
            print(f"[keep] data home: {home}")
        else:
            shutil.rmtree(home, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
