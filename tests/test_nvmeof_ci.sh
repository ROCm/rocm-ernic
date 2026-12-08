#!/usr/bin/env bash
# Copyright (c) Advanced Micro Devices, Inc. All rights reserved.
#
# SPDX-License-Identifier: MIT

# NVMe-oF backend testing for CI.
#
# The controller only becomes reachable once a guest runs `nvme connect`
# against it, so what can be checked without a VM is the server side of it:
# that every documented option spelling starts a server with the namespace it
# asked for, that a file-backed namespace really appears on disk at the right
# size, and that a malformed option is refused before the guest ever attaches.
# The end-to-end connect lives in the VM system tests
# (.github/workflows/ernic-nvmeof-lane.yml).

set -e

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
BUILD_DIR="${BUILD_DIR:-$PROJECT_ROOT/build}"
# The server: the first argument (as CTest passes it), else $SERVER_BIN,
# else the one in $BUILD_DIR.
SERVER_BIN="${1:-${SERVER_BIN:-$BUILD_DIR/rocm-ernic}}"
WORK_DIR="$(mktemp -d "/tmp/test-nvmeof-ci-$$-XXXXXX")"
# A command to run the server under, such as valgrind and its options. It's
# split on whitespace, so no word of it can contain a space.
read -r -a SERVER_WRAPPER <<<"${ERNIC_TEST_SERVER_WRAPPER:-}"

RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[1;33m'
BLUE='\033[0;34m'
NC='\033[0m'

# Each entry is "<backend string>|<substring the startup log must contain>".
declare -a CONFIGS=(
    "nvmeof|nvmeof target 'nvmet-test' 1 namespace(s) at 192.168.200.1:4420"
    "nvmeof|nsid 1 block, 67108864 bytes bs=512"
    "nvmeof:size=16M|16777216 bytes bs=512"
    "nvmeof:size=1G,bs=4096|1073741824 bytes bs=4096"
    "nvmeof:size=1MiB,bs=1024|1048576 bytes bs=1024"
    "nvmeof:nqn=nqn.2026-01.com.amd:ernic|nvmeof target 'nqn.2026-01.com.amd:ernic'"
    "nvmeof:ip=10.0.0.5,port=4421|at 10.0.0.5:4421"
    "nvmeof:queues=1,size=4M|4194304 bytes"
    "nvmeof:size=8M,model=ernic-ns,serial=DEADBEEF|8388608 bytes"
    # One controller, a block namespace and a Key Value one.
    "nvmeof:size=1G,ns=2,kv=1,size=256M|2 namespace(s)"
    "nvmeof:size=1G,ns=2,kv=1,size=256M|nsid 1 block, 1073741824 bytes bs=512"
    "nvmeof:size=1G,ns=2,kv=1,size=256M|nsid 2 key value, 268435456 bytes"
    "nvmeof:kv=1,size=64M,ns=2,size=32M,bs=4096|nsid 1 key value, 67108864 bytes"
    "nvmeof:kv=1,size=64M,ns=2,size=32M,bs=4096|nsid 2 block, 33554432 bytes bs=4096"
    # nsid= still numbers the namespace being described, wherever it appears.
    "nvmeof:size=4M,nsid=7|nsid 7 block, 4194304 bytes"
)

# Option spellings that must be rejected before the server comes up.
declare -a BAD_CONFIGS=(
    "nvmeof:size=bogus"
    "nvmeof:bs=333"
    "nvmeof:size=1000,bs=512"
    "nvmeof:port=0"
    "nvmeof:queues=0"
    "nvmeof:queues=65"
    "nvmeof:ip=999.1.1.1"
    "nvmeof:nonsense=1"
    "nvmeof:size=1M,ns=1,kv=1"
    "nvmeof:ns=0,size=1M"
    "nvmeof:ns=2,kv=1,file=/tmp/x"
    "nvmeof:ns=2,size=513,bs=512"
    "nvmeof:size=1M,ns=2,size=1M,ns=3,size=1M,ns=4,size=1M,ns=5,size=1M,ns=6,size=1M,ns=7,size=1M,ns=8,size=1M,ns=9,size=1M"
)

declare -a PASSED=()
declare -a FAILED=()

# shellcheck disable=SC2329  # called via trap, which ShellCheck misses when the script ends in exit
cleanup() {
    local pid="${SERVER_PID:-}"
    if [ -n "$pid" ]; then
        kill "$pid" 2>/dev/null || true
        wait "$pid" 2>/dev/null || true
    fi
    rm -rf "$WORK_DIR"
}

trap cleanup EXIT

if [ ! -f "$SERVER_BIN" ]; then
    echo -e "${RED}Error: Server binary not found: $SERVER_BIN${NC}"
    exit 1
fi

echo -e "${BLUE}╔════════════════════════════════════════════════════════════╗${NC}"
echo -e "${BLUE}║  NVMe-oF Backend CI Testing                                ║${NC}"
echo -e "${BLUE}╚════════════════════════════════════════════════════════════╝${NC}"
echo ""
echo "Server binary: $SERVER_BIN"
echo "Configurations: ${#CONFIGS[@]} valid, ${#BAD_CONFIGS[@]} rejected"
echo ""
echo -e "${YELLOW}Note: the guest-side connect is covered by the VM system tests.${NC}"
echo ""

# Start a server, wait until it has finished starting, and return its log
# path in SERVER_LOG. The server creates its socket before it sets up the
# device and logs what the tests check, so wait for the line it logs once
# setup is done rather than for the socket.
start_server() {
    local config="$1"
    # A unix socket path is capped well below what these option strings run
    # to, so number the runs instead of naming them after the config.
    SERVER_SEQ=$((${SERVER_SEQ:-0} + 1))
    local socket_path="$WORK_DIR/s${SERVER_SEQ}.sock"

    SERVER_LOG="$WORK_DIR/s${SERVER_SEQ}.log"
    "${SERVER_WRAPPER[@]}" "$SERVER_BIN" \
        --socket "$socket_path" \
        --backend "$config" \
        --log-level info >"$SERVER_LOG" 2>&1 &
    SERVER_PID=$!

    for _ in {1..20}; do
        if grep -q "waiting for client connection" "$SERVER_LOG"; then
            return 0
        fi
        if ! kill -0 "$SERVER_PID" 2>/dev/null; then
            return 1
        fi
        sleep 0.25
    done
    return 1
}

stop_server() {
    kill "${SERVER_PID:-}" 2>/dev/null || true
    wait "${SERVER_PID:-}" 2>/dev/null || true
    SERVER_PID=""
}

test_config() {
    local config="${1%%|*}"
    local expect="${1#*|}"

    echo -e "${BLUE}━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━${NC}"
    echo -e "${BLUE}Testing: ${config}${NC}"

    if ! start_server "$config"; then
        echo -e "${RED}✗ Server failed to start${NC}"
        tail -20 "$SERVER_LOG"
        FAILED+=("$config")
        stop_server
        return 1
    fi

    if ! grep -qF "$expect" "$SERVER_LOG"; then
        echo -e "${RED}✗ Startup log does not report: $expect${NC}"
        grep -i nvmeof "$SERVER_LOG" || tail -20 "$SERVER_LOG"
        FAILED+=("$config")
        stop_server
        return 1
    fi

    stop_server
    echo -e "${GREEN}✓ Controller reported: $expect${NC}"
    PASSED+=("$config")
    return 0
}

test_rejected() {
    local config="$1"

    echo -e "${BLUE}━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━${NC}"
    echo -e "${BLUE}Testing rejection: ${config}${NC}"

    local out
    if out=$("${SERVER_WRAPPER[@]}" "$SERVER_BIN" \
                 --socket "$WORK_DIR/reject.sock" \
                 --backend "$config" 2>&1); then
        :
    fi

    if ! grep -qi "nvmeof backend:" <<<"$out"; then
        echo -e "${RED}✗ Bad option was not refused${NC}"
        echo "$out" | head -10
        FAILED+=("reject $config")
        return 1
    fi

    echo -e "${GREEN}✓ Refused: $(grep -i -m1 'nvmeof backend:' <<<"$out")${NC}"
    PASSED+=("reject $config")
    return 0
}

test_file_namespace() {
    local image="$WORK_DIR/ns0.img"
    local config="nvmeof:file=$image,size=32M,bs=4096"

    echo -e "${BLUE}━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━${NC}"
    echo -e "${BLUE}Testing file-backed namespace${NC}"

    if ! start_server "$config"; then
        echo -e "${RED}✗ Server failed to start${NC}"
        tail -20 "$SERVER_LOG"
        FAILED+=("file-backed namespace")
        stop_server
        return 1
    fi
    stop_server

    local size
    size=$(stat -c %s "$image" 2>/dev/null || echo 0)
    if [ "$size" != "33554432" ]; then
        echo -e "${RED}✗ Namespace image is $size bytes, expected 33554432${NC}"
        FAILED+=("file-backed namespace")
        return 1
    fi

    echo -e "${GREEN}✓ Namespace image created at 32 MiB${NC}"
    PASSED+=("file-backed namespace")
    return 0
}

# A file-backed BLOCK namespace beside a Key Value one.  The file
# belongs to the namespace rather than to the controller, so this is the
# path that sizes one namespace's image while another namespace has no
# image at all -- and the one where a per-namespace path could be freed
# twice or not at all.
test_mixed_file_namespace() {
    local image="$WORK_DIR/ns-mixed.img"
    local config="nvmeof:file=$image,size=32M,bs=4096,ns=2,kv=1,size=16M"
    local what="mixed file-backed and key value"

    echo -e "${BLUE}━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━${NC}"
    echo -e "${BLUE}Testing a file-backed block namespace beside a KV one${NC}"

    if ! start_server "$config"; then
        echo -e "${RED}✗ Server failed to start${NC}"
        tail -20 "$SERVER_LOG"
        FAILED+=("$what")
        stop_server
        return 1
    fi

    local ok=0
    grep -q "nsid 1 block, 33554432 bytes bs=4096" "$SERVER_LOG" || ok=1
    grep -q "nsid 2 key value, 16777216 bytes" "$SERVER_LOG" || ok=1
    stop_server

    if [ "$ok" != 0 ]; then
        echo -e "${RED}✗ The two namespaces were not both reported${NC}"
        tail -20 "$SERVER_LOG"
        FAILED+=("$what")
        return 1
    fi

    # Only the block namespace has an image.  A KV namespace is refused
    # with file=, so there is no second file to look for -- its capacity
    # lives in the store and is allocated as values arrive.
    local size
    size=$(stat -c %s "$image" 2>/dev/null || echo 0)
    if [ "$size" != "33554432" ]; then
        echo -e "${RED}✗ Block namespace image is $size bytes, expected 33554432${NC}"
        FAILED+=("$what")
        return 1
    fi

    echo -e "${GREEN}✓ Block image at 32 MiB, KV namespace with none${NC}"
    PASSED+=("$what")
    return 0
}

test_usage() {
    echo -e "${BLUE}━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━${NC}"
    echo -e "${BLUE}Testing usage text${NC}"

    local out
    out=$("${SERVER_WRAPPER[@]}" "$SERVER_BIN" --help 2>&1 || true)
    if ! grep -q "none|loopback|tcp|nvmeof" <<<"$out"; then
        echo -e "${RED}✗ nvmeof missing from the backend list${NC}"
        FAILED+=("usage text")
        return 1
    fi
    if ! grep -q "nvmeof:file=" <<<"$out"; then
        echo -e "${RED}✗ nvmeof options missing from the usage text${NC}"
        FAILED+=("usage text")
        return 1
    fi

    echo -e "${GREEN}✓ Usage text documents the backend${NC}"
    PASSED+=("usage text")
    return 0
}

for entry in "${CONFIGS[@]}"; do
    test_config "$entry" || true
    echo ""
done

for config in "${BAD_CONFIGS[@]}"; do
    test_rejected "$config" || true
    echo ""
done

test_file_namespace || true
test_mixed_file_namespace || true
echo ""
test_usage || true
echo ""

echo -e "${BLUE}╔════════════════════════════════════════════════════════════╗${NC}"
echo -e "${BLUE}║  Test Summary                                               ║${NC}"
echo -e "${BLUE}╚════════════════════════════════════════════════════════════╝${NC}"
echo ""
echo -e "${GREEN}Passed: ${#PASSED[@]}${NC}"

if [ ${#FAILED[@]} -gt 0 ]; then
    echo -e "${RED}Failed: ${#FAILED[@]}${NC}"
    for name in "${FAILED[@]}"; do
        echo -e "  ${RED}✗${NC} $name"
    done
    echo ""
    echo -e "${RED}Some nvmeof backend tests failed!${NC}"
    exit 1
fi

echo ""
echo -e "${GREEN}All nvmeof backend tests passed!${NC}"
exit 0
