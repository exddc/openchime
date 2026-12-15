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

test_s99otaconfirm() {
    local work="$TMP_ROOT/s99otaconfirm"
    mkdir -p "$work"

    local pending="$work/pending.env"
    local confirm_called="$work/confirm_called"
    local mock_confirm="$work/ota-confirm"
    local mock_chime="$work/S99chime"
    local mock_webd="$work/S45webd"

    cat > "$mock_confirm" <<EOF
#!/bin/sh
echo "confirmed" >> "$confirm_called"
rm -f "$pending"
EOF
    chmod +x "$mock_confirm"

    # Case 1: Chime crash-looping (supervisor running, process not running) -> must reject
    : > "$pending"
    rm -f "$confirm_called"
    cat > "$mock_chime" <<'EOF'
#!/bin/sh
echo "chime supervisor is running (PID 101)"
echo "chime process is not running (supervisor will restart it)"
EOF
    cat > "$mock_webd" <<'EOF'
#!/bin/sh
echo "chime-webd supervisor is running (PID 102)"
echo "chime-webd process is running"
EOF
    chmod +x "$mock_chime" "$mock_webd"

    local out
    out="$(OTA_PENDING_FILE="$pending" OTA_CONFIRM_BIN="$mock_confirm" \
        OTA_CONFIRM_STABLE_SECONDS=0 CHIME_INIT="$mock_chime" WEBD_INIT="$mock_webd" \
        /bin/sh "$CHIME_S99OTACONFIRM" start)"
    assert_contains "$out" "WARN (chime not healthy)" "chime crash-loop rejected"
    [ ! -f "$confirm_called" ] || fail "ota-confirm was called while chime process was not running"
    [ -f "$pending" ] || fail "pending.env removed despite unhealthy chime"

    # Case 2: Ring webd crash-looping -> must reject
    cat > "$mock_webd" <<'EOF'
#!/bin/sh
echo "chime-webd supervisor is running (PID 102)"
echo "chime-webd process is not running (supervisor will restart it)"
EOF
    out="$(OTA_PENDING_FILE="$pending" OTA_CONFIRM_BIN="$mock_confirm" \
        OTA_CONFIRM_STABLE_SECONDS=0 WEBD_INIT="$mock_webd" \
        /bin/sh "$RING_S99OTACONFIRM" start)"
    assert_contains "$out" "WARN (webd not healthy)" "ring webd crash-loop rejected"
    [ ! -f "$confirm_called" ] || fail "ota-confirm was called on Ring while webd process was not running"

    # Case 3: Service healthy on first check, crashes before stability re-check -> must reject
    local webd_count="$work/webd_count"
    printf '0\n' > "$webd_count"
    cat > "$mock_webd" <<EOF
#!/bin/sh
c=\$(cat "$webd_count")
c=\$((c + 1))
echo "\$c" > "$webd_count"
echo "chime-webd supervisor is running (PID 102)"
if [ "\$c" -eq 1 ]; then
    echo "chime-webd process is running"
else
    echo "chime-webd process is not running (supervisor will restart it)"
fi
EOF
    chmod +x "$mock_webd"

    out="$(OTA_PENDING_FILE="$pending" OTA_CONFIRM_BIN="$mock_confirm" \
        OTA_CONFIRM_STABLE_SECONDS=1 WEBD_INIT="$mock_webd" \
        /bin/sh "$RING_S99OTACONFIRM" start)"
    assert_contains "$out" "WARN (webd not healthy)" "stability window catches post-start crash"
    [ ! -f "$confirm_called" ] || fail "ota-confirm was called when service crashed during stability window"

    # Case 4: Both supervisor and process running -> confirms on both Chime and Ring
    cat > "$mock_chime" <<'EOF'
#!/bin/sh
echo "chime supervisor is running (PID 101)"
echo "chime process is running"
EOF
    cat > "$mock_webd" <<'EOF'
#!/bin/sh
echo "chime-webd supervisor is running (PID 102)"
echo "chime-webd process is running"
EOF
    chmod +x "$mock_chime" "$mock_webd"

    : > "$pending"
    rm -f "$confirm_called"
    out="$(OTA_PENDING_FILE="$pending" OTA_CONFIRM_BIN="$mock_confirm" \
        OTA_CONFIRM_STABLE_SECONDS=0 CHIME_INIT="$mock_chime" WEBD_INIT="$mock_webd" \
        /bin/sh "$CHIME_S99OTACONFIRM" start)"
    assert_contains "$out" "OK (confirmed)" "chime healthy confirmation"
    [ -f "$confirm_called" ] || fail "ota-confirm was not called for healthy chime"
    [ ! -f "$pending" ] || fail "pending.env was not cleared on confirmation"

    : > "$pending"
    rm -f "$confirm_called"
    out="$(OTA_PENDING_FILE="$pending" OTA_CONFIRM_BIN="$mock_confirm" \
        OTA_CONFIRM_STABLE_SECONDS=0 WEBD_INIT="$mock_webd" \
        /bin/sh "$RING_S99OTACONFIRM" start)"
    assert_contains "$out" "OK (confirmed)" "ring healthy confirmation"
    [ -f "$confirm_called" ] || fail "ota-confirm was not called for healthy ring"

    echo "[test-ota-scripts] PASS: S99otaconfirm health checks"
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
    # Boot 1: 3 -> 2
    out="$(run_guard)"
    assert_contains "$out" "OK (attempts_left=2)" "boot 1 countdown"
    assert_eq "$(read_kv "$pending" ATTEMPTS_LEFT)" "2" "boot 1 ATTEMPTS_LEFT"
    [ ! -f "$reboot_log" ] || fail "boot 1 triggered unexpected reboot"

    # Boot 2: 2 -> 1
    out="$(run_guard)"
    assert_contains "$out" "OK (attempts_left=1)" "boot 2 countdown"
    assert_eq "$(read_kv "$pending" ATTEMPTS_LEFT)" "1" "boot 2 ATTEMPTS_LEFT"
    [ ! -f "$reboot_log" ] || fail "boot 2 triggered unexpected reboot"

    # Boot 3: 1 -> 0 (still gets its 3rd real boot attempt!)
    out="$(run_guard)"
    assert_contains "$out" "OK (attempts_left=0)" "boot 3 countdown"
    assert_eq "$(read_kv "$pending" ATTEMPTS_LEFT)" "0" "boot 3 ATTEMPTS_LEFT"
    [ ! -f "$reboot_log" ] || fail "boot 3 triggered premature rollback (off-by-one bug)"

    # Boot 4: 0 -> auto-rollback!
    out="$(run_guard)"
    assert_contains "$out" "ROLLBACK (attempts exhausted)" "boot 4 auto-rollback"
    [ -f "$reboot_log" ] || fail "boot 4 did not invoke reboot"
    assert_contains "$(cat "$reboot_log")" "reboot -f" "boot 4 reboot -f"
    [ ! -f "$pending" ] || fail "pending.env still exists after auto-rollback"
    assert_contains "$(cat "$cmdline")" "root=/dev/mmcblk0p2" "cmdline reverted to slot A"
    assert_eq "$(read_kv "$status" LAST_RESULT)" "rollback_auto" "LAST_RESULT preserved as rollback_auto"
    assert_eq "$(read_kv "$status" LAST_ERROR)" "attempts_exhausted_slot_B" "LAST_ERROR recorded"
    assert_eq "$(read_kv "$status" LAST_GOOD_SLOT)" "A" "LAST_GOOD_SLOT set to A"

    # Verify sync ran AFTER pending.env deletion and LAST_RESULT=rollback_auto write
    [ -f "$sync_log" ] || fail "sync was not called during rollback"
    if ! grep -Fq "sync pending=no last_result=rollback_auto" "$sync_log"; then
        fail "sync did not run after pending.env removal and status write: $(cat "$sync_log")"
    fi

    # Also test direct ota-rollback --no-reboot defaults to rollback_requested and syncs after writes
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

    # Provide sha256sum wrapper on systems that only have shasum
    if ! command -v sha256sum >/dev/null 2>&1; then
        cat > "$mock_bin/sha256sum" <<'EOF'
#!/bin/sh
exec shasum -a 256 "$@"
EOF
        chmod +x "$mock_bin/sha256sum"
    fi

    printf 'UNCHANGED_A' > "$dev_a"
    printf 'UNCHANGED_B' > "$dev_b"
    # Create a 4096-byte test image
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

    # Case 1: Unknown/empty current_slot -> must fail fast without writing slot A or B
    echo "console=serial0,115200 root=/dev/unknown0 rootwait" > "$proc_cmdline"
    printf '/dev/mmcblk0p1 %s vfat rw 0 0\n/dev/unknown0 / ext4 rw 0 0\n' "$boot_dir" > "$mounts"

    local out rc=0
    out="$(run_install --image "$img" --sha256 "$img_sha" --version 0.3.7 --no-reboot 2>&1)" || rc=$?
    [ "$rc" -ne 0 ] || fail "ota-install succeeded with unknown current_slot"
    assert_contains "$out" "unable to determine current root slot" "unknown slot diagnostic"
    assert_eq "$(read_kv "$status" LAST_ERROR)" "unknown_current_slot" "unknown slot LAST_ERROR"
    assert_eq "$(cat "$dev_a")" "UNCHANGED_A" "slot A untouched on unknown current_slot"
    assert_eq "$(cat "$dev_b")" "UNCHANGED_B" "slot B untouched on unknown current_slot"

    # Case 2: Target device is currently mounted -> must fail fast
    echo "console=serial0,115200 root=$dev_a rootwait" > "$proc_cmdline"
    printf '/dev/mmcblk0p1 %s vfat rw 0 0\n%s / ext4 rw 0 0\n%s /mnt/other ext4 rw 0 0\n' \
        "$boot_dir" "$dev_a" "$dev_b" > "$mounts"

    rc=0
    out="$(run_install --image "$img" --sha256 "$img_sha" --version 0.3.7 --no-reboot 2>&1)" || rc=$?
    [ "$rc" -ne 0 ] || fail "ota-install succeeded when target device was mounted"
    assert_contains "$out" "refusing to write to mounted target device" "mounted target diagnostic"
    assert_eq "$(read_kv "$status" LAST_ERROR)" "target_device_mounted" "mounted target LAST_ERROR"
    assert_eq "$(cat "$dev_b")" "UNCHANGED_B" "mounted slot B untouched"

    # Case 3: Image larger than target partition size (file mode) -> must fail fast
    printf '/dev/mmcblk0p1 %s vfat rw 0 0\n%s / ext4 rw 0 0\n' "$boot_dir" "$dev_a" > "$mounts"
    mkdir -p "$sys_block/mmcblk0p3"
    # 4 sectors * 512 = 2048 bytes < 4096-byte image
    echo "4" > "$sys_block/mmcblk0p3/size"

    rc=0
    out="$(run_install --image "$img" --sha256 "$img_sha" --version 0.3.7 --no-reboot 2>&1)" || rc=$?
    [ "$rc" -ne 0 ] || fail "ota-install succeeded when image exceeded partition size"
    assert_contains "$out" "exceeds target partition" "oversized image diagnostic"
    assert_eq "$(read_kv "$status" LAST_ERROR)" "image_too_large" "oversized image LAST_ERROR"
    assert_eq "$(cat "$dev_b")" "UNCHANGED_B" "slot B untouched when image too large"

    # Case 4: Streaming mode (--image - --size-bytes) larger than target partition -> must fail fast
    rc=0
    out="$(run_install --image - --size-bytes 4096 --sha256 "$img_sha" --version 0.3.7 --no-reboot < "$img" 2>&1)" || rc=$?
    [ "$rc" -ne 0 ] || fail "ota-install streaming succeeded when --size-bytes exceeded partition size"
    assert_contains "$out" "exceeds target partition" "streaming oversized image diagnostic"
    assert_eq "$(cat "$dev_b")" "UNCHANGED_B" "slot B untouched in streaming oversized check"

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

    # Case 1: Ring read-only rootfs firmware deploy must NOT call scp
    rm -f "$ssh_log" "$scp_log"
    local out
    out="$(PATH="$mock_bin:$PATH" MOCK_ROOTFS_STATE=ro_installed \
        bash "$DEPLOY_SCRIPT" firmware ring.local --image "$img" --version 0.3.7 --no-reboot)"
    assert_contains "$out" "mounted read-only" "ro rootfs skip message"
    [ ! -f "$scp_log" ] || fail "deploy.sh called scp on a read-only Ring rootfs: $(cat "$scp_log")"
    assert_contains "$(cat "$ssh_log")" "/usr/local/sbin/ota-install" "ota-install invoked over ssh"

    # Case 2: Read-write rootfs firmware deploy DOES sync OTA scripts via scp
    rm -f "$ssh_log" "$scp_log"
    PATH="$mock_bin:$PATH" MOCK_ROOTFS_STATE=rw \
        bash "$DEPLOY_SCRIPT" firmware chime.local --image "$img" --version 0.3.7 --no-reboot >/dev/null
    [ -f "$scp_log" ] || fail "deploy.sh did not scp OTA scripts on rw rootfs"
    assert_contains "$(cat "$scp_log")" "ota-install" "rw rootfs synced ota-install"

    # Case 3: --wait-online does NOT blindly call ota-confirm and fails if pending never clears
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

    # Case 4: --wait-online succeeds when S99otaconfirm confirms
    rm -f "$ssh_log" "$scp_log"
    out="$(PATH="$mock_bin:$PATH" MOCK_ROOTFS_STATE=ro_installed MOCK_CONFIRM_STATE=cleared:confirmed \
        DEPLOY_REBOOT_WAIT_SECONDS=0 DEPLOY_CONFIRM_TIMEOUT_SECONDS=2 DEPLOY_POLL_INTERVAL_SECONDS=1 \
        bash "$DEPLOY_SCRIPT" firmware ring.local --image "$img" --version 0.3.7 --wait-online 2>&1)"
    assert_contains "$out" "Device is back online" "confirmed --wait-online succeeds"

    # Case 5: deploy.sh chime health check rejects crash-looping service and rolls back
    local fake_bin="$work/chime-bin"
    printf '#!/bin/sh\n' > "$fake_bin"
    rm -f "$ssh_log" "$scp_log"
    rc=0
    out="$(PATH="$mock_bin:$PATH" \
        MOCK_CHIME_STATUS=$'chime supervisor is running (PID 55)\nchime process is not running (supervisor will restart it)' \
        bash "$DEPLOY_SCRIPT" chime chime.local --binary "$fake_bin" 2>&1)" || rc=$?
    [ "$rc" -ne 0 ] || fail "deploy.sh chime accepted crash-looping binary"
    assert_contains "$out" "rolling back binary" "deploy.sh chime rolled back unhealthy binary"

    # Case 6: rsync in deploy.sh excludes /output/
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
