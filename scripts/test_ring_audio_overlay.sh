#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
DTS="$SCRIPT_DIR/../buildroot/board/raspberrypizero2w/openchime-ring-audio-overlay.dts"

if [ ! -f "$DTS" ]; then
    echo "[test-ring-audio-overlay] ERROR: overlay source not found: $DTS" >&2
    exit 1
fi

if ! command -v dtc >/dev/null 2>&1 || ! command -v fdtget >/dev/null 2>&1; then
    if [ "${CI:-}" = "true" ] || [ "${REQUIRE_DTC:-0}" = "1" ]; then
        echo '[test-ring-audio-overlay] ERROR: dtc/fdtget not found (install device-tree-compiler)' >&2
        exit 1
    fi
    echo '[test-ring-audio-overlay] skipped: dtc/fdtget not found (set REQUIRE_DTC=1 to fail)'
    exit 0
fi

TMP_DIR="$(mktemp -d)"
trap 'rm -rf "$TMP_DIR"' EXIT

DTBO="$TMP_DIR/openchime-ring-audio.dtbo"

dtc -@ -I dts -O dtb -W no-unit_address_vs_reg -o "$DTBO" "$DTS"
[ -s "$DTBO" ] || {
    echo '[test-ring-audio-overlay] ERROR: compiled overlay dtbo is empty' >&2
    exit 1
}

CPU_EP=/fragment@0/__overlay__/port/endpoint
AMP=/fragment@1/__overlay__/ring-amp
MIC=/fragment@1/__overlay__/ring-mic
CARD=/fragment@2/__overlay__

fail() {
    echo "[test-ring-audio-overlay] ERROR: $*" >&2
    exit 1
}

assert_prop() {
    local node="$1" prop="$2" type="$3" expected="$4" actual
    actual="$(fdtget -t "$type" "$DTBO" "$node" "$prop" 2>&1)" ||
        fail "$node is missing $prop ($actual)"
    [ "$actual" = "$expected" ] ||
        fail "$node $prop is '$actual', expected '$expected'"
}

assert_flag() {
    local node="$1" prop="$2"
    fdtget "$DTBO" "$node" "$prop" >/dev/null 2>&1 || fail "$node is missing $prop"
}

assert_prop "$CPU_EP" dai-tdm-slot-num u 2
assert_prop "$CPU_EP" dai-tdm-slot-width u 32
assert_prop "$CPU_EP" format s i2s
assert_flag "$CPU_EP" bitclock-master
assert_flag "$CPU_EP" frame-master
assert_prop "$AMP" compatible s maxim,max98357a
assert_prop "$MIC" compatible s adi,adau7002
assert_prop "$CARD" compatible s audio-graph-card2

echo '[test-ring-audio-overlay] passed'
