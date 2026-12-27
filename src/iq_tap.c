// Copyright (c) 2026 Mike Brown
// SPDX-License-Identifier: GPL-3.0-or-later
// Lock-free narrowband IQ tap over mmap'd shared memory.
#include "iq_tap.h"
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifndef _WIN32
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#define CONSUMER_DEAD_MS 5000ULL

typedef struct {
	uint32_t gen;
	uint32_t count;
	double t_ms;
	int16_t iq[IQ_TAP_MAX_SAMPLES * 2];
} tap_block_t;

typedef struct {
	// Consumer -> Producer
	_Atomic uint32_t req_gen;
	_Atomic uint32_t req_active;
	double req_freq_hz;
	_Atomic uint64_t consumer_alive_ms;
	// Producer -> Consumer
	_Atomic uint32_t ack_gen;
	double tap_rate_hz;
	double tap_freq_hz;
	_Atomic uint32_t write_idx;
	_Atomic uint32_t read_idx;
	_Atomic uint64_t dropped_blocks;
	tap_block_t ring[IQ_TAP_RING_BLOCKS];
} tap_slot_t;

typedef struct {
	uint32_t magic;
	uint32_t version;
	uint32_t max_slots;
	uint32_t reserved;
	double center_hz;
	double rate_hz;
	double usable_hz;
	_Atomic uint64_t producer_alive_ms;
	tap_slot_t slots[IQ_TAP_MAX_SLOTS];
} tap_shm_t;

struct iq_tap_producer {
	int fd;
	tap_shm_t *shm;
	char path[512];
	uint32_t last_gen[IQ_TAP_MAX_SLOTS];
	int active[IQ_TAP_MAX_SLOTS];
};

struct iq_tap_consumer {
	int fd;
	tap_shm_t *shm;
};

static uint64_t mono_ms(void) {
#ifdef CLOCK_MONOTONIC
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
#else
	return (uint64_t)time(NULL) * 1000ULL;
#endif
}

#ifdef _WIN32
// Windows stubs (sidecar SHM tap is Linux-only for now).
iq_tap_producer_t *iq_tap_producer_open(const char *path, double c, double r, double u) { (void)path; (void)c; (void)r; (void)u; return NULL; }
void iq_tap_producer_close(iq_tap_producer_t *p) { (void)p; }
int iq_tap_producer_poll(iq_tap_producer_t *p, int s, double *f, uint32_t *g, int *ch) { (void)p; (void)s; (void)f; (void)g; (void)ch; return 0; }
void iq_tap_producer_ack(iq_tap_producer_t *p, int s, uint32_t g, double r, double f) { (void)p; (void)s; (void)g; (void)r; (void)f; }
void iq_tap_producer_push(iq_tap_producer_t *p, int s, uint32_t g, double t, const float *iq, int n) { (void)p; (void)s; (void)g; (void)t; (void)iq; (void)n; }
void iq_tap_producer_heartbeat(iq_tap_producer_t *p) { (void)p; }
iq_tap_consumer_t *iq_tap_consumer_open(const char *path) { (void)path; return NULL; }
void iq_tap_consumer_close(iq_tap_consumer_t *c) { (void)c; }
int iq_tap_consumer_producer_alive(const iq_tap_consumer_t *c) { (void)c; return 0; }
int iq_tap_consumer_band(const iq_tap_consumer_t *c, double *ch, double *rh, double *uh) { (void)c; (void)ch; (void)rh; (void)uh; return 0; }
uint32_t iq_tap_consumer_request(iq_tap_consumer_t *c, int s, double f) { (void)c; (void)s; (void)f; return 0; }
void iq_tap_consumer_touch(iq_tap_consumer_t *c, int s) { (void)c; (void)s; }
int iq_tap_consumer_ready(const iq_tap_consumer_t *c, int s, uint32_t g, double *r) { (void)c; (void)s; (void)g; (void)r; return 0; }
int iq_tap_consumer_pop(iq_tap_consumer_t *c, int s, uint32_t g, double *t, float *o) { (void)c; (void)s; (void)g; (void)t; (void)o; return 0; }
uint64_t iq_tap_consumer_dropped(const iq_tap_consumer_t *c, int s) { (void)c; (void)s; return 0; }
#else

iq_tap_producer_t *iq_tap_producer_open(const char *path, double center_hz, double rate_hz, double usable_hz) {
	int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
	if (fd < 0) { perror("iq_tap_producer_open"); return NULL; }
	if (ftruncate(fd, (off_t)sizeof(tap_shm_t)) != 0) { perror("iq_tap ftruncate"); close(fd); return NULL; }
	void *mem = mmap(NULL, sizeof(tap_shm_t), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (mem == MAP_FAILED) { perror("iq_tap mmap"); close(fd); return NULL; }
	tap_shm_t *shm = mem;
	memset(shm, 0, sizeof *shm);
	shm->magic = IQ_TAP_MAGIC;
	shm->version = IQ_TAP_VERSION;
	shm->max_slots = IQ_TAP_MAX_SLOTS;
	shm->center_hz = center_hz;
	shm->rate_hz = rate_hz;
	shm->usable_hz = usable_hz;
	atomic_store_explicit(&shm->producer_alive_ms, mono_ms(), memory_order_release);

	iq_tap_producer_t *p = calloc(1, sizeof *p);
	p->fd = fd; p->shm = shm;
	snprintf(p->path, sizeof p->path, "%s", path);
	return p;
}

void iq_tap_producer_close(iq_tap_producer_t *p) {
	if (!p) return;
	if (p->shm) {
		atomic_store_explicit(&p->shm->producer_alive_ms, 0, memory_order_release);
		munmap(p->shm, sizeof(tap_shm_t));
	}
	if (p->fd >= 0) close(p->fd);
	if (p->path[0]) unlink(p->path);
	free(p);
}

void iq_tap_producer_heartbeat(iq_tap_producer_t *p) {
	if (!p || !p->shm) return;
	atomic_store_explicit(&p->shm->producer_alive_ms, mono_ms(), memory_order_release);
}

int iq_tap_producer_poll(iq_tap_producer_t *p, int slot, double *req_freq_hz, uint32_t *req_gen, int *changed) {
	*changed = 0;
	if (!p || slot < 0 || slot >= IQ_TAP_MAX_SLOTS) return 0;
	tap_slot_t *s = &p->shm->slots[slot];
	uint32_t gen = atomic_load_explicit(&s->req_gen, memory_order_acquire);
	uint32_t want = atomic_load_explicit(&s->req_active, memory_order_acquire);
	uint64_t alive = atomic_load_explicit(&s->consumer_alive_ms, memory_order_acquire);
	uint64_t now = mono_ms();
	// Reclaim the slot's DSP front end if the consumer was SIGKILLed or stalled.
	if (want && alive > 0 && now > alive && now - alive > CONSUMER_DEAD_MS) want = 0;
	double f = want ? s->req_freq_hz : 0.0;
	if (f <= 0.0) want = 0;
	if ((int)want != p->active[slot] || (want && gen != p->last_gen[slot])) {
		*changed = 1;
		p->active[slot] = (int)want;
		p->last_gen[slot] = gen;
		if (!want) atomic_store_explicit(&s->ack_gen, gen, memory_order_release);
	}
	*req_freq_hz = f;
	*req_gen = gen;
	return p->active[slot];
}

void iq_tap_producer_ack(iq_tap_producer_t *p, int slot, uint32_t gen, double tap_rate_hz, double tap_freq_hz) {
	if (!p || slot < 0 || slot >= IQ_TAP_MAX_SLOTS) return;
	tap_slot_t *s = &p->shm->slots[slot];
	s->tap_rate_hz = tap_rate_hz;
	s->tap_freq_hz = tap_freq_hz;
	atomic_store_explicit(&s->ack_gen, gen, memory_order_release);
}

static inline int16_t float_to_i16(float v) {
	float x = v * 32767.0f;
	if (x > 32767.0f) return 32767;
	if (x < -32767.0f) return -32767;
	return (int16_t)lrintf(x);
}

void iq_tap_producer_push(iq_tap_producer_t *p, int slot, uint32_t gen, double t_ms, const float *iq, int n) {
	if (!p || slot < 0 || slot >= IQ_TAP_MAX_SLOTS || n <= 0) return;
	tap_slot_t *s = &p->shm->slots[slot];
	double rate = s->tap_rate_hz > 0 ? s->tap_rate_hz : IQ_TAP_TARGET_RATE;
	int off = 0;
	while (off < n) {
		int chunk = n - off > IQ_TAP_MAX_SAMPLES ? IQ_TAP_MAX_SAMPLES : n - off;
		uint32_t w = atomic_load_explicit(&s->write_idx, memory_order_relaxed);
		uint32_t r = atomic_load_explicit(&s->read_idx, memory_order_acquire);
		if (w - r >= IQ_TAP_RING_BLOCKS) {
			atomic_fetch_add_explicit(&s->dropped_blocks, 1, memory_order_relaxed);
			return;
		}
		tap_block_t *blk = &s->ring[w % IQ_TAP_RING_BLOCKS];
		blk->gen = gen;
		blk->count = (uint32_t)chunk;
		blk->t_ms = t_ms + (double)off / rate * 1000.0;
		const float *src = iq + 2 * off;
		for (int i = 0; i < 2 * chunk; i++) blk->iq[i] = float_to_i16(src[i]);
		atomic_store_explicit(&s->write_idx, w + 1, memory_order_release);
		off += chunk;
	}
}

iq_tap_consumer_t *iq_tap_consumer_open(const char *path) {
	int fd = open(path, O_RDWR);
	if (fd < 0) return NULL;
	struct stat st;
	if (fstat(fd, &st) != 0 || (size_t)st.st_size < sizeof(tap_shm_t)) { close(fd); return NULL; }
	void *mem = mmap(NULL, sizeof(tap_shm_t), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (mem == MAP_FAILED) { close(fd); return NULL; }
	tap_shm_t *shm = mem;
	if (shm->magic != IQ_TAP_MAGIC || shm->version != IQ_TAP_VERSION) {
		munmap(mem, sizeof(tap_shm_t)); close(fd); return NULL;
	}
	iq_tap_consumer_t *c = calloc(1, sizeof *c);
	c->fd = fd; c->shm = shm;
	return c;
}

void iq_tap_consumer_close(iq_tap_consumer_t *c) {
	if (!c) return;
	if (c->shm) munmap(c->shm, sizeof(tap_shm_t));
	if (c->fd >= 0) close(c->fd);
	free(c);
}

int iq_tap_consumer_producer_alive(const iq_tap_consumer_t *c) {
	if (!c || !c->shm) return 0;
	uint64_t alive = atomic_load_explicit(&c->shm->producer_alive_ms, memory_order_acquire);
	if (alive == 0) return 0;
	uint64_t now = mono_ms();
	return !(now > alive && now - alive > CONSUMER_DEAD_MS);
}

int iq_tap_consumer_band(const iq_tap_consumer_t *c, double *center_hz, double *rate_hz, double *usable_hz) {
	if (!c || !c->shm) return 0;
	if (center_hz) *center_hz = c->shm->center_hz;
	if (rate_hz) *rate_hz = c->shm->rate_hz;
	if (usable_hz) *usable_hz = c->shm->usable_hz;
	return 1;
}

uint32_t iq_tap_consumer_request(iq_tap_consumer_t *c, int slot, double freq_hz) {
	if (!c || !c->shm || slot < 0 || slot >= IQ_TAP_MAX_SLOTS) return 0;
	tap_slot_t *s = &c->shm->slots[slot];
	uint32_t gen = atomic_load_explicit(&s->req_gen, memory_order_relaxed) + 1;
	if (gen == 0) gen = 1;
	s->req_freq_hz = freq_hz > 0.0 ? freq_hz : 0.0;
	atomic_store_explicit(&s->consumer_alive_ms, mono_ms(), memory_order_relaxed);
	atomic_store_explicit(&s->req_active, freq_hz > 0.0 ? 1u : 0u, memory_order_release);
	atomic_store_explicit(&s->req_gen, gen, memory_order_release);
	return gen;
}

void iq_tap_consumer_touch(iq_tap_consumer_t *c, int slot) {
	if (!c || !c->shm || slot < 0 || slot >= IQ_TAP_MAX_SLOTS) return;
	atomic_store_explicit(&c->shm->slots[slot].consumer_alive_ms, mono_ms(), memory_order_release);
}

int iq_tap_consumer_ready(const iq_tap_consumer_t *c, int slot, uint32_t gen, double *tap_rate_hz) {
	if (!c || !c->shm || slot < 0 || slot >= IQ_TAP_MAX_SLOTS) return 0;
	const tap_slot_t *s = &c->shm->slots[slot];
	if (atomic_load_explicit(&s->ack_gen, memory_order_acquire) != gen) return 0;
	if (tap_rate_hz) *tap_rate_hz = s->tap_rate_hz;
	return s->tap_rate_hz > 0.0;
}

int iq_tap_consumer_pop(iq_tap_consumer_t *c, int slot, uint32_t want_gen, double *t_ms, float *out_cf32) {
	if (!c || !c->shm || slot < 0 || slot >= IQ_TAP_MAX_SLOTS) return 0;
	tap_slot_t *s = &c->shm->slots[slot];
	for (;;) {
		uint32_t r = atomic_load_explicit(&s->read_idx, memory_order_relaxed);
		uint32_t w = atomic_load_explicit(&s->write_idx, memory_order_acquire);
		if (r == w) return 0;
		const tap_block_t *blk = &s->ring[r % IQ_TAP_RING_BLOCKS];
		uint32_t bgen = blk->gen;
		uint32_t cnt = blk->count;
		if (bgen != want_gen || cnt == 0 || cnt > IQ_TAP_MAX_SAMPLES) {
			atomic_store_explicit(&s->read_idx, r + 1, memory_order_release);
			continue;
		}
		if (t_ms) *t_ms = blk->t_ms;
		const float inv = 1.0f / 32767.0f;
		for (uint32_t i = 0; i < 2 * cnt; i++) out_cf32[i] = blk->iq[i] * inv;
		atomic_store_explicit(&s->read_idx, r + 1, memory_order_release);
		return (int)cnt;
	}
}

uint64_t iq_tap_consumer_dropped(const iq_tap_consumer_t *c, int slot) {
	if (!c || !c->shm || slot < 0 || slot >= IQ_TAP_MAX_SLOTS) return 0;
	return atomic_load_explicit(&c->shm->slots[slot].dropped_blocks, memory_order_relaxed);
}
#endif
