#!/bin/bash
# SPDX-FileCopyrightText: 2026 Chimera-NAS Project Contributors
#
# SPDX-License-Identifier: Unlicense

# Usage: nfs4_compound_crash_test_wrapper.sh <chimera_binary> <pynfs_dir> <client.py> [--with-setup] [--crash-op-index=N]
#
# Mid-COMPOUND crash/retry regression (Task 6', generalized from Step 1's
# original CREATE-only form): an op commits, the server is killed before the
# COMPOUND's reply is ever produced (CHIMERA_NFS4_TEST_CRASH_AFTER_OP_INDEX,
# see src/server/nfs/nfs4_procs.h), the server restarts over the same
# persistent KV store (cairn), and the client retries the identical,
# never-answered COMPOUND. Expected outcome: the retry succeeds without
# re-running the op a second time.
#
# Two (or, with --with-setup, three) boots of one daemon over one cairn
# store, in a network namespace, like scripts/pynfs_cold_restart_test_wrapper.sh.
# The client is driven by a client.py on top of pynfs's nfs4.1 library in
# separate invocations ("attempt" against the crash boot, "retry" against the
# recovered boot), because the crash boot's process does not survive to run
# the retry phase's connection.
#
# --with-setup adds an initial, NOT-crash-armed boot that runs the client's
# "setup" phase first. The crash hook fires on any op reaching
# CRASH_AFTER_OP_INDEX with NFS4_OK, not just the op under test -- a client
# that needs pre-existing state (e.g. REMOVE needs something to remove)
# cannot create it with an ordinary compound during the crash-armed boot,
# because a plain [SEQUENCE, PUTROOTFH, LOOKUP, CREATE]-shaped setup compound
# puts its own op at the same index the real op under test uses, and would
# trip the same hook prematurely. --with-setup's boot has no crash armed at
# all, so any compound shape is safe there.

set -u

SAVED_LD_PRELOAD="${LD_PRELOAD:-}"
unset LD_PRELOAD

CHIMERA_BINARY=$1; shift
PYNFS_DIR=$1; shift
CLIENT_PY=$1; shift

WITH_SETUP=0
if [ "${1:-}" = "--with-setup" ]; then
    WITH_SETUP=1
    shift
fi

# Override for ops whose COMPOUND naturally needs a different shape before
# the op under test than [SEQUENCE, PUTROOTFH, LOOKUP, <op>] -- e.g. LINK
# needs a SAVEFH/PUTFH dance to set up both its source and destination
# handles, which pushes LINK itself to a later op index than CREATE/REMOVE/
# mknod's shared index 3. Defaults to 3 (set below) when not given.
CRASH_OP_INDEX_OVERRIDE=""
case "${1:-}" in
    --crash-op-index=*)
        CRASH_OP_INDEX_OVERRIDE="${1#--crash-op-index=}"
        shift
        ;;
esac

NETNS_NAME="nfs4ccrash_$$_$(date +%s%N)"
BUILD_DIR=$(dirname "$(dirname "$CHIMERA_BINARY")")
SESSION_DIR=$(mktemp -d "${BUILD_DIR}/nfs4ccrash_XXXXXX")
CONFIG_FILE="${SESSION_DIR}/chimera.json"
CAIRN_DIR="${SESSION_DIR}/cairn"
STATE_FILE="${SESSION_DIR}/client_state.json"
SCRIPT_DIR="$(cd "$(dirname "$(readlink -f "$0")")" && pwd)"
CHIMERA_PID=""
CHIMERA_LOG=""
BOOT_N=0

cleanup() {
    if [ -n "$CHIMERA_PID" ]; then
        kill -9 "$CHIMERA_PID" 2>/dev/null || true
        wait "$CHIMERA_PID" 2>/dev/null || true
    fi
    for f in "${SESSION_DIR}"/chimera_*.log; do
        [ -f "$f" ] || continue
        echo "=== $(basename "$f") (last 60 lines) ==="
        tail -60 "$f"
    done
    ip netns delete "${NETNS_NAME}" 2>/dev/null || true
    rm -rf "$SESSION_DIR"
}
trap cleanup EXIT

fail() {
    echo "FAIL: $*"
    exit 1
}

# Check the same file CMake gates registration on, so a half-present checkout
# skips here instead of failing inside the import.
if [ ! -f "${PYNFS_DIR}/nfs4.1/nfs4lib.py" ]; then
    echo "pynfs not found at ${PYNFS_DIR}; skipping"
    exit 77
fi

# $1 = cairn initialize flag (true on the first boot, false afterwards).
generate_config() {
    cat > "$CONFIG_FILE" << EOF
{
    "common": {
        "rcu_reclaim_threads": 4
    },
    "server": {
        "nfs_enabled": true,
        "threads": 4,
        "delegation_threads": 4,
        "kv_module": "cairn",
        "nfs4_drc": true,
        "vfs": {
            "cairn": {
                "config": {"initialize":$1,"path":"${CAIRN_DIR}"}
            }
        },
        "external_portmap": false
    },
    "filesystems": {
        "fs0": { "module": "cairn" }
    },
    "mounts": {
        "share": { "module": "cairn", "path": "fs0" }
    },
    "exports": {
        "/share": { "path": "/share" }
    }
}
EOF
}

start_chimera() {
    BOOT_N=$((BOOT_N + 1))
    CHIMERA_LOG="${SESSION_DIR}/chimera_${BOOT_N}.log"
    # The crash hook is not single-shot: it fires every time op_index
    # CRASH_AFTER_OP_INDEX completes with NFS4_OK in that process, not just
    # once. Boot 1 is the only boot under test for the crash itself -- boot 2
    # is the recovered server the retry runs against, and a correct fix can
    # legitimately make the retried op succeed (NFS4_OK) for the first time
    # in boot 2, which would otherwise re-trigger the same hook and kill the
    # very server the retry needs to answer it. Arm it for boot 1 only.
    local crash_boot_n=1
    if [ "${WITH_SETUP}" -eq 1 ]; then
        crash_boot_n=2
    fi
    local boot_crash_env=()
    if [ "${BOOT_N}" -eq "${crash_boot_n}" ]; then
        boot_crash_env=(CHIMERA_NFS4_TEST_CRASH_AFTER_OP_INDEX="${CRASH_AFTER_OP_INDEX}")
    fi
    if [ -n "${SAVED_LD_PRELOAD}" ]; then
        ip netns exec "${NETNS_NAME}" env LD_PRELOAD="${SAVED_LD_PRELOAD}" \
            "${boot_crash_env[@]}" \
            "$CHIMERA_BINARY" -c "$CONFIG_FILE" >"$CHIMERA_LOG" 2>&1 &
    else
        ip netns exec "${NETNS_NAME}" env \
            "${boot_crash_env[@]}" \
            "$CHIMERA_BINARY" -c "$CONFIG_FILE" >"$CHIMERA_LOG" 2>&1 &
    fi
    CHIMERA_PID=$!
    for _ in $(seq 1 500); do
        if grep -q "Server is ready." "$CHIMERA_LOG" &&
           ip netns exec "${NETNS_NAME}" bash -c "echo > /dev/tcp/127.0.0.1/2049" 2>/dev/null; then
            return 0
        fi
        kill -0 "$CHIMERA_PID" 2>/dev/null || fail "boot ${BOOT_N}: daemon exited during startup"
        sleep 0.02
    done
    fail "boot ${BOOT_N}: NFS port never became ready"
}

# True if the daemon from the most recent start_chimera has exited.
chimera_has_exited() {
    ! kill -0 "$CHIMERA_PID" 2>/dev/null
}

wait_for_crash() {
    for _ in $(seq 1 250); do
        chimera_has_exited && return 0
        sleep 0.02
    done
    return 1
}

# run_client <label> <phase> <client.py args...>: sets $RC to the client's
# exit code. Prints the client's own stdout/stderr directly (not captured),
# so it shows up in the test log.
run_client() {
    local label=$1; shift
    local timeout_s=$1; shift
    timeout --foreground -k 2 "${timeout_s}" \
        ip netns exec "${NETNS_NAME}" env PYNFS_DIR="${PYNFS_DIR}" \
        python3 "${CLIENT_PY}" --host 127.0.0.1 --export share \
        --state "${STATE_FILE}" "$@"
    RC=$?
}

export PYTHONPATH="${SCRIPT_DIR}/pynfs_pycompat:${PYNFS_DIR}:${PYTHONPATH:-}"

ip netns add "${NETNS_NAME}"
ip netns exec "${NETNS_NAME}" ip link set lo up
ulimit -l unlimited
mkdir -p "$CAIRN_DIR"

# COMPOUND op indices (0-based, including the leading SEQUENCE):
#   0 SEQUENCE  1 PUTROOTFH  2 LOOKUP  3 CREATE  4 GETFH
# Crash right after CREATE (index 3) commits, before GETFH runs or any
# reply is produced.
CRASH_AFTER_OP_INDEX=3
if [ -n "${CRASH_OP_INDEX_OVERRIDE}" ]; then
    CRASH_AFTER_OP_INDEX="${CRASH_OP_INDEX_OVERRIDE}"
fi

if [ "${WITH_SETUP}" -eq 1 ]; then
    # --- boot 0: fresh store, no crash armed -- the client's "setup" phase
    # creates whatever state the op under test needs to act on -----------
    generate_config true
    start_chimera
    run_client setup 15 setup --name ccrash1
    [ "$RC" -eq 0 ] || fail "setup phase exited ${RC}"
    kill -TERM "$CHIMERA_PID" 2>/dev/null
    wait "$CHIMERA_PID" 2>/dev/null
    CHIMERA_PID=""
    CAIRN_INIT=false
else
    CAIRN_INIT=true
fi

# --- boot 1 (boot 2 with --with-setup): CREATE (or the op under test)
# commits, then the server is killed by the crash-injection hook before it
# can reply ------------------------------------------------------------
generate_config "${CAIRN_INIT}"
start_chimera
# A dropped connection does not make pynfs's compound() raise promptly -- it
# blocks in rpc.listen() until this outer timeout kills it. Exit 124 (killed
# by `timeout`) is therefore the expected outcome here, on equal footing
# with an exception the client code can catch itself; anything else (0: the
# compound actually completed; any other nonzero: a real client error) is a
# genuine failure.
attempt_timeout=8
if [ "${WITH_SETUP}" -eq 1 ]; then
    # An extra round trip: the first send on a slot hydrated fresh after
    # boot 0's restart answers NFS4ERR_RETRY_UNCACHED_REP (not a crash) and
    # must be resent once at seqid+1 before the real crash-armed send.
    attempt_timeout=15
fi
run_client attempt "${attempt_timeout}" attempt --name ccrash1
[ "$RC" -eq 124 ] || fail "attempt phase exited ${RC} (expected 124: killed while blocked on the crashed server's dead connection)"
wait_for_crash || fail "server did not exit after CREATE committed -- crash hook did not fire"
echo "ok: server exited after CREATE committed (crash hook fired)"

# --- boot 2: same cairn store; client retries the identical, never-answered
# COMPOUND on the same session/slot/seqid ----------------------------------
generate_config false
start_chimera
run_client retry 180 retry --name ccrash1
[ "$RC" -eq 0 ] || fail "retry phase exited ${RC}"

echo "PASS: nfs4 mid-compound crash/retry"
exit 0
