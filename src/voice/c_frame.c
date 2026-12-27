// Copyright (c) 2026 Mike Brown
// SPDX-License-Identifier: GPL-3.0-or-later
// Classic Aero 8.4 kbps C-channel 0.5 s superframe decoder, following JAERO's verified 8400 bps
// C-channel de-interleaver, rate 2/3 depuncturer, scrambler, and 24 x (1+96+12)-bit frame demux.
#include "c_frame.h"
#include "../aero.h"
#include "../fec.h"
#include <stdlib.h>
#include <string.h>

// Classic Aero 8.4 kbps C-channel 52-symbol dual I/Q Unique Word (JAERO aerol.cpp):
// 52 symbols (104 bits) + 2048 symbols (4096 coded bits) = 2100 symbols (4200 bits = 0.5 s).
#define C_PRE_I 0x000AB376938BCA30ULL
#define C_PRE_Q 0x0000C53D1C96ECD5ULL
#define C_PREAMBLE_BITS 52
#define C_SYNC_TOL 6
#define C_FRAME_SYMBOLS 2100          // 4200 bits / 2 = 0.5 s at 4200 baud
#define C_ROWS 64
#define C_COLS 4
#define C_BLOCK (C_ROWS * C_COLS)     // 256 bits
#define C_BLOCKS 16
#define C_CODED (C_BLOCKS * C_BLOCK)  // 4096 bits
#define C_DEPUNCT 5460                // 1365 * 4 (rate 2/3 depunctured from 4095 bits)
#define C_DECODED 2730                // 5460 / 2
#define C_INFO 2714
#define C_SUBFRAME_BITS 109           // 1 flag + 96 AMBE + 12 sub-band signaling

struct c_frame {
	c_superframe_cb on_sf;
	c_subband_su_cb on_su;
	c_ambe_frame_cb on_ambe;
	void *user;
	float *s1, *s2;
	size_t cap1, cap2;
	int len;
	long long base, next;
	c_frame_stats_t stats;
};

static uint8_t C_PN[C_INFO];
static int C_PREI[C_PREAMBLE_BITS];
static int C_PREQ[C_PREAMBLE_BITS];
static int c_tables_ready;

static void c_init_tables(void) {
	if (c_tables_ready) return;
	int st[15] = {1, 1, 0, 1, 0, 0, 1, 0, 1, 0, 1, 1, 0, 0, 1};
	for (int i = 0; i < C_INFO; i++) {
		int v = st[0] ^ st[14];
		C_PN[i] = (uint8_t)v;
		memmove(st + 1, st, 14 * sizeof(int));
		st[0] = v;
	}
	for (int i = 0; i < C_PREAMBLE_BITS; i++) {
		C_PREI[i] = (int)((C_PRE_I >> (C_PREAMBLE_BITS - 1 - i)) & 1ULL);
		C_PREQ[i] = (int)((C_PRE_Q >> (C_PREAMBLE_BITS - 1 - i)) & 1ULL);
	}
	c_tables_ready = 1;
}

c_frame_t *c_frame_new(c_superframe_cb on_sf, c_subband_su_cb on_su, c_ambe_frame_cb on_ambe, void *user) {
	c_init_tables();
	c_frame_t *f = calloc(1, sizeof *f);
	f->on_sf = on_sf; f->on_su = on_su; f->on_ambe = on_ambe; f->user = user;
	f->next = -1; f->stats.ber = -1.0;
	return f;
}

void c_frame_free(c_frame_t *f) {
	if (!f) return;
	free(f->s1); free(f->s2); free(f);
}

void c_frame_reset(c_frame_t *f) {
	if (!f) return;
	f->len = 0; f->base = 0; f->next = -1;
	f->stats.synced = 0;
}

c_frame_stats_t c_frame_stats(const c_frame_t *f) { return f->stats; }

static void push_f(float **buf, size_t *cap, int len, float v) {
	if ((size_t)len + 1 > *cap) { *cap = *cap ? *cap * 2 : 16384; *buf = realloc(*buf, *cap * sizeof(float)); }
	(*buf)[len] = v;
}

static void trim_f(c_frame_t *f, int count) {
	if (count <= 0) return;
	if (count > f->len) count = f->len;
	memmove(f->s1, f->s1 + count, (size_t)(f->len - count) * sizeof(float));
	memmove(f->s2, f->s2 + count, (size_t)(f->len - count) * sizeof(float));
	f->len -= count; f->base += count;
	if (f->next >= 0 && f->next < f->base) f->next = -1;
}

static int polarity_pat(const float *s, int p, const int *pat) {
	int m = 0;
	for (int i = 0; i < C_PREAMBLE_BITS; i++) if ((s[p + i] > 0 ? 1 : 0) == pat[i]) m++;
	return m >= C_PREAMBLE_BITS - C_SYNC_TOL ? 1 : m <= C_SYNC_TOL ? -1 : 0;
}

typedef struct { const float *first, *second; int lag, pf, ps; } arr_t;
static int find_arr(const c_frame_t *f, int p, arr_t *r) {
	// 0° / 180° lock: I=PREI on s1[p], Q=PREQ on s2[p].
	int pi = polarity_pat(f->s1, p, C_PREI), pq = polarity_pat(f->s2, p, C_PREQ);
	if (pi && pq) { *r = (arr_t){f->s1, f->s2, 0, pi, pq}; return 1; }
	// 90° / 270° OQPSK lock: I=PREI on s2[p], Q=PREQ on s1[p+1].
	int p2i = polarity_pat(f->s2, p, C_PREI), p1q = polarity_pat(f->s1, p + 1, C_PREQ);
	if (p2i && p1q) { *r = (arr_t){f->s2, f->s1, 1, p2i, p1q}; return 1; }
	// Swapped/conjugate I/Q orientations (safe at 52 bits: false-positive prob < 1e-8).
	int p1q0 = polarity_pat(f->s1, p, C_PREQ);
	if (p2i && p1q0) { *r = (arr_t){f->s2, f->s1, 0, p2i, p1q0}; return 1; }
	int p2q1 = polarity_pat(f->s2, p + 1, C_PREQ);
	if (pi && p2q1) { *r = (arr_t){f->s1, f->s2, 1, pi, p2q1}; return 1; }
	return 0;
}

static float clip2(float v) { return v > 2.0f ? 2.0f : v < -2.0f ? -2.0f : v; }

// Classic Aero Type-C sub-band SU call-release / teardown check (0x30 Call_progress disconnect).
// Verified live on I-4 F3: Call_progress disconnect carries octet 7 (su[6]) == 0xE1 (0xE0..0xEF).
static int su_is_teardown(const uint8_t su[12]) {
	if (su[0] == 0x30 && (su[6] & 0xf0) == 0xe0) return 1;
	return 0;
}

static void decode_superframe(c_frame_t *f, int p, const arr_t *r) {
	float raw[C_CODED], deint[C_CODED], depunct[C_DEPUNCT];
	const int o = p + C_PREAMBLE_BITS;
	for (int k = 0; k < C_CODED / 2; k++) {
		raw[2 * k] = clip2(r->pf * r->first[o + k]);
		raw[2 * k + 1] = clip2(r->ps * r->second[o + k + r->lag]);
	}
	// 16 blocks of 64 rows x 4 columns (256 bits each).
	for (int b = 0; b < C_CODED; b += C_BLOCK)
		for (int j = 0; j < C_COLS; j++)
			for (int i = 0; i < C_ROWS; i++)
				deint[b + j * C_ROWS + i] = raw[b + ((i * 27) % C_ROWS) * C_COLS + j];

	// Rate 2/3 depuncture: every 3 transmitted soft bits -> 3 soft bits + 1 neutral erasure (0.0f).
	int dp = 0;
	for (int i = 0; i < C_CODED - 1 && dp < C_DEPUNCT; i++) {
		depunct[dp++] = deint[i];
		if ((i % 3) == 2 && dp < C_DEPUNCT) depunct[dp++] = 0.0f;
	}

	uint8_t info[C_DECODED];
	int start = fec_viterbi(depunct, C_DEPUNCT, info);

	// Channel BER over transmitted (non-erasure) bit positions.
	uint8_t re[C_DEPUNCT];
	fec_encode(info, C_DECODED, start, re);
	int errs = 0, tot = 0;
	for (int i = 0; i < C_DEPUNCT; i++) {
		if ((i % 4) == 3) continue;  // Punctured position.
		if ((depunct[i] > 0.0f ? 1 : 0) != re[i]) errs++;
		tot++;
	}
	double ber = tot > 0 ? (double)errs / tot : 0.0;

	// Descramble 2714 bits with 15-bit LFSR.
	uint8_t bits[C_INFO];
	for (int i = 0; i < C_INFO; i++) bits[i] = (uint8_t)(info[i] ^ C_PN[i]);

	c_superframe_t sf = {.ber = ber, .voice_frames = C_VOICE_FRAMES_PER_SF};
	uint8_t su[12] = {0};
	int su_byte = 0, su_bit = 0;

	for (int y = 0; y < C_VOICE_FRAMES_PER_SF; y++) {
		int off = y * C_SUBFRAME_BITS;
		// 96-bit AMBE voice frame (bits off+1 .. off+96) — all 25 frames (500 ms).
		if (f->on_ambe) {
			uint8_t ambe[C_AMBE_FRAME_BYTES] = {0};
			for (int k = 0; k < 96; k++)
				if (bits[off + 1 + k]) ambe[k >> 3] |= (uint8_t)(1u << (k & 7));
			f->on_ambe(ambe, f->user);
		}
		// 12 sub-band signaling bits exist on the first 24 subframes (24 * 12 = 288 bits = 3 SUs).
		if (y >= 24) continue;
		for (int h = off + 97; h < off + 109; h++) {
			if (bits[h]) su[su_byte] |= (uint8_t)(1u << su_bit);
			if (++su_bit == 8) { su_bit = 0; su_byte++; }
		}
		if (su_byte == 12) {
			uint16_t rec = (uint16_t)((su[11] << 8) | su[10]);
			int ok = rec == aero_su_crc(su);
			if (!ok && rec == 0) { ok = 1; for (int k = 0; k < 10; k++) if (su[k]) ok = 0; }
			if (ok) {
				sf.su_ok++;
				int td = su_is_teardown(su);
				if (td) sf.teardown_su = 1;
				if (f->on_su) f->on_su(su, td, f->user);
			} else sf.su_bad++;
			memset(su, 0, sizeof su);
			su_byte = 0; su_bit = 0;
		}
	}

	f->stats.superframes++;
	f->stats.synced = 1;
	f->stats.ber = ber;
	f->stats.su_ok += sf.su_ok;
	f->stats.su_bad += sf.su_bad;
	f->stats.voice_frames += sf.voice_frames;
	if (f->on_sf) f->on_sf(&sf, f->user);
}

void c_frame_feed_symbols(c_frame_t *f, const float *iq, int n) {
	for (int k = 0; k < n; k++) {
		push_f(&f->s1, &f->cap1, f->len, iq[2 * k]);
		push_f(&f->s2, &f->cap2, f->len, iq[2 * k + 1]);
		f->len++;
	}
	arr_t r;
	for (;;) {
		int len = f->len;
		if (f->next < 0) {
			int found = -1;
			for (int p = 0; p + C_PREAMBLE_BITS + 1 <= len; p++)
				if (find_arr(f, p, &r)) { found = p; break; }
			if (found < 0) { trim_f(f, len - C_PREAMBLE_BITS); return; }
			f->next = f->base + found;
		}
		int p = (int)(f->next - f->base);
		if (p + C_PREAMBLE_BITS + C_CODED / 2 + 2 > len) { trim_f(f, p - 1); return; }
		int at = -1;
		for (int d = 0; d < 3 && at < 0; d++) {
			int q = p + (d == 0 ? 0 : d == 1 ? -1 : 1);
			if (q >= 0 && find_arr(f, q, &r)) at = q;
		}
		if (at < 0) { f->next = -1; f->stats.synced = 0; trim_f(f, p + 1); continue; }
		decode_superframe(f, at, &r);
		f->next = f->base + at + C_FRAME_SYMBOLS;
	}
}
