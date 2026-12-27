// Copyright (c) 2026 Mike Brown
// SPDX-License-Identifier: GPL-3.0-or-later
// Worker FSM & scheduler for aero-voice-rx.
#include "scheduler.h"
#include "../out.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SEQ_HIST 64

struct vw_sched {
	vw_sched_cfg_t cfg;
	vw_sched_cbs_t cbs;
	vw_slot_t slots[IQ_TAP_MAX_SLOTS];
	unsigned long session_seq;
	unsigned long emit_seq;
	unsigned long seen_seq[SEQ_HIST];
	int seen_pos, seen_count;
};

const char *vw_state_name(vw_state_t st) {
	switch (st) {
	case VW_IDLE: return "IDLE";
	case VW_ACQUIRING: return "ACQUIRING";
	case VW_LOCKED: return "LOCKED";
	case VW_HOLDOVER: return "HOLDOVER";
	case VW_PREEMPTING: return "PREEMPTING";
	case VW_RELEASING: return "RELEASING";
	default: return "UNKNOWN";
	}
}

vw_sched_cfg_t vw_sched_default_cfg(void) {
	return (vw_sched_cfg_t){
		.n_workers = 4,
		.acq_ttl_ms = 12000.0,
		.holdover_trigger_ms = 2500.0,
		.holdover_timeout_ms = 12000.0,
		.min_dwell_ms = 5000.0,
		.max_call_ms = 30.0 * 60.0 * 1000.0,
		.degraded_snr_db = 4.0,
		.freq_dedupe_hz = 1000.0,
		.tick_report_ms = 2000.0,
	};
}

vw_sched_t *vw_sched_new(const vw_sched_cfg_t *cfg, const vw_sched_cbs_t *cbs) {
	vw_sched_t *s = calloc(1, sizeof *s);
	s->cfg = cfg ? *cfg : vw_sched_default_cfg();
	if (s->cfg.n_workers < 1) s->cfg.n_workers = 1;
	if (s->cfg.n_workers > IQ_TAP_MAX_SLOTS) s->cfg.n_workers = IQ_TAP_MAX_SLOTS;
	if (s->cfg.acq_ttl_ms <= 0) s->cfg.acq_ttl_ms = 6000.0;
	if (s->cfg.holdover_trigger_ms <= 0) s->cfg.holdover_trigger_ms = 2500.0;
	if (s->cfg.holdover_timeout_ms <= 0) s->cfg.holdover_timeout_ms = 12000.0;
	if (s->cfg.max_call_ms <= 0) s->cfg.max_call_ms = 1800000.0;
	if (s->cfg.freq_dedupe_hz <= 0) s->cfg.freq_dedupe_hz = 1000.0;
	if (s->cfg.tick_report_ms <= 0) s->cfg.tick_report_ms = 2000.0;
	if (cbs) s->cbs = *cbs;
	return s;
}

void vw_sched_free(vw_sched_t *s) { free(s); }
int vw_sched_n_workers(const vw_sched_t *s) { return s ? s->cfg.n_workers : 0; }
const vw_slot_t *vw_sched_slot(const vw_sched_t *s, int slot) {
	return (s && slot >= 0 && slot < s->cfg.n_workers) ? &s->slots[slot] : NULL;
}

static int seq_is_dup(vw_sched_t *s, unsigned long seq) {
	if (!seq) return 0;  // seq == 0 means caller doesn't sequence.
	for (int i = 0; i < s->seen_count; i++) if (s->seen_seq[i] == seq) return 1;
	s->seen_seq[s->seen_pos] = seq;
	s->seen_pos = (s->seen_pos + 1) % SEQ_HIST;
	if (s->seen_count < SEQ_HIST) s->seen_count++;
	return 0;
}

static void emit_state(vw_sched_t *s, int idx, double now_ms, int is_terminal) {
	if (!s->cbs.on_state_json) return;
	const vw_slot_t *w = &s->slots[idx];
	double rem = 0.0;
	if (w->state == VW_ACQUIRING) rem = w->acq_expires_ms - now_ms;
	else if (w->state == VW_LOCKED) rem = w->lease_expires_ms - now_ms;
	else if (w->state == VW_HOLDOVER) rem = (w->holdover_start_ms + s->cfg.holdover_timeout_ms) - now_ms;
	if (rem < 0.0) rem = 0.0;

	char wid[16];
	snprintf(wid, sizeof wid, "vw-%d", idx);
	jbuf_t b = {0};
	jb_raw(&b, "{\"schema\":\"inmarsat.voice.v1\"");
	jb_key(&b, "type"); jb_str(&b, "voice_worker_state");
	jb_printf(&b, ",\"ts_ms\":%.0f,\"seq\":%lu", now_ms, ++s->emit_seq);
	jb_key(&b, "sat"); jb_str(&b, w->sat);
	jb_key(&b, "worker_id"); jb_str(&b, wid);
	jb_key(&b, "call_id"); jb_str(&b, w->call_id);
	jb_key(&b, "aes_hash"); jb_str(&b, w->aes_hash);
	jb_key(&b, "state"); jb_str(&b, vw_state_name(w->state));
	jb_key(&b, "prev_state"); jb_str(&b, vw_state_name(w->prev_state));
	jb_printf(&b, ",\"freq_hz\":%.0f,\"c_ch_snr_db\":%.1f,\"ber_est\":%.4f,\"vox_active\":%s",
		w->freq_hz, w->c_ch_snr_db, w->ber_est < 0 ? 0.0 : w->ber_est, w->vox_active ? "true" : "false");
	jb_printf(&b, ",\"voice_frames\":%lu,\"concealed_frames\":%lu,\"su_ok\":%lu,\"lease_remaining_ms\":%.0f",
		w->voice_frames, w->concealed_frames, w->su_ok, rem);
	jb_key(&b, "drop_reason");
	if (w->drop_reason[0]) jb_str(&b, w->drop_reason); else jb_raw(&b, "null");
	jb_raw(&b, "}");
	s->cbs.on_state_json(b.s, is_terminal, s->cbs.user);
	jb_free(&b);
}

static void emit_preempt(vw_sched_t *s, int idx, const vw_slot_t *evicted, const char *new_call_id,
	const char *reason, int new_prio, double now_ms) {
	if (!s->cbs.on_preempt_json) return;
	char wid[16];
	snprintf(wid, sizeof wid, "vw-%d", idx);
	jbuf_t b = {0};
	jb_raw(&b, "{\"schema\":\"inmarsat.voice.v1\"");
	jb_key(&b, "type"); jb_str(&b, "voice_preempt");
	jb_printf(&b, ",\"ts_ms\":%.0f,\"seq\":%lu", now_ms, ++s->emit_seq);
	jb_key(&b, "sat"); jb_str(&b, evicted->sat);
	jb_key(&b, "worker_id"); jb_str(&b, wid);
	jb_key(&b, "evicted_call_id"); jb_str(&b, evicted->call_id);
	jb_key(&b, "new_call_id"); jb_str(&b, new_call_id);
	jb_key(&b, "reason"); jb_str(&b, reason);
	jb_printf(&b, ",\"evicted_c_ch_snr_db\":%.1f,\"evicted_priority\":%d,\"new_priority\":%d}",
		evicted->c_ch_snr_db, evicted->priority, new_prio);
	s->cbs.on_preempt_json(b.s, s->cbs.user);
	jb_free(&b);
}

static void set_state(vw_sched_t *s, int idx, vw_state_t next, double now_ms, int is_terminal) {
	vw_slot_t *w = &s->slots[idx];
	w->prev_state = w->state;
	w->state = next;
	w->last_report_ms = now_ms;
	emit_state(s, idx, now_ms, is_terminal);
}

static void release_slot(vw_sched_t *s, int idx, const char *reason, double now_ms) {
	vw_slot_t *w = &s->slots[idx];
	if (w->state == VW_IDLE) return;
	snprintf(w->drop_reason, sizeof w->drop_reason, "%s", reason ? reason : "released");
	w->vox_active = 0;
	set_state(s, idx, VW_RELEASING, now_ms, 1);
	if (s->cbs.on_tap_target) s->cbs.on_tap_target(idx, 0.0, "", s->cbs.user);
	vw_state_t prev = w->state;
	memset(w, 0, sizeof *w);
	w->prev_state = prev;
	w->state = VW_IDLE;
}

static void bind_slot(vw_sched_t *s, int idx, const vw_assign_t *a, const char *call_id, double now_ms) {
	vw_slot_t *w = &s->slots[idx];
	vw_state_t prev = w->state;
	memset(w, 0, sizeof *w);
	w->state = prev;
	snprintf(w->call_id, sizeof w->call_id, "%s", call_id);
	snprintf(w->sat, sizeof w->sat, "%s", a->sat[0] ? a->sat : "?");
	snprintf(w->ges_id, sizeof w->ges_id, "%s", a->ges_id);
	snprintf(w->aes_hash, sizeof w->aes_hash, "%s", a->aes_hash);
	w->freq_hz = a->freq_hz;
	w->tuned_freq_hz = a->freq_hz + a->p_ch_offset_hz;
	w->priority = a->priority;
	w->ber_est = -1.0;
	w->call_start_ms = now_ms;
	double ttl = a->acq_ttl_ms > 0 ? a->acq_ttl_ms : s->cfg.acq_ttl_ms;
	w->acq_expires_ms = now_ms + ttl;
	w->lease_expires_ms = w->acq_expires_ms;
	if (s->cbs.on_tap_target) s->cbs.on_tap_target(idx, w->tuned_freq_hz, w->call_id, s->cbs.user);
	set_state(s, idx, VW_ACQUIRING, now_ms, 0);
}

static int find_matching_slot(const vw_sched_t *s, const char *sat, double freq_hz) {
	for (int i = 0; i < s->cfg.n_workers; i++) {
		const vw_slot_t *w = &s->slots[i];
		if (w->state == VW_IDLE) continue;
		if (!strcmp(w->sat, sat) && fabs(w->freq_hz - freq_hz) <= s->cfg.freq_dedupe_hz) return i;
	}
	return -1;
}

static int pick_preempt_victim(const vw_sched_t *s, const vw_assign_t *a, double now_ms, const char **why) {
	int best = -1;
	// 1. Prefer HOLDOVER (longest silent first).
	for (int i = 0; i < s->cfg.n_workers; i++) {
		const vw_slot_t *w = &s->slots[i];
		if (w->state != VW_HOLDOVER) continue;
		if (best < 0 || w->holdover_start_ms < s->slots[best].holdover_start_ms) best = i;
	}
	if (best >= 0) { *why = "holdover_reclaim"; return best; }

	// 2. Next prefer ACQUIRING (lowest priority, tie-break oldest).
	for (int i = 0; i < s->cfg.n_workers; i++) {
		const vw_slot_t *w = &s->slots[i];
		if (w->state != VW_ACQUIRING) continue;
		if (best < 0 || w->priority < s->slots[best].priority ||
		    (w->priority == s->slots[best].priority && w->call_start_ms < s->slots[best].call_start_ms)) best = i;
	}
	if (best >= 0) { *why = "acquiring_reclaim"; return best; }

	// 3. Finally LOCKED: honor min_dwell_ms except for priority == 2 override.
	for (int i = 0; i < s->cfg.n_workers; i++) {
		const vw_slot_t *w = &s->slots[i];
		if (w->state != VW_LOCKED) continue;
		if (a->priority < 2 && (now_ms - w->locked_since_ms) < s->cfg.min_dwell_ms) continue;
		int higher = a->priority > w->priority;
		int equal_degraded = (a->priority == w->priority) && (w->c_ch_snr_db < s->cfg.degraded_snr_db);
		if (!higher && !equal_degraded) continue;
		if (best < 0 || w->priority < s->slots[best].priority ||
		    (w->priority == s->slots[best].priority && w->c_ch_snr_db < s->slots[best].c_ch_snr_db)) {
			best = i;
			*why = higher ? "higher_priority" : "degraded_snr";
		}
	}
	return best;
}

int vw_sched_on_assign(vw_sched_t *s, const vw_assign_t *a, double now_ms) {
	if (!s || !a) return -1;
	if (seq_is_dup(s, a->seq)) return -1;
	if (!a->in_passband) return -1;
	if (a->channel_rate_bps != 0 && a->channel_rate_bps != 8400) return -1;
	if (a->freq_hz <= 0.0 || !a->aes_hash[0]) return -1;

	const char *sat = a->sat[0] ? a->sat : "?";
	int existing = find_matching_slot(s, sat, a->freq_hz);
	if (existing >= 0) {
		vw_slot_t *w = &s->slots[existing];
		if (a->priority > w->priority) w->priority = a->priority;
		if (w->state == VW_ACQUIRING) {
			double ttl = a->acq_ttl_ms > 0 ? a->acq_ttl_ms : s->cfg.acq_ttl_ms;
			w->acq_expires_ms = now_ms + ttl;
		}
		return existing;
	}

	char new_id[48];
	snprintf(new_id, sizeof new_id, "v-%05lu-%s", ++s->session_seq, a->aes_hash);

	for (int i = 0; i < s->cfg.n_workers; i++) {
		if (s->slots[i].state == VW_IDLE) {
			bind_slot(s, i, a, new_id, now_ms);
			return i;
		}
	}

	const char *why = "preempted";
	int victim = pick_preempt_victim(s, a, now_ms, &why);
	if (victim < 0) return -1;

	vw_slot_t snapshot = s->slots[victim];
	snprintf(s->slots[victim].drop_reason, sizeof s->slots[victim].drop_reason, "%s", why);
	set_state(s, victim, VW_PREEMPTING, now_ms, 0);
	emit_preempt(s, victim, &snapshot, new_id, why, a->priority, now_ms);
	bind_slot(s, victim, a, new_id, now_ms);
	return victim;
}

int vw_sched_on_release(vw_sched_t *s, const char *sat, double freq_hz, const char *reason, double now_ms) {
	if (!s || !sat) return -1;
	int idx = find_matching_slot(s, sat, freq_hz);
	if (idx < 0) return -1;
	release_slot(s, idx, reason ? reason : "p_ch_teardown", now_ms);
	return idx;
}

void vw_sched_on_superframe(vw_sched_t *s, int slot, double snr_db, double ber_est, int vox_active,
	unsigned long add_voice_frames, unsigned long add_concealed, unsigned long add_su_ok,
	int teardown_su, double now_ms) {
	if (!s || slot < 0 || slot >= s->cfg.n_workers) return;
	vw_slot_t *w = &s->slots[slot];
	if (w->state != VW_ACQUIRING && w->state != VW_LOCKED && w->state != VW_HOLDOVER) return;
	w->c_ch_snr_db = snr_db;
	if (ber_est >= 0.0) w->ber_est = ber_est;
	w->vox_active = vox_active;
	w->voice_frames += add_voice_frames;
	w->concealed_frames += add_concealed;
	w->su_ok += add_su_ok;
	w->last_sync_ms = now_ms;
	// Self-renew lease from valid C-channel superframes (bounded by max_call_ms).
	double cap = w->call_start_ms + s->cfg.max_call_ms;
	double renew = now_ms + s->cfg.holdover_timeout_ms;
	w->lease_expires_ms = renew < cap ? renew : cap;

	if (teardown_su) {
		release_slot(s, slot, "c_ch_teardown", now_ms);
		return;
	}
	if (w->state != VW_LOCKED) {
		if (w->locked_since_ms == 0.0) w->locked_since_ms = now_ms;
		set_state(s, slot, VW_LOCKED, now_ms, 0);
	}
}

void vw_sched_on_carrier_loss(vw_sched_t *s, int slot, double snr_db, double now_ms) {
	if (!s || slot < 0 || slot >= s->cfg.n_workers) return;
	vw_slot_t *w = &s->slots[slot];
	if (w->state != VW_LOCKED) return;
	w->c_ch_snr_db = snr_db;
	w->vox_active = 0;
	w->holdover_start_ms = now_ms;
	set_state(s, slot, VW_HOLDOVER, now_ms, 0);
}

void vw_sched_update_metrics(vw_sched_t *s, int slot, double snr_db, int vox_active) {
	if (!s || slot < 0 || slot >= s->cfg.n_workers) return;
	vw_slot_t *w = &s->slots[slot];
	if (w->state == VW_IDLE) return;
	if (snr_db > w->c_ch_snr_db || w->state == VW_LOCKED) w->c_ch_snr_db = snr_db;
	if (w->state == VW_LOCKED) w->vox_active = vox_active;
}

void vw_sched_tick(vw_sched_t *s, double now_ms) {
	if (!s) return;
	for (int i = 0; i < s->cfg.n_workers; i++) {
		vw_slot_t *w = &s->slots[i];
		if (w->state == VW_IDLE) continue;
		if (w->state == VW_ACQUIRING && now_ms >= w->acq_expires_ms) {
			release_slot(s, i, "acq_timeout", now_ms);
			continue;
		}
		if (w->state == VW_LOCKED) {
			if (now_ms >= w->call_start_ms + s->cfg.max_call_ms) {
				release_slot(s, i, "max_call_cap", now_ms);
				continue;
			}
			if (w->last_sync_ms > 0.0 && now_ms - w->last_sync_ms >= s->cfg.holdover_trigger_ms) {
				w->vox_active = 0;
				w->holdover_start_ms = now_ms;
				set_state(s, i, VW_HOLDOVER, now_ms, 0);
				continue;
			}
		}
		if (w->state == VW_HOLDOVER && now_ms - w->holdover_start_ms >= s->cfg.holdover_timeout_ms) {
			release_slot(s, i, "holdover_expired", now_ms);
			continue;
		}
		if (now_ms - w->last_report_ms >= s->cfg.tick_report_ms) {
			w->last_report_ms = now_ms;
			emit_state(s, i, now_ms, 0);
		}
	}
}
