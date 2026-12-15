#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
DTS="$SCRIPT_DIR/../buildroot/board/raspberrypizero2w/openchime-ring-audio-overlay.dts"

if [ ! -f "$DTS" ]; then
    echo "[test-ring-audio-overlay] ERROR: overlay source not found: $DTS" >&2
    exit 1
fi

if ! command -v dtc >/dev/null 2>&1; then
    if [ "${CI:-}" = "true" ] || [ "${REQUIRE_DTC:-0}" = "1" ]; then
        echo '[test-ring-audio-overlay] ERROR: dtc not found (install device-tree-compiler)' >&2
        exit 1
    fi
    echo '[test-ring-audio-overlay] skipped: dtc not found (set REQUIRE_DTC=1 to fail)'
    exit 0
fi

TMP_DIR="$(mktemp -d)"
trap 'rm -rf "$TMP_DIR"' EXIT

DTBO="$TMP_DIR/openchime-ring-audio.dtbo"
DECOMPILED="$TMP_DIR/openchime-ring-audio.decompiled.dts"

dtc -@ -I dts -O dtb -W no-unit_address_vs_reg -o "$DTBO" "$DTS"
[ -s "$DTBO" ] || {
    echo '[test-ring-audio-overlay] ERROR: compiled overlay dtbo is empty' >&2
    exit 1
}

dtc -I dtb -O dts -W no-unit_address_vs_reg -o "$DECOMPILED" "$DTBO"

assert_match() {
    local pattern="$1"
    local description="$2"
    if ! grep -Eq "$pattern" "$DECOMPILED"; then
        echo "[test-ring-audio-overlay] ERROR: missing $description in decompiled overlay" >&2
        cat "$DECOMPILED" >&2
        exit 1
    fi
}

assert_match 'dai-tdm-slot-num[[:space:]]*=[[:space:]]*<(0x0*2|2)>;' 'dai-tdm-slot-num = <2>'
assert_match 'dai-tdm-slot-width[[:space:]]*=[[:space:]]*<(0x0*20|32)>;' 'dai-tdm-slot-width = <32>'
assert_match 'format[[:space:]]*=[[:space:]]*"i2s";' 'format = "i2s"'
assert_match 'bitclock-master;' 'bitclock-master'
assert_match 'frame-master;' 'frame-master'
assert_match 'compatible[[:space:]]*=[[:space:]]*"maxim,max98357a";' 'maxim,max98357a codec'
assert_match 'compatible[[:space:]]*=[[:space:]]*"adi,adau7002";' 'adi,adau7002 codec'
assert_match 'compatible[[:space:]]*=[[:space:]]*"audio-graph-card2";' 'audio-graph-card2 card'

echo '[test-ring-audio-overlay] passed'
