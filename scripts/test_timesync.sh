#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
INIT_SCRIPT="$SCRIPT_DIR/../buildroot/board/common/rootfs_overlay/etc/init.d/S41timesync"
# shellcheck source=/dev/null
source /dev/stdin <<< "$(sed '/^case "\$1" in/,$d' "$INIT_SCRIPT")"

TMP_DIR="$(mktemp -d)"
CALLS_FILE="$TMP_DIR/calls.log"
BG_PIDS=()

cleanup() {
    local pid
    for pid in "${BG_PIDS[@]:-}"; do
        [ -n "$pid" ] && kill "$pid" 2>/dev/null || true
    done
    local pidfile
    for pidfile in "$TMP_DIR"/*.pid; do
        [ -f "$pidfile" ] || continue
        pid="$(cat "$pidfile" 2>/dev/null || true)"
        [ -n "$pid" ] && kill "$pid" 2>/dev/null || true
    done
    rm -rf "$TMP_DIR"
}
trap cleanup EXIT

fail() {
    echo "[test-timesync] ERROR: $*" >&2
    exit 1
}

timeout() {
    local expected_sec="$EXPECTED_TIMEOUT"
    [ "$1 $2 $3" = "-s KILL $expected_sec" ] || fail "unexpected timeout args: $1 $2 $3 (expected -s KILL $expected_sec)"
    shift 3
    if [ "$FORCE_TIMEOUT" -eq 1 ]; then
        printf 'timeout %s\n' "$1" >> "$CALLS_FILE"
        return 124
    fi
    "$@"
}

ntpd() {
    if [ "$1" = --version ]; then
        if [ "$NTP_KIND" = full ]; then
            echo 'ntpd 4.2.8p17'
            return 0
        fi
        return 1
    fi
    printf 'ntpd %s\n' "$*" >> "$CALLS_FILE"
    return "$NTP_RESULT"
}

busybox() {
    printf 'busybox %s\n' "$*" >> "$CALLS_FILE"
    return "$BUSYBOX_RESULT"
}

wget() {
    printf 'wget %s\n' "$*" >> "$CALLS_FILE"
    if [ "$WGET_RESULT" -eq 0 ]; then
        echo "  Date: Tue, 15 Dec 2026 06:00:00 GMT" >&2
    fi
    return "$WGET_RESULT"
}

check_sync() {
    local expected_status="$1"
    shift
    : > "$CALLS_FILE"
    local status=0
    sync_with_server clock.example.test || status=$?
    [ "$status" -eq "$expected_status" ] || fail "sync_with_server status=$status expected=$expected_status"
    [ "$(cat "$CALLS_FILE")" = "$(printf '%s\n' "$@")" ] || \
        fail "unexpected calls:\ngot:\n$(cat "$CALLS_FILE")\nexpected:\n$(printf '%s\n' "$@")"
}

EXPECTED_TIMEOUT=10
FORCE_TIMEOUT=0
NTP_KIND=full
NTP_RESULT=0
BUSYBOX_RESULT=1
WGET_RESULT=0

check_sync 0 'ntpd -n -gq -c /proc/self/fd/0 -- clock.example.test'

NTP_RESULT=1
check_sync 1 'ntpd -n -gq -c /proc/self/fd/0 -- clock.example.test' \
    'busybox ntpd -n -q -p clock.example.test'

BUSYBOX_RESULT=0
check_sync 0 'ntpd -n -gq -c /proc/self/fd/0 -- clock.example.test' \
    'busybox ntpd -n -q -p clock.example.test'

NTP_KIND=busybox
NTP_RESULT=0
BUSYBOX_RESULT=1
check_sync 0 'ntpd -n -q -p clock.example.test'

# Verify BOTH full ntpd and busybox ntpd are wrapped with timeout
NTP_KIND=full
FORCE_TIMEOUT=1
check_sync 1 'timeout ntpd' 'timeout busybox'

# Verify wget uses both timeout -s KILL and -T <timeout>
FORCE_TIMEOUT=0
WGET_RESULT=0
: > "$CALLS_FILE"
HTTP_DATE="$(extract_http_date "http://example.test/")"
[ "$HTTP_DATE" = "Tue, 15 Dec 2026 06:00:00 GMT" ] || fail "unexpected extracted HTTP date: '$HTTP_DATE'"
[ "$(cat "$CALLS_FILE")" = "wget -T 10 -S -O /dev/null http://example.test/" ] || \
    fail "unexpected wget invocation: $(cat "$CALLS_FILE")"

FORCE_TIMEOUT=1
: > "$CALLS_FILE"
HTTP_DATE="$(extract_http_date "http://example.test/" || true)"
[ -z "$HTTP_DATE" ] || fail "expected empty HTTP date on wget timeout, got '$HTTP_DATE'"
[ "$(cat "$CALLS_FILE")" = "timeout wget" ] || fail "wget was not wrapped with timeout: $(cat "$CALLS_FILE")"

# Verify S41timesync start is non-blocking offline AND closes stdout/stderr promptly
MOCK_BIN="$TMP_DIR/mock_bin"
mkdir -p "$MOCK_BIN"
cat > "$MOCK_BIN/timeout" <<'EOF'
#!/bin/sh
# Simulate slow/offline hang while still respecting command args
shift 3
exec "$@"
EOF
cat > "$MOCK_BIN/ntpd" <<'EOF'
#!/bin/sh
[ "${1:-}" = "--version" ] && exit 1
sleep 30
exit 1
EOF
cat > "$MOCK_BIN/busybox" <<'EOF'
#!/bin/sh
[ "${2:-}" = "--help" ] && exit 0
sleep 30
exit 1
EOF
cat > "$MOCK_BIN/wget" <<'EOF'
#!/bin/sh
sleep 30
exit 1
EOF
chmod +x "$MOCK_BIN/timeout" "$MOCK_BIN/ntpd" "$MOCK_BIN/busybox" "$MOCK_BIN/wget"

OFFLINE_CONF="$TMP_DIR/offline.conf"
cat > "$OFFLINE_CONF" <<'EOF'
ntp_servers=192.0.2.1
time_http_urls=http://192.0.2.1/
time_sync_retries=2
time_sync_retry_delay=5
time_sync_interval=3600
EOF

OFFLINE_PIDFILE="$TMP_DIR/timesync.pid"
OFFLINE_LOGFILE="$TMP_DIR/timesync.log"
OFFLINE_OUT="$TMP_DIR/start.out"

t0="$(date +%s)"
(
    PATH="$MOCK_BIN:$PATH" \
    CONFIG_FILE="$OFFLINE_CONF" \
    PIDFILE="$OFFLINE_PIDFILE" \
    LOGFILE="$OFFLINE_LOGFILE" \
    TIMESYNC_DEFAULTS_FILE="$TMP_DIR/no-defaults" \
    /bin/sh "$INIT_SCRIPT" start 2>&1 | cat > "$OFFLINE_OUT"
) &
PIPE_PID=$!

waited=0
while kill -0 "$PIPE_PID" 2>/dev/null; do
    if [ "$waited" -ge 4 ]; then
        kill "$PIPE_PID" 2>/dev/null || true
        wait "$PIPE_PID" 2>/dev/null || true
        fail "S41timesync start blocked offline or held stdout/stderr open"
    fi
    sleep 1
    waited=$((waited + 1))
done
wait "$PIPE_PID"
t1="$(date +%s)"
elapsed=$((t1 - t0))

grep -Fq "Starting timesync: OK" "$OFFLINE_OUT" || fail "unexpected S41timesync start output: $(cat "$OFFLINE_OUT")"
[ -f "$OFFLINE_PIDFILE" ] || fail "S41timesync start did not write pidfile"
TS_PID="$(cat "$OFFLINE_PIDFILE")"
BG_PIDS+=("$TS_PID")
kill "$TS_PID" 2>/dev/null || true

# Verify synchronous --once mode works for direct sync testing
cat > "$MOCK_BIN/ntpd" <<'EOF'
#!/bin/sh
[ "${1:-}" = "--version" ] && exit 1
exit 0
EOF
PATH="$MOCK_BIN:$PATH" \
CONFIG_FILE="$OFFLINE_CONF" \
PIDFILE="$OFFLINE_PIDFILE" \
LOGFILE="$OFFLINE_LOGFILE" \
TIMESYNC_DEFAULTS_FILE="$TMP_DIR/no-defaults" \
    /bin/sh "$INIT_SCRIPT" --once

for config in openchime_rpi0w_defconfig openchime_ring_rpi0w_defconfig openchime_ring_rpi02w_defconfig; do
    grep -qx 'BR2_PACKAGE_BUSYBOX_CONFIG_FRAGMENT_FILES="$(BR2_EXTERNAL_OPENCHIME_PATH)/board/common/busybox.fragment"' \
        "$SCRIPT_DIR/../buildroot/configs/$config"
done
grep -qx 'CONFIG_TIMEOUT=y' "$SCRIPT_DIR/../buildroot/board/common/busybox.fragment"

echo "PASS: NTP/HTTP timeouts, non-blocking offline start (${elapsed}s), --once mode, and BusyBox config"
