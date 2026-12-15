#!/usr/bin/env bash
# Linux 离线依赖预取：把 FetchContent 会用到的四个依赖放到 vendor/。
# 与 scripts/fetch-deps.ps1 对齐（版本/commit 同源），断网构建也能 configure。
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
VENDOR="$ROOT/vendor"
mkdir -p "$VENDOR"

clone_dep() {
    local name="$1" url="$2" tag="$3"
    local dest="$VENDOR/$name"
    if [ -d "$dest/.git" ]; then
        echo "[skip] $name already vendored"
        return
    fi
    rm -rf "$dest"
    local ok=0
    for i in 1 2 3 4 5; do
        echo "[clone $i/5] $url -> $dest"
        if git clone --quiet --depth 1 --branch "$tag" "$url" "$dest"; then
            ok=1
            break
        fi
        rm -rf "$dest"
        sleep $((10 * i))
    done
    if [ "$ok" -ne 1 ]; then
        echo "failed to vendor $name after 5 attempts" >&2
        exit 1
    fi
}

clone_dep sqlite-vec  https://github.com/asg017/sqlite-vec.git    v0.1.6
clone_dep cpp-httplib https://github.com/yhirose/cpp-httplib.git v0.16.3
clone_dep json        https://github.com/nlohmann/json.git       v3.11.3

SQLITE_VERSION=3460100
SQLITE_URL="https://www.sqlite.org/2024/sqlite-amalgamation-${SQLITE_VERSION}.zip"
SQLITE_SHA256="77823cb110929c2bcb0f5d48e4833b5c59a8a6e40cdea3936b99e199dbbe5784"
SQLITE_DIR="$VENDOR/sqlite"

if [ -f "$SQLITE_DIR/sqlite3.c" ]; then
    echo "[skip] sqlite amalgamation already vendored"
else
    tmp="$(mktemp -d)"
    trap 'rm -rf "$tmp"' EXIT
    zip="$tmp/sqlite.zip"
    echo "[download] $SQLITE_URL"
    curl -fsSL --retry 5 --retry-delay 5 -o "$zip" "$SQLITE_URL"
    echo "$SQLITE_SHA256  $zip" | sha256sum -c - >/dev/null
    mkdir -p "$SQLITE_DIR"
    (
      cd "$SQLITE_DIR"
      if command -v unzip >/dev/null 2>&1; then
        unzip -q "$zip"
      else
        python3 -m zipfile -e "$zip" .
      fi
      cp sqlite-amalgamation-"$SQLITE_VERSION"/*.c sqlite-amalgamation-"$SQLITE_VERSION"/*.h .
      rm -rf sqlite-amalgamation-"$SQLITE_VERSION"
    )
fi

echo "vendor ready:"
find "$VENDOR" -maxdepth 4 -type f \( -name 'sqlite3.c' -o -name 'httplib.h' -o -name 'json.hpp' \) -print | sort
