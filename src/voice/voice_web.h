// Copyright (c) 2026 Mike Brown
// SPDX-License-Identifier: GPL-3.0-or-later
// Loopback-only (127.0.0.1) live voice monitor for aero-voice-rx (default port 8895).
// Serves embedded HTML, /api/state JSON, /api/audio?slot=N&after=SEQ ephemeral RAM PCM, and /healthz.
#ifndef VOICE_WEB_H
#define VOICE_WEB_H

#include "clip_store.h"
#include "scheduler.h"
#include "vocoder.h"
#include <stdint.h>

// Start HTTP monitor on 127.0.0.1:port (port==0 picks an ephemeral port for tests). Returns 0 ok.
int voice_web_start(int port, int n_workers, const char *vocoder_name, const char *tap_path);
void voice_web_stop(void);
int voice_web_port(void);
void voice_web_set_tap_ok(int ok);
// Attach optional opt-in WAV clip store for /api/state, /api/save, and /api/clip/<file>.
void voice_web_set_clip_store(clip_store_t *cs);
// Update live snapshot of all worker slots from scheduler.
void voice_web_update_workers(const vw_sched_t *sched);
// Record a recent call/preempt/SU JSON event (kept in RAM ring for the live page).
void voice_web_add_event(const char *json_line);
// Push one 20 ms (160-sample, 8 kHz mono int16) ephemeral PCM frame for slot.
void voice_web_push_pcm(int slot, const int16_t pcm[VOICE_PCM_SAMPLES]);

#endif
