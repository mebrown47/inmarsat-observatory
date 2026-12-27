// Copyright (c) 2026 Mike Brown
// SPDX-License-Identifier: GPL-3.0-or-later
// Runtime-loadable AMBE vocoder plugin loader (dlopen), packet-loss concealment (PLC),
// and lightweight AGC/soft-limiter.
#include "vocoder.h"
#include <dlfcn.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PLC_MAX_FRAMES 10   // 200 ms max fade concealment before clean silence.

typedef int (*abi_ver_fn)(void);
typedef const char *(*abi_name_fn)(void);
typedef void *(*abi_new_fn)(void);
typedef void (*abi_free_fn)(void *);
typedef void (*abi_reset_fn)(void *);
typedef int (*abi_decode_fn)(void *, const uint8_t[VOICE_AMBE_BYTES], int16_t[VOICE_PCM_SAMPLES]);

struct vocoder_lib {
	void *dl;
	char name[64];
	abi_new_fn fn_new;
	abi_free_fn fn_free;
	abi_reset_fn fn_reset;
	abi_decode_fn fn_decode;
};

struct vocoder {
	const vocoder_lib_t *lib;
	void *ctx;
	int16_t last_pcm[VOICE_PCM_SAMPLES];
	int have_last;
	int plc_run;
	double agc_gain;
};

vocoder_lib_t *vocoder_lib_open(const char *so_path) {
	if (!so_path || !*so_path) return NULL;
	void *dl = dlopen(so_path, RTLD_NOW | RTLD_LOCAL);
	if (!dl) {
		fprintf(stderr, "vocoder: cannot load %s: %s\n", so_path, dlerror());
		return NULL;
	}
	abi_ver_fn fn_ver = (abi_ver_fn)dlsym(dl, "ambe_plugin_abi_version");
	abi_name_fn fn_name = (abi_name_fn)dlsym(dl, "ambe_plugin_name");
	abi_new_fn fn_new = (abi_new_fn)dlsym(dl, "ambe_plugin_new");
	abi_free_fn fn_free = (abi_free_fn)dlsym(dl, "ambe_plugin_free");
	abi_reset_fn fn_reset = (abi_reset_fn)dlsym(dl, "ambe_plugin_reset");
	abi_decode_fn fn_decode = (abi_decode_fn)dlsym(dl, "ambe_plugin_decode_4800");
	if (!fn_ver || !fn_name || !fn_new || !fn_free || !fn_reset || !fn_decode) {
		fprintf(stderr, "vocoder: %s missing required inmarsat_ambe_v1 symbols\n", so_path);
		dlclose(dl);
		return NULL;
	}
	int ver = fn_ver();
	if (ver != AMBE_PLUGIN_ABI_V1) {
		fprintf(stderr, "vocoder: %s ABI version %d (expected %d)\n", so_path, ver, AMBE_PLUGIN_ABI_V1);
		dlclose(dl);
		return NULL;
	}
	vocoder_lib_t *lib = calloc(1, sizeof *lib);
	lib->dl = dl;
	lib->fn_new = fn_new;
	lib->fn_free = fn_free;
	lib->fn_reset = fn_reset;
	lib->fn_decode = fn_decode;
	const char *nm = fn_name();
	snprintf(lib->name, sizeof lib->name, "%s", nm && *nm ? nm : so_path);
	return lib;
}

void vocoder_lib_close(vocoder_lib_t *lib) {
	if (!lib) return;
	if (lib->dl) dlclose(lib->dl);
	free(lib);
}

const char *vocoder_lib_name(const vocoder_lib_t *lib) {
	return lib ? lib->name : "none (metadata-only)";
}

vocoder_t *vocoder_new(const vocoder_lib_t *lib) {
	vocoder_t *v = calloc(1, sizeof *v);
	v->lib = lib;
	v->agc_gain = 1.0;
	if (lib && lib->fn_new) v->ctx = lib->fn_new();
	return v;
}

void vocoder_free(vocoder_t *v) {
	if (!v) return;
	if (v->lib && v->lib->fn_free && v->ctx) v->lib->fn_free(v->ctx);
	free(v);
}

void vocoder_reset(vocoder_t *v) {
	if (!v) return;
	if (v->lib && v->lib->fn_reset && v->ctx) v->lib->fn_reset(v->ctx);
	memset(v->last_pcm, 0, sizeof v->last_pcm);
	v->have_last = 0;
	v->plc_run = 0;
	v->agc_gain = 1.0;
}

// Lightweight RMS AGC + soft knee limiter targeting ~-14 dBFS (rms ~ 6500), linear below 0.85.
static void post_fx(vocoder_t *v, int16_t pcm[VOICE_PCM_SAMPLES]) {
	double sum2 = 0.0;
	for (int i = 0; i < VOICE_PCM_SAMPLES; i++) { double s = pcm[i]; sum2 += s * s; }
	double rms = sqrt(sum2 / VOICE_PCM_SAMPLES);
	if (rms > 300.0) {
		double target = 6500.0 / rms;
		if (target > 3.5) target = 3.5;
		if (target < 0.25) target = 0.25;
		v->agc_gain += 0.05 * (target - v->agc_gain);
	}
	for (int i = 0; i < VOICE_PCM_SAMPLES; i++) {
		double x = pcm[i] * v->agc_gain / 32767.0;
		double ax = fabs(x), y;
		if (ax <= 0.85) y = x;
		else y = copysign(0.85 + 0.14 * tanh((ax - 0.85) / 0.14), x);
		double s = y * 32767.0;
		if (s > 32767.0) s = 32767.0;
		if (s < -32767.0) s = -32767.0;
		pcm[i] = (int16_t)lrint(s);
	}
}

void vocoder_conceal(vocoder_t *v, int16_t pcm_out[VOICE_PCM_SAMPLES]) {
	if (!v || !v->have_last || v->plc_run >= PLC_MAX_FRAMES) {
		memset(pcm_out, 0, VOICE_PCM_SAMPLES * sizeof(int16_t));
		return;
	}
	v->plc_run++;
	double decay = pow(0.78, (double)v->plc_run);
	for (int i = 0; i < VOICE_PCM_SAMPLES; i++) {
		double fade = (v->plc_run == PLC_MAX_FRAMES) ? (1.0 - (double)i / VOICE_PCM_SAMPLES) : 1.0;
		pcm_out[i] = (int16_t)lrint(v->last_pcm[i] * decay * fade);
	}
}

int vocoder_decode(vocoder_t *v, const uint8_t frame[VOICE_AMBE_BYTES], int16_t pcm_out[VOICE_PCM_SAMPLES]) {
	if (!v || !v->lib || !v->ctx) {
		memset(pcm_out, 0, VOICE_PCM_SAMPLES * sizeof(int16_t));
		return 0;
	}
	int rc = v->lib->fn_decode(v->ctx, frame, pcm_out);
	if (rc == 0) {
		post_fx(v, pcm_out);
		memcpy(v->last_pcm, pcm_out, sizeof v->last_pcm);
		v->have_last = 1;
		v->plc_run = 0;
		return 0;
	}
	vocoder_conceal(v, pcm_out);
	return 1;
}
