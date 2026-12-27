// Copyright (c) 2026 Mike Brown
// SPDX-License-Identifier: GPL-3.0-or-later
// Stage 1 tests for Aero P-channel C-channel assignment decoding, voice_bus JSON/UDP emission,
// passband gating, and privacy (raw AES must never appear on the voice bus).
#include "../src/aero.c"
#include "../src/voice_bus.h"
#include "../src/sha256.h"
#include "../src/compat.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

static aero_c_assign_t got[16];
static int ngot;

static void on_cassign(const aero_c_assign_t *ca, void *u) {
	(void)u;
	if (ngot < 16) got[ngot++] = *ca;
}

static void make_su(uint8_t su[12], uint8_t type, uint32_t aes, uint8_t ges, uint8_t oct6,
	int ch_rx, int rx_spot, int ch_tx, int tx_spot, int bad_crc) {
	su[0] = type;
	su[1] = (uint8_t)(aes >> 16); su[2] = (uint8_t)(aes >> 8); su[3] = (uint8_t)aes;
	su[4] = ges; su[5] = oct6;
	su[6] = (uint8_t)((rx_spot ? 0x80 : 0) | ((ch_rx >> 8) & 0x7f));
	su[7] = (uint8_t)(ch_rx & 0xff);
	su[8] = (uint8_t)((tx_spot ? 0x80 : 0) | ((ch_tx >> 8) & 0x7f));
	su[9] = (uint8_t)(ch_tx & 0xff);
	uint16_t crc = aero_su_crc(su);
	if (bad_crc) crc ^= 0x00ff;
	su[10] = (uint8_t)(crc & 0xff);
	su[11] = (uint8_t)(crc >> 8);
}

// Encode 6 signal units into an Aero-L 600 bps frame (1200 soft bits: preamble + 16 hdr + 1152 interleaved coded).
static void encode_aerol600_frame(const uint8_t sus[6][12], float out[L_FRAME_BITS]) {
	init_tables();
	uint8_t info[L_CODED / 2] = {0};
	for (int s = 0; s < 6; s++) {
		for (int b = 0; b < 12; b++) {
			for (int k = 0; k < 8; k++) {
				int idx = (s * 12 + b) * 8 + k;
				uint8_t bit = (uint8_t)((sus[s][b] >> k) & 1);
				info[idx] = (uint8_t)(bit ^ PN[idx]);
			}
		}
	}
	uint8_t coded[L_CODED];
	fec_encode(info, L_CODED / 2, 0, coded);
	for (int i = 0; i < PREAMBLE_BITS; i++) out[i] = PRE[i] ? 1.0f : -1.0f;
	for (int i = 0; i < 16; i++) out[PREAMBLE_BITS + i] = -1.0f;
	// Reverse of frame_l() de-interleaver (cols = 6, ROWS = 64, block = 384).
	const int cols = 6, block = cols * ROWS;
	float *d = out + PREAMBLE_BITS + 16;
	for (int b = 0; b < L_CODED; b += block)
		for (int j = 0; j < cols; j++)
			for (int i = 0; i < ROWS; i++)
				d[b + ((i * 27) % ROWS) * cols + j] = coded[b + j * ROWS + i] ? 1.0f : -1.0f;
}

int main(void) {
	int fails = 0;
	if (sock_init()) { printf("sock_init failed\n"); return 1; }

	// 1. End-to-end Aero-L P-channel SU decode (FEC -> de-interleave -> descramble -> CRC -> parser).
	uint8_t sus[6][12];
	make_su(sus[0], 0x31, 0x4B1A92, 0x24, 0x12, 14736, 1, 14736, 1, 0);  // 1546.8400 / 1648.3400 MHz, distress (prio 2)
	make_su(sus[1], 0x32, 0xC051E6, 0x44, 0x04, 14420, 0, 14420, 0, 0);  // 1546.0500 / 1647.5500 MHz, flight safety (prio 2)
	make_su(sus[2], 0x33, 0xA12345, 0xD0, 0x00, 14500, 1, 14500, 0, 0);  // 1546.2500 / 1647.7500 MHz, other safety (prio 1)
	make_su(sus[3], 0x34, 0x00CAFE, 0x90, 0x08, 14800, 1, 14800, 1, 0);  // 1547.0000 / 1648.5000 MHz, non-safety (prio 0)
	make_su(sus[4], 0x34, 0x112233, 0x24, 0x00, 14736, 0, 768,   0, 0);  // invalid uplink 1613.42 MHz -> reject
	make_su(sus[5], 0x20, 0x445566, 0x24, 0x00, 14736, 1, 14736, 1, 0);  // non-assignment opcode 0x20 -> reject

	float frame[L_FRAME_BITS], pad[L_FRAME_BITS];
	encode_aerol600_frame(sus, frame);
	uint8_t zeros[6][12] = {{0}};
	encode_aerol600_frame(zeros, pad);

	aero_t *a = aero_new(600, NULL, NULL, NULL);
	aero_set_c_assign_cb(a, on_cassign);
	aero_feed_bits(a, frame, L_FRAME_BITS);
	aero_feed_bits(a, pad, L_FRAME_BITS);  // Trailing frame allows lookahead window to flush frame 0.

	if (ngot != 4) { printf("expected 4 c-channel assignments, got %d\n", ngot); fails++; }
	if (ngot >= 4) {
		if (got[0].type != 0x31 || got[0].priority != 2 || got[0].aes_id != 0x4B1A92 ||
		    strcmp(got[0].ges, "24") || got[0].octet6 != 0x12 || !got[0].rx_spotbeam || !got[0].tx_spotbeam ||
		    fabs(got[0].rx_freq_hz - 1546840000.0) > 0.5 || fabs(got[0].tx_freq_hz - 1648340000.0) > 0.5) {
			printf("su[0] mismatch: type=%02x prio=%d aes=%06X ges=%s rx=%.1f tx=%.1f\n",
				got[0].type, got[0].priority, got[0].aes_id, got[0].ges, got[0].rx_freq_hz, got[0].tx_freq_hz);
			fails++;
		}
		if (got[1].type != 0x32 || got[1].priority != 2 || got[1].rx_spotbeam || got[1].tx_spotbeam ||
		    fabs(got[1].rx_freq_hz - 1546050000.0) > 0.5) {
			printf("su[1] mismatch\n"); fails++;
		}
		if (got[2].type != 0x33 || got[2].priority != 1 || !got[2].rx_spotbeam || got[2].tx_spotbeam ||
		    fabs(got[2].rx_freq_hz - 1546250000.0) > 0.5) {
			printf("su[2] mismatch\n"); fails++;
		}
		if (got[3].type != 0x34 || got[3].priority != 0 || strcmp(got[3].aes, "00CAFE") ||
		    fabs(got[3].rx_freq_hz - 1547000000.0) > 0.5) {
			printf("su[3] mismatch\n"); fails++;
		}
	}
	aero_free(a);

	// 2. Passband check, JSON wire format, and privacy invariant (no raw AES in payload).
	voice_bus_set_band(1546000000.0, 1000000.0);
	if (!voice_bus_in_passband(1546840000.0)) { printf("expected 1546.84 MHz in passband\n"); fails++; }
	if (voice_bus_in_passband(1548500000.0)) { printf("expected 1548.50 MHz out of passband\n"); fails++; }

	const unsigned char key[16] = "test-voice-key!!";
	unsigned char msg[7] = {'a', 'e', 's', ':', 0x4B, 0x1A, 0x92}, digest[32];
	hmac_sha256(key, sizeof key, msg, sizeof msg, digest);
	char aes_hash[11] = "";
	for (int i = 0; i < 5; i++) snprintf(aes_hash + 2 * i, 3, "%02x", digest[i]);

	ev_c_assign_t ev = {
		.t_ms = 1798378140120.0, .freq_hz = 1546840000.0, .tx_freq_hz = 1648340000.0, .p_freq_hz = 1546005000.0,
		.sat = "i4f3", .p_svc = "aero", .ges_id = "24", .aes_hash = aes_hash,
		.su_type = 0x31, .octet6 = 0x12, .priority = 2, .rx_spotbeam = 1, .tx_spotbeam = 1,
		.in_passband = 1, .p_ch_offset_hz = 4120.5, .p_ch_snr_db = 11.4,
	};
	jbuf_t b = {0};
	voice_bus_format_assign(&b, &ev, 7);
	if (!strstr(b.s, "\"schema\":\"inmarsat.voice.v1\"") ||
	    !strstr(b.s, "\"type\":\"c_channel_assign\"") ||
	    !strstr(b.s, "\"sat\":\"i4f3\"") ||
	    !strstr(b.s, "\"freq_hz\":1546840000") ||
	    !strstr(b.s, "\"p_ch_offset_hz\":4120.5") ||
	    !strstr(b.s, "\"priority\":2") ||
	    !strstr(b.s, "\"in_passband\":true") ||
	    !strstr(b.s, aes_hash)) {
		printf("unexpected voice_bus JSON: %s\n", b.s);
		fails++;
	}
	if (strstr(b.s, "4B1A92") || strstr(b.s, "4b1a92")) {
		printf("PRIVACY FAIL: raw AES leaked into voice_bus JSON: %s\n", b.s);
		fails++;
	}
	jb_free(&b);

	// 3. Loopback UDP delivery and monotonic sequence numbers.
	int rx = socket(AF_INET, SOCK_DGRAM, 0);
	struct sockaddr_in sin = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK), .sin_port = 0};
	socklen_t slen = sizeof sin;
	if (rx < 0 || bind(rx, (struct sockaddr *)&sin, sizeof sin) != 0 ||
	    getsockname(rx, (struct sockaddr *)&sin, &slen) != 0) {
		printf("loopback UDP bind failed\n");
		fails++;
	} else {
		sock_timeouts(rx, 2, 0);
		char dst[64];
		snprintf(dst, sizeof dst, "127.0.0.1:%u", (unsigned)ntohs(sin.sin_port));
		if (voice_bus_open(dst) != 0) { printf("voice_bus_open(%s) failed\n", dst); fails++; }
		else {
			voice_bus_emit_assign(&ev);
			voice_bus_emit_assign(&ev);
			char pkt1[1024] = "", pkt2[1024] = "";
			ssize_t n1 = recv(rx, pkt1, sizeof pkt1 - 1, 0);
			ssize_t n2 = recv(rx, pkt2, sizeof pkt2 - 1, 0);
			if (n1 <= 0 || n2 <= 0 || !strstr(pkt1, "\"seq\":1") || !strstr(pkt2, "\"seq\":2")) {
				printf("UDP recv mismatch: n1=%zd n2=%zd\n", n1, n2);
				fails++;
			}
			voice_bus_close();
		}
		sock_close(rx);
	}
	return fails;
}
