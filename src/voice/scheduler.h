// Copyright (c) 2026 Mike Brown
// SPDX-License-Identifier: GPL-3.0-or-later
// Worker FSM & scheduler for aero-voice-rx (implements Section 4 of the voice sidecar spec).
// Time progression uses caller-supplied sample timestamps (t_ms) for deterministic replay testing.
#ifndef VOICE_SCHEDULER_H
#define VOICE_SCHEDULER_H

#include "../iq_tap.h"
#include <stdint.h>

typedef enum {
	VW_IDLE = 0,
	VW_ACQUIRING,
	VW_LOCKED,
	VW_HOLDOVER,
	VW_PREEMPTING,
	VW_RELEASING
} vw_state_t;

const char *vw_state_name(vw_state_t st);

typedef struct {
	unsigned long seq;
	double ts_ms;
	char sat[24];
	char ges_id[8];
	char aes_hash[16];
	double freq_hz;
	double p_ch_offset_hz;
	int channel_rate_bps;
	int priority;        // 2 safety/distress/ATC, 1 operational, 0 public
	double acq_ttl_ms;   // <= 0 uses scheduler default
	double p_ch_snr_db;
	int in_passband;
} vw_assign_t;

typedef struct {
	int n_workers;              // 1..IQ_TAP_MAX_SLOTS (default 4)
	double acq_ttl_ms;          // default 6000
	double holdover_trigger_ms; // LOCKED -> HOLDOVER without superframe (default 2500)
	double holdover_timeout_ms; // HOLDOVER -> RELEASING (default 12000)
	double min_dwell_ms;        // LOCKED preemption protection except prio==2 (default 5000)
	double max_call_ms;         // safety cap per call (default 1800000 = 30 min)
	double degraded_snr_db;     // equal-priority LOCKED eviction floor (default 4.0 dB)
	double freq_dedupe_hz;      // (sat, freq_hz) dedupe tolerance (default 1000 Hz)
	double tick_report_ms;      // periodic telemetry cadence while active (default 2000)
} vw_sched_cfg_t;

typedef struct {
	// Bind/retarget tap (tuned_freq_hz > 0) or release tap (tuned_freq_hz <= 0).
	void (*on_tap_target)(int slot, double tuned_freq_hz, const char *call_id, void *user);
	// Emitted on state transitions, 2s ticks, and terminal summary (is_terminal=1 on RELEASING->IDLE).
	void (*on_state_json)(const char *json, int is_terminal, void *user);
	// Emitted when an active slot is preempted.
	void (*on_preempt_json)(const char *json, void *user);
	void *user;
} vw_sched_cbs_t;

typedef struct {
	vw_state_t state, prev_state;
	char call_id[48];
	char sat[24];
	char ges_id[8];
	char aes_hash[16];
	double freq_hz, tuned_freq_hz;
	int priority;
	double c_ch_snr_db, ber_est;
	int vox_active;
	unsigned long voice_frames, concealed_frames, su_ok;
	double call_start_ms, locked_since_ms, last_sync_ms, holdover_start_ms;
	double acq_expires_ms, lease_expires_ms, last_report_ms;
	char drop_reason[48];
} vw_slot_t;

typedef struct vw_sched vw_sched_t;

vw_sched_cfg_t vw_sched_default_cfg(void);
vw_sched_t *vw_sched_new(const vw_sched_cfg_t *cfg, const vw_sched_cbs_t *cbs);
void vw_sched_free(vw_sched_t *s);

// Returns slot index (>=0) assigned/refreshed, or -1 if dropped/ignored.
int vw_sched_on_assign(vw_sched_t *s, const vw_assign_t *a, double now_ms);
// Explicit release from P-channel or operator. Returns released slot index or -1.
int vw_sched_on_release(vw_sched_t *s, const char *sat, double freq_hz, const char *reason, double now_ms);
// Called by worker when a valid 0.5 s C-channel superframe decodes (self-renews lease).
void vw_sched_on_superframe(vw_sched_t *s, int slot, double snr_db, double ber_est, int vox_active,
	unsigned long add_voice_frames, unsigned long add_concealed, unsigned long add_su_ok,
	int teardown_su, double now_ms);
// Called by worker when carrier drops / VOX squelch closes while LOCKED.
void vw_sched_on_carrier_loss(vw_sched_t *s, int slot, double snr_db, double now_ms);
// Update measured RF SNR and VOX flag while ACQUIRING/LOCKED/HOLDOVER (for telemetry/timeout diagnostics).
void vw_sched_update_metrics(vw_sched_t *s, int slot, double snr_db, int vox_active);
// Periodic sweep (call every ~250-500 ms of sample time).
void vw_sched_tick(vw_sched_t *s, double now_ms);

int vw_sched_n_workers(const vw_sched_t *s);
const vw_slot_t *vw_sched_slot(const vw_sched_t *s, int slot);

#endif
