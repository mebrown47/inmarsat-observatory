#!/usr/bin/env bash
# Copyright (c) 2026 Mike Brown
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Build the optional out-of-tree Classic Aero 4800x3600 AMBE vocoder plugin (.so) for aero-voice-rx.
# Clones jontio/libaeroambe's mbelib-master into a temporary directory (outside this repo) and compiles
# ambe_aero_4800.so implementing the inmarsat_ambe_v1 dlopen ABI.
#
# Usage:
#   ./tools/ambe-plugin/build_plugin.sh [OUTPUT_SO_PATH]
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
OUT="${1:-$HERE/ambe_aero_4800.so}"
TMP="$(mktemp -d)"; trap 'rm -rf "$TMP"' EXIT

echo "==> Cloning jontio/libaeroambe (mbelib-master) into $TMP"
git clone -q --depth 1 https://github.com/jontio/libaeroambe.git "$TMP/libaeroambe"
MBE="$TMP/libaeroambe/mbelib-master"

echo "==> Compiling $OUT"
cc -O2 -fPIC -shared -I"$MBE" \
  "$HERE/ambe_mbelib_plugin.c" \
  "$MBE/mbelib.c" \
  "$MBE/ambe4800x3600.c" \
  "$MBE/ambe3600x2400.c" \
  "$MBE/ambe3600x2450.c" \
  "$MBE/imbe7100x4400.c" \
  "$MBE/imbe7200x4400.c" \
  "$MBE/ecc.c" \
  -lm -o "$OUT"

echo "==> Verifying exported inmarsat_ambe_v1 symbols"
nm -D "$OUT" | grep -E "ambe_plugin_(abi_version|name|new|free|reset|decode_4800)"
echo "ok: built $OUT"
