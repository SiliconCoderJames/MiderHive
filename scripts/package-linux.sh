#!/usr/bin/env bash
# Linux x86_64 打包：AppImage + 便携 tar.gz + .deb。
# 前置：build/linux-release 已构建完成（cmake --build），Qt 前缀可用，
# build/tools 里有 linuxdeploy / Qt 插件 / appimagetool（scripts/fetch-linuxdeploy.sh）。
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"
VERSION=""
BUILD_DIR="$ROOT/build/linux-release"
QT_PREFIX="${QT_ROOT_DIR:-}"
OUT_DIR="$ROOT/release"
TOOLS="$ROOT/build/tools"

while [ $# -gt 0 ]; do
    case "$1" in
        --version) VERSION="${2:?--version needs a value}"; shift 2;;
        --build-dir) BUILD_DIR="${2:?--build-dir needs a value}"; shift 2;;
        --qt-prefix) QT_PREFIX="${2:?--qt-prefix needs a value}"; shift 2;;
        --output-dir) OUT_DIR="${2:?--output-dir needs a value}"; shift 2;;
        --tools-dir) TOOLS="${2:?--tools-dir needs a value}"; shift 2;;
        -h|--help)
            sed -n '2,8p' "$0"; exit 0;;
        *) echo "unknown argument: $1" >&2; exit 2;;
    esac
done

[ -n "$VERSION" ] || { echo "ERROR: --version is required (e.g. 1.7.0-rc1)" >&2; exit 2; }
VERSION="${VERSION#v}"  # 接受 v1.7.0-rc1，产物名统一无 v 前缀
[ -n "$QT_PREFIX" ] || { echo "ERROR: set QT_ROOT_DIR or pass --qt-prefix" >&2; exit 2; }
[ -x "$QT_PREFIX/bin/qmake" ] || { echo "ERROR: qmake not found under $QT_PREFIX/bin" >&2; exit 2; }

GUI="$BUILD_DIR/src/gui/miderhive"
CLI_DIR="$BUILD_DIR/src/cli"
for f in "$GUI" "$CLI_DIR/agent-cli" "$CLI_DIR/platformd" "$CLI_DIR/miderhive-mcp"; do
    [ -x "$f" ] || { echo "ERROR: missing build output: $f" >&2; exit 1; }
done
for f in "$TOOLS/linuxdeploy-x86_64.AppImage" "$TOOLS/linuxdeploy-plugin-qt-x86_64.AppImage"; do
    [ -x "$f" ] || { echo "ERROR: missing packaging tool: $f (run scripts/fetch-linuxdeploy.sh)" >&2; exit 1; }
done
[ -x "$TOOLS/appimagetool-x86_64.AppImage" ] || \
    echo "WARN: appimagetool not found; linuxdeploy will try to download it" >&2

STAGE="$ROOT/build/stage-linux"
APPDIR="$ROOT/build/AppDir"
DEBROOT="$ROOT/build/deb-root"
rm -rf "$STAGE" "$APPDIR" "$DEBROOT"
mkdir -p "$OUT_DIR" "$STAGE" "$APPDIR/usr/bin" "$APPDIR/usr/share/applications" \
         "$APPDIR/usr/share/icons/hicolor/256x256/apps"

echo "[1/5] cmake --install -> $STAGE"
cmake --install "$BUILD_DIR" --prefix "$STAGE" >/dev/null

echo "[2/5] stage AppDir"
cp "$STAGE/miderhive" "$STAGE/agent-cli" "$STAGE/platformd" "$STAGE/miderhive-mcp" \
   "$APPDIR/usr/bin/"
cp "$ROOT/packaging/linux/miderhive.desktop" "$APPDIR/usr/share/applications/"
mkdir -p "$APPDIR/usr/share/icons/hicolor/256x256/apps"
cp "$ROOT/packaging/linux/miderhive.png" "$APPDIR/usr/share/icons/hicolor/256x256/apps/"
cp "$ROOT/packaging/linux/README.md" "$APPDIR/README-Linux.txt"

echo "[3/5] linuxdeploy (Qt plugin) -> AppImage"
export PATH="$QT_PREFIX/bin:$TOOLS:$PATH"
export QMAKE="$QT_PREFIX/bin/qmake"
export OUTPUT="$OUT_DIR/MiderHive-${VERSION}-x86_64.AppImage"
export APPIMAGE_EXTRACT_AND_RUN=1
"$TOOLS/linuxdeploy-x86_64.AppImage" \
    --appdir "$APPDIR" \
    --plugin qt \
    --output appimage \
    --desktop-file "$ROOT/packaging/linux/miderhive.desktop" \
    --icon-file "$ROOT/packaging/linux/miderhive.png"
[ -f "$OUTPUT" ] || { echo "ERROR: AppImage was not produced: $OUTPUT" >&2; exit 1; }

echo "[4/5] portable tar.gz"
tar -C "$APPDIR" -czf "$OUT_DIR/MiderHive-${VERSION}-linux-x86_64.tar.gz" .

echo "[5/5] .deb"
case "$VERSION" in
    *-*) DEB_VERSION="${VERSION/-/\~}-1";;
    *)   DEB_VERSION="${VERSION}-1";;
esac
mkdir -p "$DEBROOT/DEBIAN" "$DEBROOT/opt/miderhive" "$DEBROOT/usr/bin" \
         "$DEBROOT/usr/share/applications" "$DEBROOT/usr/share/icons/hicolor/256x256/apps"
cp -a "$APPDIR/." "$DEBROOT/opt/miderhive/"
cp "$ROOT/packaging/linux/miderhive.desktop" "$DEBROOT/usr/share/applications/"
cp "$ROOT/packaging/linux/miderhive.png" "$DEBROOT/usr/share/icons/hicolor/256x256/apps/"

cat > "$DEBROOT/DEBIAN/control" <<CONTROL
Package: miderhive
Version: $DEB_VERSION
Section: devel
Priority: optional
Architecture: amd64
Maintainer: SiliconCoderJames <13371891127@139.com>
Depends: libc6 (>= 2.35), libgl1, libxkbcommon-x11-0, libxcb-cursor0, libxcb-xinerama0, libxcb-icccm4, libxcb-image0, libxcb-keysyms1, libxcb-render-util0, libxcb-shape0, libxcb-xkb1, libfontconfig1, libfreetype6, libglib2.0-0t64 | libglib2.0-0, libdbus-1-3
Description: Local-first collaboration hub for AI agents
 MiderHive gives Claude Code, Codex, Cursor, Copilot and other coding
 agents a shared local brain: knowledge, skills, user memory, messages,
 tasks, errors, token usage and audit, over HTTP and MCP. All data stays
 in a local SQLite database; the HTTP server binds 127.0.0.1 only.
CONTROL

cat > "$DEBROOT/DEBIAN/postinst" <<'POSTINST'
#!/bin/sh
set -e
for b in miderhive agent-cli platformd miderhive-mcp; do
    ln -sf "/opt/miderhive/usr/bin/$b" "/usr/bin/$b"
done
if command -v update-desktop-database >/dev/null 2>&1; then
    update-desktop-database || true
fi
if command -v gtk-update-icon-cache >/dev/null 2>&1; then
    gtk-update-icon-cache -f -t /usr/share/icons/hicolor || true
fi
POSTINST

cat > "$DEBROOT/DEBIAN/prerm" <<'PRERM'
#!/bin/sh
set -e
for b in miderhive agent-cli platformd miderhive-mcp; do
    rm -f "/usr/bin/$b"
done
PRERM
chmod 755 "$DEBROOT/DEBIAN/postinst" "$DEBROOT/DEBIAN/prerm"

{
    echo "Format: https://www.debian.org/doc/packaging-manuals/copyright-format/1.0/"
    echo "Upstream-Name: MiderHive"
    echo "Files: *"
    echo "Copyright: 2026 MiderHive contributors"
    echo "License: MIT"
    echo " On Debian systems, the complete text of the MIT license is in"
    echo " /usr/share/common-licenses/MIT if available; the upstream text is"
    echo " shipped in /opt/miderhive/licenses/LICENSE."
    echo "Files: /opt/miderhive/usr/lib/*Qt6*"
    echo "Copyright: The Qt Company Ltd."
    echo "License: LGPL-3.0-or-later"
    echo " The Qt runtime is dynamically linked and accompanied by the"
    echo " corresponding source offer; see /opt/miderhive/licenses/."
    echo "Files: /opt/miderhive/usr/lib/libssl3.so* /opt/miderhive/usr/lib/libcrypto.so3*"
    echo "Copyright: The OpenSSL Project Authors"
    echo "License: Apache-2.0"
    echo " See /opt/miderhive/licenses/THIRD-PARTY-NOTICES.md."
} > "$DEBROOT/DEBIAN/copyright"

dpkg-deb --build --root-owner-group "$DEBROOT" \
    "$OUT_DIR/miderhive_${DEB_VERSION}_amd64.deb"

(
    cd "$OUT_DIR"
    sha256sum \
        "MiderHive-${VERSION}-x86_64.AppImage" \
        "MiderHive-${VERSION}-linux-x86_64.tar.gz" \
        "miderhive_${DEB_VERSION}_amd64.deb" > SHA256SUMS-linux.txt
)

echo
echo "Linux artifacts in $OUT_DIR:"
ls -lh \
    "$OUT_DIR/MiderHive-${VERSION}-x86_64.AppImage" \
    "$OUT_DIR/MiderHive-${VERSION}-linux-x86_64.tar.gz" \
    "$OUT_DIR/miderhive_${DEB_VERSION}_amd64.deb" \
    "$OUT_DIR/SHA256SUMS-linux.txt"
