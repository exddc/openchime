#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_DIR="$(dirname "$SCRIPT_DIR")"

COMMON_OVERLAY="$PROJECT_DIR/buildroot/board/common/rootfs_overlay"
CHIME_OVERLAY="$PROJECT_DIR/buildroot/board/raspberrypi0w/rootfs_overlay"
RING_OVERLAY="$PROJECT_DIR/buildroot/board/raspberrypizero2w/rootfs_overlay"

OTA_COMMON="$COMMON_OVERLAY/usr/local/sbin/ota-common.sh"
OTA_INSTALL="$COMMON_OVERLAY/usr/local/sbin/ota-install"
OTA_ROLLBACK="$COMMON_OVERLAY/usr/local/sbin/ota-rollback"
S42OTAGUARD="$COMMON_OVERLAY/etc/init.d/S42otaguard"
CHIME_S99OTACONFIRM="$CHIME_OVERLAY/etc/init.d/S99otaconfirm"
RING_S99OTACONFIRM="$RING_OVERLAY/etc/init.d/S99otaconfirm"
DEPLOY_SCRIPT="$PROJECT_DIR/scripts/deploy.sh"

TMP_ROOT="$(mktemp -d)"
trap 'rm -rf "$TMP_ROOT"' EXIT

fail() {
    echo "[test-ota-scripts] ERROR: $*" >&2
    exit 1
}

assert_eq() {
    local actual="$1"
    local expected="$2"
    local label="$3"
    if [ "$actual" != "$expected" ]; then
        fail "$label: expected '$expected', got '$actual'"
    fi
}

assert_contains() {
    local haystack="$1"
    local needle="$2"
    local label="$3"
    if ! grep -Fq "$needle" <<< "$haystack"; then
        fail "$label: expected '$needle' in output: $haystack"
    fi
}

sha256_of_file() {
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum "$1" | awk '{print $1}'
    else
        shasum -a 256 "$1" | awk '{print $1}'
    fi
}

read_kv() {
    local file="$1"
    local key="$2"
    sed -n "s/^${key}=//p" "$file" | tail -n 1
}

write_status_mock() {
    local path="$1"
    local name="$2"
    cat > "$path" <<EOF
#!/bin/sh
c=\$(cat "$path.count" 2>/dev/null || echo 0)
c=\$((c + 1))
echo "\$c" > "$path.count"
state=\$(sed -n "\${c}p" "$path.states")
[ -n "\$state" ] || state=\$(tail -n 1 "$path.states")
echo "$name supervisor is running (PID 100)"
if [ "\$state" = up ]; then
    echo "$name process is running"
else
    echo "$name process is not running (supervisor will restart it)"
fi
EOF
    chmod +x "$path"
}

set_states() {
    local path="$1"
    shift
    printf '%s\n' "$@" > "$path.states"
    rm -f "$path.count"
}

test_s99otaconfirm() {
    local work="$TMP_ROOT/s99otaconfirm"
    mkdir -p "$work"

    local pending="$work/pending.env"
    local confirm_log="$work/confirm.log"
    local log="$work/chime.log"
    local mock_confirm="$work/ota-confirm"
    local mock_chime="$work/S99chime"
    local mock_webd="$work/S45webd"

    cat > "$mock_confirm" <<EOF
#!/bin/sh
echo "webd_calls=\$(cat "$mock_webd.count")" >> "$confirm_log"
rm -f "$pending"
EOF
    chmod +x "$mock_confirm"
    write_status_mock "$mock_chime" chime
    write_status_mock "$mock_webd" chime-webd

    reset_case() {
        : > "$pending"
        rm -f "$confirm_log" "$log"
    }

    run_confirm() {
        local script="$1"
        shift
        env OTA_PENDING_FILE="$pending" OTA_CONFIRM_BIN="$mock_confirm" OTA_CONFIRM_LOG="$log" \
            OTA_CONFIRM_POLL_SECONDS=1 OTA_CONFIRM_STABLE_SECONDS=2 OTA_CONFIRM_TIMEOUT_SECONDS=8 \
            CHIME_INIT="$mock_chime" WEBD_INIT="$mock_webd" "$@" \
            /bin/sh "$script" confirm
    }

    local out rc

    reset_case
    set_states "$mock_chime" up down up down up down up down up down
    set_states "$mock_webd" up
    rc=0
    out="$(run_confirm "$CHIME_S99OTACONFIRM" OTA_CONFIRM_TIMEOUT_SECONDS=5)" || rc=$?
    [ "$rc" -ne 0 ] || fail "chime crash loop: expected non-zero exit, got 0: $out"
    assert_contains "$out" "WARN (timed out" "chime crash loop result"
    [ ! -f "$confirm_log" ] || fail "chime crash loop: ota-confirm was called"
    [ -f "$pending" ] || fail "chime crash loop: pending.env was removed"
    assert_contains "$(cat "$log")" "update left pending" "chime crash loop log"

    reset_case
    set_states "$mock_webd" down
    rc=0
    out="$(run_confirm "$RING_S99OTACONFIRM" OTA_CONFIRM_TIMEOUT_SECONDS=2)" || rc=$?
    [ "$rc" -ne 0 ] || fail "ring webd down: expected non-zero exit, got 0: $out"
    assert_contains "$out" "WARN (timed out: webd not healthy)" "ring webd down result"
    [ ! -f "$confirm_log" ] || fail "ring webd down: ota-confirm was called"
    [ -f "$pending" ] || fail "ring webd down: pending.env was removed"

    reset_case
    set_states "$mock_webd" down down up
    rc=0
    out="$(run_confirm "$RING_S99OTACONFIRM")" || rc=$?
    [ "$rc" -eq 0 ] || fail "webd healthy after restarts: expected exit 0, got $rc: $out"
    assert_contains "$out" "OK (confirmed)" "webd healthy after restarts result"
    [ ! -f "$pending" ] || fail "webd healthy after restarts: pending.env was not cleared"
    assert_contains "$(cat "$log")" "confirmed pending update" "webd healthy after restarts log"

    reset_case
    set_states "$mock_webd" up down up
    rc=0
    out="$(run_confirm "$RING_S99OTACONFIRM")" || rc=$?
    [ "$rc" -eq 0 ] || fail "webd crash mid-window: expected exit 0, got $rc: $out"
    assert_contains "$out" "OK (confirmed)" "webd crash mid-window result"
    local calls
    calls="$(sed -n 's/^webd_calls=//p' "$confirm_log")"
    [ "$calls" -ge 4 ] || fail "webd crash mid-window: expected confirmation at status call 4 or later, got call $calls"

    reset_case
    set_states "$mock_chime" up
    set_states "$mock_webd" up
    rc=0
    out="$(run_confirm "$CHIME_S99OTACONFIRM" OTA_CONFIRM_STABLE_SECONDS=1)" || rc=$?
    [ "$rc" -eq 0 ] || fail "chime healthy: expected exit 0, got $rc: $out"
    assert_contains "$out" "OK (confirmed)" "chime healthy result"
    [ -f "$mock_chime.count" ] || fail "chime healthy: S99chime status was not checked"
    [ ! -f "$pending" ] || fail "chime healthy: pending.env was not cleared"

    reset_case
    set_states "$mock_chime" down
    set_states "$mock_webd" up
    rc=0
    out="$(run_confirm "$RING_S99OTACONFIRM" OTA_CONFIRM_STABLE_SECONDS=1)" || rc=$?
    [ "$rc" -eq 0 ] || fail "ring healthy: expected exit 0, got $rc: $out"
    assert_contains "$out" "OK (confirmed)" "ring healthy result"
    [ ! -f "$mock_chime.count" ] || fail "ring healthy: S99chime status was checked on Ring"
    [ ! -f "$pending" ] || fail "ring healthy: pending.env was not cleared"

    reset_case
    set_states "$mock_webd" down
    (sleep 1; rm -f "$pending") &
    local remover_pid=$!
    rc=0
    out="$(run_confirm "$RING_S99OTACONFIRM")" || rc=$?
    wait "$remover_pid"
    [ "$rc" -eq 0 ] || fail "pending removed externally: expected exit 0, got $rc: $out"
    assert_contains "$out" "OK (no pending update)" "pending removed externally result"
    [ ! -f "$confirm_log" ] || fail "pending removed externally: ota-confirm was called"

    rm -f "$pending"
    out="$(OTA_PENDING_FILE="$pending" /bin/sh "$CHIME_S99OTACONFIRM" start)"
    assert_eq "$out" "Starting ota-confirm: OK (no pending update)" "start without pending update"

    reset_case
    set_states "$mock_chime" up
    set_states "$mock_webd" up
    local start_out="$work/start.out"
    local t0 t1
    t0="$(date +%s)"
    env OTA_PENDING_FILE="$pending" OTA_CONFIRM_BIN="$mock_confirm" OTA_CONFIRM_LOG="$log" \
        OTA_CONFIRM_POLL_SECONDS=1 OTA_CONFIRM_STABLE_SECONDS=2 OTA_CONFIRM_TIMEOUT_SECONDS=8 \
        CHIME_INIT="$mock_chime" WEBD_INIT="$mock_webd" \
        /bin/sh "$CHIME_S99OTACONFIRM" start 2>&1 | cat > "$start_out"
    t1="$(date +%s)"
    [ $((t1 - t0)) -le 1 ] || fail "start: expected return within 1s, took $((t1 - t0))s"
    assert_eq "$(cat "$start_out")" "Starting ota-confirm: OK (confirming in background)" "start output"
    [ ! -f "$confirm_log" ] || fail "start: ota-confirm ran before the stability window elapsed"
    local tries=0
    while [ -f "$pending" ] && [ "$tries" -lt 10 ]; do
        sleep 1
        tries=$((tries + 1))
    done
    [ -f "$confirm_log" ] || fail "start: background check did not run ota-confirm within 10s"
    assert_contains "$(cat "$log")" "confirmed pending update" "start background log"

    local mock_bin="$work/bin"
    local reboot_log="$work/reboot.log"
    local state_dir="$work/state"
    mkdir -p "$mock_bin" "$state_dir"
    printf '#!/bin/sh\necho "reboot $*" >> "%s"\n' "$reboot_log" > "$mock_bin/reboot"
    printf '#!/bin/sh\nexit 0\n' > "$mock_bin/sync"
    chmod +x "$mock_bin/reboot" "$mock_bin/sync"
    echo "root=/dev/mmcblk0p3 rootwait" > "$work/proc_cmdline"

    run_start_until_timeout() {
        local script="$1"
        local target_slot="$2"
        local status_file="$3"
        reset_case
        rm -f "$reboot_log"
        printf 'TARGET_SLOT=%s\nATTEMPTS_LEFT=2\n' "$target_slot" > "$pending"
        set_states "$mock_chime" down
        set_states "$mock_webd" down
        env PATH="$mock_bin:$PATH" OTA_COMMON_SH="$OTA_COMMON" OTA_PROC_CMDLINE="$work/proc_cmdline" \
            OTA_STATUS_FILE="$status_file" OTA_PENDING_FILE="$pending" OTA_CONFIRM_BIN="$mock_confirm" \
            OTA_CONFIRM_LOG="$log" OTA_CONFIRM_POLL_SECONDS=1 OTA_CONFIRM_STABLE_SECONDS=1 \
            OTA_CONFIRM_TIMEOUT_SECONDS=1 REBOOT_GRACE_SECONDS=0 \
            CHIME_INIT="$mock_chime" WEBD_INIT="$mock_webd" \
            /bin/sh "$script" start >/dev/null
        local waited=0
        while ! grep -Eq "not rebooting|rebooting to retry" "$log" 2>/dev/null && [ "$waited" -lt 10 ]; do
            sleep 1
            waited=$((waited + 1))
        done
        sleep 1
    }

    local script
    for script in "$CHIME_S99OTACONFIRM" "$RING_S99OTACONFIRM"; do
        rm -f "$state_dir/status.env"
        run_start_until_timeout "$script" B "$state_dir/status.env"
        [ -f "$reboot_log" ] || fail "$script timeout on pending slot: did not reboot"
        assert_eq "$(cat "$reboot_log")" $'reboot \nreboot -f' "$script timeout reboot sequence"
        assert_eq "$(read_kv "$state_dir/status.env" LAST_ERROR)" "confirm_timeout_slot_B" "$script timeout LAST_ERROR"
        [ -f "$pending" ] || fail "$script timeout: pending.env was removed"

        run_start_until_timeout "$script" A "$state_dir/status.env"
        [ ! -f "$reboot_log" ] || fail "$script timeout on another slot: rebooted"
        assert_contains "$(cat "$log")" "not rebooting" "$script timeout on another slot log"

        : > "$work/not-a-dir"
        run_start_until_timeout "$script" B "$work/not-a-dir/status.env"
        [ ! -f "$reboot_log" ] || fail "$script timeout with unwritable state: rebooted"
        assert_contains "$(cat "$log")" "not rebooting" "$script timeout with unwritable state log"
    done

    echo "[test-ota-scripts] PASS: S99otaconfirm stability window, background start, and timeout reboot"
}

test_s42otaguard_and_rollback() {
    local work="$TMP_ROOT/s42otaguard"
    local mock_bin="$work/bin"
    local state_dir="$work/ota"
    local boot_dir="$work/boot"
    mkdir -p "$mock_bin" "$state_dir" "$boot_dir"

    local cmdline="$boot_dir/cmdline.txt"
    local proc_cmdline="$work/proc_cmdline"
    local mounts="$work/mounts"
    local reboot_log="$work/reboot.log"
    local sync_log="$work/sync.log"
    local pending="$state_dir/pending.env"
    local status="$state_dir/status.env"

    echo "console=serial0,115200 root=/dev/mmcblk0p3 rootfstype=ext4 rootwait" > "$cmdline"
    echo "console=serial0,115200 root=/dev/mmcblk0p3 rootfstype=ext4 rootwait" > "$proc_cmdline"
    printf '/dev/mmcblk0p1 %s vfat rw 0 0\n/dev/mmcblk0p3 / ext4 ro 0 0\n' "$boot_dir" > "$mounts"

    cat > "$pending" <<'EOF'
STATE=pending
TARGET_SLOT=B
PREVIOUS_SLOT=A
FW_VERSION=0.3.7
SHA256=deadbeef
APPLY_TIME_UTC=2026-01-01T00:00:00Z
ATTEMPTS_LEFT=3
EOF

    cat > "$mock_bin/reboot" <<EOF
#!/bin/sh
echo "reboot \$*" >> "$reboot_log"
EOF
    cat > "$mock_bin/sync" <<EOF
#!/bin/sh
pending_exists=no
[ -f "$pending" ] && pending_exists=yes
last_result=""
[ -f "$status" ] && last_result=\$(sed -n 's/^LAST_RESULT=//p' "$status" | tail -n 1)
echo "sync pending=\${pending_exists} last_result=\${last_result}" >> "$sync_log"
EOF
    chmod +x "$mock_bin/reboot" "$mock_bin/sync"

    run_guard() {
        PATH="$mock_bin:$PATH" \
        OTA_COMMON_SH="$OTA_COMMON" \
        OTA_ROLLBACK_BIN="$OTA_ROLLBACK" \
        OTA_STATE_DIR="$state_dir" \
        OTA_PENDING_FILE="$pending" \
        OTA_STATUS_FILE="$status" \
        OTA_BOOT_MOUNT_DIR="$boot_dir" \
        OTA_CMDLINE_PATH="$cmdline" \
        OTA_PROC_CMDLINE="$proc_cmdline" \
        OTA_MOUNTS_FILE="$mounts" \
        OTA_MAX_ATTEMPTS=3 \
            /bin/sh "$S42OTAGUARD" start
    }

    local out
    out="$(run_guard)"
    assert_contains "$out" "OK (attempts_left=2)" "boot 1 countdown"
    assert_eq "$(read_kv "$pending" ATTEMPTS_LEFT)" "2" "boot 1 ATTEMPTS_LEFT"
    [ ! -f "$reboot_log" ] || fail "boot 1 triggered unexpected reboot"

    out="$(run_guard)"
    assert_contains "$out" "OK (attempts_left=1)" "boot 2 countdown"
    assert_eq "$(read_kv "$pending" ATTEMPTS_LEFT)" "1" "boot 2 ATTEMPTS_LEFT"
    [ ! -f "$reboot_log" ] || fail "boot 2 triggered unexpected reboot"

    out="$(run_guard)"
    assert_contains "$out" "OK (attempts_left=0)" "boot 3 countdown"
    assert_eq "$(read_kv "$pending" ATTEMPTS_LEFT)" "0" "boot 3 ATTEMPTS_LEFT"
    [ ! -f "$reboot_log" ] || fail "boot 3 triggered unexpected reboot"

    out="$(run_guard)"
    assert_contains "$out" "ROLLBACK (attempts exhausted)" "boot 4 auto-rollback"
    [ -f "$reboot_log" ] || fail "boot 4 did not invoke reboot"
    assert_contains "$(cat "$reboot_log")" "reboot -f" "boot 4 reboot -f"
    [ ! -f "$pending" ] || fail "pending.env still exists after auto-rollback"
    assert_contains "$(cat "$cmdline")" "root=/dev/mmcblk0p2" "cmdline reverted to slot A"
    assert_eq "$(read_kv "$status" LAST_RESULT)" "rollback_auto" "LAST_RESULT preserved as rollback_auto"
    assert_eq "$(read_kv "$status" LAST_ERROR)" "attempts_exhausted_slot_B" "LAST_ERROR recorded"
    assert_eq "$(read_kv "$status" LAST_GOOD_SLOT)" "A" "LAST_GOOD_SLOT set to A"

    [ -f "$sync_log" ] || fail "sync was not called during rollback"
    if ! grep -Fq "sync pending=no last_result=rollback_auto" "$sync_log"; then
        fail "sync did not run after pending.env removal and status write: $(cat "$sync_log")"
    fi

    : > "$pending"
    rm -f "$sync_log"
    PATH="$mock_bin:$PATH" \
    OTA_COMMON_SH="$OTA_COMMON" \
    OTA_STATE_DIR="$state_dir" \
    OTA_PENDING_FILE="$pending" \
    OTA_STATUS_FILE="$status" \
    OTA_BOOT_MOUNT_DIR="$boot_dir" \
    OTA_CMDLINE_PATH="$cmdline" \
    OTA_PROC_CMDLINE="$proc_cmdline" \
    OTA_MOUNTS_FILE="$mounts" \
        /bin/sh "$OTA_ROLLBACK" --slot A --no-reboot >/dev/null
    assert_eq "$(read_kv "$status" LAST_RESULT)" "rollback_requested" "direct rollback default LAST_RESULT"
    if ! grep -Fq "sync pending=no last_result=rollback_requested" "$sync_log"; then
        fail "direct ota-rollback --no-reboot did not sync after writes: $(cat "$sync_log")"
    fi

    echo "[test-ota-scripts] PASS: S42otaguard 3-attempt budget and ota-rollback durability"
}

test_ota_install_guards() {
    local work="$TMP_ROOT/ota_install"
    local state_dir="$work/ota"
    local boot_dir="$work/boot"
    local sys_block="$work/sys_block"
    local dev_dir="$work/dev"
    local mock_bin="$work/bin"
    mkdir -p "$state_dir" "$boot_dir" "$sys_block" "$dev_dir" "$mock_bin"

    local cmdline="$boot_dir/cmdline.txt"
    local proc_cmdline="$work/proc_cmdline"
    local mounts="$work/mounts"
    local status="$state_dir/status.env"
    local pending="$state_dir/pending.env"
    local dev_a="$dev_dir/mmcblk0p2"
    local dev_b="$dev_dir/mmcblk0p3"
    local img="$work/rootfs.ext4"

    if ! command -v sha256sum >/dev/null 2>&1; then
        cat > "$mock_bin/sha256sum" <<'EOF'
#!/bin/sh
exec shasum -a 256 "$@"
EOF
        chmod +x "$mock_bin/sha256sum"
    fi

    printf 'UNCHANGED_A' > "$dev_a"
    printf 'UNCHANGED_B' > "$dev_b"
    dd if=/dev/zero of="$img" bs=1024 count=4 2>/dev/null
    local img_sha
    img_sha="$(sha256_of_file "$img")"

    echo "console=serial0,115200 root=$dev_a rootfstype=ext4 rootwait" > "$cmdline"

    run_install() {
        PATH="$mock_bin:$PATH" \
        OTA_COMMON_SH="$OTA_COMMON" \
        OTA_STATE_DIR="$state_dir" \
        OTA_PENDING_FILE="$pending" \
        OTA_STATUS_FILE="$status" \
        OTA_BOOT_MOUNT_DIR="$boot_dir" \
        OTA_ROOT_A_DEVICE="$dev_a" \
        OTA_ROOT_B_DEVICE="$dev_b" \
        OTA_CMDLINE_PATH="$cmdline" \
        OTA_PROC_CMDLINE="$proc_cmdline" \
        OTA_MOUNTS_FILE="$mounts" \
        OTA_SYS_BLOCK_DIR="$sys_block" \
            /bin/sh "$OTA_INSTALL" "$@"
    }

    echo "console=serial0,115200 root=/dev/unknown0 rootwait" > "$proc_cmdline"
    printf '/dev/mmcblk0p1 %s vfat rw 0 0\n/dev/unknown0 / ext4 rw 0 0\n' "$boot_dir" > "$mounts"

    local out rc=0
    out="$(run_install --image "$img" --sha256 "$img_sha" --version 0.3.7 --no-reboot 2>&1)" || rc=$?
    [ "$rc" -ne 0 ] || fail "ota-install succeeded with unknown current_slot"
    assert_contains "$out" "unable to determine current root slot" "unknown slot diagnostic"
    assert_eq "$(read_kv "$status" LAST_ERROR)" "unknown_current_slot" "unknown slot LAST_ERROR"
    assert_eq "$(cat "$dev_a")" "UNCHANGED_A" "slot A untouched on unknown current_slot"
    assert_eq "$(cat "$dev_b")" "UNCHANGED_B" "slot B untouched on unknown current_slot"

    echo "console=serial0,115200 root=$dev_a rootwait" > "$proc_cmdline"
    printf '/dev/mmcblk0p1 %s vfat rw 0 0\n%s / ext4 rw 0 0\n%s /mnt/other ext4 rw 0 0\n' \
        "$boot_dir" "$dev_a" "$dev_b" > "$mounts"

    rc=0
    out="$(run_install --image "$img" --sha256 "$img_sha" --version 0.3.7 --no-reboot 2>&1)" || rc=$?
    [ "$rc" -ne 0 ] || fail "ota-install succeeded when target device was mounted"
    assert_contains "$out" "refusing to write to mounted target device" "mounted target diagnostic"
    assert_eq "$(read_kv "$status" LAST_ERROR)" "target_device_mounted" "mounted target LAST_ERROR"
    assert_eq "$(cat "$dev_b")" "UNCHANGED_B" "mounted slot B untouched"

    printf '/dev/mmcblk0p1 %s vfat rw 0 0\n%s / ext4 rw 0 0\n' "$boot_dir" "$dev_a" > "$mounts"
    mkdir -p "$sys_block/mmcblk0p3"
    echo "4" > "$sys_block/mmcblk0p3/size"

    rc=0
    out="$(run_install --image "$img" --sha256 "$img_sha" --version 0.3.7 --no-reboot 2>&1)" || rc=$?
    [ "$rc" -ne 0 ] || fail "ota-install succeeded when image exceeded partition size"
    assert_contains "$out" "exceeds target partition" "oversized image diagnostic"
    assert_eq "$(read_kv "$status" LAST_ERROR)" "image_too_large" "oversized image LAST_ERROR"
    assert_eq "$(cat "$dev_b")" "UNCHANGED_B" "slot B untouched when image too large"

    printf 'TARGET_SLOT=A\nPREVIOUS_SLOT=B\nATTEMPTS_LEFT=2\n' > "$pending"
    rc=0
    out="$(run_install --image - --size-bytes 4096 --sha256 "$img_sha" --version 0.3.7 --no-reboot < "$img" 2>&1)" || rc=$?
    [ "$rc" -ne 0 ] || fail "ota-install streaming succeeded when --size-bytes exceeded partition size"
    assert_contains "$out" "exceeds target partition" "streaming oversized image diagnostic"
    assert_eq "$(cat "$dev_b")" "UNCHANGED_B" "slot B untouched in streaming oversized check"

    [ -f "$pending" ] || fail "rejected install cleared the pending update without writing"

    echo "64" > "$sys_block/mmcblk0p3/size"
    local mock_dd="$mock_bin/dd"
    printf '#!/bin/sh\ncat > /dev/null\n[ ! -f "%s" ] || echo present > "%s"\nexit 1\n' \
        "$pending" "$work/pending_during_write" > "$mock_dd"
    chmod +x "$mock_dd"
    rc=0
    run_install --image - --size-bytes 4096 --sha256 "$img_sha" --version 0.3.7 --no-reboot < "$img" >/dev/null 2>&1 || rc=$?
    rm -f "$mock_dd"
    [ "$rc" -ne 0 ] || fail "ota-install succeeded when the write failed"
    [ ! -f "$work/pending_during_write" ] || fail "pending update still present while overwriting its rollback slot"
    [ ! -f "$pending" ] || fail "interrupted install left a pending update that rolls back to a damaged slot"

    echo "[test-ota-scripts] PASS: ota-install safety guards"
}

test_deploy_script() {
    local work="$TMP_ROOT/deploy"
    local mock_bin="$work/bin"
    mkdir -p "$mock_bin"

    local img="$work/rootfs.ext4"
    printf 'fake-rootfs-image' > "$img"

    local ssh_log="$work/ssh.log"
    local scp_log="$work/scp.log"

    cat > "$mock_bin/scp" <<EOF
#!/usr/bin/env bash
printf 'scp %s\n' "\$*" >> "$scp_log"
exit 0
EOF

    cat > "$mock_bin/ssh" <<EOF
#!/usr/bin/env bash
cmd="\${@: -1}"
printf 'ssh %s\n' "\$cmd" >> "$ssh_log"
case "\$cmd" in
    *"/proc/mounts"*)
        echo "\${MOCK_ROOTFS_STATE:-ro_installed}"
        ;;
    *"/usr/local/sbin/ota-install --image"*)
        cat >/dev/null
        echo "[ota] mock install ok"
        ;;
    *"echo online"*)
        echo "online"
        ;;
    *"/data/ota/pending.env"*S99otaconfirm*)
        echo "\${MOCK_CONFIRM_STATE:-cleared:confirmed}"
        ;;
    *"/etc/init.d/S99chime status"*)
        printf '%s\n' "\${MOCK_CHIME_STATUS:-}"
        ;;
    *"=== current root ==="*)
        echo "=== current root ==="
        echo "root=/dev/mmcblk0p3"
        ;;
    *)
        exit 0
        ;;
esac
EOF
    chmod +x "$mock_bin/ssh" "$mock_bin/scp"

    rm -f "$ssh_log" "$scp_log"
    local out
    out="$(PATH="$mock_bin:$PATH" MOCK_ROOTFS_STATE=ro_installed \
        bash "$DEPLOY_SCRIPT" firmware ring.local --image "$img" --version 0.3.7 --no-reboot)"
    assert_contains "$out" "mounted read-only" "ro rootfs skip message"
    [ ! -f "$scp_log" ] || fail "deploy.sh called scp on a read-only Ring rootfs: $(cat "$scp_log")"
    assert_contains "$(cat "$ssh_log")" "/usr/local/sbin/ota-install" "ota-install invoked over ssh"

    rm -f "$ssh_log" "$scp_log"
    PATH="$mock_bin:$PATH" MOCK_ROOTFS_STATE=rw \
        bash "$DEPLOY_SCRIPT" firmware chime.local --image "$img" --version 0.3.7 --no-reboot >/dev/null
    [ -f "$scp_log" ] || fail "deploy.sh did not scp OTA scripts on rw rootfs"
    assert_contains "$(cat "$scp_log")" "ota-install" "rw rootfs synced ota-install"

    rm -f "$ssh_log" "$scp_log"
    local rc=0
    out="$(PATH="$mock_bin:$PATH" MOCK_ROOTFS_STATE=ro_installed MOCK_CONFIRM_STATE=pending \
        DEPLOY_REBOOT_WAIT_SECONDS=0 DEPLOY_CONFIRM_TIMEOUT_SECONDS=0 DEPLOY_POLL_INTERVAL_SECONDS=1 \
        bash "$DEPLOY_SCRIPT" firmware ring.local --image "$img" --version 0.3.7 --wait-online 2>&1)" || rc=$?
    [ "$rc" -ne 0 ] || fail "deploy.sh --wait-online succeeded when OTA stayed unconfirmed"
    assert_contains "$out" "not confirmed healthy" "unconfirmed --wait-online error"
    if grep -Fq "/usr/local/sbin/ota-confirm || true" "$ssh_log"; then
        fail "deploy.sh --wait-online blindly called ota-confirm"
    fi

    rm -f "$ssh_log" "$scp_log"
    out="$(PATH="$mock_bin:$PATH" MOCK_ROOTFS_STATE=ro_installed MOCK_CONFIRM_STATE=cleared:confirmed \
        DEPLOY_REBOOT_WAIT_SECONDS=0 DEPLOY_CONFIRM_TIMEOUT_SECONDS=2 DEPLOY_POLL_INTERVAL_SECONDS=1 \
        bash "$DEPLOY_SCRIPT" firmware ring.local --image "$img" --version 0.3.7 --wait-online 2>&1)"
    assert_contains "$out" "Device is back online" "confirmed --wait-online succeeds"

    local fake_bin="$work/chime-bin"
    printf '#!/bin/sh\n' > "$fake_bin"
    rm -f "$ssh_log" "$scp_log"
    rc=0
    out="$(PATH="$mock_bin:$PATH" \
        MOCK_CHIME_STATUS=$'chime supervisor is running (PID 55)\nchime process is not running (supervisor will restart it)' \
        bash "$DEPLOY_SCRIPT" chime chime.local --binary "$fake_bin" 2>&1)" || rc=$?
    [ "$rc" -ne 0 ] || fail "deploy.sh chime accepted crash-looping binary"
    assert_contains "$out" "rolling back binary" "deploy.sh chime rolled back unhealthy binary"

    if ! grep -Fq -- "rsync -a --delete --exclude /output/ /home/builder/openchime/buildroot/ /home/builder/br2-external/" "$DEPLOY_SCRIPT"; then
        fail "deploy.sh rsync command is missing --exclude /output/"
    fi

    echo "[test-ota-scripts] PASS: deploy.sh ro-rootfs, health checks, --wait-online, and rsync exclude"
}

test_s99otaconfirm
test_s42otaguard_and_rollback
test_ota_install_guards
test_deploy_script
echo "[test-ota-scripts] ALL PASSED"
