// Copyright (c) 2026 Mike Brown
// SPDX-License-Identifier: GPL-3.0-or-later
// Stage 3 tests: dlopen AMBE vocoder plugin ABI + PLC/AGC + loopback voice_web HTTP & PCM API.
#include "../src/voice/vocoder.h"
#include "../src/voice/clip_store.h"
#include "../src/voice/voice_web.h"
#include "../src/voice/scheduler.h"
#include "../src/compat.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int http_req(int port, const char *method, const char *path, const char *extra_hdr,
	char *resp, size_t cap, size_t *out_len) {
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) return -1;
	sock_timeouts(fd, 2, 2);
	struct sockaddr_in sin = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK), .sin_port = htons((uint16_t)port)};
	if (connect(fd, (struct sockaddr *)&sin, sizeof sin) != 0) { sock_close(fd); return -1; }
	char req[512];
	int rn = snprintf(req, sizeof req, "%s %s HTTP/1.1\r\nHost: 127.0.0.1\r\n%sConnection: close\r\n\r\n",
		method, path, extra_hdr ? extra_hdr : "");
	send(fd, req, (size_t)rn, 0);
	size_t tot = 0;
	while (tot + 1 < cap) {
		ssize_t r = recv(fd, resp + tot, cap - 1 - tot, 0);
		if (r <= 0) break;
		tot += (size_t)r;
	}
	resp[tot] = 0;
	if (out_len) *out_len = tot;
	sock_close(fd);
	return 0;
}

static int http_get(int port, const char *path, char *resp, size_t cap, size_t *out_len) {
	return http_req(port, "GET", path, NULL, resp, cap, out_len);
}

static long long pcm_energy(const int16_t pcm[VOICE_PCM_SAMPLES]) {
	long long e = 0;
	for (int i = 0; i < VOICE_PCM_SAMPLES; i++) e += (long long)pcm[i] * pcm[i];
	return e;
}

int main(int argc, char **argv) {
	if (argc < 2) { printf("usage: %s PATH_TO_MOCK_VOCODER_SO\n", argv[0]); return 2; }
	int fails = 0;
	if (sock_init()) { printf("sock_init failed\n"); return 1; }

	// 1. Metadata-only (NULL lib) outputs clean silence.
	vocoder_t *vnull = vocoder_new(NULL);
	uint8_t good[VOICE_AMBE_BYTES] = {0x11, 0x22, 0x33};
	int16_t pcm[VOICE_PCM_SAMPLES];
	if (vocoder_decode(vnull, good, pcm) != 0 || pcm_energy(pcm) != 0) {
		printf("vocoder(NULL) should output silence\n"); fails++;
	}
	vocoder_free(vnull);

	// 2. Real dlopen() of mock plugin, AGC/limiter, and decaying PLC -> silence.
	vocoder_lib_t *lib = vocoder_lib_open(argv[1]);
	if (!lib || strcmp(vocoder_lib_name(lib), "mock-ambe-4800")) {
		printf("vocoder_lib_open(%s) failed\n", argv[1]);
		return 1;
	}
	vocoder_t *v = vocoder_new(lib);
	if (vocoder_decode(v, good, pcm) != 0 || pcm_energy(pcm) == 0) {
		printf("vocoder decode failed\n"); fails++;
	}
	long long e_good = pcm_energy(pcm);
	uint8_t erased[VOICE_AMBE_BYTES] = {0xff};
	int16_t plc1[VOICE_PCM_SAMPLES], plc_end[VOICE_PCM_SAMPLES];
	if (vocoder_decode(v, erased, plc1) != 1 || pcm_energy(plc1) == 0 || pcm_energy(plc1) >= e_good) {
		printf("PLC frame 1 did not decay (e_good=%lld e_plc1=%lld)\n", e_good, pcm_energy(plc1));
		fails++;
	}
	for (int k = 0; k < 12; k++) vocoder_conceal(v, plc_end);
	if (pcm_energy(plc_end) != 0) { printf("PLC did not fade to silence after max frames\n"); fails++; }

	// 3. Loopback voice_web HTTP server + ephemeral PCM audio endpoint.
	if (voice_web_start(0, 2, vocoder_lib_name(lib), "/tmp/test.tap") != 0) {
		printf("voice_web_start failed\n"); return 1;
	}
	int port = voice_web_port();
	voice_web_set_tap_ok(1);

	vw_sched_cfg_t cfg = vw_sched_default_cfg(); cfg.n_workers = 2;
	vw_sched_t *sched = vw_sched_new(&cfg, NULL);
	vw_assign_t a = {.seq = 1, .freq_hz = 1546840000.0, .channel_rate_bps = 8400, .priority = 2, .in_passband = 1};
	snprintf(a.sat, sizeof a.sat, "i4f3");
	snprintf(a.ges_id, sizeof a.ges_id, "24");
	snprintf(a.aes_hash, sizeof a.aes_hash, "a1b2c3d4e5");
	vw_sched_on_assign(sched, &a, 1000.0);
	vw_sched_on_superframe(sched, 0, 10.2, 0.005, 1, 24, 0, 3, 0, 1500.0);
	voice_web_update_workers(sched);
	voice_web_add_event("{\"schema\":\"inmarsat.voice.v1\",\"type\":\"voice_subband_su\",\"ts_ms\":1500,\"sat\":\"i4f3\",\"call_id\":\"v-00001-a1b2c3d4e5\",\"aes_hash\":\"a1b2c3d4e5\",\"su_type\":\"0x16\",\"teardown\":false,\"hex\":\"160000000000000000000000\"}");

	for (int f = 0; f < 3; f++) {
		vocoder_decode(v, good, pcm);
		voice_web_push_pcm(0, pcm);
	}

	char resp[32768]; size_t rlen = 0;
	if (http_get(port, "/healthz", resp, sizeof resp, &rlen) != 0 || !strstr(resp, "200 OK") || !strstr(resp, "\r\n\r\nok")) {
		printf("/healthz failed: %s\n", resp); fails++;
	}
	if (http_get(port, "/", resp, sizeof resp, &rlen) != 0 || !strstr(resp, "Aero C-Channel Voice Monitor")) {
		printf("/ failed\n"); fails++;
	}
	if (http_get(port, "/api/state", resp, sizeof resp, &rlen) != 0 ||
	    !strstr(resp, "\"vocoder\":\"mock-ambe-4800\"") ||
	    !strstr(resp, "\"call_id\":\"v-00001-a1b2c3d4e5\"") ||
	    !strstr(resp, "\"pcm_seq\":3")) {
		printf("/api/state mismatch: %s\n", resp); fails++;
	}
	if (http_get(port, "/api/audio?slot=0&after=0", resp, sizeof resp, &rlen) != 0 ||
	    !strstr(resp, "200 OK") || !strstr(resp, "X-Next-Seq: 3") ||
	    !strstr(resp, "Content-Length: 960")) {
		printf("/api/audio?after=0 failed\n"); fails++;
	}
	if (http_get(port, "/api/audio?slot=0&after=3", resp, sizeof resp, &rlen) != 0 ||
	    !strstr(resp, "204 No Content") || !strstr(resp, "X-Next-Seq: 3")) {
		printf("/api/audio?after=3 failed\n"); fails++;
	}

	// 4. Opt-in WAV clip store + /api/clip/<file> (full & Range 206) + /api/save toggle.
	char clip_dir[128];
	snprintf(clip_dir, sizeof clip_dir, "/tmp/test-voice-clips-%d", (int)getpid());
	clip_store_t *cs = clip_store_open(clip_dir, 24, 64);
	if (!cs) { printf("clip_store_open failed\n"); fails++; }
	else {
		voice_web_set_clip_store(cs);
		// Empty clip should be unlinked on finish.
		clip_writer_t *empty = clip_begin(cs, "v-00000-empty", "i4f3", "02", "deadbeef00", 1542987500.0, 1, 1798400000000.0);
		clip_finish(empty, NULL);
		// Real 5-frame clip (5 * 160 = 800 samples -> 1600 PCM bytes -> 1644 WAV bytes).
		clip_writer_t *cw = clip_begin(cs, "v-00001-a1b2c3d4e5", "i4f3", "24", "a1b2c3d4e5", 1546840000.0, 2, 1798400001000.0);
		for (int f = 0; f < 5; f++) {
			vocoder_decode(v, good, pcm);
			clip_write_pcm(cw, pcm);
		}
		clip_finish(cw, vw_sched_slot(sched, 0));

		// Path traversal must be rejected.
		char resolved[256];
		if (clip_store_resolve(cs, "../etc/passwd.wav", resolved, sizeof resolved) == 0 ||
		    clip_store_resolve(cs, "bad.txt", resolved, sizeof resolved) == 0 ||
		    clip_store_resolve(cs, "sub/clip.wav", resolved, sizeof resolved) == 0) {
			printf("clip_store_resolve allowed unsafe path\n"); fails++;
		}

		// /api/state must list only the non-empty clip and expose save_enabled/recording.
		if (http_get(port, "/api/state", resp, sizeof resp, &rlen) != 0 ||
		    !strstr(resp, "\"save_enabled\":true") || !strstr(resp, "\"recording\":true") ||
		    strstr(resp, "v-00000-empty") != NULL ||
		    !strstr(resp, "v-00001-a1b2c3d4e5.wav")) {
			printf("/api/state clip listing mismatch: %s\n", resp); fails++;
		}

		// Extract filename from /api/state JSON and fetch full + partial WAV.
		const char *fn = strstr(resp, "\"file\":\"");
		char clip_name[160] = "";
		if (fn) {
			fn += 8;
			const char *fe = strchr(fn, '"');
			if (fe && (size_t)(fe - fn) < sizeof clip_name) {
				memcpy(clip_name, fn, (size_t)(fe - fn));
				clip_name[fe - fn] = 0;
			}
		}
		char url[220];
		snprintf(url, sizeof url, "/api/clip/%s", clip_name);
		if (!clip_name[0] || http_get(port, url, resp, sizeof resp, &rlen) != 0 ||
		    !strstr(resp, "200 OK") || !strstr(resp, "Content-Type: audio/wav") ||
		    !strstr(resp, "Content-Length: 1644") || !strstr(resp, "\r\n\r\nRIFF")) {
			printf("GET %s failed\n", url); fails++;
		}
		if (clip_name[0] && (http_req(port, "GET", url, "Range: bytes=0-43\r\n", resp, sizeof resp, &rlen) != 0 ||
		    !strstr(resp, "206 Partial Content") || !strstr(resp, "Content-Range: bytes 0-43/1644") ||
		    !strstr(resp, "Content-Length: 44"))) {
			printf("Range GET %s failed: %s\n", url, resp); fails++;
		}
		// Pause & resume recording via /api/save.
		if (http_req(port, "POST", "/api/save?on=0", NULL, resp, sizeof resp, &rlen) != 0 ||
		    !strstr(resp, "\"recording\":false") || clip_store_recording(cs) != 0) {
			printf("POST /api/save?on=0 failed: %s\n", resp); fails++;
		}
		if (clip_begin(cs, "v-00002-paused", "i4f3", "24", "a1b2c3d4e5", 1546840000.0, 1, 1798400002000.0) != NULL) {
			printf("clip_begin should return NULL while paused\n"); fails++;
		}
		if (http_req(port, "POST", "/api/save?on=1", NULL, resp, sizeof resp, &rlen) != 0 ||
		    !strstr(resp, "\"recording\":true") || clip_store_recording(cs) != 1) {
			printf("POST /api/save?on=1 failed: %s\n", resp); fails++;
		}

		// Clean up temp clip directory.
		if (clip_name[0]) {
			char fp[512];
			snprintf(fp, sizeof fp, "%s/%s", clip_dir, clip_name); unlink(fp);
			size_t cl = strlen(clip_name);
			if (cl > 4) { snprintf(fp, sizeof fp, "%s/%.*s.json", clip_dir, (int)(cl - 4), clip_name); unlink(fp); }
		}
		rmdir(clip_dir);
		voice_web_set_clip_store(NULL);
		clip_store_close(cs);
	}

	vw_sched_free(sched);
	voice_web_stop();
	vocoder_free(v);
	vocoder_lib_close(lib);
	return fails;
}
