// Copyright (c) 2026 Mike Brown
// SPDX-License-Identifier: GPL-3.0-or-later
// Classic Aero 8.4 kbps C-channel 0.5 s superframe decoder, following JAERO's verified 8400 bps
// C-channel de-interleaver, rate 2/3 depuncturer, scrambler, and 25 x (1+96+12)-bit frame demux.
#include "c_frame.h"
#include "../aero.h"
#include "../fec.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

// Classic Aero 8.4 kbps C-channel 52-symbol dual I/Q Unique Word (JAERO aerol.cpp):
// 52 symbols (104 bits) + 2048 symbols (4096 coded bits) = 2100 symbols (4200 bits = 0.5 s).
#define C_PRE_I 0x000AB376938BCA30ULL
#define C_PRE_Q 0x0000C53D1C96ECD5ULL
#define C_PREAMBLE_BITS 52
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

// Soft cosine-similarity Unique Word sync thresholds (104 joint soft symbols):
// Acquisition: >5.7 sigma above Gaussian noise (false-positive < 1e-9 across all 4 OQPSK rotations).
// Tracking (locked 2100-symbol cadence, checking p +- 1 only): holds sync down to ~1.5 dB Eb/N0.
#define C_UW_ACQ_JOINT 0.56
#define C_UW_ACQ_HALF  0.35
#define C_UW_TRK_JOINT 0.40
#define C_UW_TRK_HALF  0.20

typedef struct { const float *first, *second; int lag, pf, ps, swapped; } arr_t;

struct c_frame {
	c_superframe_cb on_sf;
	c_subband_su_cb on_su;
	c_ambe_frame_cb on_ambe;
	void *user;
	float *s1, *s2;
	size_t cap1, cap2;
	int len;
	long long base, next;
	int last_swapped, last_lag, last_pf, last_ps, have_last, miss_run;
	c_frame_stats_t stats;
};

static uint8_t C_PN[C_INFO];
static float C_PREI_S[C_PREAMBLE_BITS];
static float C_PREQ_S[C_PREAMBLE_BITS];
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
		C_PREI_S[i] = ((C_PRE_I >> (C_PREAMBLE_BITS - 1 - i)) & 1ULL) ? 1.0f : -1.0f;
		C_PREQ_S[i] = ((C_PRE_Q >> (C_PREAMBLE_BITS - 1 - i)) & 1ULL) ? 1.0f : -1.0f;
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
	f->have_last = 0; f->miss_run = 0;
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

static double eval_arr(const float *first, const float *second, int p, int lag, int swapped,
	double min_joint, double min_half, arr_t *out) {
	double di = 0.0, dq = 0.0, ei = 0.0, eq = 0.0;
	for (int i = 0; i < C_PREAMBLE_BITS; i++) {
		double vi = first[p + i], vq = second[p + i + lag];
		di += vi * C_PREI_S[i];
		dq += vq * C_PREQ_S[i];
		ei += vi * vi;
		eq += vq * vq;
	}
	if (ei < 1e-6 || eq < 1e-6) return 0.0;
	double adi = fabs(di), adq = fabs(dq);
	double ci = adi / sqrt((double)C_PREAMBLE_BITS * ei);
	double cq = adq / sqrt((double)C_PREAMBLE_BITS * eq);
	double cj = (adi + adq) / sqrt((double)(2 * C_PREAMBLE_BITS) * (ei + eq));
	if (cj >= min_joint && ci >= min_half && cq >= min_half) {
		*out = (arr_t){first, second, lag, di >= 0.0 ? 1 : -1, dq >= 0.0 ? 1 : -1, swapped};
		return cj;
	}
	return 0.0;
}

static double find_arr(const c_frame_t *f, int p, int tracking, arr_t *best_r) {
	double min_j = tracking ? C_UW_TRK_JOINT : C_UW_ACQ_JOINT;
	double min_h = tracking ? C_UW_TRK_HALF : C_UW_ACQ_HALF;
	double best = 0.0, sc;
	arr_t cand;
	// 0/180 deg: I=PREI on s1[p], Q=PREQ on s2[p].
	if ((sc = eval_arr(f->s1, f->s2, p, 0, 0, min_j, min_h, &cand)) > best) { best = sc; *best_r = cand; }
	// 90/270 deg OQPSK: I=PREI on s2[p], Q=PREQ on s1[p+1].
	if ((sc = eval_arr(f->s2, f->s1, p, 1, 1, min_j, min_h, &cand)) > best) { best = sc; *best_r = cand; }
	// Swapped/conjugate I/Q orientations.
	if ((sc = eval_arr(f->s2, f->s1, p, 0, 1, min_j, min_h, &cand)) > best) { best = sc; *best_r = cand; }
	if ((sc = eval_arr(f->s1, f->s2, p, 1, 0, min_j, min_h, &cand)) > best) { best = sc; *best_r = cand; }
	return best;
}

static float clip_soft(float v) { return v > 2.5f ? 2.5f : v < -2.5f ? -2.5f : v; }

// Verified live on I-4 F3: Call_progress disconnect carries octet 7 (su[6]) == 0xE1 (0xE0..0xEF).
static int su_is_teardown(const uint8_t su[12]) {
	if (su[0] == 0x30 && (su[6] & 0xf0) == 0xe0) return 1;
	return 0;
}

// Returns decoded channel BER (< 0 if flywheel rejected).
static double decode_superframe(c_frame_t *f, int p, const arr_t *r, int flywheel) {
	float raw[C_CODED], deint[C_CODED], depunct[C_DEPUNCT];
	const int o = p + C_PREAMBLE_BITS;
	double e_sum = 0.0;
	for (int k = 0; k < C_CODED / 2; k++) {
		float v0 = r->pf * r->first[o + k];
		float v1 = r->ps * r->second[o + k + r->lag];
		raw[2 * k] = v0;
		raw[2 * k + 1] = v1;
		e_sum += (double)v0 * v0 + (double)v1 * v1;
	}
	// Normalize soft symbols by per-superframe RMS before clipping so outlier spikes cannot
	// distort Viterbi branch metrics on marginal fading links.
	float inv_rms = e_sum > 1e-6 ? (float)(1.0 / sqrt(e_sum / C_CODED)) : 1.0f;
	for (int i = 0; i < C_CODED; i++) raw[i] = clip_soft(raw[i] * inv_rms);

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

	// Pre-check embedded SUs when flywheeling: pure noise yields ~10-12% Viterbi chBER and 0 valid SUs,
	// so require either low BER (< 8.5%) or at least one CRC-valid SU before accepting a flywheeled frame.
	if (flywheel && ber >= 0.085) {
		int pre_su_ok = 0;
		uint8_t su_chk[12] = {0};
		int sb = 0, sbit = 0;
		for (int y = 0; y < 24; y++) {
			int off = y * C_SUBFRAME_BITS;
			for (int h = off + 97; h < off + 109; h++) {
				if (bits[h]) su_chk[sb] |= (uint8_t)(1u << sbit);
				if (++sbit == 8) { sbit = 0; sb++; }
			}
			if (sb == 12) {
				uint16_t rec = (uint16_t)((su_chk[11] << 8) | su_chk[10]);
				if (rec == aero_su_crc(su_chk)) pre_su_ok++;
				memset(su_chk, 0, sizeof su_chk);
				sb = 0; sbit = 0;
			}
		}
		if (pre_su_ok == 0) return -1.0;
	}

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
	return ber;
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
			double best_sc = 0.0;
			arr_t best_r = {0};
			for (int p = 0; p + C_PREAMBLE_BITS + 1 <= len; p++) {
				double sc = find_arr(f, p, 0, &r);
				if (sc > best_sc) {
					best_sc = sc;
					best_r = r;
					found = p;
					// Check immediate neighbor (+1) in case the true peak is 1 symbol later.
					if (p + 1 + C_PREAMBLE_BITS + 1 <= len) {
						arr_t r1;
						double sc1 = find_arr(f, p + 1, 0, &r1);
						if (sc1 > best_sc) { best_sc = sc1; best_r = r1; found = p + 1; }
					}
					break;
				}
			}
			if (found < 0) { trim_f(f, len - C_PREAMBLE_BITS); return; }
			(void)best_r;
			f->next = f->base + found;
		}
		int p = (int)(f->next - f->base);
		if (p + C_PREAMBLE_BITS + C_CODED / 2 + 2 > len) { trim_f(f, p - 1); return; }

		int at = -1;
		double best_sc = 0.0;
		arr_t best_r = {0};
		for (int d = 0; d < 3; d++) {
			int q = p + (d == 0 ? 0 : d == 1 ? -1 : 1);
			if (q < 0 || q + C_PREAMBLE_BITS + 1 > len) continue;
			double sc = find_arr(f, q, f->have_last, &r);
			if (sc > best_sc) { best_sc = sc; best_r = r; at = q; }
		}

		if (at >= 0) {
			f->last_swapped = best_r.swapped;
			f->last_lag = best_r.lag;
			f->last_pf = best_r.pf;
			f->last_ps = best_r.ps;
			f->have_last = 1;
			f->miss_run = 0;
			decode_superframe(f, at, &best_r, 0);
			f->next = f->base + at + C_FRAME_SYMBOLS;
		} else if (f->have_last && f->miss_run == 0) {
			// Single-superframe fade flywheel: keep locked cadence and verify via Viterbi channel BER.
			arr_t fw = {
				.first = f->last_swapped ? f->s2 : f->s1,
				.second = f->last_swapped ? f->s1 : f->s2,
				.lag = f->last_lag, .pf = f->last_pf, .ps = f->last_ps, .swapped = f->last_swapped,
			};
			if (decode_superframe(f, p, &fw, 1) >= 0.0) {
				f->miss_run = 1;
				f->next = f->base + p + C_FRAME_SYMBOLS;
			} else {
				f->next = -1; f->have_last = 0; f->miss_run = 0; f->stats.synced = 0;
				trim_f(f, p + 1);
			}
		} else {
			f->next = -1; f->have_last = 0; f->miss_run = 0; f->stats.synced = 0;
			trim_f(f, p + 1);
		}
	}
}
