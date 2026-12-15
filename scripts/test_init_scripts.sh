#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_DIR="$(dirname "$SCRIPT_DIR")"

COMMON_OVERLAY="$PROJECT_DIR/buildroot/board/common/rootfs_overlay"
CHIME_OVERLAY="$PROJECT_DIR/buildroot/board/raspberrypi0w/rootfs_overlay"
RING_OVERLAY="$PROJECT_DIR/buildroot/board/raspberrypizero2w/rootfs_overlay"

S99CHIME="$CHIME_OVERLAY/etc/init.d/S99chime"
S45WEBD="$COMMON_OVERLAY/etc/init.d/S45webd"
S16POWERLOG="$RING_OVERLAY/etc/init.d/S16powerlog"
S40NETWORK="$COMMON_OVERLAY/etc/init.d/S40network"
POLICY_SH="$COMMON_OVERLAY/usr/local/sbin/chime-supervisor-policy.sh"

TMP_ROOT="$(mktemp -d)"
PIDS_TO_CLEAN=()

cleanup() {
    local pid
    for pid in "${PIDS_TO_CLEAN[@]:-}"; do
        [ -n "$pid" ] || continue
        kill "$pid" 2>/dev/null || true
    done
    # Also clean any recorded child or supervisor PIDs in temp files
    local pidfile
    for pidfile in "$TMP_ROOT"/*.pid "$TMP_ROOT"/*/*.pid; do
        [ -f "$pidfile" ] || continue
        pid="$(cat "$pidfile" 2>/dev/null || true)"
        [ -n "$pid" ] && kill "$pid" 2>/dev/null || true
    done
    rm -rf "$TMP_ROOT"
}
trap cleanup EXIT

fail() {
    echo "[test-init-scripts] ERROR: $*" >&2
    exit 1
}

# Run a command piped to cat and verify it closes stdout/stderr within deadline seconds.
run_piped_within() {
    local deadline="$1"
    local out_file="$2"
    shift 2

    ( "$@" 2>&1 | cat > "$out_file" ) &
    local pipe_pid=$!

    local waited=0
    while kill -0 "$pipe_pid" 2>/dev/null; do
        if [ "$waited" -ge "$deadline" ]; then
            kill "$pipe_pid" 2>/dev/null || true
            wait "$pipe_pid" 2>/dev/null || true
            return 124
        fi
        sleep 1
        waited=$((waited + 1))
    done

    wait "$pipe_pid"
}

test_s99chime_fd_close_and_fast_crash_recovery() {
    local work="$TMP_ROOT/s99chime"
    mkdir -p "$work"

    local fake_daemon="$work/fake-chime"
    local child_pidfile="$work/child.pid"
    local starts_log="$work/starts.log"
    local sup_pidfile="$work/supervisor.pid"
    local logfile="$work/chime.log"
    local conffile="$work/chime.conf"
    local fatal_stamp="$work/config.fatal"
    local out_file="$work/start.out"

    cat > "$conffile" <<'EOF'
log_rotate_check_interval=30
EOF

    cat > "$fake_daemon" <<EOF
#!/bin/sh
echo "\$\$" > "$child_pidfile"
echo "start:\$\$" >> "$starts_log"
exec sleep 60
EOF
    chmod +x "$fake_daemon"

    # 1. Verify S99chime start closes stdout/stderr promptly (pipe to cat does not hang)
    local rc=0
    run_piped_within 5 "$out_file" \
        env \
            DAEMON_PATH="$fake_daemon" \
            LOGFILE="$logfile" \
            CONFIG_FILE="$conffile" \
            SUPERVISOR_PIDFILE="$sup_pidfile" \
            SUPERVISOR_POLICY_SH="$POLICY_SH" \
            CHIME_CONFIG_FATAL_STAMP="$fatal_stamp" \
            RESTART_DELAY_SECONDS=2 \
            CHILD_POLL_INTERVAL_SECONDS=1 \
            /bin/sh "$S99CHIME" start || rc=$?

    if [ "$rc" -eq 124 ]; then
        fail "S99chime start held stdout/stderr open (pipe to cat hung)"
    fi
    [ "$rc" -eq 0 ] || fail "S99chime start failed (rc=$rc): $(cat "$out_file")"
    grep -Fq "OK" "$out_file" || fail "S99chime start did not report OK: $(cat "$out_file")"

    local sup_pid
    sup_pid="$(cat "$sup_pidfile")"
    PIDS_TO_CLEAN+=("$sup_pid")
    kill -0 "$sup_pid" 2>/dev/null || fail "S99chime supervisor is not running"

    # Wait for first child PID
    local tries=0
    while [ ! -s "$child_pidfile" ] && [ "$tries" -lt 20 ]; do
        sleep 1
        tries=$((tries + 1))
    done
    [ -s "$child_pidfile" ] || fail "fake chime daemon never wrote child pid"

    local first_pid
    first_pid="$(cat "$child_pidfile")"
    kill -0 "$first_pid" 2>/dev/null || fail "first child pid $first_pid not running"

    # 2. Kill child and verify supervisor restarts it in ~2-3s despite log_rotate_check_interval=30
    local t0 t1 elapsed second_pid
    t0="$(date +%s)"
    kill -9 "$first_pid" 2>/dev/null || true

    tries=0
    second_pid=""
    while [ "$tries" -lt 10 ]; do
        if [ "$(wc -l < "$starts_log" | tr -d '[:space:]')" -ge 2 ]; then
            second_pid="$(cat "$child_pidfile")"
            break
        fi
        sleep 1
        tries=$((tries + 1))
    done
    t1="$(date +%s)"
    elapsed=$((t1 - t0))

    [ -n "$second_pid" ] || fail "S99chime did not restart crashed child within 10s (log_rotate_check_interval=30 lag bug)"
    [ "$second_pid" != "$first_pid" ] || fail "restarted child PID did not change"
    if [ "$elapsed" -gt 6 ]; then
        fail "S99chime crash recovery took ${elapsed}s (expected <= 6s with RESTART_DELAY_SECONDS=2)"
    fi

    kill "$sup_pid" 2>/dev/null || true
    kill "$second_pid" 2>/dev/null || true
    echo "[test-init-scripts] PASS: S99chime closed FDs promptly and recovered from crash in ${elapsed}s (with 30s log rotate interval)"
}

test_s45webd_fd_close() {
    local work="$TMP_ROOT/s45webd"
    mkdir -p "$work"

    local fake_webd="$work/fake-webd"
    local child_pidfile="$work/child.pid"
    local sup_pidfile="$work/supervisor.pid"
    local logfile="$work/webd.log"
    local fatal_stamp="$work/config.fatal"
    local out_file="$work/start.out"

    cat > "$fake_webd" <<EOF
#!/bin/sh
echo "\$\$" > "$child_pidfile"
exec sleep 60
EOF
    chmod +x "$fake_webd"

    local rc=0
    run_piped_within 5 "$out_file" \
        env \
            DAEMON_PATH="$fake_webd" \
            LOGFILE="$logfile" \
            SUPERVISOR_PIDFILE="$sup_pidfile" \
            WEBD_DEFAULTS_FILE="$work/nonexistent-defaults" \
            SUPERVISOR_POLICY_SH="$POLICY_SH" \
            CHIME_CONFIG_FATAL_STAMP="$fatal_stamp" \
            /bin/sh "$S45WEBD" start || rc=$?

    if [ "$rc" -eq 124 ]; then
        fail "S45webd start held stdout/stderr open (pipe to cat hung)"
    fi
    [ "$rc" -eq 0 ] || fail "S45webd start failed (rc=$rc): $(cat "$out_file")"
    grep -Fq "OK" "$out_file" || fail "S45webd start did not report OK: $(cat "$out_file")"

    local sup_pid
    sup_pid="$(cat "$sup_pidfile")"
    kill "$sup_pid" 2>/dev/null || true
    [ -f "$child_pidfile" ] && kill "$(cat "$child_pidfile")" 2>/dev/null || true
    echo "[test-init-scripts] PASS: S45webd closed FDs promptly"
}

test_s16powerlog_fd_close() {
    local work="$TMP_ROOT/s16powerlog"
    mkdir -p "$work"

    local pidfile="$work/powerlog.pid"
    local logfile="$work/power.log"
    local out_file="$work/start.out"

    local rc=0
    run_piped_within 4 "$out_file" \
        env \
            PIDFILE="$pidfile" \
            LOGFILE="$logfile" \
            POLL_SECONDS=60 \
            /bin/sh "$S16POWERLOG" start || rc=$?

    if [ "$rc" -eq 124 ]; then
        fail "S16powerlog start held stdout/stderr open (pipe to cat hung)"
    fi
    [ "$rc" -eq 0 ] || fail "S16powerlog start failed (rc=$rc): $(cat "$out_file")"
    grep -Fq "OK" "$out_file" || fail "S16powerlog start did not report OK: $(cat "$out_file")"

    local pid
    pid="$(cat "$pidfile")"
    pkill -P "$pid" 2>/dev/null || true
    kill "$pid" 2>/dev/null || true
    echo "[test-init-scripts] PASS: S16powerlog closed FDs promptly"
}

test_s40network_wifi_wait() {
    local work="$TMP_ROOT/s40network"
    local sys_net="$work/sys_net"
    mkdir -p "$sys_net"

    # shellcheck source=/dev/null
    source /dev/stdin <<< "$(sed '/^case "\$1" in/,$d' "$S40NETWORK")"

    # Case 1: wlan0 already exists -> returns immediately without sleeping
    mkdir -p "$sys_net/wlan0"
    local t0 t1
    t0="$(date +%s)"
    SYS_NET_DIR="$sys_net" WIFI_IFACE="wlan0" WIFI_WAIT_RETRIES=5 WIFI_WAIT_INTERVAL=2 wait_for_wifi_iface
    t1="$(date +%s)"
    if [ $((t1 - t0)) -gt 1 ]; then
        fail "wait_for_wifi_iface slept when wlan0 already existed ($((t1 - t0))s)"
    fi

    # Case 2: wlan0 appears after 1s -> succeeds
    rmdir "$sys_net/wlan0"
    (sleep 1; mkdir -p "$sys_net/wlan0") &
    local creator_pid=$!
    SYS_NET_DIR="$sys_net" WIFI_IFACE="wlan0" WIFI_WAIT_RETRIES=5 WIFI_WAIT_INTERVAL=1 wait_for_wifi_iface
    wait "$creator_pid"

    # Case 3: wlan0 never appears -> returns non-zero after bounded wait
    rmdir "$sys_net/wlan0"
    local rc=0
    SYS_NET_DIR="$sys_net" WIFI_IFACE="wlan0" WIFI_WAIT_RETRIES=1 WIFI_WAIT_INTERVAL=1 wait_for_wifi_iface || rc=$?
    [ "$rc" -ne 0 ] || fail "wait_for_wifi_iface succeeded when wlan0 never appeared"

    echo "[test-init-scripts] PASS: S40network bounded wlan0 readiness poll"
}

test_s99chime_fd_close_and_fast_crash_recovery
test_s45webd_fd_close
test_s16powerlog_fd_close
test_s40network_wifi_wait
echo "[test-init-scripts] ALL PASSED"
