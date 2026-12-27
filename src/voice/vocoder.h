// Copyright (c) 2026 Mike Brown
// SPDX-License-Identifier: GPL-3.0-or-later
// Runtime-loadable (dlopen) AMBE vocoder plugin boundary + PLC + lightweight AGC/limiter.
// Keeps AMBE codec implementations completely outside core binaries for patent/redistribution hygiene.
//
// Plugin ABI (inmarsat_ambe_v1) — symbols a shared library (.so) must export:
//   int         ambe_plugin_abi_version(void);           // must return AMBE_PLUGIN_ABI_V1 (1)
//   const char *ambe_plugin_name(void);                  // e.g. "libaeroambe-shim"
//   void       *ambe_plugin_new(void);                   // per-worker isolated decoder state
//   void        ambe_plugin_free(void *ctx);
//   void        ambe_plugin_reset(void *ctx);
//   int         ambe_plugin_decode_4800(void *ctx, const uint8_t frame[12], int16_t pcm[160]);
//               // returns 0 on clean decode, >0 on erased/uncorrectable (triggers PLC), <0 on fatal error
#ifndef VOICE_VOCODER_H
#define VOICE_VOCODER_H

#include <stdint.h>

#define AMBE_PLUGIN_ABI_V1 1
#define VOICE_PCM_RATE 8000
#define VOICE_PCM_SAMPLES 160    // 20 ms at 8000 Hz mono int16_t
#define VOICE_AMBE_BYTES 12      // 96 bits / 20 ms = 4800 bps Classic Aero AMBE

typedef struct vocoder_lib vocoder_lib_t;
typedef struct vocoder vocoder_t;

// Load an AMBE plugin shared library via dlopen(). Returns NULL on error (details on stderr).
vocoder_lib_t *vocoder_lib_open(const char *so_path);
void vocoder_lib_close(vocoder_lib_t *lib);
const char *vocoder_lib_name(const vocoder_lib_t *lib);

// Create a per-worker vocoder instance. lib may be NULL (metadata-only mode: outputs silence).
vocoder_t *vocoder_new(const vocoder_lib_t *lib);
void vocoder_free(vocoder_t *v);
void vocoder_reset(vocoder_t *v);
// Decode one 12-byte 4800 bps AMBE frame into 160 int16 PCM samples with AGC + soft limiter.
// Returns 0 on clean decode, 1 if PLC concealment was substituted.
int vocoder_decode(vocoder_t *v, const uint8_t frame[VOICE_AMBE_BYTES], int16_t pcm_out[VOICE_PCM_SAMPLES]);
// Generate one 20 ms PLC concealment frame (exponentially decayed last good frame, then silence).
void vocoder_conceal(vocoder_t *v, int16_t pcm_out[VOICE_PCM_SAMPLES]);

#endif
