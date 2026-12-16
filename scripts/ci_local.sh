#!/usr/bin/env bash
# Linux 本地 CI：对齐 .github/workflows/ci.yml 的 post-build 检查。
# 不负责构建：先 cmake -S . -B build/linux-release -G Ninja ... && cmake --build。
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

BUILD_DIR="${1:-${BUILD_DIR:-build/linux-release}}"
CLI_DIR="$BUILD_DIR/src/cli"
GUI_DIR="$BUILD_DIR/src/gui"
PLATFORMD="$CLI_DIR/platformd"
AGENT_CLI="$CLI_DIR/agent-cli"
MCP_EXE="$CLI_DIR/miderhive-mcp"
HARNESS="$GUI_DIR/ui_harness"
QT_PREFIX="${QT_ROOT_DIR:-}"
export PYTHONIOENCODING=utf-8

FAILURES=()
PLATFORMD_PID=""
PLATFORMD_HOME=""

step() { printf '\n=== %s ===\n' "$1"; }
run() {
    local name="$1"; shift
    step "$name"
    if "$@"; then
        echo "ok"
    else
        local rc=$?
        echo "FAIL ($rc)"
        FAILURES+=("$name")
    fi
}

health() {
    local port="$1"
    curl -fsS --max-time 2 "http://127.0.0.1:$port/api/health" >/dev/null 2>&1
}

start_platformd() {
    local port="$1" home="$2"
    rm -rf "$home"
    mkdir -p "$home"
    MIDERHIVE_MASTER_KEY="${MIDERHIVE_MASTER_KEY:-ci-test-master-key-not-a-secret}" \
    MIDERHIVE_HOME="$home" MIDERHIVE_PORT="$port" "$PLATFORMD" \
        >"$home/platformd.log" 2>&1 &
    PLATFORMD_PID=$!
    PLATFORMD_HOME="$home"
    local i
    for i in $(seq 1 30); do
        if ! kill -0 "$PLATFORMD_PID" 2>/dev/null; then
            echo "platformd exited early on port $port; log:"
            cat "$home/platformd.log"
            return 1
        fi
        if health "$port"; then return 0; fi
        sleep 1
    done
    echo "platformd did not become healthy on port $port within 30s"
    cat "$home/platformd.log"
    return 1
}

stop_platformd() {
    if [ -n "$PLATFORMD_PID" ]; then
        kill "$PLATFORMD_PID" 2>/dev/null || true
        wait "$PLATFORMD_PID" 2>/dev/null || true
        PLATFORMD_PID=""
    fi
}
trap stop_platformd EXIT

zcode_key() {
    python3 - "$1" <<'PY'
import json, sys
try:
    print(json.load(open(sys.argv[1], encoding="utf-8"))["zcode"])
except Exception as e:
    print("cannot read zcode key: %s" % e, file=sys.stderr)
    sys.exit(1)
PY
}

run "build outputs" bash -c '
    for f in "$1" "$2" "$3" "$4" "$5"; do
        [ -x "$f" ] || { echo "missing: $f"; exit 1; }
    done
' _ "$PLATFORMD" "$AGENT_CLI" "$MCP_EXE" "$GUI_DIR/miderhive" "$HARNESS"

run "unit tests" ctest --test-dir "$BUILD_DIR" --output-on-failure

feasibility_home="$(mktemp -d "$PWD/build/ci-feasibility.XXXXXX")"
if MIDERHIVE_MASTER_KEY=ci-test-master-key-not-a-secret start_platformd 19090 "$feasibility_home"; then
    if ZCODE_KEY="$(zcode_key "$feasibility_home/config/agents.json")"; then
        run "integration feasibility check" \
            env MIDERHIVE_MASTER_KEY=ci-test-master-key-not-a-secret \
            MIDERHIVE_ZCODE_KEY="$ZCODE_KEY" python3 scripts/feasibility_check.py 19090
    else
        FAILURES+=("read zcode key (feasibility)")
    fi
    stop_platformd
else
    FAILURES+=("start platformd (feasibility)")
fi

mcp_home="$(mktemp -d "$PWD/build/ci-mcp.XXXXXX")"
if MIDERHIVE_MASTER_KEY=ci-test-master-key-not-a-secret start_platformd 19091 "$mcp_home"; then
    if ZCODE_KEY="$(zcode_key "$mcp_home/config/agents.json")"; then
        run "MCP server check" \
            env MIDERHIVE_MASTER_KEY=ci-test-master-key-not-a-secret \
            python3 scripts/mcp_check.py 19091 "$MCP_EXE" zcode "$ZCODE_KEY"
    else
        FAILURES+=("read zcode key (mcp)")
    fi
    stop_platformd
else
    FAILURES+=("start platformd (mcp)")
fi

run "GUI end-to-end self-test" python3 scripts/verify_gui_selftest.py --build "$BUILD_DIR"

harness_home="$(mktemp -d "$PWD/build/ci-harness.XXXXXX")"
if [ -n "$QT_PREFIX" ]; then
    export LD_LIBRARY_PATH="$QT_PREFIX/lib:${LD_LIBRARY_PATH:-}"
    export QT_QPA_PLATFORM_PLUGIN_PATH="$QT_PREFIX/plugins/platforms"
    export QT_PLUGIN_PATH="$QT_PREFIX/plugins"
fi
run "UI harness baseline check" \
    env MIDERHIVE_HOME="$harness_home" QT_QPA_PLATFORM=offscreen "$HARNESS"

run "onboarding and key-rotation self-test" \
    env MH_PLATFORMD="$PLATFORMD" MH_PORT=19092 python3 scripts/test_onboarding_and_safety.py
run "config merge fuzz test" python3 scripts/fuzz_config_merge.py --agent-cli "$AGENT_CLI"
run "per-client connect matrix" python3 scripts/verify_clients.py --agent-cli "$AGENT_CLI"
run "external embedding endpoint round-trip" \
    python3 scripts/embed_cli_check.py --agent-cli "$AGENT_CLI" --platformd "$PLATFORMD"
run "bool-return discipline" python3 scripts/check_bool_returns.py --fail

rm -rf "$feasibility_home" "$mcp_home" "$harness_home"

step "summary"
if [ "${#FAILURES[@]}" -gt 0 ]; then
    printf '  FAIL  %s\n' ${FAILURES[@]+"${FAILURES[@]}"}
    printf '\n%s check(s) failed. Do not push until ci_local.sh is clean.\n' "${#FAILURES[@]}"
    exit 1
fi
echo "All required checks passed."
