// Copyright (c) 2026 Mike Brown
// SPDX-License-Identifier: GPL-3.0-or-later
// Test mock plugin implementing the inmarsat_ambe_v1 dlopen ABI (no real AMBE code).
#include "../src/voice/vocoder.h"
#include <math.h>
#include <stdlib.h>

typedef struct { int phase; } mock_ctx_t;

int ambe_plugin_abi_version(void) { return AMBE_PLUGIN_ABI_V1; }
const char *ambe_plugin_name(void) { return "mock-ambe-4800"; }
void *ambe_plugin_new(void) { return calloc(1, sizeof(mock_ctx_t)); }
void ambe_plugin_free(void *ctx) { free(ctx); }
void ambe_plugin_reset(void *ctx) { if (ctx) ((mock_ctx_t *)ctx)->phase = 0; }

int ambe_plugin_decode_4800(void *ctx, const uint8_t frame[VOICE_AMBE_BYTES], int16_t pcm[VOICE_PCM_SAMPLES]) {
	mock_ctx_t *m = ctx;
	if (!m) return -1;
	if (frame[0] == 0xff) return 1;  // Simulate erased frame -> triggers PLC.
	for (int i = 0; i < VOICE_PCM_SAMPLES; i++) {
		double s = sin(2.0 * 3.14159265358979323846 * 1000.0 * (m->phase++) / VOICE_PCM_RATE);
		pcm[i] = (int16_t)(s * 12000.0);
	}
	return 0;
}
