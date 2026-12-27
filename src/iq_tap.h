// Copyright (c) 2026 Mike Brown
// SPDX-License-Identifier: GPL-3.0-or-later
// Lock-free narrowband IQ tap over mmap'd shared memory (inmarsat-rx -> aero-voice-rx).
// Each slot carries one decimated (~33.6-48 kHz) ci16 IQ stream with exact IQ sample timestamps.
// Non-blocking: if the consumer stalls or is SIGKILLed, the producer drops blocks without waiting
// and reclaims the slot's front end after a short heartbeat timeout.
#ifndef IQ_TAP_H
#define IQ_TAP_H

#include <stdint.h>

#define IQ_TAP_MAGIC 0x50415456u   // "VTAP"
#define IQ_TAP_VERSION 1u
#define IQ_TAP_MAX_SLOTS 8
#define IQ_TAP_RING_BLOCKS 64
#define IQ_TAP_MAX_SAMPLES 4096    // Complex samples per ring block (2 * int16_t each).
#define IQ_TAP_TARGET_RATE 33600.0 // 8 samples/symbol at 4200 baud (8.4 kbps OQPSK).

typedef struct iq_tap_producer iq_tap_producer_t;
typedef struct iq_tap_consumer iq_tap_consumer_t;

// ---- Producer API (inmarsat-rx) ----

// Create/open the shared-memory tap file at path (e.g. /dev/shm/inmarsat-voice.tap).
iq_tap_producer_t *iq_tap_producer_open(const char *path, double center_hz, double rate_hz, double usable_hz);
void iq_tap_producer_close(iq_tap_producer_t *p);
// Sync consumer slot requests between IQ blocks; returns 1 if slot i is active and provides req_freq_hz.
int iq_tap_producer_poll(iq_tap_producer_t *p, int slot, double *req_freq_hz, uint32_t *req_gen, int *changed);
// Acknowledge an activated/retargeted slot with its actual decimated rate and center frequency.
void iq_tap_producer_ack(iq_tap_producer_t *p, int slot, uint32_t gen, double tap_rate_hz, double tap_freq_hz);
// Push n complex float samples (2*n floats) at sample timestamp t_ms; never blocks.
void iq_tap_producer_push(iq_tap_producer_t *p, int slot, uint32_t gen, double t_ms, const float *iq, int n);
// Update producer liveness stamp (monotonic ms).
void iq_tap_producer_heartbeat(iq_tap_producer_t *p);

// ---- Consumer API (aero-voice-rx) ----

iq_tap_consumer_t *iq_tap_consumer_open(const char *path);
void iq_tap_consumer_close(iq_tap_consumer_t *c);
// Returns 1 if the producer is still alive on this mmap'd inode, 0 if closed/restarted.
int iq_tap_consumer_producer_alive(const iq_tap_consumer_t *c);
int iq_tap_consumer_band(const iq_tap_consumer_t *c, double *center_hz, double *rate_hz, double *usable_hz);
// Request a narrowband tap on slot (freq_hz > 0 activates/retargets; freq_hz <= 0 releases).
// Returns the new generation id.
uint32_t iq_tap_consumer_request(iq_tap_consumer_t *c, int slot, double freq_hz);
// Keep consumer slot alive (call periodically while slot is active).
void iq_tap_consumer_touch(iq_tap_consumer_t *c, int slot);
// Returns 1 if the producer has acknowledged gen and fills actual tap_rate_hz.
int iq_tap_consumer_ready(const iq_tap_consumer_t *c, int slot, uint32_t gen, double *tap_rate_hz);
// Pop next IQ block into out_cf32 (at least 2*IQ_TAP_MAX_SAMPLES floats). Returns complex sample
// count (>0), or 0 if empty. Stale blocks (block.gen != want_gen) are skipped automatically.
int iq_tap_consumer_pop(iq_tap_consumer_t *c, int slot, uint32_t want_gen, double *t_ms, float *out_cf32);
uint64_t iq_tap_consumer_dropped(const iq_tap_consumer_t *c, int slot);

#endif
