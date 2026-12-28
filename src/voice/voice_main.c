// Copyright (c) 2026 Mike Brown
// SPDX-License-Identifier: GPL-3.0-or-later
// aero-voice-rx: decoupled Classic Aero 8.4 kbps C-channel voice sidecar for inmarsat-observatory.
// Consumes inmarsat.voice.v1 UDP assignments and narrowband IQ slices from inmarsat-rx's SHM tap.
#define _GNU_SOURCE
#include "c_demod.h"
#include "c_frame.h"
#include "clip_store.h"
#include "scheduler.h"
#include "vocoder.h"
#include "voice_web.h"
#include "../compat.h"
#include "../iq_tap.h"
#include "../out.h"
#include <errno.h>
#include <getopt.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

static volatile sig_atomic_t stop;
static void on_signal(int sig) { (void)sig; stop = 1; }

static double wall_ms(void) {
	struct timeval tv;
	gettimeofday(&tv, NULL);
	return tv.tv_sec * 1000.0 + tv.tv_usec / 1000.0;
}

// ---- Minimal JSON field extractors for inmarsat.voice.v1 datagrams ----

static const char *json_find_val(const char *json, const char *key) {
	char pat[64];
	snprintf(pat, sizeof pat, "\"%s\"", key);
	const char *p = strstr(json, pat);
	if (!p) return NULL;
	p += strlen(pat);
	while (*p == ' ' || *p == '\t') p++;
	if (*p != ':') return NULL;
	p++;
	while (*p == ' ' || *p == '\t') p++;
	return p;
}

static int json_str(const char *json, const char *key, char *out, size_t cap) {
	const char *p = json_find_val(json, key);
	if (!p || *p != '"') return 0;
	p++;
	size_t n = 0;
	while (*p && *p != '"' && n + 1 < cap) {
		if (*p == '\\' && p[1]) p++;
		out[n++] = *p++;
	}
	out[n] = 0;
	return 1;
}

static int json_num(const char *json, const char *key, double *out) {
	const char *p = json_find_val(json, key);
	if (!p) return 0;
	char *end = NULL;
	double v = strtod(p, &end);
	if (end == p) return 0;
	*out = v;
	return 1;
}

static int json_bool(const char *json, const char *key, int *out) {
	const char *p = json_find_val(json, key);
	if (!p) return 0;
	if (!strncmp(p, "true", 4)) { *out = 1; return 1; }
	if (!strncmp(p, "false", 5)) { *out = 0; return 1; }
	return 0;
}

// ---- Append-only voice archive (inmarsat-voice-YYYYMMDD.jsonl) ----

static char varch_dir[512];
static FILE *varch_fp;
static int varch_day;

static int varch_open(const char *dir) {
	if (compat_mkdir(dir, 0755) != 0 && errno != EEXIST) {
		fprintf(stderr, "aero-voice-rx: cannot create archive dir %s: %s\n", dir, strerror(errno));
		return -1;
	}
	snprintf(varch_dir, sizeof varch_dir, "%s", dir);
	return 0;
}

static void varch_write(double t_ms, const char *line) {
	if (!varch_dir[0]) return;
	time_t t = (time_t)(t_ms / 1000.0);
	struct tm g;
	gmtime_r(&t, &g);
	int d = (g.tm_year + 1900) * 10000 + (g.tm_mon + 1) * 100 + g.tm_mday;
	if (d != varch_day || !varch_fp) {
		if (varch_fp) fclose(varch_fp);
		char path[700];
		snprintf(path, sizeof path, "%s/inmarsat-voice-%08d.jsonl", varch_dir, d);
		varch_fp = fopen(path, "ab");
		varch_day = d;
	}
	if (varch_fp) { fputs(line, varch_fp); fputc('\n', varch_fp); fflush(varch_fp); }
}

static void varch_close(void) {
	if (varch_fp) { fclose(varch_fp); varch_fp = NULL; }
}

// ---- Worker runtime ----

typedef struct {
	int slot;
	int active;
	uint32_t tap_gen;
	int tap_ready;
	double tap_rate_hz;
	double tuned_freq_hz;
	c_demod_t *demod;
	c_frame_t *frame;
	vocoder_t *vocoder;
	clip_writer_t *clip;
	vw_slot_t clip_meta;
	int in_feed, pending_free;
	int was_vox;
	unsigned long sf_concealed;
	double cur_t_ms;
} rt_worker_t;

typedef struct {
	iq_tap_consumer_t *tap;
	vw_sched_t *sched;
	vocoder_lib_t *vlib;
	clip_store_t *clips;
	rt_worker_t workers[IQ_TAP_MAX_SLOTS];
	int quiet, web_on;
	double cur_ms;
} voice_app_t;

typedef struct { voice_app_t *app; int slot; } worker_ctx_t;
static worker_ctx_t wctxs[IQ_TAP_MAX_SLOTS];

static void on_ambe_frame(const uint8_t ambe[C_AMBE_FRAME_BYTES], void *user) {
	worker_ctx_t *ctx = user;
	voice_app_t *app = ctx->app;
	rt_worker_t *w = &app->workers[ctx->slot];
	if (!w->active || (!app->web_on && !app->clips) || !w->vocoder) return;
	int16_t pcm[VOICE_PCM_SAMPLES];
	if (vocoder_decode(w->vocoder, ambe, pcm) > 0) w->sf_concealed++;
	if (app->web_on) voice_web_push_pcm(ctx->slot, pcm);
	if (app->clips) {
		if (!w->clip) {
			const vw_slot_t *sl = vw_sched_slot(app->sched, ctx->slot);
			if (sl && sl->call_id[0]) {
				w->clip = clip_begin(app->clips, sl->call_id, sl->sat, sl->ges_id, sl->aes_hash,
					sl->freq_hz, sl->priority, w->cur_t_ms > 0.0 ? w->cur_t_ms : app->cur_ms);
				w->clip_meta = *sl;
			}
		}
		if (w->clip) clip_write_pcm(w->clip, pcm);
	}
}

static void on_superframe(const c_superframe_t *sf, void *user) {
	worker_ctx_t *ctx = user;
	voice_app_t *app = ctx->app;
	rt_worker_t *w = &app->workers[ctx->slot];
	if (!w->active || !w->demod) return;
	c_demod_notify_sync(w->demod);
	c_demod_status_t st = c_demod_status(w->demod);
	unsigned long conc = w->sf_concealed;
	w->sf_concealed = 0;
	vw_sched_on_superframe(app->sched, ctx->slot, st.snr_db, sf->ber, st.vox_active,
		(unsigned long)sf->voice_frames, conc, (unsigned long)sf->su_ok, sf->teardown_su, w->cur_t_ms);
	const vw_slot_t *sl = vw_sched_slot(app->sched, ctx->slot);
	if (w->active && sl && sl->call_id[0]) w->clip_meta = *sl;
}

static void on_subband_su(const uint8_t su[12], int is_teardown, void *user) {
	worker_ctx_t *ctx = user;
	voice_app_t *app = ctx->app;
	if (!app->workers[ctx->slot].active) return;
	if (su[0] == 0x01) return;  // Fill_in_signal_unit (AEROTypeC idle fill).
	const vw_slot_t *sl = vw_sched_slot(app->sched, ctx->slot);
	if (!sl) return;
	// Redact bytes 1..3 (raw 24-bit AES) before logging/archiving so voice logs keep aes_hash only.
	uint8_t masked[12];
	memcpy(masked, su, 12);
	masked[1] = masked[2] = masked[3] = 0;
	char hex[25];
	for (int i = 0; i < 12; i++) snprintf(hex + 2 * i, 3, "%02x", masked[i]);
	jbuf_t b = {0};
	jb_raw(&b, "{\"schema\":\"inmarsat.voice.v1\",\"type\":\"voice_subband_su\"");
	jb_printf(&b, ",\"ts_ms\":%.0f", app->workers[ctx->slot].cur_t_ms);
	jb_key(&b, "sat"); jb_str(&b, sl->sat);
	jb_key(&b, "call_id"); jb_str(&b, sl->call_id);
	jb_key(&b, "aes_hash"); jb_str(&b, sl->aes_hash);
	jb_printf(&b, ",\"su_type\":\"0x%02x\",\"teardown\":%s", su[0], is_teardown ? "true" : "false");
	jb_key(&b, "hex"); jb_str(&b, hex);
	jb_raw(&b, "}");
	if (!app->quiet) { fputs(b.s, stdout); fputc('\n', stdout); fflush(stdout); }
	if (app->web_on) voice_web_add_event(b.s);
	varch_write(app->workers[ctx->slot].cur_t_ms, b.s);
	jb_free(&b);
}

static void on_tap_target(int slot, double tuned_freq_hz, const char *call_id, void *user) {
	(void)call_id;
	voice_app_t *app = user;
	rt_worker_t *w = &app->workers[slot];
	if (w->clip) {
		vw_slot_t fin = w->clip_meta;
		if (tuned_freq_hz <= 0.0) {
			const vw_slot_t *sl = vw_sched_slot(app->sched, slot);
			if (sl && sl->call_id[0]) fin = *sl;
		} else if (!fin.drop_reason[0]) {
			snprintf(fin.drop_reason, sizeof fin.drop_reason, "preempted");
		}
		clip_finish(w->clip, &fin);
		w->clip = NULL;
	}
	memset(&w->clip_meta, 0, sizeof w->clip_meta);
	if (w->in_feed) {
		// Called re-entrantly from c_frame_feed_symbols() on c_ch_teardown: defer free until unwind.
		w->pending_free = 1;
	} else {
		c_demod_free(w->demod); w->demod = NULL;
		c_frame_free(w->frame); w->frame = NULL;
		vocoder_free(w->vocoder); w->vocoder = NULL;
		w->pending_free = 0;
	}
	w->tap_ready = 0;
	w->was_vox = 0;
	w->sf_concealed = 0;
	w->tuned_freq_hz = tuned_freq_hz;
	w->active = tuned_freq_hz > 0.0;
	if (app->tap) w->tap_gen = iq_tap_consumer_request(app->tap, slot, tuned_freq_hz);
}

static void on_state_json(const char *json, int is_terminal, void *user) {
	voice_app_t *app = user;
	if (!app->quiet) { fputs(json, stdout); fputc('\n', stdout); fflush(stdout); }
	if (is_terminal) {
		if (app->web_on) voice_web_add_event(json);
		varch_write(app->cur_ms, json);
	}
}

static void on_preempt_json(const char *json, void *user) {
	voice_app_t *app = user;
	if (!app->quiet) { fputs(json, stdout); fputc('\n', stdout); fflush(stdout); }
	if (app->web_on) voice_web_add_event(json);
	varch_write(app->cur_ms, json);
}

static int bind_udp(const char *host_port) {
	const char *colon = strrchr(host_port, ':');
	if (!colon || colon == host_port || !colon[1]) return -1;
	char host[256], port[16];
	const char *h = host_port;
	size_t hl = (size_t)(colon - host_port);
	if (hl >= 2 && h[0] == '[' && h[hl - 1] == ']') { h++; hl -= 2; }
	if (hl == 0 || hl >= sizeof host || strlen(colon + 1) >= sizeof port) return -1;
	memcpy(host, h, hl); host[hl] = 0;
	snprintf(port, sizeof port, "%s", colon + 1);

	struct addrinfo hints = {.ai_family = AF_UNSPEC, .ai_socktype = SOCK_DGRAM}, *res = NULL;
	if (getaddrinfo(host, port, &hints, &res)) return -1;
	int fd = socket(res->ai_family, SOCK_DGRAM, 0);
	if (fd >= 0) {
		sock_reuse(fd);
		sock_nonblock(fd);
		if (bind(fd, res->ai_addr, res->ai_addrlen) != 0) { sock_close(fd); fd = -1; }
	}
	freeaddrinfo(res);
	return fd;
}

static void handle_datagram(voice_app_t *app, const char *buf) {
	char schema[32] = "", type[32] = "";
	if (!json_str(buf, "schema", schema, sizeof schema) || strcmp(schema, "inmarsat.voice.v1")) return;
	if (!json_str(buf, "type", type, sizeof type)) return;

	double ts = wall_ms();
	json_num(buf, "ts_ms", &ts);
	app->cur_ms = ts;

	if (!strcmp(type, "c_channel_assign")) {
		vw_assign_t a = {0};
		double v = 0;
		a.ts_ms = ts;
		if (json_num(buf, "seq", &v)) a.seq = (unsigned long)v;
		json_str(buf, "sat", a.sat, sizeof a.sat);
		json_str(buf, "ges_id", a.ges_id, sizeof a.ges_id);
		json_str(buf, "aes_hash", a.aes_hash, sizeof a.aes_hash);
		json_num(buf, "freq_hz", &a.freq_hz);
		json_num(buf, "p_ch_offset_hz", &a.p_ch_offset_hz);
		if (json_num(buf, "channel_rate_bps", &v)) a.channel_rate_bps = (int)v;
		if (json_num(buf, "priority", &v)) a.priority = (int)v;
		json_num(buf, "acq_ttl_ms", &a.acq_ttl_ms);
		json_num(buf, "p_ch_snr_db", &a.p_ch_snr_db);
		json_bool(buf, "in_passband", &a.in_passband);
		vw_sched_on_assign(app->sched, &a, ts);
	} else if (!strcmp(type, "c_channel_release")) {
		char sat[24] = "", reason[48] = "p_ch_teardown";
		double freq = 0;
		json_str(buf, "sat", sat, sizeof sat);
		json_str(buf, "reason", reason, sizeof reason);
		if (json_num(buf, "freq_hz", &freq)) vw_sched_on_release(app->sched, sat, freq, reason, ts);
	}
}

static void usage(FILE *f) {
	fprintf(f,
		"Usage: aero-voice-rx [options]\n"
		"\n"
		"Classic Aero 8.4 kbps C-channel voice sidecar for inmarsat-observatory.\n"
		"\n"
		"Options:\n"
		"      --udp HOST:PORT   listen for inmarsat.voice.v1 datagrams (default 127.0.0.1:8896)\n"
		"      --tap PATH        narrowband IQ tap SHM path from inmarsat-rx (default /dev/shm/inmarsat-voice.tap)\n"
		"      --workers N       concurrent voice worker slots, 1-%d (default 4)\n"
		"      --vocoder PATH    optional AMBE plugin .so (inmarsat_ambe_v1 ABI; default metadata-only)\n"
		"      --web PORT        loopback-only live monitor on 127.0.0.1:PORT (default 8895, 0 = off)\n"
		"      --archive DIR     write inmarsat-voice-YYYYMMDD.jsonl summaries and embedded SUs\n"
		"      --save-clips DIR  opt-in: save decoded calls as 8 kHz WAV + JSON sidecars in DIR (mode 0700)\n"
		"      --clip-ttl-hours H  delete saved clips older than H hours (default 24, 0 = no age limit)\n"
		"      --clip-max-mb MB  cap saved clips directory to MB megabytes (default 256, 0 = no quota)\n"
		"      --stats SEC       status line on stderr every SEC seconds (default 30, 0 = off)\n"
		"  -q, --quiet           no JSON telemetry on stdout\n"
		"  -h, --help\n", IQ_TAP_MAX_SLOTS);
}

int main(int argc, char **argv) {
	if (sock_init()) { fprintf(stderr, "aero-voice-rx: sock_init failed\n"); return 1; }
	const char *udp_addr = "127.0.0.1:8896";
	const char *tap_path = "/dev/shm/inmarsat-voice.tap";
	const char *archive_dir = NULL, *vocoder_path = NULL, *save_clips_dir = NULL;
	int n_workers = 4, quiet = 0, web_port = 8895, clip_ttl_h = 24, clip_max_mb = 256;
	double stats_every = 30.0;

	enum { OPT_UDP = 256, OPT_TAP, OPT_WORKERS, OPT_ARCHIVE, OPT_STATS, OPT_VOCODER, OPT_WEB,
	       OPT_SAVE_CLIPS, OPT_CLIP_TTL, OPT_CLIP_MAX_MB };
	static const struct option longopts[] = {
		{"udp", required_argument, 0, OPT_UDP},
		{"tap", required_argument, 0, OPT_TAP},
		{"workers", required_argument, 0, OPT_WORKERS},
		{"vocoder", required_argument, 0, OPT_VOCODER},
		{"web", required_argument, 0, OPT_WEB},
		{"archive", required_argument, 0, OPT_ARCHIVE},
		{"save-clips", required_argument, 0, OPT_SAVE_CLIPS},
		{"clip-ttl-hours", required_argument, 0, OPT_CLIP_TTL},
		{"clip-max-mb", required_argument, 0, OPT_CLIP_MAX_MB},
		{"stats", required_argument, 0, OPT_STATS},
		{"quiet", no_argument, 0, 'q'},
		{"help", no_argument, 0, 'h'},
		{0, 0, 0, 0},
	};
	int c;
	while ((c = getopt_long(argc, argv, "qh", longopts, NULL)) != -1) {
		switch (c) {
		case OPT_UDP: udp_addr = optarg; break;
		case OPT_TAP: tap_path = optarg; break;
		case OPT_WORKERS: n_workers = atoi(optarg); break;
		case OPT_VOCODER: vocoder_path = optarg; break;
		case OPT_WEB: web_port = atoi(optarg); break;
		case OPT_ARCHIVE: archive_dir = optarg; break;
		case OPT_SAVE_CLIPS: save_clips_dir = optarg; break;
		case OPT_CLIP_TTL: clip_ttl_h = atoi(optarg); break;
		case OPT_CLIP_MAX_MB: clip_max_mb = atoi(optarg); break;
		case OPT_STATS: stats_every = atof(optarg); break;
		case 'q': quiet = 1; break;
		case 'h': usage(stdout); return 0;
		default: usage(stderr); return 2;
		}
	}

	int ufd = bind_udp(udp_addr);
	if (ufd < 0) {
		fprintf(stderr, "aero-voice-rx: cannot bind UDP %s: %s\n", udp_addr, sock_err());
		return 1;
	}
	if (archive_dir && varch_open(archive_dir)) { sock_close(ufd); return 1; }

	voice_app_t app = {.quiet = quiet, .cur_ms = wall_ms()};
	for (int i = 0; i < IQ_TAP_MAX_SLOTS; i++) {
		app.workers[i].slot = i;
		wctxs[i] = (worker_ctx_t){.app = &app, .slot = i};
	}
	vw_sched_cfg_t cfg = vw_sched_default_cfg();
	cfg.n_workers = n_workers;
	vw_sched_cbs_t cbs = {
		.on_tap_target = on_tap_target,
		.on_state_json = on_state_json,
		.on_preempt_json = on_preempt_json,
		.user = &app,
	};
	app.sched = vw_sched_new(&cfg, &cbs);
	app.tap = iq_tap_consumer_open(tap_path);
	if (vocoder_path) app.vlib = vocoder_lib_open(vocoder_path);
	if (save_clips_dir) {
		app.clips = clip_store_open(save_clips_dir, clip_ttl_h, clip_max_mb);
		if (!app.clips) {
			vw_sched_free(app.sched);
			iq_tap_consumer_close(app.tap);
			vocoder_lib_close(app.vlib);
			varch_close();
			sock_close(ufd);
			return 1;
		}
		fprintf(stderr, "aero-voice-rx: saving WAV clips to %s (ttl=%dh, max=%dMB)\n",
			save_clips_dir, clip_ttl_h, clip_max_mb);
	}
	if (web_port > 0) {
		if (voice_web_start(web_port, vw_sched_n_workers(app.sched), vocoder_lib_name(app.vlib), tap_path) == 0) {
			app.web_on = 1;
			voice_web_set_tap_ok(app.tap != NULL);
			voice_web_set_clip_store(app.clips);
			voice_web_update_workers(app.sched);
		}
	}

	fprintf(stderr, "aero-voice-rx: listening on udp://%s, %d workers, vocoder=%s, tap=%s (%s)\n",
		udp_addr, vw_sched_n_workers(app.sched), vocoder_lib_name(app.vlib), tap_path, app.tap ? "connected" : "waiting");

	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);

	float *iq_buf = malloc((size_t)IQ_TAP_MAX_SAMPLES * 2 * sizeof(float));
	double next_retry = wall_ms() + 500.0;
	double next_stats = stats_every > 0 ? wall_ms() + stats_every * 1000.0 : 0.0;

	while (!stop) {
		fd_set rfds;
		FD_ZERO(&rfds);
		FD_SET(ufd, &rfds);
		struct timeval tv = {.tv_sec = 0, .tv_usec = 5000};
		if (select(ufd + 1, &rfds, NULL, NULL, &tv) > 0 && FD_ISSET(ufd, &rfds)) {
			char pkt[4096];
			for (;;) {
				ssize_t n = recv(ufd, pkt, sizeof pkt - 1, MSG_DONTWAIT);
				if (n <= 0) break;
				pkt[n] = 0;
				handle_datagram(&app, pkt);
			}
		}

		double now = wall_ms();
		if (app.tap && !iq_tap_consumer_producer_alive(app.tap)) {
			fprintf(stderr, "aero-voice-rx: IQ tap producer closed; waiting to reattach\n");
			iq_tap_consumer_close(app.tap);
			app.tap = NULL;
			if (app.web_on) voice_web_set_tap_ok(0);
			for (int i = 0; i < vw_sched_n_workers(app.sched); i++) app.workers[i].tap_ready = 0;
		}
		if (!app.tap && now >= next_retry) {
			app.tap = iq_tap_consumer_open(tap_path);
			if (app.tap) {
				if (app.web_on) voice_web_set_tap_ok(1);
				fprintf(stderr, "aero-voice-rx: attached to IQ tap %s\n", tap_path);
				for (int i = 0; i < vw_sched_n_workers(app.sched); i++)
					if (app.workers[i].active)
						app.workers[i].tap_gen = iq_tap_consumer_request(app.tap, i, app.workers[i].tuned_freq_hz);
			}
			next_retry = now + 500.0;
		}

		int got_iq = 0;
		for (int i = 0; app.tap && i < vw_sched_n_workers(app.sched); i++) {
			rt_worker_t *w = &app.workers[i];
			if (!w->active) continue;
			iq_tap_consumer_touch(app.tap, i);
			if (!w->tap_ready) {
				double rate = 0.0;
				if (!iq_tap_consumer_ready(app.tap, i, w->tap_gen, &rate)) continue;
				w->tap_rate_hz = rate;
				w->demod = c_demod_new(rate);
				w->vocoder = vocoder_new(app.vlib);
				w->frame = c_frame_new(on_superframe, on_subband_su, on_ambe_frame, &wctxs[i]);
				w->tap_ready = 1;
			}
			double t_ms = 0.0;
			int n;
			while ((n = iq_tap_consumer_pop(app.tap, i, w->tap_gen, &t_ms, iq_buf)) > 0) {
				got_iq = 1;
				w->cur_t_ms = t_ms;
				app.cur_ms = t_ms;
				const float *syms = NULL;
				int nsyms = c_demod_process(w->demod, iq_buf, n, &syms);
				w->in_feed = 1;
				if (nsyms > 0) c_frame_feed_symbols(w->frame, syms, nsyms);
				w->in_feed = 0;
				if (w->pending_free || !w->active || !w->demod) {
					if (w->pending_free) {
						c_demod_free(w->demod); w->demod = NULL;
						c_frame_free(w->frame); w->frame = NULL;
						vocoder_free(w->vocoder); w->vocoder = NULL;
						w->pending_free = 0;
					}
					break;
				}
				c_demod_status_t st = c_demod_status(w->demod);
				if (st.acquired) vw_sched_update_metrics(app.sched, i, st.snr_db, st.vox_active);
				if (w->was_vox && !st.vox_active) {
					vw_sched_on_carrier_loss(app.sched, i, st.snr_db, t_ms);
					if ((app.web_on || app.clips) && w->vocoder) {
						int16_t pcm[VOICE_PCM_SAMPLES];
						vocoder_conceal(w->vocoder, pcm);
						if (app.web_on) voice_web_push_pcm(i, pcm);
						if (w->clip) clip_write_pcm(w->clip, pcm);
					}
				}
				w->was_vox = st.vox_active;
			}
		}
		if (!got_iq) app.cur_ms = now;
		vw_sched_tick(app.sched, app.cur_ms);
		if (app.web_on) voice_web_update_workers(app.sched);

		if (stats_every > 0 && now >= next_stats) {
			int busy = 0;
			for (int i = 0; i < vw_sched_n_workers(app.sched); i++)
				if (vw_sched_slot(app.sched, i)->state != VW_IDLE) busy++;
			fprintf(stderr, "aero-voice-rx: %d/%d workers active, tap=%s\n",
				busy, vw_sched_n_workers(app.sched), app.tap ? "ok" : "waiting");
			next_stats = now + stats_every * 1000.0;
		}
	}

	for (int i = 0; i < vw_sched_n_workers(app.sched); i++) {
		if (app.workers[i].clip) {
			const vw_slot_t *sl = vw_sched_slot(app.sched, i);
			clip_finish(app.workers[i].clip, (sl && sl->call_id[0]) ? sl : &app.workers[i].clip_meta);
			app.workers[i].clip = NULL;
		}
		if (app.tap && app.workers[i].active) iq_tap_consumer_request(app.tap, i, 0.0);
		c_demod_free(app.workers[i].demod);
		c_frame_free(app.workers[i].frame);
		vocoder_free(app.workers[i].vocoder);
	}
	if (app.web_on) { voice_web_set_clip_store(NULL); voice_web_stop(); }
	clip_store_close(app.clips);
	vocoder_lib_close(app.vlib);
	free(iq_buf);
	vw_sched_free(app.sched);
	iq_tap_consumer_close(app.tap);
	varch_close();
	sock_close(ufd);
	return 0;
}
