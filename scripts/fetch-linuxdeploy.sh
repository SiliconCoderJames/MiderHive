#!/usr/bin/env bash
# 下载 AppImage 打包工具（linuxdeploy + Qt 插件 + appimagetool）。
# 这些工具是 continuous release，二进制会滚动更新：生产发布应在 CI 里设置
# *_SHA256 环境变量做固定校验；本地/预发布可用 --allow-unverified 显式跳过。
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
TOOLS="$ROOT/build/tools"
mkdir -p "$TOOLS"

ALLOW_UNVERIFIED=0
[ "${1:-}" = "--allow-unverified" ] && ALLOW_UNVERIFIED=1

LINUXDEPLOY_URL="${LINUXDEPLOY_URL:-https://github.com/linuxdeploy/linuxdeploy/releases/download/continuous/linuxdeploy-x86_64.AppImage}"
QT_PLUGIN_URL="${QT_PLUGIN_URL:-https://github.com/linuxdeploy/linuxdeploy-plugin-qt/releases/download/continuous/linuxdeploy-plugin-qt-x86_64.AppImage}"
APPIMAGETOOL_URL="${APPIMAGETOOL_URL:-https://github.com/AppImage/appimagetool/releases/download/continuous/appimagetool-x86_64.AppImage}"

fetch() {
    local name="$1" url="$2" expected="$3"
    local dest="$TOOLS/$name"
    if [ -f "$dest" ] && [ -z "$expected" ]; then
        echo "[skip] $name already present (no hash to verify)"
        return
    fi
    echo "[download] $url"
    local tmp="$dest.part"
    curl -fL --retry 5 --retry-delay 5 -o "$tmp" "$url"
    if [ -n "$expected" ]; then
        echo "$expected  $tmp" | sha256sum -c - >/dev/null
        echo "[verify] $name sha256 ok"
    elif [ "$ALLOW_UNVERIFIED" -ne 1 ]; then
        rm -f "$tmp"
        echo "ERROR: $name 没有设置 SHA256。请设置 LINUXDEPLOY_SHA256 / QT_PLUGIN_SHA256 / APPIMAGETOOL_SHA256，或显式加 --allow-unverified。" >&2
        exit 1
    else
        echo "[warn] $name 未做 SHA256 校验（--allow-unverified）" >&2
    fi
    mv "$tmp" "$dest"
    chmod +x "$dest"
}

fetch linuxdeploy-x86_64.AppImage "$LINUXDEPLOY_URL" "${LINUXDEPLOY_SHA256:-}"
fetch linuxdeploy-plugin-qt-x86_64.AppImage "$QT_PLUGIN_URL" "${QT_PLUGIN_SHA256:-}"
fetch appimagetool-x86_64.AppImage "$APPIMAGETOOL_URL" "${APPIMAGETOOL_SHA256:-}"

echo "linuxdeploy tools ready in $TOOLS"
ls -l "$TOOLS"
