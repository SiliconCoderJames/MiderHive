#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Extract an AppImage and run its platformd through the Linux health smoke test.

Avoids FUSE at runtime by using --appimage-extract. The GUI is not launched here;
this proves the bundled Qt/OpenSSL/runtime dependencies are sufficient for the
headless service, which is what the AppImage needs to be useful at all.

Exit codes: 0 = healthy; 1 = extraction/health failure; 2 = bad arguments.
"""
import argparse
import os
import shutil
import subprocess
import sys
import tempfile

if hasattr(sys.stdout, "reconfigure"):
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--appimage", required=True)
    ap.add_argument("--version", default="1.7.0-rc1")
    ap.add_argument("--timeout", type=int, default=45)
    args = ap.parse_args()

    appimage = os.path.abspath(args.appimage)
    if not os.path.isfile(appimage):
        print(f"AppImage not found: {appimage}")
        return 2

    work = tempfile.mkdtemp(prefix="miderhive-appimage-smoke-")
    try:
        env = os.environ.copy()
        env["APPIMAGE_EXTRACT_AND_RUN"] = "1"
        extract = subprocess.run([appimage, "--appimage-extract"], cwd=work,
                                 env=env, capture_output=True, text=True,
                                 encoding="utf-8", errors="replace", timeout=120)
        if extract.returncode != 0:
            print("AppImage extraction failed:")
            print((extract.stdout or "") + (extract.stderr or ""))
            return 1
        platformd = os.path.join(work, "squashfs-root", "usr", "bin", "platformd")
        if not os.path.isfile(platformd):
            print(f"extracted AppImage has no platformd: {platformd}")
            return 1
        libdir = os.path.join(work, "squashfs-root", "usr", "lib")
        smoke_env = os.environ.copy()
        if os.path.isdir(libdir):
            smoke_env["LD_LIBRARY_PATH"] = libdir + os.pathsep + smoke_env.get("LD_LIBRARY_PATH", "")
        smoke = subprocess.run(
            [sys.executable, os.path.join(ROOT, "scripts", "linux_smoke_test.py"),
             "--platformd", platformd, "--version", args.version,
             "--timeout", str(args.timeout)],
            env=smoke_env, text=True, encoding="utf-8", errors="replace")
        return smoke.returncode
    finally:
        shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
