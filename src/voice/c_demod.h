// Copyright (c) 2026 Mike Brown
// SPDX-License-Identifier: GPL-3.0-or-later
// Burst-capable 8.4 kbps (4200 baud) Classic Aero C-channel A-QPSK (OQPSK) demodulator.
// Operates on narrowband tap IQ (~24-48 kHz) already mixed near 0 Hz. Holds carrier frequency
// and timing estimates warm across VOX-off pauses so speech bursts re-lock quickly.
#ifndef VOICE_C_DEMOD_H
#define VOICE_C_DEMOD_H

typedef struct {
	int acquired, locked, vox_active;
	double snr_db, offset_hz, baud_hz;
} c_demod_status_t;

typedef struct c_demod c_demod_t;

c_demod_t *c_demod_new(double in_rate_hz);
void c_demod_free(c_demod_t *d);
void c_demod_reset(c_demod_t *d);
// Notify demodulator that downstream superframe sync succeeded (prevents premature unlock reset at low SNR).
void c_demod_notify_sync(c_demod_t *d);
// Process n complex samples (2*n floats); writes interleaved I/Q soft symbols to *symbols, returns symbol count.
int c_demod_process(c_demod_t *d, const float *iq, int n, const float **symbols);
c_demod_status_t c_demod_status(const c_demod_t *d);

#endif
