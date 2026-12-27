# Design Spec: `--voice` Sidecar for `inmarsat-observatory` (`aero-voice-rx`)

**Target repo:** `mebrown47/inmarsat-observatory`  
**License alignment:** Core `inmarsat-rx` and `aero-voice-rx` are **GPL-3.0-or-later** (matching `LICENSE` and `NOTICE`). Isolate any AMBE vocoder implementation behind an optional runtime plugin (`dlopen`) or subprocess boundary for patent and redistribution hygiene (including static Windows builds), so `aero-voice-rx` builds and decodes C-channel signaling metadata even when no vocoder plugin is installed.  
**Goal:** Add optional Classic Aero **8.4 kbps A-QPSK (OQPSK) + AMBE** C-channel voice reception as a decoupled C11 sidecar (`aero-voice-rx`) driven by P-channel assignments, without affecting `inmarsat-rx` stability, ACARS/STD-C throughput, or `rollup.py` cadence.

> **Scope & RF reality notes:**
> * **Forward link only (ground-to-air):** Inmarsat L-band (1545–1555 MHz) carries only the GES → aircraft side of Classic Aero voice calls. Aircraft → GES voice uplinks at 1.6 GHz and downlinks to the GES on C-band (~3.6 GHz), so an L-band receiver hears only the ground side (ATC/dispatch/ground caller).
> * **21 kbps Aero-H (MPLPC) out of scope for v1:** Legacy 21 kbps Aero-H voice uses a different codec (Multi-Pulse LPC) and is nearly extinct on air; v1 targets 8.4 kbps AMBE exclusively and ignores other channel rates.
> * **Passband & spot beams:** C-channels often sit above the Aero-H+ P-channels (1545–1555 MHz) on power-controlled spot beams. Combined STD-C+Aero tunings (e.g. 10 MS/s at 1541.6 MHz, top usable edge ~1546.1 MHz) will see many assignments as `in_passband: false`; Aero-focused tunings (e.g. centered at 1546–1548 MHz) will capture far more C-channels.

---

## 1. Architecture & Boundaries

* **Language & build:** Pure C11 inside the existing CMake project (`-DBUILD_VOICE=ON`), reusing `src/dsp.c`, `src/fec.c`, and an adapted burst-capable OQPSK demodulator based on `src/psk.c`. Gate deployment behind an opt-in systemd service unit (`aero-voice-rx.service`) and `/etc/inmarsat-observatory.conf` toggle; default install leaves voice off.
* **Control plane:** `inmarsat-rx`'s P-channel decoder (`src/aero.c`) parses C-channel assignment / call-announcement Signal Units (SUs) and emits `inmarsat.voice.v1` JSON datagrams over local UDP (`127.0.0.1` by default) to the scheduler in `aero-voice-rx`.
* **Data plane (narrowband IQ tap):** To avoid duplicating wideband decimation or pushing 40–80 MB/s of raw wideband IQ across processes, `inmarsat-rx` taps narrowband IQ off its existing `cluster_t` shared first stage (`src/cluster.c`) / lightweight `frontend_t` per active voice slot and writes **24 kHz or 48 kHz `ci16`** (~96–192 KB/s per slot) with sample timestamps (`t_ms`) into fixed-size lock-free SPSC shared-memory rings (or local UNIX datagrams). If `aero-voice-rx` crashes, stalls, or is `SIGKILL`ed, `inmarsat-rx` overwrites/drops unread ring frames without blocking and continues ACARS/STD-C decoding unaffected.
* **Observatory integration (`rollup.py` / SQLite):** `observatory/rollup.py` ingests append-only JSONL files from `--archive DIR` and `observatory/server.py` is read-only over SQLite. Rather than feeding UDP to `rollup.py` or sharing file appends with `inmarsat-rx`, `aero-voice-rx` writes its own append-only archive (`inmarsat-voice-YYYYMMDD.jsonl`) containing call metadata and worker summaries, which `rollup.py` folds incrementally.
* **Local-only audio monitor:** Follows the exact security model of `--stdc-content` (`src/content.h`, `127.0.0.1:8894`):
  * Optional loopback-only HTTP/WebAudio monitor on **`127.0.0.1:8895`** (accessed via SSH tunnel), embedded HTML with zero external assets.
  * Decoded PCM/Opus streams remain ephemeral in RAM and are never sent over shared UDP feeds, stdout, or public Observatory pages.
  * Disk recording (`WAV`/`OGG`) is disabled by default; if explicitly enabled, enforce `0700`/`0600` permissions and TTL/quota rotation.
* **Privacy & identifiers:**
  * Use HMAC-SHA256 keyed `aes_hash` (10 hex chars, reusing `mobile.key` or a dedicated voice key) for all voice bus events, voice archive records, and local audio streams.
  * **Never embed raw AES hex (or assignment timestamps) in `call_id`.** Mint an opaque `call_id` when a slot opens (e.g., `vw-<session_seq>-<aes_hash>`), and key scheduler deduplication/renewal by `(sat, freq_hz)`.

---

## 2. Wire Protocol (`inmarsat.voice.v1`)

All control/telemetry messages share a common envelope (`schema`, `type`, `ts_ms`, `seq`, `sat`) using **canonical lowercase satellite IDs** matching `src/plans.c` (`"i4f3"`, `"i3f5"`, `"alphasat"`). Receivers must ignore unknown fields and handle duplicate or out-of-order `seq` numbers.

### A. Assignment / Re-announcement (`c_channel_assign`)
Emitted by `src/aero.c` whenever a P-channel SU announces or assigns a C-channel call. Includes `p_ch_offset_hz` (the locked P-channel's measured carrier offset from `demod_status_t.offset_hz`) so `aero-voice-rx` can pre-correct uncalibrated SDR clock error (often 5–6 kHz at 1.5 GHz) before acquiring the C-channel.

```json
{
  "schema": "inmarsat.voice.v1",
  "type": "c_channel_assign",
  "ts_ms": 1798378140120,
  "seq": 4812,
  "sat": "i4f3",
  "ges_id": "24",
  "aes_hash": "k9d2a71f8a",
  "freq_hz": 1546840000,
  "p_ch_offset_hz": 4120.5,
  "channel_rate_bps": 8400,
  "modulation": "aqpsk",
  "codec": "ambe_4800",
  "priority": 2,
  "acq_ttl_ms": 6000,
  "p_ch_snr_db": 11.4,
  "in_passband": true
}
```

* `priority` maps directly from the Aero SU priority / Q-number service class: `2` = safety/distress/ATC, `1` = operational/airline, `0` = public correspondence / cabin telephony.

### B. P-Channel Explicit Release (`c_channel_release`)
Emitted if a P-channel teardown SU is observed for an active frequency. (Note: most Classic Aero call teardowns occur on the C-channel's own embedded sub-band SUs rather than the P-channel.)

```json
{
  "schema": "inmarsat.voice.v1",
  "type": "c_channel_release",
  "ts_ms": 1798378205450,
  "seq": 4839,
  "sat": "i4f3",
  "ges_id": "24",
  "aes_hash": "k9d2a71f8a",
  "freq_hz": 1546840000,
  "reason": "p_ch_teardown"
}
```

### C. Worker Telemetry / Lease State (`voice_worker_state`)
Emitted by `aero-voice-rx` on state transitions and periodic 2 s ticks while active (for the live local monitor), with session start/end summaries written to `inmarsat-voice-YYYYMMDD.jsonl` for `rollup.py`.

```json
{
  "schema": "inmarsat.voice.v1",
  "type": "voice_worker_state",
  "ts_ms": 1798378142100,
  "seq": 914,
  "sat": "i4f3",
  "worker_id": "vw-0",
  "call_id": "v-00042-k9d2a71f8a",
  "aes_hash": "k9d2a71f8a",
  "state": "LOCKED",
  "prev_state": "ACQUIRING",
  "freq_hz": 1546840000,
  "c_ch_snr_db": 8.9,
  "ber_est": 0.014,
  "vox_active": true,
  "voice_frames": 96,
  "concealed_frames": 2,
  "su_ok": 12,
  "lease_remaining_ms": 11400,
  "drop_reason": null
}
```

### D. Preemption Audit (`voice_preempt`)
Emitted whenever an active worker slot is reclaimed for a higher-priority or healthier call.

```json
{
  "schema": "inmarsat.voice.v1",
  "type": "voice_preempt",
  "ts_ms": 1798378151000,
  "seq": 927,
  "sat": "i4f3",
  "worker_id": "vw-1",
  "evicted_call_id": "v-00039-11c40e9b21",
  "new_call_id": "v-00043-7f02aa4c10",
  "reason": "higher_priority",
  "evicted_c_ch_snr_db": 4.1,
  "evicted_priority": 0,
  "new_priority": 2
}
```

---

## 3. DSP Pipeline (Per Worker `vw-0..vw-(N-1)`)

1. **Narrowband IQ Tap & Clock Pre-correction:** Request a narrowband slice centered at `freq_hz + p_ch_offset_hz` (24 kHz or 48 kHz) from `inmarsat-rx`'s tap ring. Idle slots consume zero DSP and hold no tap.
2. **Burst-Capable 8.4 kbps A-QPSK (4200 baud OQPSK) Demodulator:** RRC matched filter, Costas carrier loop, and Gardner symbol timing recovery (derived from `src/psk.c`). Because Classic Aero C-channels use **voice-activated (VOX) carriers** that drop between utterances, do *not* rely on `psk.c`'s 0.5 s FFT acquisition on every burst: perform initial coarse acquisition on `ACQUIRING`, then hold carrier frequency and timing estimates warm across `HOLDOVER` / VOX pauses so subsequent speech bursts re-lock in tens of milliseconds without clipping opening syllables.
3. **0.5 s Superframe Sync & Demux:** Lock 4200-bit (2100-symbol) 0.5 s superframes and split the two multiplexed sub-streams:
   * **Embedded sub-band signaling channel:** De-interleave, soft-Viterbi decode (K=7, rate-1/2 via `src/fec.c`), descramble, verify 12-byte SU CRC-16, and feed embedded call-supervision/teardown SUs directly into the worker FSM and voice archive.
   * **Voice channel (25 × 20 ms AMBE frames / superframe):** De-interleave and decode the unequal-error-protection (UEP) voice FEC, passing 20 ms AMBE frames to the vocoder boundary.
4. **Pluggable Vocoder & Concealment:** Dynamically load the AMBE decoder (`dlopen` ABI wrapping `libaeroambe` / `mbelib` or compatible decoder), with isolated codec state per worker. Run PLC/concealment on brief fades and emit clean silence during VOX-off pauses. If no vocoder plugin is loaded, run in metadata-only mode (demod + embedded SU decoding still active).
5. **Optional Post-FX:** Lightweight VAD gating and AGC/limiter only while `LOCKED` and `vox_active == true`.

---

## 4. Worker Finite State Machine (FSM) & Scheduler Rules

> **Lease & time-base model:** Classic Aero P-channels do **not** transmit periodic heartbeats for active voice calls. Once `LOCKED`, the worker self-renews its lease from valid C-channel superframes and embedded SUs (bounded by a configurable safety cap `max_call_ms`, e.g., 30 min). Time progression for leases, timeouts, and dwell windows uses **IQ sample timestamps (`t_ms`)** from the tap stream so offline IQ recordings replay deterministically faster than real time; a monotonic wall clock is used solely for live IPC stall/disconnect watchdogs.

| State | Entry Condition | Active Behavior | Exit Transitions |
| :--- | :--- | :--- | :--- |
| **`IDLE`** | Startup or post-cleanup | Slot free; zero demod/vocoder CPU, no IQ tap | `c_channel_assign` (`in_passband=true`) → `ACQUIRING` |
| **`ACQUIRING`** | Slot granted | Attach IQ tap at `freq_hz + p_ch_offset_hz`; run coarse AFC + OQPSK lock; start `acq_ttl_ms` (default 6 s) | Superframe sync → `LOCKED`<br>Timeout / `c_channel_release` → `RELEASING` |
| **`LOCKED`** | Superframe sync established | Decode voice frames + embedded SUs; self-renew `lease_expires_at` on valid superframes; track `vox_active` | Embedded teardown SU / `c_channel_release` / `max_call_ms` → `RELEASING`<br>Carrier drop or sync loss → `HOLDOVER`<br>Preempted → `PREEMPTING` |
| **`HOLDOVER`** | VOX pause or brief fade | Keep IQ tap, NCO frequency, and timing state warm; emit PLC briefly on mid-utterance fade, then silence (up to `holdover_timeout_ms`, default 12 s) | Fast re-sync on next burst → `LOCKED`<br>Holdover expired / `c_channel_release` → `RELEASING`<br>Preempted → `PREEMPTING` |
| **`PREEMPTING`** | Evicted by scheduler | Flush final SU metadata, emit `voice_preempt`, reset vocoder + demod state, retarget IQ tap | Immediate → `ACQUIRING` (bound to `new_call_id`) |
| **`RELEASING`** | Teardown, expiry, or error | Release IQ tap, destroy vocoder/demod state, write final call summary to voice archive and emit `voice_worker_state` | Cleanup complete → `IDLE` |

### Scheduler Policy
* **Ingress filters:** Drop immediately if `in_passband == false` (log metadata count for visibility) or `channel_rate_bps != 8400`.
* **Deduplication & refresh:** Index active slots by `(sat, freq_hz)` (matching within ±1 kHz). Duplicate announcements arriving from multiple P-channels or retransmissions refresh `acq_ttl_ms` if `ACQUIRING` and are ignored as no-ops if already `LOCKED`/`HOLDOVER` on that frequency—never opening a second slot or self-preempting.
* **Preemption order when all `N` slots are busy:**
  1. Prefer reclaiming a slot in `HOLDOVER` (longest silent first), then `ACQUIRING` (lowest priority first).
  2. Never preempt a `LOCKED` call unless incoming `priority` is strictly higher, **or** `priority` is equal and an active slot's measured `c_ch_snr_db` is degraded below a configurable floor (do *not* compare `p_ch_snr_db` directly against `c_ch_snr_db`, as P-channels and spot-beam C-channels have independent link budgets).
  3. Enforce `min_dwell_ms` (default 5,000 ms) after entering `LOCKED` before preemption, except for `priority == 2` (safety/distress/ATC).

---

## 5. Sizing, Guardrails & Phased Rollout

* **Worker pool sizing:** Default `N = 4` concurrent voice workers (`--voice-workers N` / `VOICE_WORKERS` in `/etc/inmarsat-observatory.conf`), configurable up to CPU/passband limits. Idle workers execute zero DSP.
* **Non-blocking rings:** Fixed-size lock-free SPSC rings per worker; drop/overwrite cleanly on overrun so `inmarsat-rx`'s worker barrier loop is never delayed.
* **Tuner discipline:** Never retune the SDR center frequency for out-of-passband assignments; surface `in_passband: false` in logs/telemetry so operators can choose an Aero-centered `-F` or secondary SDR if desired.

### Phased Implementation Plan
1. **Stage 1 — P-channel C-channel signaling in `inmarsat-rx`:** Extend `src/aero.c` to parse C-channel assignment/release SUs and log/archive call-assignment metadata (frequency, GES, `aes_hash`, priority, `in_passband`). Use live observations from Stage 1 to capture a real SigMF IQ recording of an active 8.4 kbps C-channel for bit-exact verification.
2. **Stage 2 — Narrowband IQ tap & `aero-voice-rx` demod/SU sidecar (no vocoder):** Implement the `cluster_t`/tap SPSC ring in `inmarsat-rx`, the `aero-voice-rx` scheduler/FSM, burst-capable 8.4k OQPSK demod, superframe sync, and embedded SU decoder. Validate against the recorded SigMF capture.
3. **Stage 3 — Pluggable AMBE vocoder, local audio monitor & Observatory views:** Add the `dlopen` AMBE plugin boundary, the loopback-only `127.0.0.1:8895` live audio UI, and `rollup.py` / Aviation view tables for `inmarsat-voice-YYYYMMDD.jsonl`.

### Required Contract & Regression Tests
* **Deduplication & sequencing:** Duplicate/out-of-order `seq` handling and multi-P-channel `(sat, freq_hz)` deduplication.
* **Sample-time FSM & lease lifecycle:** Deterministic faster-than-real-time replay verifying `ACQUIRING` timeout, `LOCKED` self-renewal from C-channel superframes (without P-channel heartbeats), VOX `HOLDOVER` → fast re-lock, and embedded SU teardown.
* **Preemption policy:** Priority ordering, `HOLDOVER`-first eviction, `min_dwell_ms` guard, and `priority == 2` override.
* **Crash isolation:** Verify `inmarsat-rx` continues emitting ACARS/STD-C with zero dropped samples when `aero-voice-rx` is `SIGKILL`ed mid-call and restarted.
* **Privacy invariant:** Assert raw AES hex never appears in `call_id`, wire messages, or `inmarsat-voice-*.jsonl`.
