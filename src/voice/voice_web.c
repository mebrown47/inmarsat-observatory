// Copyright (c) 2026 Mike Brown
// SPDX-License-Identifier: GPL-3.0-or-later
// Loopback-only (127.0.0.1) live voice monitor for aero-voice-rx.
#define _GNU_SOURCE
#include "voice_web.h"
#include "../compat.h"
#include "../out.h"
#include <ctype.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#define PCM_RING_FRAMES 200   // 4.0 seconds at 20 ms/frame per worker (ephemeral RAM only)
#define EVENT_HIST 64

extern const char VOICE_PAGE[];

typedef struct {
	int16_t ring[PCM_RING_FRAMES][VOICE_PCM_SAMPLES];
	uint64_t seq;   // total frames pushed
} pcm_buf_t;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static int running, listen_fd = -1, bound_port, n_workers_g, tap_ok_g;
static char vocoder_name_g[64], tap_path_g[256];
static vw_slot_t snap_slots[IQ_TAP_MAX_SLOTS];
static pcm_buf_t pcm_bufs[IQ_TAP_MAX_SLOTS];
static char *ev_ring[EVENT_HIST];
static int ev_pos, ev_count;
static clip_store_t *clip_store_g;
static pthread_t web_tid;

int voice_web_port(void) { return bound_port; }

void voice_web_set_tap_ok(int ok) {
	pthread_mutex_lock(&lock);
	tap_ok_g = ok;
	pthread_mutex_unlock(&lock);
}

void voice_web_set_clip_store(clip_store_t *cs) {
	pthread_mutex_lock(&lock);
	clip_store_g = cs;
	pthread_mutex_unlock(&lock);
}

void voice_web_update_workers(const vw_sched_t *sched) {
	if (!sched) return;
	pthread_mutex_lock(&lock);
	int n = vw_sched_n_workers(sched);
	if (n > IQ_TAP_MAX_SLOTS) n = IQ_TAP_MAX_SLOTS;
	n_workers_g = n;
	for (int i = 0; i < n; i++) snap_slots[i] = *vw_sched_slot(sched, i);
	pthread_mutex_unlock(&lock);
}

void voice_web_add_event(const char *json_line) {
	if (!json_line || !*json_line) return;
	pthread_mutex_lock(&lock);
	free(ev_ring[ev_pos]);
	ev_ring[ev_pos] = strdup(json_line);
	ev_pos = (ev_pos + 1) % EVENT_HIST;
	if (ev_count < EVENT_HIST) ev_count++;
	pthread_mutex_unlock(&lock);
}

void voice_web_push_pcm(int slot, const int16_t pcm[VOICE_PCM_SAMPLES]) {
	if (slot < 0 || slot >= IQ_TAP_MAX_SLOTS) return;
	pthread_mutex_lock(&lock);
	pcm_buf_t *pb = &pcm_bufs[slot];
	memcpy(pb->ring[pb->seq % PCM_RING_FRAMES], pcm, VOICE_PCM_SAMPLES * sizeof(int16_t));
	pb->seq++;
	pthread_mutex_unlock(&lock);
}

static void build_state_json(jbuf_t *b) {
	struct timeval tv; gettimeofday(&tv, NULL);
	pthread_mutex_lock(&lock);
	clip_store_t *cs = clip_store_g;
	jb_printf(b, "{\"now\":%.0f,\"pcm_rate\":%d,\"tap_ok\":%s,\"save_enabled\":%s,\"recording\":%s",
		tv.tv_sec * 1000.0 + tv.tv_usec / 1000.0, VOICE_PCM_RATE, tap_ok_g ? "true" : "false",
		cs ? "true" : "false", (cs && clip_store_recording(cs)) ? "true" : "false");
	jb_key(b, "save_dir"); jb_str(b, cs ? clip_store_dir(cs) : "");
	jb_key(b, "vocoder"); jb_str(b, vocoder_name_g);
	jb_key(b, "tap"); jb_str(b, tap_path_g);
	jb_key(b, "workers"); jb_raw(b, "[");
	for (int i = 0; i < n_workers_g; i++) {
		const vw_slot_t *w = &snap_slots[i];
		char wid[16]; snprintf(wid, sizeof wid, "vw-%d", i);
		jb_raw(b, i ? ",{" : "{");
		jb_key(b, "id"); jb_str(b, wid);
		jb_printf(b, ",\"slot\":%d", i);
		jb_key(b, "state"); jb_str(b, vw_state_name(w->state));
		jb_key(b, "call_id"); jb_str(b, w->call_id);
		jb_key(b, "sat"); jb_str(b, w->sat);
		jb_key(b, "ges_id"); jb_str(b, w->ges_id);
		jb_key(b, "aes_hash"); jb_str(b, w->aes_hash);
		jb_printf(b, ",\"freq_hz\":%.0f,\"priority\":%d,\"c_ch_snr_db\":%.1f,\"ber_est\":%.4f",
			w->freq_hz, w->priority, w->c_ch_snr_db, w->ber_est < 0 ? 0.0 : w->ber_est);
		jb_printf(b, ",\"vox_active\":%s,\"voice_frames\":%lu,\"concealed_frames\":%lu,\"su_ok\":%lu,\"pcm_seq\":%llu}",
			w->vox_active ? "true" : "false", w->voice_frames, w->concealed_frames, w->su_ok,
			(unsigned long long)pcm_bufs[i].seq);
	}
	jb_raw(b, "]");
	jb_key(b, "events"); jb_raw(b, "[");
	int first = 1;
	for (int k = 0; k < ev_count; k++) {
		int idx = (ev_pos - 1 - k + EVENT_HIST) % EVENT_HIST;
		if (!ev_ring[idx]) continue;
		if (!first) jb_raw(b, ",");
		jb_raw(b, ev_ring[idx]);
		first = 0;
	}
	jb_raw(b, "]");
	pthread_mutex_unlock(&lock);
	jb_key(b, "clips");
	clip_store_list_json(cs, b, 64);
	jb_raw(b, "}");
}

static void send_all(int fd, const void *buf, size_t len) {
	const char *p = buf;
	for (size_t off = 0; off < len;) {
		ssize_t w = send(fd, p + off, len - off, MSG_NOSIGNAL);
		if (w <= 0) break;
		off += (size_t)w;
	}
}

static void handle_audio(int fd, const char *query) {
	int slot = 0;
	unsigned long long after = 0;
	if (query) {
		const char *ps = strstr(query, "slot=");
		if (ps) slot = atoi(ps + 5);
		const char *pa = strstr(query, "after=");
		if (pa) after = strtoull(pa + 6, NULL, 10);
	}
	if (slot < 0 || slot >= IQ_TAP_MAX_SLOTS) {
		const char *r = "HTTP/1.1 400 Bad Request\r\nContent-Length: 8\r\nConnection: close\r\n\r\nbad slot";
		send_all(fd, r, strlen(r));
		return;
	}
	int16_t out[PCM_RING_FRAMES * VOICE_PCM_SAMPLES];
	size_t nframes = 0;
	uint64_t next_seq = 0;
	pthread_mutex_lock(&lock);
	pcm_buf_t *pb = &pcm_bufs[slot];
	next_seq = pb->seq;
	uint64_t start = after;
	if (start == 0 && next_seq > 10) start = next_seq - 10;
	if (next_seq > start) {
		if (next_seq - start > PCM_RING_FRAMES) start = next_seq - PCM_RING_FRAMES;
		nframes = (size_t)(next_seq - start);
		for (size_t k = 0; k < nframes; k++) {
			memcpy(out + k * VOICE_PCM_SAMPLES, pb->ring[(start + k) % PCM_RING_FRAMES],
				VOICE_PCM_SAMPLES * sizeof(int16_t));
		}
	}
	pthread_mutex_unlock(&lock);

	char hdr[256];
	if (nframes == 0) {
		int h = snprintf(hdr, sizeof hdr,
			"HTTP/1.1 204 No Content\r\nX-Next-Seq: %llu\r\nX-Sample-Rate: %d\r\n"
			"Cache-Control: no-store\r\nConnection: close\r\n\r\n",
			(unsigned long long)next_seq, VOICE_PCM_RATE);
		send_all(fd, hdr, (size_t)h);
		return;
	}
	size_t nbytes = nframes * VOICE_PCM_SAMPLES * sizeof(int16_t);
	int h = snprintf(hdr, sizeof hdr,
		"HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nContent-Length: %zu\r\n"
		"X-Next-Seq: %llu\r\nX-Sample-Rate: %d\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n",
		nbytes, (unsigned long long)next_seq, VOICE_PCM_RATE);
	send_all(fd, hdr, (size_t)h);
	send_all(fd, out, nbytes);
}

static const char *find_header_ci(const char *req, const char *name) {
	size_t nlen = strlen(name);
	const char *p = strchr(req, '\n');
	while (p) {
		p++;
		if (*p == '\r' || *p == '\n' || !*p) break;
		size_t i = 0;
		while (i < nlen && tolower((unsigned char)p[i]) == tolower((unsigned char)name[i])) i++;
		if (i == nlen && p[i] == ':') {
			p += i + 1;
			while (*p == ' ' || *p == '\t') p++;
			return p;
		}
		p = strchr(p, '\n');
	}
	return NULL;
}

static void handle_save_toggle(int fd, const char *query) {
	pthread_mutex_lock(&lock);
	clip_store_t *cs = clip_store_g;
	pthread_mutex_unlock(&lock);
	if (!cs) {
		const char *b = "{\"save_enabled\":false,\"recording\":false}";
		char hdr[256];
		int h = snprintf(hdr, sizeof hdr,
			"HTTP/1.1 404 Not Found\r\nContent-Type: application/json\r\nContent-Length: %zu\r\n"
			"Cache-Control: no-store\r\nConnection: close\r\n\r\n", strlen(b));
		send_all(fd, hdr, (size_t)h);
		send_all(fd, b, strlen(b));
		return;
	}
	if (query) {
		const char *po = strstr(query, "on=");
		if (po) clip_store_set_recording(cs, atoi(po + 3) != 0);
	}
	char body[128];
	int bl = snprintf(body, sizeof body, "{\"save_enabled\":true,\"recording\":%s}",
		clip_store_recording(cs) ? "true" : "false");
	char hdr[256];
	int h = snprintf(hdr, sizeof hdr,
		"HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: %d\r\n"
		"Cache-Control: no-store\r\nConnection: close\r\n\r\n", bl);
	send_all(fd, hdr, (size_t)h);
	send_all(fd, body, (size_t)bl);
}

static void handle_clip(int fd, const char *method, const char *filename, const char *query, const char *req) {
	pthread_mutex_lock(&lock);
	clip_store_t *cs = clip_store_g;
	pthread_mutex_unlock(&lock);
	char full[768];
	if (!cs || clip_store_resolve(cs, filename, full, sizeof full) != 0) {
		const char *r = "HTTP/1.1 404 Not Found\r\nContent-Length: 9\r\nConnection: close\r\n\r\nnot found";
		send_all(fd, r, strlen(r));
		return;
	}
	int cfd = open(full, O_RDONLY | O_BINARY);
	struct stat st;
	if (cfd < 0 || fstat(cfd, &st) != 0 || st.st_size <= 0) {
		if (cfd >= 0) close(cfd);
		const char *r = "HTTP/1.1 404 Not Found\r\nContent-Length: 9\r\nConnection: close\r\n\r\nnot found";
		send_all(fd, r, strlen(r));
		return;
	}
	uint64_t total = (uint64_t)st.st_size;
	uint64_t start = 0, end = total - 1;
	int partial = 0;
	const char *rng = find_header_ci(req, "Range");
	if (rng && !strncmp(rng, "bytes=", 6)) {
		const char *p = rng + 6;
		char *dash = NULL;
		if (*p == '-') {
			uint64_t suffix = strtoull(p + 1, NULL, 10);
			if (suffix > 0) {
				start = suffix >= total ? 0 : total - suffix;
				end = total - 1;
				partial = 1;
			}
		} else {
			start = strtoull(p, &dash, 10);
			if (dash && *dash == '-') {
				if (isdigit((unsigned char)dash[1])) end = strtoull(dash + 1, NULL, 10);
				else end = total - 1;
				if (start >= total || end < start) {
					close(cfd);
					char hdr[256];
					int h = snprintf(hdr, sizeof hdr,
						"HTTP/1.1 416 Range Not Satisfiable\r\nContent-Range: bytes */%llu\r\n"
						"Content-Length: 0\r\nConnection: close\r\n\r\n", (unsigned long long)total);
					send_all(fd, hdr, (size_t)h);
					return;
				}
				if (end >= total) end = total - 1;
				partial = 1;
			}
		}
	}
	uint64_t len = end - start + 1;
	int dl = query && strstr(query, "download=1") != NULL;
	char hdr[512];
	int h;
	if (partial) {
		h = snprintf(hdr, sizeof hdr,
			"HTTP/1.1 206 Partial Content\r\nContent-Type: audio/wav\r\nAccept-Ranges: bytes\r\n"
			"Content-Range: bytes %llu-%llu/%llu\r\nContent-Length: %llu\r\n"
			"Content-Disposition: %s; filename=\"%s\"\r\nCache-Control: private, max-age=3600\r\n"
			"Connection: close\r\n\r\n",
			(unsigned long long)start, (unsigned long long)end, (unsigned long long)total,
			(unsigned long long)len, dl ? "attachment" : "inline", filename);
	} else {
		h = snprintf(hdr, sizeof hdr,
			"HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nAccept-Ranges: bytes\r\n"
			"Content-Length: %llu\r\nContent-Disposition: %s; filename=\"%s\"\r\n"
			"Cache-Control: private, max-age=3600\r\nConnection: close\r\n\r\n",
			(unsigned long long)len, dl ? "attachment" : "inline", filename);
	}
	send_all(fd, hdr, (size_t)h);
	if (!strcmp(method, "GET")) {
		if (start > 0) (void)lseek(cfd, (off_t)start, SEEK_SET);
		char buf[16384];
		uint64_t rem = len;
		while (rem > 0) {
			size_t chunk = rem > sizeof buf ? sizeof buf : (size_t)rem;
			ssize_t r = read(cfd, buf, chunk);
			if (r <= 0) break;
			send_all(fd, buf, (size_t)r);
			rem -= (uint64_t)r;
		}
	}
	close(cfd);
}

static void handle_client(int fd) {
	char req[2048]; size_t n = 0;
	while (n < sizeof req - 1) {
		ssize_t r = recv(fd, req + n, sizeof req - 1 - n, 0);
		if (r <= 0) break;
		n += (size_t)r; req[n] = 0;
		if (strstr(req, "\r\n\r\n") || strstr(req, "\n\n")) break;
	}
	req[n] = 0;
	char method[8] = "", path[256] = "";
	if (sscanf(req, "%7s %255s", method, path) != 2) return;
	char *query = strchr(path, '?');
	if (query) *query++ = 0;

	if (!strcmp(path, "/api/save") && (!strcmp(method, "POST") || !strcmp(method, "GET"))) {
		handle_save_toggle(fd, query);
		return;
	}
	if (strcmp(method, "GET") && strcmp(method, "HEAD")) {
		const char *r = "HTTP/1.1 405 Method Not Allowed\r\nContent-Length: 8\r\nConnection: close\r\n\r\nGET only";
		send_all(fd, r, strlen(r));
		return;
	}
	if (!strcmp(path, "/api/audio")) { handle_audio(fd, query); return; }
	if (!strncmp(path, "/api/clip/", 10)) { handle_clip(fd, method, path + 10, query, req); return; }

	jbuf_t body = {0};
	const char *ctype = "text/plain", *status = "200 OK";
	if (!strcmp(path, "/")) { jb_raw(&body, VOICE_PAGE); ctype = "text/html; charset=utf-8"; }
	else if (!strcmp(path, "/api/state")) { build_state_json(&body); ctype = "application/json"; }
	else if (!strcmp(path, "/healthz")) { jb_raw(&body, "ok"); }
	else { status = "404 Not Found"; jb_raw(&body, "not found"); }

	char hdr[256];
	int h = snprintf(hdr, sizeof hdr,
		"HTTP/1.1 %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n",
		status, ctype, body.len);
	send_all(fd, hdr, (size_t)h);
	if (!strcmp(method, "GET")) send_all(fd, body.s, body.len);
	jb_free(&body);
}

static void *serve_loop(void *arg) {
	(void)arg;
	while (running) {
		fd_set rf; FD_ZERO(&rf); FD_SET(listen_fd, &rf);
		struct timeval tv = {.tv_sec = 0, .tv_usec = 250000};
		if (select(listen_fd + 1, &rf, NULL, NULL, &tv) <= 0) continue;
		int fd = accept(listen_fd, NULL, NULL);
		if (fd < 0) continue;
		sock_timeouts(fd, 2, 2);
		handle_client(fd);
		sock_close(fd);
	}
	return NULL;
}

int voice_web_start(int port, int n_workers, const char *vocoder_name, const char *tap_path) {
	if (port < 0) return 0;
	listen_fd = socket(AF_INET, SOCK_STREAM, 0);
	if (listen_fd < 0) { fprintf(stderr, "voice-web: socket: %s\n", sock_err()); return -1; }
	sock_reuse(listen_fd);
	struct sockaddr_in addr = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK), .sin_port = htons((uint16_t)port)};
	socklen_t alen = sizeof addr;
	if (bind(listen_fd, (struct sockaddr *)&addr, sizeof addr) < 0 ||
	    listen(listen_fd, 8) < 0 ||
	    getsockname(listen_fd, (struct sockaddr *)&addr, &alen) < 0) {
		fprintf(stderr, "voice-web: cannot listen on 127.0.0.1:%d: %s\n", port, sock_err());
		sock_close(listen_fd); listen_fd = -1;
		return -1;
	}
	bound_port = ntohs(addr.sin_port);
	n_workers_g = n_workers > IQ_TAP_MAX_SLOTS ? IQ_TAP_MAX_SLOTS : n_workers;
	snprintf(vocoder_name_g, sizeof vocoder_name_g, "%s", vocoder_name ? vocoder_name : "none (metadata-only)");
	snprintf(tap_path_g, sizeof tap_path_g, "%s", tap_path ? tap_path : "");
	memset(snap_slots, 0, sizeof snap_slots);
	memset(pcm_bufs, 0, sizeof pcm_bufs);
	running = 1;
	pthread_create(&web_tid, NULL, serve_loop, NULL);
	fprintf(stderr, "aero-voice-rx: local monitor on http://127.0.0.1:%d/ (loopback only)\n", bound_port);
	return 0;
}

void voice_web_stop(void) {
	if (!running) return;
	running = 0;
	pthread_join(web_tid, NULL);
	if (listen_fd >= 0) { sock_close(listen_fd); listen_fd = -1; }
	pthread_mutex_lock(&lock);
	for (int i = 0; i < EVENT_HIST; i++) { free(ev_ring[i]); ev_ring[i] = NULL; }
	ev_pos = ev_count = 0;
	pthread_mutex_unlock(&lock);
}
