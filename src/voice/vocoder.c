// Copyright (c) 2026 Mike Brown
// SPDX-License-Identifier: GPL-3.0-or-later
// Runtime-loadable AMBE vocoder plugin loader (dlopen), packet-loss concealment (PLC),
// 250 Hz voice high-pass filter, and click-resistant AGC/soft-limiter.
#include "vocoder.h"
#include <dlfcn.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PLC_MAX_FRAMES 10   // 200 ms max fade concealment before clean silence.
#define PLC_XFADE_SAMPS 20  // 2.5 ms boundary crossfade at 8 kHz to prevent PLC clicks.

// 2nd-order Butterworth high-pass filter at fc = 250 Hz, fs = 8000 Hz (Q = 0.70710678).
// Removes sub-voice rumble and DC offset observed in live Inmarsat Aero AMBE recordings.
#define HPF_B0  0.87033078
#define HPF_B1 -1.74066156
#define HPF_B2  0.87033078
#define HPF_A1 -1.72377617
#define HPF_A2  0.75754694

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
	double ema_rms;
	double hpf_z1, hpf_z2;
	double last_out_s;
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
	v->ema_rms = 0.0;
	v->hpf_z1 = 0.0;
	v->hpf_z2 = 0.0;
	v->last_out_s = 0.0;
}

// 250 Hz Butterworth HPF + click-resistant RMS AGC + soft knee limiter (~-14 dBFS target).
static void post_fx(vocoder_t *v, int16_t pcm[VOICE_PCM_SAMPLES]) {
	double buf[VOICE_PCM_SAMPLES];
	double sum2 = 0.0;
	for (int i = 0; i < VOICE_PCM_SAMPLES; i++) {
		double x = (double)pcm[i];
		double y = HPF_B0 * x + v->hpf_z1;
		v->hpf_z1 = HPF_B1 * x - HPF_A1 * y + v->hpf_z2;
		v->hpf_z2 = HPF_B2 * x - HPF_A2 * y;
		buf[i] = y;
		sum2 += y * y;
	}
	double rms = sqrt(sum2 / VOICE_PCM_SAMPLES);
	if (rms > 300.0) {
		// Detect sudden transient clicks/chirps (>2.5x recent speech RMS) so AGC does not duck the next syllable.
		int is_spike = (v->ema_rms > 400.0 && rms > 2.5 * v->ema_rms);
		if (v->ema_rms == 0.0) v->ema_rms = rms;
		else v->ema_rms += (is_spike ? 0.02 : 0.12) * (rms - v->ema_rms);

		double target = 6500.0 / rms;
		if (target > 3.5) target = 3.5;
		if (target < 0.25) target = 0.25;
		double alpha = is_spike ? 0.015 : 0.05;
		v->agc_gain += alpha * (target - v->agc_gain);
	}
	for (int i = 0; i < VOICE_PCM_SAMPLES; i++) {
		double x = buf[i] * v->agc_gain / 32767.0;
		double ax = fabs(x), y;
		if (ax <= 0.85) y = x;
		else y = copysign(0.85 + 0.14 * tanh((ax - 0.85) / 0.14), x);
		double s = y * 32767.0;
		if (s > 32767.0) s = 32767.0;
		if (s < -32767.0) s = -32767.0;
		pcm[i] = (int16_t)lrint(s);
	}
	v->last_out_s = (double)pcm[VOICE_PCM_SAMPLES - 1];
}

void vocoder_conceal(vocoder_t *v, int16_t pcm_out[VOICE_PCM_SAMPLES]) {
	if (!v || !v->have_last || v->plc_run >= PLC_MAX_FRAMES) {
		memset(pcm_out, 0, VOICE_PCM_SAMPLES * sizeof(int16_t));
		if (v) v->last_out_s = 0.0;
		return;
	}
	v->plc_run++;
	double decay = pow(0.78, (double)v->plc_run);
	double prev_s = v->last_out_s;
	for (int i = 0; i < VOICE_PCM_SAMPLES; i++) {
		double fade = (v->plc_run == PLC_MAX_FRAMES) ? (1.0 - (double)i / VOICE_PCM_SAMPLES) : 1.0;
		double val = v->last_pcm[i] * decay * fade;
		// Smooth 2.5 ms entry crossfade from previous boundary sample to eliminate click discontinuities.
		if (i < PLC_XFADE_SAMPS) {
			double w = 0.5 - 0.5 * cos(3.14159265358979323846 * (double)(i + 1) / PLC_XFADE_SAMPS);
			val = prev_s * (1.0 - w) + val * w;
		}
		pcm_out[i] = (int16_t)lrint(val);
	}
	v->last_out_s = (double)pcm_out[VOICE_PCM_SAMPLES - 1];
}

int vocoder_decode(vocoder_t *v, const uint8_t frame[VOICE_AMBE_BYTES], int16_t pcm_out[VOICE_PCM_SAMPLES]) {
	if (!v || !v->lib || !v->ctx) {
		memset(pcm_out, 0, VOICE_PCM_SAMPLES * sizeof(int16_t));
		return 0;
	}
	int rc = v->lib->fn_decode(v->ctx, frame, pcm_out);
	if (rc == 0) {
		int recovering = v->plc_run > 0;
		double prev_s = v->last_out_s;
		post_fx(v, pcm_out);
		if (recovering) {
			for (int i = 0; i < PLC_XFADE_SAMPS; i++) {
				double w = 0.5 - 0.5 * cos(3.14159265358979323846 * (double)(i + 1) / PLC_XFADE_SAMPS);
				pcm_out[i] = (int16_t)lrint(prev_s * (1.0 - w) + pcm_out[i] * w);
			}
			v->last_out_s = (double)pcm_out[VOICE_PCM_SAMPLES - 1];
		}
		memcpy(v->last_pcm, pcm_out, sizeof v->last_pcm);
		v->have_last = 1;
		v->plc_run = 0;
		return 0;
	}
	vocoder_conceal(v, pcm_out);
	return 1;
}
