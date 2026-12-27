// Copyright (c) 2026 Mike Brown
// SPDX-License-Identifier: GPL-3.0-or-later
// Opt-in WAV clip recorder with TTL & disk-quota rotation for aero-voice-rx (mode 0700/0600).
// Writes standard 8 kHz mono 16-bit PCM .wav + metadata .json sidecars for local replay.
#ifndef VOICE_CLIP_STORE_H
#define VOICE_CLIP_STORE_H

#include "scheduler.h"
#include "vocoder.h"
#include "../out.h"
#include <stdint.h>

typedef struct clip_store clip_store_t;
typedef struct clip_writer clip_writer_t;

// Open/create clip directory (mode 0700). ttl_hours <= 0 disables age pruning; max_mb <= 0 disables quota.
clip_store_t *clip_store_open(const char *dir, int ttl_hours, int max_mb);
void clip_store_close(clip_store_t *cs);
const char *clip_store_dir(const clip_store_t *cs);
int clip_store_recording(const clip_store_t *cs);
void clip_store_set_recording(clip_store_t *cs, int on);

// Open a streaming WAV clip writer for a call. Returns NULL if recording is paused or failed.
clip_writer_t *clip_begin(clip_store_t *cs, const char *call_id, const char *sat,
	const char *ges_id, const char *aes_hash, double freq_hz, int priority, double start_ms);
void clip_write_pcm(clip_writer_t *cw, const int16_t pcm[VOICE_PCM_SAMPLES]);
// Finalize WAV header & write JSON metadata sidecar (or delete if 0 frames). Runs TTL/quota prune.
void clip_finish(clip_writer_t *cw, const vw_slot_t *final_slot);

// Serialize saved clips list (newest first, up to max_items) as a JSON array into b.
void clip_store_list_json(clip_store_t *cs, jbuf_t *b, int max_items);
// Validate safe clip filename (*.wav, no path traversal) and build full path. Returns 0 ok, -1 invalid.
int clip_store_resolve(clip_store_t *cs, const char *filename, char *out_path, size_t cap);

#endif
