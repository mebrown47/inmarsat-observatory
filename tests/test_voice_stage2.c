// Copyright (c) 2026 Mike Brown
// SPDX-License-Identifier: GPL-3.0-or-later
// Stage 2 contract tests:
//   1. Voice scheduler FSM (dedupe, out-of-order seq, sample-time self-renewal without P-ch heartbeats,
//      VOX holdover, embedded teardown, min_dwell_ms + priority==2 preemption, privacy invariant).
//   2. Classic Aero 8.4 kbps C-channel superframe encoder -> c_frame_feed_symbols (including 90° OQPSK
//      rotation), verifying bit-exact 24x96-bit AMBE frames + 3x12-byte embedded SUs + teardown detection.
//   3. Lock-free SHM IQ tap ring (round-trip samples, sample timestamps, non-blocking overrun, gen skip).
#include "../src/voice/scheduler.h"
#include "../src/voice/c_demod.h"
#include "../src/voice/c_frame.h"
#include "../src/aero.h"
#include "../src/fec.h"
#include "../src/iq_tap.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// ---- Test 1: Scheduler FSM & Preemption ----

typedef struct {
	int tap_calls;
	double last_tap_freq[IQ_TAP_MAX_SLOTS];
	int state_events, terminal_events, preempt_events;
	char last_state[1024], last_preempt[1024];
	int privacy_leak;
} sched_rec_t;

static void cb_tap(int slot, double f, const char *cid, void *u) {
	(void)cid;
	sched_rec_t *r = u;
	r->tap_calls++;
	if (slot >= 0 && slot < IQ_TAP_MAX_SLOTS) r->last_tap_freq[slot] = f;
}
static void cb_state(const char *json, int is_term, void *u) {
	sched_rec_t *r = u;
	r->state_events++;
	if (is_term) r->terminal_events++;
	snprintf(r->last_state, sizeof r->last_state, "%s", json);
	if (strstr(json, "4B1A92") || strstr(json, "4b1a92")) r->privacy_leak = 1;
}
static void cb_preempt(const char *json, void *u) {
	sched_rec_t *r = u;
	r->preempt_events++;
	snprintf(r->last_preempt, sizeof r->last_preempt, "%s", json);
	if (strstr(json, "4B1A92") || strstr(json, "4b1a92")) r->privacy_leak = 1;
}

static vw_assign_t mk_assign(unsigned long seq, const char *sat, const char *ah, double f_hz, int prio, int in_band) {
	vw_assign_t a = {
		.seq = seq, .freq_hz = f_hz, .p_ch_offset_hz = 150.0,
		.channel_rate_bps = 8400, .priority = prio, .acq_ttl_ms = 6000.0,
		.p_ch_snr_db = 12.0, .in_passband = in_band,
	};
	snprintf(a.sat, sizeof a.sat, "%s", sat);
	snprintf(a.ges_id, sizeof a.ges_id, "24");
	snprintf(a.aes_hash, sizeof a.aes_hash, "%s", ah);
	return a;
}

static int test_scheduler(void) {
	int fails = 0;
	sched_rec_t rec = {0};
	vw_sched_cfg_t cfg = vw_sched_default_cfg();
	cfg.n_workers = 2;
	vw_sched_cbs_t cbs = {.on_tap_target = cb_tap, .on_state_json = cb_state, .on_preempt_json = cb_preempt, .user = &rec};
	vw_sched_t *s = vw_sched_new(&cfg, &cbs);

	// Reject out-of-passband and disallowed 21 kbps rate.
	vw_assign_t oob = mk_assign(1, "i4f3", "aaaa111100", 1549000000.0, 2, 0);
	if (vw_sched_on_assign(s, &oob, 1000.0) >= 0) { printf("sched: accepted out-of-band\n"); fails++; }
	vw_assign_t r21 = mk_assign(2, "i4f3", "aaaa111100", 1546840000.0, 2, 1);
	r21.channel_rate_bps = 21000;
	if (vw_sched_on_assign(s, &r21, 1000.0) >= 0) { printf("sched: accepted 21000 bps\n"); fails++; }

	// Assign slot 0 (seq 10), then duplicate seq 10 -> ignored; out-of-order seq 8 on same freq -> deduplicated!
	vw_assign_t a0 = mk_assign(10, "i4f3", "k9d2a71f8a", 1546840000.0, 0, 1);
	int s0 = vw_sched_on_assign(s, &a0, 1000.0);
	if (s0 != 0 || vw_sched_slot(s, 0)->state != VW_ACQUIRING) { printf("sched: slot 0 did not acquire\n"); fails++; }
	// Check SDR clock pre-correction applied to tap frequency (1546840000 + 150).
	if (fabs(rec.last_tap_freq[0] - 1546840150.0) > 0.5) { printf("sched: tap offset not applied\n"); fails++; }
	if (vw_sched_on_assign(s, &a0, 1100.0) != -1) { printf("sched: dup seq accepted\n"); fails++; }
	vw_assign_t a0_dup = mk_assign(8, "i4f3", "k9d2a71f8a", 1546840400.0, 0, 1);  // within +-1 kHz, out-of-order seq
	if (vw_sched_on_assign(s, &a0_dup, 2000.0) != 0) { printf("sched: (sat,freq) dedupe failed\n"); fails++; }
	if (vw_sched_slot(s, 1)->state != VW_IDLE) { printf("sched: dedupe opened second slot\n"); fails++; }

	// Acquire timeout on slot 1.
	vw_assign_t a1 = mk_assign(11, "i4f3", "bbbb222200", 1546860000.0, 0, 1);
	int s1 = vw_sched_on_assign(s, &a1, 2000.0);
	if (s1 != 1) { printf("sched: expected slot 1\n"); fails++; }
	// Lock slot 0 at t=2500, let slot 1 time out at t=8500 (> 2000 + 6000).
	vw_sched_on_superframe(s, 0, 9.5, 0.01, 1, 24, 0, 3, 0, 2500.0);
	if (vw_sched_slot(s, 0)->state != VW_LOCKED) { printf("sched: slot 0 did not lock\n"); fails++; }
	// Keep slot 0 alive across 60 seconds with ZERO P-channel heartbeats (self-renewal from superframes).
	for (double t = 3000.0; t <= 65000.0; t += 500.0) {
		vw_sched_on_superframe(s, 0, 9.5, 0.01, 1, 24, 0, 3, 0, t);
		vw_sched_tick(s, t);
	}
	if (vw_sched_slot(s, 0)->state != VW_LOCKED) { printf("sched: slot 0 lost lock without P-ch heartbeat\n"); fails++; }
	if (vw_sched_slot(s, 1)->state != VW_IDLE) { printf("sched: slot 1 did not acq_timeout\n"); fails++; }

	// VOX carrier drop -> HOLDOVER -> fast re-sync -> LOCKED.
	vw_sched_on_carrier_loss(s, 0, 1.0, 65500.0);
	if (vw_sched_slot(s, 0)->state != VW_HOLDOVER) { printf("sched: slot 0 did not enter HOLDOVER\n"); fails++; }
	vw_sched_on_superframe(s, 0, 9.2, 0.01, 1, 24, 0, 3, 0, 68000.0);
	if (vw_sched_slot(s, 0)->state != VW_LOCKED) { printf("sched: slot 0 did not re-lock from HOLDOVER\n"); fails++; }

	// Fill slot 1 and lock it at t=68500 (prio 0).
	vw_assign_t b1 = mk_assign(20, "i4f3", "cccc333300", 1546880000.0, 0, 1);
	if (vw_sched_on_assign(s, &b1, 68100.0) != 1) { printf("sched: slot 1 reuse failed\n"); fails++; }
	vw_sched_on_superframe(s, 1, 10.0, 0.01, 1, 24, 0, 3, 0, 68500.0);

	// Preemption: slot 0 has been locked since 2500 (> min_dwell_ms), slot 1 locked since 68500 (< min_dwell_ms).
	// Also test both slots within min_dwell_ms by giving slot 0 prio 1 first, then try prio 1 vs slot 1 -> blocked by min_dwell_ms!
	vw_assign_t bump0 = mk_assign(21, "i4f3", "k9d2a71f8a", 1546840000.0, 1, 1);
	vw_sched_on_assign(s, &bump0, 68600.0);  // slot 0 now prio 1.
	vw_assign_t p1 = mk_assign(22, "i4f3", "dddd444400", 1546900000.0, 1, 1);
	// At t=69000, slot 1 is prio 0 but within min_dwell_ms (69000 - 68500 = 500 < 5000) -> must NOT be preempted by prio 1!
	if (vw_sched_on_assign(s, &p1, 69000.0) != -1) { printf("sched: min_dwell_ms violated for prio 1\n"); fails++; }
	// Now priority == 2 (Safety/Distress/ATC) MUST override min_dwell_ms and preempt slot 1!
	vw_assign_t p2 = mk_assign(23, "i4f3", "eeee555500", 1546920000.0, 2, 1);
	int p2_slot = vw_sched_on_assign(s, &p2, 69500.0);
	if (p2_slot != 1 || rec.preempt_events != 1 || !strstr(rec.last_preempt, "\"reason\":\"higher_priority\"")) {
		printf("sched: prio 2 override failed (slot=%d preempts=%d)\n", p2_slot, rec.preempt_events);
		fails++;
	}

	// Embedded C-channel teardown SU immediately releases slot 0.
	vw_sched_on_superframe(s, 0, 9.0, 0.01, 1, 24, 0, 3, 1, 70000.0);
	if (vw_sched_slot(s, 0)->state != VW_IDLE || !strstr(rec.last_state, "\"drop_reason\":\"c_ch_teardown\"")) {
		printf("sched: embedded teardown SU failed\n"); fails++;
	}
	if (rec.privacy_leak) { printf("sched: privacy leak detected\n"); fails++; }
	vw_sched_free(s);
	return fails;
}

// ---- Test 2: 8.4 kbps C-channel Superframe Decode ----

typedef struct {
	int sf_count, su_count, teardown_seen, ambe_count, ambe_bad;
	double last_ber;
	uint8_t sus[8][12];
} cf_rec_t;

static void cb_sf(const c_superframe_t *sf, void *u) {
	cf_rec_t *r = u;
	r->sf_count++;
	r->last_ber = sf->ber;
	if (sf->teardown_su) r->teardown_seen = 1;
}
static void cb_su(const uint8_t su[12], int is_td, void *u) {
	(void)is_td;
	cf_rec_t *r = u;
	if (r->su_count < 8) memcpy(r->sus[r->su_count], su, 12);
	r->su_count++;
}
static void cb_ambe(const uint8_t ambe[C_AMBE_FRAME_BYTES], void *u) {
	cf_rec_t *r = u;
	int y = r->ambe_count;
	for (int b = 0; b < C_AMBE_FRAME_BYTES; b++) {
		uint8_t want = (uint8_t)((y * 13 + b * 7) & 0xff);
		if (ambe[b] != want) r->ambe_bad++;
	}
	r->ambe_count++;
}

static void seal_su(uint8_t su[12]) {
	uint16_t crc = aero_su_crc(su);
	su[10] = (uint8_t)(crc & 0xff);
	su[11] = (uint8_t)(crc >> 8);
}

static void build_c_superframe(const uint8_t sus[3][12], float iq[2101 * 2], int rotate_90) {
	uint8_t pn[2714];
	int st[15] = {1, 1, 0, 1, 0, 0, 1, 0, 1, 0, 1, 1, 0, 0, 1};
	for (int i = 0; i < 2714; i++) {
		int v = st[0] ^ st[14]; pn[i] = (uint8_t)v;
		memmove(st + 1, st, 14 * sizeof(int)); st[0] = v;
	}
	uint8_t plain[2730] = {0};
	int sb_idx = 0;
	for (int y = 0; y < 25; y++) {
		int off = y * 109;
		plain[off] = 1;
		for (int b = 0; b < 12; b++) {
			uint8_t v = (uint8_t)((y * 13 + b * 7) & 0xff);
			for (int k = 0; k < 8; k++) plain[off + 1 + b * 8 + k] = (uint8_t)((v >> k) & 1);
		}
		if (y < 24) {
			for (int h = 0; h < 12; h++) {
				int su_n = sb_idx / 96, bit_in_su = sb_idx % 96;
				plain[off + 97 + h] = (uint8_t)((sus[su_n][bit_in_su >> 3] >> (bit_in_su & 7)) & 1);
				sb_idx++;
			}
		}
	}
	uint8_t scram[2730] = {0};
	for (int i = 0; i < 2714; i++) scram[i] = (uint8_t)(plain[i] ^ pn[i]);

	uint8_t unpunct[5460];
	fec_encode(scram, 2730, 0, unpunct);

	// Rate 2/3 puncture: keep 3 of every 4 coded bits -> 4095 bits (+ 1 pad = 4096).
	uint8_t punct[4096] = {0};
	int p = 0;
	for (int i = 0; i < 5460 && p < 4095; i++) {
		if ((i % 4) == 3) continue;
		punct[p++] = unpunct[i];
	}

	// Interleave: 16 blocks of 64 rows x 4 cols.
	uint8_t tx[4096];
	for (int b = 0; b < 4096; b += 256)
		for (int j = 0; j < 4; j++)
			for (int i = 0; i < 64; i++)
				tx[b + ((i * 27) % 64) * 4 + j] = punct[b + j * 64 + i];

	float s1[2100] = {0}, s2[2100] = {0};
	const uint64_t pre_i = 0x000AB376938BCA30ULL, pre_q = 0x0000C53D1C96ECD5ULL;
	for (int i = 0; i < 52; i++) {
		s1[i] = ((pre_i >> (51 - i)) & 1ULL) ? 1.0f : -1.0f;
		s2[i] = ((pre_q >> (51 - i)) & 1ULL) ? 1.0f : -1.0f;
	}
	for (int k = 0; k < 2048; k++) {
		s1[52 + k] = tx[2 * k] ? 1.0f : -1.0f;
		s2[52 + k] = tx[2 * k + 1] ? 1.0f : -1.0f;
	}
	for (int k = 0; k < 2101; k++) {
		if (!rotate_90) {
			iq[2 * k] = k < 2100 ? s1[k] : 0.0f;
			iq[2 * k + 1] = k < 2100 ? s2[k] : 0.0f;
		} else {
			// Simulate 90-degree QPSK phase lock: true I arrives on Q, true Q on I shifted by +1 symbol.
			iq[2 * k + 1] = k < 2100 ? s1[k] : 0.0f;
			iq[2 * k] = (k > 0) ? -s2[k - 1] : 0.0f;
		}
	}
}

static int test_c_frame(void) {
	int fails = 0;
	uint8_t sus[3][12] = {
		{0x01, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},                    // Fill_in_signal_unit (AEROTypeC)
		{0x30, 0x4b, 0x1a, 0x92, 0xd0, 0xdb, 0x03, 0, 0, 0, 0, 0},  // Call_progress (active)
		{0x30, 0x4b, 0x1a, 0x92, 0xd0, 0xdb, 0xe1, 0, 0x1c, 0, 0, 0}, // Call_progress (disconnect 0xE1)
	};
	for (int i = 0; i < 3; i++) seal_su(sus[i]);

	for (int rot = 0; rot <= 1; rot++) {
		float iq[2101 * 2], pad[128 * 2] = {0};
		build_c_superframe(sus, iq, rot);
		cf_rec_t rec = {0};
		c_frame_t *cf = c_frame_new(cb_sf, cb_su, cb_ambe, &rec);
		c_frame_feed_symbols(cf, iq, 2101);
		c_frame_feed_symbols(cf, pad, 128);
		if (rec.sf_count != 1 || rec.last_ber > 1e-6 || rec.su_count != 3 || !rec.teardown_seen ||
		    rec.ambe_count != 25 || rec.ambe_bad != 0) {
			printf("c_frame(rot=%d) fail: sf=%d ber=%.4f su=%d td=%d ambe=%d bad=%d\n",
				rot, rec.sf_count, rec.last_ber, rec.su_count, rec.teardown_seen, rec.ambe_count, rec.ambe_bad);
			fails++;
		}
		c_frame_free(cf);
	}
	return fails;
}

// ---- Test 3: Lock-free SHM IQ Tap Ring ----

static int test_iq_tap(void) {
	int fails = 0;
	char path[128];
	snprintf(path, sizeof path, "/tmp/test-iq-tap-%d.shm", (int)getpid());
	iq_tap_producer_t *p = iq_tap_producer_open(path, 1546.5e6, 10e6, 4.99e6);
	iq_tap_consumer_t *c = iq_tap_consumer_open(path);
	if (!p || !c) { printf("iq_tap open failed\n"); return 1; }

	uint32_t g1 = iq_tap_consumer_request(c, 0, 1546.84e6);
	double req_f = 0; uint32_t req_g = 0; int chg = 0;
	if (!iq_tap_producer_poll(p, 0, &req_f, &req_g, &chg) || !chg || req_g != g1 || fabs(req_f - 1546.84e6) > 0.5) {
		printf("iq_tap poll failed\n"); fails++;
	}
	iq_tap_producer_ack(p, 0, req_g, 33600.0, req_f);
	double rate = 0;
	if (!iq_tap_consumer_ready(c, 0, g1, &rate) || fabs(rate - 33600.0) > 0.5) {
		printf("iq_tap ack/ready failed\n"); fails++;
	}

	float tx[128 * 2], rx[IQ_TAP_MAX_SAMPLES * 2];
	for (int i = 0; i < 128; i++) { tx[2 * i] = 0.5f * cosf(i * 0.1f); tx[2 * i + 1] = 0.5f * sinf(i * 0.1f); }
	iq_tap_producer_push(p, 0, g1, 123456.0, tx, 128);
	double t_ms = 0;
	int got = iq_tap_consumer_pop(c, 0, g1, &t_ms, rx);
	if (got != 128 || fabs(t_ms - 123456.0) > 0.01 || fabs(rx[0] - tx[0]) > 0.001) {
		printf("iq_tap pop mismatch: got=%d t=%.2f\n", got, t_ms); fails++;
	}

	// Non-blocking overrun test: push RING_BLOCKS + 5 without reading.
	for (int k = 0; k < IQ_TAP_RING_BLOCKS + 5; k++) iq_tap_producer_push(p, 0, g1, 200000.0 + k, tx, 16);
	if (iq_tap_consumer_dropped(c, 0) != 5) {
		printf("iq_tap expected 5 dropped, got %llu\n", (unsigned long long)iq_tap_consumer_dropped(c, 0));
		fails++;
	}

	// Generation skip after retarget: old g1 blocks must be skipped cleanly when asking for g2.
	uint32_t g2 = iq_tap_consumer_request(c, 0, 1547.00e6);
	if (iq_tap_consumer_pop(c, 0, g2, &t_ms, rx) != 0) {
		printf("iq_tap did not skip stale gen blocks\n"); fails++;
	}
	iq_tap_consumer_close(c);
	iq_tap_producer_close(p);
	return fails;
}

// ---- Test 4: C-channel OQPSK Demodulator acquire() + step_symbol() smoke test ----

static int test_c_demod(void) {
	int fails = 0;
	const double rate = 33600.0;
	c_demod_t *d = c_demod_new(rate);
	// Feed 0.4 s of constant-envelope 4200 baud OQPSK at +250 Hz offset so acquire() and tracking run.
	const int n = (int)(rate * 0.4);
	float *iq = malloc((size_t)n * 2 * sizeof(float));
	double ph = 0.0, dph = 2.0 * M_PI * 250.0 / rate;
	for (int i = 0; i < n; i++) {
		int sym = i / 8;
		float bi = ((sym * 7 + 1) & 1) ? 0.707f : -0.707f;
		float bq = ((((i + 4) / 8) * 11 + 3) & 1) ? 0.707f : -0.707f;
		double c = cos(ph), s = sin(ph);
		iq[2 * i] = (float)(bi * c - bq * s);
		iq[2 * i + 1] = (float)(bi * s + bq * c);
		ph += dph;
	}
	const float *syms = NULL;
	int got = 0;
	for (int off = 0; off < n; off += 1024) {
		int chunk = n - off > 1024 ? 1024 : n - off;
		got += c_demod_process(d, iq + 2 * off, chunk, &syms);
	}
	c_demod_status_t st = c_demod_status(d);
	if (!st.acquired || got < 1000) {
		printf("c_demod failed: acquired=%d got=%d off=%.1f\n", st.acquired, got, st.offset_hz);
		fails++;
	}
	free(iq);

	// Long continuous 6 s carrier must NOT false-drop VOX or self-reset (regression test for noise_pwr creep).
	c_demod_reset(d);
	const int n6 = (int)(rate * 6.0);
	float *iq6 = malloc((size_t)n6 * 2 * sizeof(float));
	ph = 0.0;
	for (int i = 0; i < n6; i++) {
		int sym = i / 8;
		float bi = ((sym * 7 + 1) & 1) ? 0.707f : -0.707f;
		float bq = ((((i + 4) / 8) * 11 + 3) & 1) ? 0.707f : -0.707f;
		double c = cos(ph), s = sin(ph);
		iq6[2 * i] = (float)(bi * c - bq * s);
		iq6[2 * i + 1] = (float)(bi * s + bq * c);
		ph += dph;
	}
	int vox_drops = 0, acq_seen = 0;
	for (int off = 0; off < n6; off += 880) {
		int chunk = n6 - off > 880 ? 880 : n6 - off;
		c_demod_process(d, iq6 + 2 * off, chunk, &syms);
		c_demod_status_t s6 = c_demod_status(d);
		if (s6.acquired) acq_seen = 1;
		if (acq_seen && !s6.vox_active) vox_drops++;
	}
	if (!acq_seen || vox_drops > 0) {
		printf("c_demod 6s continuous regression failed: acq=%d vox_drops=%d\n", acq_seen, vox_drops);
		fails++;
	}
	free(iq6);
	c_demod_free(d);
	return fails;
}

int main(void) {
	int fails = 0;
	fails += test_scheduler();
	fails += test_c_frame();
	fails += test_iq_tap();
	fails += test_c_demod();
	return fails;
}
