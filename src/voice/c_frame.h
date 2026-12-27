// Copyright (c) 2026 Mike Brown
// SPDX-License-Identifier: GPL-3.0-or-later
// Classic Aero 8.4 kbps C-channel 0.5 s superframe decoder (2100 OQPSK symbols = 4200 bits).
// De-interleaves 16x(64x4) = 4096 bits, depunctures rate 2/3 -> 5460 bits, soft-Viterbi decodes,
// descrambles, extracts 24 x 96-bit AMBE voice frames + 3 x 12-byte embedded sub-band SUs.
#ifndef VOICE_C_FRAME_H
#define VOICE_C_FRAME_H

#include <stdint.h>

#define C_VOICE_FRAMES_PER_SF 25  // 25 x 20 ms = 500 ms exact per superframe
#define C_AMBE_FRAME_BYTES 12     // 96 bits / 20 ms = 4800 bps AMBE + FEC
#define C_SUBBAND_SUS_PER_SF 3    // 24 * 12 bits = 288 bits = 3 * 12-byte SUs

typedef struct {
	double ber;
	int su_ok, su_bad;
	int voice_frames;
	int teardown_su;
} c_superframe_t;

typedef struct {
	int synced;
	long superframes, su_ok, su_bad, voice_frames;
	double ber;
} c_frame_stats_t;

typedef void (*c_superframe_cb)(const c_superframe_t *sf, void *user);
typedef void (*c_subband_su_cb)(const uint8_t su[12], int is_teardown, void *user);
typedef void (*c_ambe_frame_cb)(const uint8_t ambe[C_AMBE_FRAME_BYTES], void *user);

typedef struct c_frame c_frame_t;

c_frame_t *c_frame_new(c_superframe_cb on_sf, c_subband_su_cb on_su, c_ambe_frame_cb on_ambe, void *user);
void c_frame_free(c_frame_t *f);
void c_frame_reset(c_frame_t *f);
void c_frame_feed_symbols(c_frame_t *f, const float *iq, int n);
c_frame_stats_t c_frame_stats(const c_frame_t *f);

#endif
