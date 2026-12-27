// Copyright (c) 2026 Mike Brown
// SPDX-License-Identifier: GPL-3.0-or-later
// Control-plane UDP emitter for aero-voice-rx (inmarsat.voice.v1).
#include "voice_bus.h"
#include "compat.h"
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static int sock_fd = -1;
static struct sockaddr_storage dest_addr;
static socklen_t dest_len;
static unsigned long seq_num;
static double band_center_hz, band_usable_hz;

int voice_bus_open(const char *host_port) {
	if (!host_port || !*host_port) return -1;
	const char *colon = strrchr(host_port, ':');
	if (!colon || colon == host_port || !colon[1]) {
		fprintf(stderr, "--voice-udp wants HOST:PORT, not %s\n", host_port);
		return -1;
	}
	char host[256], port[16];
	const char *h = host_port;
	size_t hl = (size_t)(colon - host_port);
	if (hl >= 2 && h[0] == '[' && h[hl - 1] == ']') { h++; hl -= 2; }
	if (hl == 0 || hl >= sizeof host || strlen(colon + 1) >= sizeof port) {
		fprintf(stderr, "--voice-udp: invalid address %s\n", host_port);
		return -1;
	}
	memcpy(host, h, hl); host[hl] = 0;
	snprintf(port, sizeof port, "%s", colon + 1);

	struct addrinfo hints = {.ai_family = AF_UNSPEC, .ai_socktype = SOCK_DGRAM}, *res = NULL;
	int err = getaddrinfo(host, port, &hints, &res);
	if (err) {
		fprintf(stderr, "--voice-udp %s:%s: %s\n", host, port, gai_strerror(err));
		return -1;
	}
	int fd = socket(res->ai_family, SOCK_DGRAM, 0);
	if (fd < 0) {
		fprintf(stderr, "--voice-udp: socket failed: %s\n", sock_err());
		freeaddrinfo(res);
		return -1;
	}
	sock_nonblock(fd);
	pthread_mutex_lock(&lock);
	if (sock_fd >= 0) sock_close(sock_fd);
	sock_fd = fd;
	memcpy(&dest_addr, res->ai_addr, res->ai_addrlen);
	dest_len = res->ai_addrlen;
	pthread_mutex_unlock(&lock);
	freeaddrinfo(res);
	return 0;
}

int voice_bus_enabled(void) {
	pthread_mutex_lock(&lock);
	int on = sock_fd >= 0;
	pthread_mutex_unlock(&lock);
	return on;
}

void voice_bus_set_band(double center_hz, double usable_half_bw) {
	pthread_mutex_lock(&lock);
	band_center_hz = center_hz;
	band_usable_hz = usable_half_bw;
	pthread_mutex_unlock(&lock);
}

int voice_bus_in_passband(double freq_hz) {
	pthread_mutex_lock(&lock);
	double c = band_center_hz, u = band_usable_hz;
	pthread_mutex_unlock(&lock);
	return u > 0 && fabs(freq_hz - c) <= u;
}

void voice_bus_format_assign(jbuf_t *b, const ev_c_assign_t *ev, unsigned long seq) {
	jb_raw(b, "{\"schema\":\"inmarsat.voice.v1\"");
	jb_key(b, "type"); jb_str(b, "c_channel_assign");
	jb_printf(b, ",\"ts_ms\":%.0f,\"seq\":%lu", ev->t_ms, seq);
	jb_key(b, "sat"); jb_str(b, ev->sat);
	jb_key(b, "ges_id"); jb_str(b, ev->ges_id);
	jb_key(b, "aes_hash"); jb_str(b, ev->aes_hash);
	jb_printf(b, ",\"freq_hz\":%.0f,\"tx_freq_hz\":%.0f,\"p_ch_offset_hz\":%.1f",
		ev->freq_hz, ev->tx_freq_hz, ev->p_ch_offset_hz);
	jb_raw(b, ",\"channel_rate_bps\":8400,\"modulation\":\"aqpsk\",\"codec\":\"ambe_4800\"");
	jb_printf(b, ",\"su_type\":\"0x%02x\",\"octet6\":\"0x%02x\"", ev->su_type, ev->octet6);
	jb_printf(b, ",\"rx_spotbeam\":%s,\"tx_spotbeam\":%s",
		ev->rx_spotbeam ? "true" : "false", ev->tx_spotbeam ? "true" : "false");
	jb_printf(b, ",\"priority\":%d,\"acq_ttl_ms\":12000,\"p_ch_snr_db\":%.1f,\"in_passband\":%s}",
		ev->priority, ev->p_ch_snr_db, ev->in_passband ? "true" : "false");
}

void voice_bus_emit_assign(const ev_c_assign_t *ev) {
	pthread_mutex_lock(&lock);
	if (sock_fd < 0) { pthread_mutex_unlock(&lock); return; }
	unsigned long seq = ++seq_num;
	jbuf_t b = {0};
	voice_bus_format_assign(&b, ev, seq);
	sendto(sock_fd, b.s, b.len, MSG_DONTWAIT, (struct sockaddr *)&dest_addr, dest_len);
	pthread_mutex_unlock(&lock);
	jb_free(&b);
}

void voice_bus_close(void) {
	pthread_mutex_lock(&lock);
	if (sock_fd >= 0) { sock_close(sock_fd); sock_fd = -1; }
	pthread_mutex_unlock(&lock);
}
