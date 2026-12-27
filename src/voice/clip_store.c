// Copyright (c) 2026 Mike Brown
// SPDX-License-Identifier: GPL-3.0-or-later
// Opt-in WAV clip store (8 kHz mono 16-bit PCM) with TTL + quota rotation and JSON sidecars.
#define _GNU_SOURCE
#include "clip_store.h"
#include "../compat.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

struct clip_store {
	pthread_mutex_t lock;
	char dir[512];
	int ttl_hours;
	int max_mb;
	int recording;
};

struct clip_writer {
	clip_store_t *cs;
	int fd;
	char wav_path[700];
	char json_path[700];
	char filename[160];
	char call_id[48], sat[24], ges_id[8], aes_hash[16];
	double freq_hz, start_ms;
	int priority;
	uint32_t samples;
};

static void put_le16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put_le32(uint8_t *p, uint32_t v) {
	p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static void make_wav_header(uint8_t hdr[44], uint32_t num_samples) {
	uint32_t data_bytes = num_samples * 2u;
	uint32_t riff_size = 36u + data_bytes;
	memcpy(hdr + 0, "RIFF", 4);
	put_le32(hdr + 4, riff_size);
	memcpy(hdr + 8, "WAVE", 4);
	memcpy(hdr + 12, "fmt ", 4);
	put_le32(hdr + 16, 16u);
	put_le16(hdr + 20, 1u);                        // PCM
	put_le16(hdr + 22, 1u);                        // mono
	put_le32(hdr + 24, VOICE_PCM_RATE);            // 8000 Hz
	put_le32(hdr + 28, VOICE_PCM_RATE * 2u);       // byte rate
	put_le16(hdr + 32, 2u);                        // block align
	put_le16(hdr + 34, 16u);                       // bits per sample
	memcpy(hdr + 36, "data", 4);
	put_le32(hdr + 40, data_bytes);
}

static void sanitize_token(const char *in, char *out, size_t cap) {
	size_t n = 0;
	for (const char *p = in ? in : ""; *p && n + 1 < cap; p++) {
		char c = *p;
		if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_')
			out[n++] = c;
		else out[n++] = '_';
	}
	if (n == 0 && cap > 1) out[n++] = 'x';
	out[n] = 0;
}

typedef struct { char name[160]; time_t mtime; off_t size; } clip_ent_t;
static int cmp_oldest(const void *a, const void *b) {
	const clip_ent_t *x = a, *y = b;
	if (x->mtime != y->mtime) return x->mtime < y->mtime ? -1 : 1;
	return strcmp(x->name, y->name);
}
static int cmp_newest(const void *a, const void *b) { return -cmp_oldest(a, b); }

static void unlink_pair(const char *dir, const char *wav_name) {
	char p[768];
	snprintf(p, sizeof p, "%s/%s", dir, wav_name);
	unlink(p);
	size_t l = strlen(wav_name);
	if (l > 4 && !strcmp(wav_name + l - 4, ".wav")) {
		snprintf(p, sizeof p, "%s/%.*s.json", dir, (int)(l - 4), wav_name);
		unlink(p);
	}
}

static void prune_locked(clip_store_t *cs) {
	DIR *d = opendir(cs->dir);
	if (!d) return;
	clip_ent_t *ents = NULL;
	size_t n = 0, cap = 0;
	struct dirent *de;
	while ((de = readdir(d))) {
		size_t l = strlen(de->d_name);
		if (l < 5 || strcmp(de->d_name + l - 4, ".wav")) continue;
		char p[768];
		snprintf(p, sizeof p, "%s/%s", cs->dir, de->d_name);
		struct stat st;
		if (stat(p, &st) != 0) continue;
		if (n == cap) { cap = cap ? cap * 2 : 64; ents = realloc(ents, cap * sizeof *ents); }
		snprintf(ents[n].name, sizeof ents[n].name, "%s", de->d_name);
		ents[n].mtime = st.st_mtime;
		ents[n].size = st.st_size;
		n++;
	}
	closedir(d);
	if (!n) { free(ents); return; }
	qsort(ents, n, sizeof *ents, cmp_oldest);

	time_t now = time(NULL);
	time_t cutoff = cs->ttl_hours > 0 ? now - (time_t)cs->ttl_hours * 3600 : 0;
	uint64_t total_bytes = 0;
	for (size_t i = 0; i < n; i++) total_bytes += (uint64_t)ents[i].size;
	uint64_t limit = cs->max_mb > 0 ? (uint64_t)cs->max_mb * 1024ULL * 1024ULL : 0;

	for (size_t i = 0; i < n; i++) {
		int expired = cutoff > 0 && ents[i].mtime < cutoff;
		int over = limit > 0 && total_bytes > limit;
		if (!expired && !over) break;
		unlink_pair(cs->dir, ents[i].name);
		if (total_bytes >= (uint64_t)ents[i].size) total_bytes -= (uint64_t)ents[i].size;
	}
	free(ents);
}

clip_store_t *clip_store_open(const char *dir, int ttl_hours, int max_mb) {
	if (!dir || !*dir) return NULL;
	if (compat_mkdir(dir, 0700) != 0 && errno != EEXIST) {
		fprintf(stderr, "clip-store: cannot create %s: %s\n", dir, strerror(errno));
		return NULL;
	}
	chmod(dir, 0700);
	clip_store_t *cs = calloc(1, sizeof *cs);
	pthread_mutex_init(&cs->lock, NULL);
	snprintf(cs->dir, sizeof cs->dir, "%s", dir);
	cs->ttl_hours = ttl_hours;
	cs->max_mb = max_mb;
	cs->recording = 1;
	pthread_mutex_lock(&cs->lock);
	prune_locked(cs);
	pthread_mutex_unlock(&cs->lock);
	return cs;
}

void clip_store_close(clip_store_t *cs) {
	if (!cs) return;
	pthread_mutex_destroy(&cs->lock);
	free(cs);
}

const char *clip_store_dir(const clip_store_t *cs) { return cs ? cs->dir : ""; }

int clip_store_recording(const clip_store_t *cs) {
	if (!cs) return 0;
	pthread_mutex_lock((pthread_mutex_t *)&cs->lock);
	int r = cs->recording;
	pthread_mutex_unlock((pthread_mutex_t *)&cs->lock);
	return r;
}

void clip_store_set_recording(clip_store_t *cs, int on) {
	if (!cs) return;
	pthread_mutex_lock(&cs->lock);
	cs->recording = on ? 1 : 0;
	pthread_mutex_unlock(&cs->lock);
}

clip_writer_t *clip_begin(clip_store_t *cs, const char *call_id, const char *sat,
	const char *ges_id, const char *aes_hash, double freq_hz, int priority, double start_ms) {
	if (!cs || !clip_store_recording(cs)) return NULL;
	time_t t = (time_t)(start_ms / 1000.0);
	struct tm g; gmtime_r(&t, &g);
	char s_sat[24], s_ah[20], s_cid[48];
	sanitize_token(sat, s_sat, sizeof s_sat);
	sanitize_token(aes_hash, s_ah, sizeof s_ah);
	sanitize_token(call_id, s_cid, sizeof s_cid);

	clip_writer_t *cw = calloc(1, sizeof *cw);
	cw->cs = cs;
	cw->fd = -1;
	cw->freq_hz = freq_hz;
	cw->start_ms = start_ms;
	cw->priority = priority;
	snprintf(cw->call_id, sizeof cw->call_id, "%s", call_id ? call_id : "");
	snprintf(cw->sat, sizeof cw->sat, "%s", sat ? sat : "?");
	snprintf(cw->ges_id, sizeof cw->ges_id, "%s", ges_id ? ges_id : "");
	snprintf(cw->aes_hash, sizeof cw->aes_hash, "%s", aes_hash ? aes_hash : "");

	char stem[148];
	snprintf(stem, sizeof stem, "%04d%02d%02d-%02d%02d%02dZ_%s_%.4fMHz_%s",
		g.tm_year + 1900, g.tm_mon + 1, g.tm_mday, g.tm_hour, g.tm_min, g.tm_sec,
		s_sat, freq_hz / 1e6, s_cid);
	snprintf(cw->filename, sizeof cw->filename, "%s.wav", stem);
	snprintf(cw->wav_path, sizeof cw->wav_path, "%s/%s.wav", cs->dir, stem);
	snprintf(cw->json_path, sizeof cw->json_path, "%s/%s.json", cs->dir, stem);

	cw->fd = open(cw->wav_path, O_WRONLY | O_CREAT | O_TRUNC | O_BINARY, 0600);
	if (cw->fd < 0) { free(cw); return NULL; }
	uint8_t hdr[44];
	make_wav_header(hdr, 0);
	if (write(cw->fd, hdr, sizeof hdr) != (ssize_t)sizeof hdr) {
		close(cw->fd); unlink(cw->wav_path); free(cw); return NULL;
	}
	return cw;
}

void clip_write_pcm(clip_writer_t *cw, const int16_t pcm[VOICE_PCM_SAMPLES]) {
	if (!cw || cw->fd < 0) return;
	// Little-endian PCM write (native on x86/ARM little-endian).
	size_t nbytes = VOICE_PCM_SAMPLES * sizeof(int16_t);
	if (write(cw->fd, pcm, nbytes) == (ssize_t)nbytes) cw->samples += VOICE_PCM_SAMPLES;
}

void clip_finish(clip_writer_t *cw, const vw_slot_t *final_slot) {
	if (!cw) return;
	if (cw->samples == 0) {
		if (cw->fd >= 0) close(cw->fd);
		unlink(cw->wav_path);
		free(cw);
		return;
	}
	uint8_t hdr[44];
	make_wav_header(hdr, cw->samples);
	if (lseek(cw->fd, 0, SEEK_SET) == 0) {
		ssize_t w = write(cw->fd, hdr, sizeof hdr);
		(void)w;
	}
	close(cw->fd);

	// Write JSON metadata sidecar (0600) so the UI lists saved clips even across restarts.
	jbuf_t b = {0};
	double dur = (double)cw->samples / VOICE_PCM_RATE;
	jb_raw(&b, "{");
	jb_key(&b, "file"); jb_str(&b, cw->filename);
	jb_printf(&b, ",\"ts_ms\":%.0f,\"duration_s\":%.2f,\"freq_hz\":%.0f,\"priority\":%d",
		cw->start_ms, dur, cw->freq_hz, cw->priority);
	jb_key(&b, "sat"); jb_str(&b, cw->sat);
	jb_key(&b, "ges_id"); jb_str(&b, cw->ges_id);
	jb_key(&b, "aes_hash"); jb_str(&b, cw->aes_hash);
	jb_key(&b, "call_id"); jb_str(&b, cw->call_id);
	if (final_slot) {
		jb_printf(&b, ",\"c_ch_snr_db\":%.1f,\"ber_est\":%.4f,\"voice_frames\":%lu,\"su_ok\":%lu",
			final_slot->c_ch_snr_db, final_slot->ber_est < 0 ? 0.0 : final_slot->ber_est,
			final_slot->voice_frames, final_slot->su_ok);
		jb_key(&b, "drop_reason");
		if (final_slot->drop_reason[0]) jb_str(&b, final_slot->drop_reason); else jb_raw(&b, "null");
	}
	jb_raw(&b, "}\n");
	int jfd = open(cw->json_path, O_WRONLY | O_CREAT | O_TRUNC | O_BINARY, 0600);
	if (jfd >= 0) { ssize_t w = write(jfd, b.s, b.len); (void)w; close(jfd); }
	jb_free(&b);

	pthread_mutex_lock(&cw->cs->lock);
	prune_locked(cw->cs);
	pthread_mutex_unlock(&cw->cs->lock);
	free(cw);
}

int clip_store_resolve(clip_store_t *cs, const char *filename, char *out_path, size_t cap) {
	if (!cs || !filename || !*filename) return -1;
	size_t l = strlen(filename);
	if (l < 5 || l > 150 || strcmp(filename + l - 4, ".wav")) return -1;
	for (size_t i = 0; i < l; i++) {
		char c = filename[i];
		int ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
		         c == '-' || c == '_' || c == '.';
		if (!ok) return -1;
	}
	if (strstr(filename, "..")) return -1;
	snprintf(out_path, cap, "%s/%s", cs->dir, filename);
	return 0;
}

void clip_store_list_json(clip_store_t *cs, jbuf_t *b, int max_items) {
	jb_raw(b, "[");
	if (!cs) { jb_raw(b, "]"); return; }
	pthread_mutex_lock(&cs->lock);
	DIR *d = opendir(cs->dir);
	if (!d) { pthread_mutex_unlock(&cs->lock); jb_raw(b, "]"); return; }
	clip_ent_t *ents = NULL;
	size_t n = 0, cap = 0;
	struct dirent *de;
	while ((de = readdir(d))) {
		size_t l = strlen(de->d_name);
		if (l < 5 || strcmp(de->d_name + l - 4, ".wav")) continue;
		char p[768];
		snprintf(p, sizeof p, "%s/%s", cs->dir, de->d_name);
		struct stat st;
		if (stat(p, &st) != 0 || st.st_size <= 44) continue;
		if (n == cap) { cap = cap ? cap * 2 : 64; ents = realloc(ents, cap * sizeof *ents); }
		snprintf(ents[n].name, sizeof ents[n].name, "%s", de->d_name);
		ents[n].mtime = st.st_mtime;
		ents[n].size = st.st_size;
		n++;
	}
	closedir(d);
	qsort(ents, n, sizeof *ents, cmp_newest);
	if (max_items > 0 && n > (size_t)max_items) n = (size_t)max_items;

	int first = 1;
	for (size_t i = 0; i < n; i++) {
		size_t l = strlen(ents[i].name);
		char jp[768];
		snprintf(jp, sizeof jp, "%s/%.*s.json", cs->dir, (int)(l - 4), ents[i].name);
		FILE *jf = fopen(jp, "rb");
		if (jf) {
			char buf[2048];
			size_t r = fread(buf, 1, sizeof buf - 1, jf);
			fclose(jf);
			while (r > 0 && (buf[r - 1] == '\n' || buf[r - 1] == '\r' || buf[r - 1] == ' ')) r--;
			buf[r] = 0;
			if (r > 2 && buf[0] == '{' && buf[r - 1] == '}') {
				if (!first) jb_raw(b, ",");
				jb_rawn(b, buf, r);
				first = 0;
				continue;
			}
		}
		// Fallback if no JSON sidecar exists.
		double dur = (double)(ents[i].size - 44) / (VOICE_PCM_RATE * 2.0);
		if (!first) jb_raw(b, ",");
		jb_raw(b, "{");
		jb_key(b, "file"); jb_str(b, ents[i].name);
		jb_printf(b, ",\"ts_ms\":%.0f,\"duration_s\":%.2f}", (double)ents[i].mtime * 1000.0, dur);
		first = 0;
	}
	free(ents);
	pthread_mutex_unlock(&cs->lock);
	jb_raw(b, "]");
}
