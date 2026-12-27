#!/usr/bin/env bash
# Copyright (c) 2026 Mike Brown
# SPDX-License-Identifier: GPL-3.0-or-later
#
# run_tests.sh BUILD_DIR — inmarsat-rx and the Observatory on the committed test recording:
# 34 s of two I-4 F3 Aero-L 600 bit/s P-channels (tests/data). install.sh runs this before it
# installs anything. Prints one line per check and a RESULT line.
set -uo pipefail
BUILD="${1:-build}"
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# BUILD_DIR from where you are, else from the repository root (so tests/run_tests.sh build and
# ./run_tests.sh build both work).
[ -d "$BUILD" ] || [ ! -d "$HERE/../$BUILD" ] || BUILD="$HERE/../$BUILD"
BIN="$BUILD/inmarsat-rx"
[ -f "$BIN" ] || [ ! -f "$BIN.exe" ] || BIN="$BIN.exe"   # Windows (MSYS2)
DATA="$HERE/data/aerol600-i4f3-12k5.sigmf-meta"
TMP="$(mktemp -d)"; trap 'rm -rf "$TMP"' EXIT
pass=0; fail=0
check() { if eval "$2"; then echo "ok   $1"; pass=$((pass+1)); else echo "FAIL $1"; fail=$((fail+1)); fi; }
CH="-c 1545.060:aerol600:i4f3 -c 1545.065:aerol600:i4f3"

[ -x "$BIN" ] || { echo "no binary at $BIN"; echo "RESULT: 0 passed, 1 failed"; exit 1; }
# Tools the checks use. A missing one would fail its check as if the program were wrong (MSYS2's
# base install, for one, has no cmp or diff: pacman -S diffutils).
missing=""
for t in cmp diff sed sort grep python3; do command -v "$t" >/dev/null || missing="$missing $t"; done
[ -z "$missing" ] || { echo "missing tools:$missing (on MSYS2: pacman -S diffutils, and python for python3)"; echo "RESULT: 0 passed, 1 failed"; exit 1; }
check "plans list I-4 F3" "'$BIN' --plans | grep -q '^  i4f3 '"

# Decode: every frame, no channel errors, and the messages a check of the recording found.
"$BIN" -i "$DATA" $CH --stats 0 > "$TMP/out.jsonl" 2> "$TMP/err.txt"
check "decodes without error" "[ \$? -eq 0 ] && [ -s '$TMP/out.jsonl' ]"
check "both channels: 16 of 17 frames at 0.0% BER" "[ \$(grep -c 'SYNC frames 16 ber 0.0% SU 96/0' '$TMP/err.txt') -eq 2 ]"
check "five ACARS messages" "[ \$(wc -l < '$TMP/out.jsonl') -eq 5 ]"
check "PT-TME route clearance, word for word" \
  "grep -qF '\"text\":\"- #MDFPN/FNTAM3668/RP:DA:SBRJ:AA:SBBR:F:MUDKA,S21343W043345.UM409..ISIPI,S17078W' '$TMP/out.jsonl'"
check "records carry satellite and service" "grep -q '\"sat\":\"i4f3\",\"channel\":\"aerol600\"' '$TMP/out.jsonl'"
# Read the startup line into a variable: piping into grep -q would stop the program early, and
# with pipefail that broken pipe reads as "not found".
if [[ "$("$BIN" -i "$DATA" $CH --stats 0 2>&1 >/dev/null)" == *"without libacars"* ]]; then
  echo "skip CPDLC decode (built without libacars)"
else
  check "CPDLC for C-GFAJ decoded by libacars" "grep '\"reg\":\"C-GFAJ\"' '$TMP/out.jsonl' | grep -q '\"kind\":\"CPDLC\"'"
fi

# STD-C packets split across two frames (no recording here has one, so they are made up).
check "STD-C broadcast split across frames comes out whole" "'$BUILD/test-stdc-split'"
# Aero P-channel C-channel assignment SUs + inmarsat.voice.v1 UDP & privacy invariants.
check "Aero C-channel assignment SUs, voice_bus UDP and privacy" "'$BUILD/test-aero-cassign'"
if [ -x "$BUILD/test-voice-stage2" ]; then
  check "Voice sidecar FSM, 8.4k C-frame codec, and lock-free IQ tap" "'$BUILD/test-voice-stage2'"
fi
if [ -x "$BUILD/test-voice-stage3" ]; then
  MOCK_SO="$(ls "$BUILD"/libtest-mock-vocoder.* 2>/dev/null | head -1)"
  check "Voice vocoder dlopen ABI, PLC, and 127.0.0.1 live monitor" "'$BUILD/test-voice-stage3' '$MOCK_SO' 2>/dev/null"
fi
if [ -x "$BUILD/aero-voice-rx" ]; then
  # Crash-isolation test: SIGKILL aero-voice-rx while attached to inmarsat-rx's tap & UDP bus.
  "$BUILD/aero-voice-rx" --udp 127.0.0.1:18896 --tap "$TMP/voice.tap" --workers 2 --web 0 -q >/dev/null 2>&1 &
  VPID=$!
  "$BIN" -i "$DATA" $CH --voice-udp 127.0.0.1:18896 --voice-tap "$TMP/voice.tap" --stats 0 > "$TMP/iso.jsonl" 2>/dev/null &
  RPID=$!
  kill -9 "$VPID" 2>/dev/null || true
  wait "$VPID" 2>/dev/null || true
  wait "$RPID"
  RRC=$?
  check "SIGKILL aero-voice-rx leaves inmarsat-rx ACARS intact" "[ $RRC -eq 0 ] && cmp -s <(sed 's/\"firstSeen\":[0-9]*,\"lastSeen\":[0-9]*,//' '$TMP/out.jsonl' | sort) <(sed 's/\"firstSeen\":[0-9]*,\"lastSeen\":[0-9]*,//' '$TMP/iso.jsonl' | sort)"
fi

# The loops act sample by sample, so how the input is blocked changes nothing.
# (Record times follow the read a message completes in, so compare the messages themselves; and
# two channels' messages that complete in the same read may come out in either order, as the
# operating system schedules their threads, so compare them sorted.)
"$BIN" -i "$DATA" $CH --stats 0 --block 777 > "$TMP/small.jsonl" 2>/dev/null
"$BIN" -i "$DATA" $CH --stats 0 --block 65536 > "$TMP/big.jsonl" 2>/dev/null
keys() { sed 's/"firstSeen":[0-9]*,"lastSeen":[0-9]*,//' "$1" | sort; }
check "same messages with 777- and 65536-sample reads" "cmp -s <(keys '$TMP/small.jsonl') <(keys '$TMP/big.jsonl')"
cmp -s <(keys "$TMP/small.jsonl") <(keys "$TMP/big.jsonl") || { echo "     777-sample reads: $(wc -l < "$TMP/small.jsonl") records, 65536: $(wc -l < "$TMP/big.jsonl"); first difference:"
  diff <(keys "$TMP/small.jsonl") <(keys "$TMP/big.jsonl") | head -4 | cut -c1-200 | sed 's/^/     /'; }

# Discovery alone finds both carriers.
"$BIN" -i "$DATA" --scan --scan-period 5 --sat i4f3 --stats 0 -q 2> "$TMP/scan.txt"
check "--scan finds and keeps both carriers" "[ \$(grep -c 'is aerol600' '$TMP/scan.txt') -eq 2 ]"

# Archive -> rollup -> dashboard data.
"$BIN" -i "$DATA" $CH --stats 0 -q --archive "$TMP/archive" 2>/dev/null
check "archive written" "ls '$TMP/archive'/inmarsat-2026100*.jsonl >/dev/null 2>&1"
# Append one synthetic Stage 1 cassign event and Stage 3 voice archive to verify rollup.py ingests both cleanly.
printf '{"e":"cassign","t":1791000000000,"freq":1546840000,"tx_freq":1648340000,"p_freq":1545060000,"sat":"i4f3","svc":"aerol600","ges":"24","aes_hash":"a1b2c3d4e5","su":"20","oct6":"12","prio":2,"rx_spot":1,"tx_spot":1,"p_off":120.5,"p_snr":11.4,"in_band":1}\n' \
  >> "$(ls "$TMP/archive"/inmarsat-2026100*.jsonl | head -1)"
cat > "$TMP/archive/inmarsat-voice-20261004.jsonl" <<'VEOF'
{"schema":"inmarsat.voice.v1","type":"voice_worker_state","ts_ms":1791000010000,"seq":4,"sat":"i4f3","worker_id":"vw-0","call_id":"v-00001-a1b2c3d4e5","aes_hash":"a1b2c3d4e5","state":"RELEASING","prev_state":"LOCKED","freq_hz":1546840000,"c_ch_snr_db":9.4,"ber_est":0.0120,"vox_active":false,"voice_frames":48,"concealed_frames":1,"su_ok":6,"lease_remaining_ms":0,"drop_reason":"c_ch_teardown"}
{"schema":"inmarsat.voice.v1","type":"voice_preempt","ts_ms":1791000012000,"seq":5,"sat":"i4f3","worker_id":"vw-1","evicted_call_id":"v-00002-1122334455","new_call_id":"v-00003-a1b2c3d4e5","reason":"higher_priority","evicted_c_ch_snr_db":5.1,"evicted_priority":0,"new_priority":2}
{"schema":"inmarsat.voice.v1","type":"voice_subband_su","ts_ms":1791000015000,"sat":"i4f3","call_id":"v-00001-a1b2c3d4e5","aes_hash":"a1b2c3d4e5","su_type":"0x16","teardown":false,"hex":"160000000000000000000000"}
VEOF
python3 "$HERE/../observatory/rollup.py" --archive "$TMP/archive" --db "$TMP/obs.db" > "$TMP/rollup.txt" 2>&1
check "rollup runs" "grep -q 'new events' '$TMP/rollup.txt'"
python3 - "$HERE/../observatory" "$TMP/obs.db" > "$TMP/views.txt" 2>&1 <<'EOF'
import sqlite3, sys
sys.path.insert(0, sys.argv[1])
import overview_view, aviation_view, maritime_view, search, search_view
o = overview_view.build_overview(sys.argv[2], "0", None)
a = aviation_view.build_aviation(sys.argv[2], "0", None, "C051E6")
m = maritime_view.build_maritime(sys.argv[2], "0", None)
assert "error" not in o and "error" not in a and "error" not in m, (o.get("error"), a.get("error"), m.get("error"))
assert o["kinds"]["acars"] == 3 and o["kinds"]["ack"] == 2, o["kinds"]
assert len(o["sats"]) == 1 and len(o["sats"][0]["channels"]) == 2, o["sats"]
assert any(h["reg"] == "C-GFAJ" for h in a["history"]), a["history"]
# Search backend + literal LIKE escaping + CSV export + EGC mode.
s_all = search.build_search(sys.argv[2], {})
assert s_all["total"] == 3 and len(s_all["rows"]) == 3, s_all
s_hb = search.build_search(sys.argv[2], {"hb": ["1"]})
assert s_hb["total"] == 5, s_hb
s_txt = search.build_search(sys.argv[2], {"q": ["MUDKA"]})
assert s_txt["total"] == 1 and s_txt["rows"][0]["reg"] == "PT-TME", s_txt
s_lit = search.build_search(sys.argv[2], {"q": ["%"]})
assert s_lit["total"] == 0, s_lit
s_ac = search.build_search(sys.argv[2], {"ac": ["C051E6"]})
assert s_ac["total"] >= 1 and all(r["aes"] == "C051E6" for r in s_ac["rows"]), s_ac
s_egc = search.build_search(sys.argv[2], {"kind": ["egc"]})
assert s_egc["mode"] == "egc" and "error" not in s_egc, s_egc
csv_out = search.search_csv(sys.argv[2], {"q": ["MUDKA"]})
assert "PT-TME" in csv_out and csv_out.startswith("time_utc,"), csv_out
assert "/api/search" in search_view.SEARCH_PAGE
con = sqlite3.connect(sys.argv[2])
row = con.execute("SELECT sat, freq, ges, aes_hash, prio, in_band FROM c_assignments").fetchone()
assert row == ("i4f3", 1546840000, "24", "a1b2c3d4e5", 2, 1), row
vc = con.execute("SELECT sat, call_id, aes_hash, voice_frames, drop_reason FROM voice_calls").fetchone()
assert vc == ("i4f3", "v-00001-a1b2c3d4e5", "a1b2c3d4e5", 48, "c_ch_teardown"), vc
ve = con.execute("SELECT COUNT(*) FROM voice_events").fetchone()[0]
assert ve == 2, ve
con.close()
print("views ok")
EOF
check "Overview, Aviation and Maritime data" "grep -q 'views ok' '$TMP/views.txt'"
[ "$fail" -eq 0 ] || cat "$TMP/views.txt"

echo "RESULT: $pass passed, $fail failed"
[ "$fail" -eq 0 ]
