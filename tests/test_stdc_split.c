// SPDX-License-Identifier: GPL-3.0-or-later
// A safety broadcast whose second part is split across two frames (0xBD + 0xBE) must come out whole,
// and a split packet that lost its continuation must not be joined to the next one's.
#include "../src/stdc.c"

static char got[2048]; static int emitted;
static void on_egc(const stdc_egc_t *e, void *u) { (void)u; snprintf(got, sizeof got, "%s", e->text); emitted++; }

static void seal(uint8_t *f, int len) { f[len - 2] = f[len - 1] = 0; int c = checksum(f, len); f[len - 2] = c >> 8; f[len - 1] = c & 0xff; }

// An EGC part (0xB1 or 0xB2) of service 0x31 (4 address bytes); returns its length.
static int part(uint8_t *f, int desc, int id, int no, int more, char fill, int n) {
	int len = 12 + n + 2;
	memset(f, 0, len);
	f[0] = desc; f[1] = len - 2; f[2] = 0x31; f[3] = more ? 0x81 : 0x01; f[4] = id >> 8; f[5] = id & 0xff; f[6] = no;
	memset(f + 12, fill, n);
	seal(f, len);
	return len;
}
static void frame(stdc_t *s, int d, const uint8_t *body, int n, double now) {
	uint8_t f[FRAME_BYTES] = {0};
	if (d) { f[0] = d; f[1] = n + 2; memcpy(f + 2, body, n); seal(f, n + 4); } else memcpy(f, body, n);
	s->now = now; parse(s, f, FRAME_BYTES);
}

int main(void) {
	uint8_t a[300], b[300], c[300]; int fails = 0;
	stdc_t *s = stdc_new(on_egc, NULL, NULL);
	int na = part(a, 0xb1, 7, 1, 1, 'A', 16), nb = part(b, 0xb2, 7, 1, 0, 'B', 240);
	frame(s, 0, a, na, 0);
	frame(s, 0xbd, b, 60, 0);
	frame(s, 0xbe, b + 60, nb - 2 - 60, 8640);  // The inner checksum is never sent.
	char want[300]; memset(want, 'A', 16); memset(want + 16, 'B', 240); want[256] = 0;
	if (emitted != 1 || strcmp(got, want)) { printf("split packet: emitted %d, %zu characters\n", emitted, strlen(got)); fails++; }
	// Start of one packet, a lost frame, then the end of another.
	int nc = part(c, 0xb2, 8, 1, 0, 'C', 240);
	frame(s, 0xbd, c, 60, 20000);
	frame(s, 0xbe, b + 60, nb - 2 - 60, 20000 + 3 * 8640);
	if (emitted != 1) { printf("pieces of two packets were joined\n"); fails++; }
	(void)nc; stdc_free(s);
	return fails;
}
