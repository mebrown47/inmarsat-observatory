// Copyright (c) 2026 Mike Brown
// SPDX-License-Identifier: GPL-3.0-or-later
// Out-of-tree inmarsat_ambe_v1 dlopen plugin shim wrapping jontio/libaeroambe's mbelib
// (mbe_processAmbe4800x3600Frame). Built separately via tools/ambe-plugin/build_plugin.sh so
// core inmarsat-observatory binaries remain free of bundled AMBE codec code.
#include "../../src/voice/vocoder.h"
#include "mbelib.h"
#include <stdlib.h>
#include <string.h>

// Classic Aero 4800x3600 AMBE bit de-interleaving tables (matching jontio/libaeroambe).
static const unsigned char rX[96] = {
	23, 11, 14,  2,  5,  8,  9, 11, 22, 10, 13,  1,  4,  7,  8, 10,
	21,  9, 12,  0,  3,  6,  7,  9, 20,  8, 11, 14,  2,  5,  6,  8,
	19,  7, 10, 13,  1,  4,  5,  7, 18,  6,  9, 12,  0,  3,  4,  6,
	17,  5,  8, 11, 14,  2,  3,  5, 16,  4,  7, 10, 13,  1,  2,  4,
	15,  3,  6,  9, 12,  0,  1,  3, 14,  2,  5,  8, 11, 12,  0,  2,
	13,  1,  4,  7, 10, 11, 13,  1, 12,  0,  3,  6,  9, 10, 12,  0
};

static const unsigned char rW[96] = {
	0, 0, 1, 1, 2, 3, 4, 5, 0, 0, 1, 1, 2, 3, 4, 5,
	0, 0, 1, 1, 2, 3, 4, 5, 0, 0, 1, 2, 2, 3, 4, 5,
	0, 0, 1, 2, 2, 3, 4, 5, 0, 0, 1, 2, 2, 3, 4, 5,
	0, 0, 1, 2, 3, 3, 4, 5, 0, 0, 1, 2, 3, 3, 4, 5,
	0, 0, 1, 2, 3, 3, 4, 5, 0, 0, 1, 2, 3, 4, 4, 5,
	0, 0, 1, 2, 3, 4, 5, 5, 0, 0, 1, 2, 3, 4, 5, 5
};

typedef struct {
	mbe_parms cur, prev, prev_enh;
	char ambe_fr[6][24];
	char ambe_d[72];
	char err_str[1024];
} shim_ctx_t;

int ambe_plugin_abi_version(void) { return AMBE_PLUGIN_ABI_V1; }
const char *ambe_plugin_name(void) { return "libaeroambe-mbelib-4800"; }

void *ambe_plugin_new(void) {
	shim_ctx_t *c = calloc(1, sizeof *c);
	if (c) mbe_initMbeParms(&c->cur, &c->prev, &c->prev_enh);
	return c;
}

void ambe_plugin_free(void *ctx) { free(ctx); }

void ambe_plugin_reset(void *ctx) {
	shim_ctx_t *c = ctx;
	if (!c) return;
	memset(c->ambe_fr, 0, sizeof c->ambe_fr);
	memset(c->ambe_d, 0, sizeof c->ambe_d);
	mbe_initMbeParms(&c->cur, &c->prev, &c->prev_enh);
}

int ambe_plugin_decode_4800(void *ctx, const uint8_t frame[VOICE_AMBE_BYTES], int16_t pcm[VOICE_PCM_SAMPLES]) {
	shim_ctx_t *c = ctx;
	if (!c) return -1;
	unsigned char bits[96];
	for (int x = 0; x < VOICE_AMBE_BYTES; x++)
		for (int i = 0; i < 8; i++)
			bits[x * 8 + i] = (unsigned char)((frame[x] >> i) & 1u);
	memset(c->ambe_fr, 0, sizeof c->ambe_fr);
	for (int i = 0; i < 96; i++) c->ambe_fr[rW[i]][rX[i]] = (char)bits[i];
	int errs = 0, errs2 = 0;
	c->err_str[0] = 0;
	mbe_processAmbe4800x3600Frame(pcm, &errs, &errs2, c->err_str,
		c->ambe_fr, c->ambe_d, &c->cur, &c->prev, &c->prev_enh, 3);
	// mbelib already performs parametric MBE frame repeat/mute concealment internally on errs2 > 3;
	// return 0 so the caller preserves mbelib's synthesized concealment/silence rather than overwriting it.
	return 0;
}
