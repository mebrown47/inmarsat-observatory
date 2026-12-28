// Copyright (c) 2026 Mike Brown
// SPDX-License-Identifier: GPL-3.0-or-later
// Burst-capable 4200 baud (8400 bps) OQPSK demodulator for Classic Aero C-channels.
#include "c_demod.h"
#include "../dsp.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define C_BAUD 4200.0
#define C_SEARCH_HZ 1500.0
#define C_ACQ_SECONDS 0.35
#define C_ACQ_FFT 2048
#define C_ACQ_PEAK_RATIO 3.6
#define C_LOCK_SUSTAIN 120
#define C_LOCK_HOLDOFF 160
#define C_COH_ALPHA 0.005
#define C_COH_THRESH 0.22
#define C_VOX_ON_RATIO 1.85
#define C_VOX_OFF_SIG_FRAC 0.42
#define C_VOX_OFF_NOISE_RATIO 1.35
#define C_VOX_OFF_HOLDOFF 40

typedef struct { double alpha, beta; } c_gains_t;
static c_gains_t c_loop_gains(double bn) {
	const double zeta = 0.707, theta = bn / (zeta + 0.25 / zeta), d = 1 + 2 * zeta * theta + theta * theta;
	return (c_gains_t){4 * zeta * theta / d, 4 * theta * theta / d};
}

struct c_demod {
	double rate, sps;
	fir_t *channel;
	c_gains_t carrier_acq, carrier_track, timing;
	double phase, freq;
	int acquired, vox_active, have_noise, frame_synced, ever_locked;
	double env_pwr, sig_pwr, noise_pwr;
	float *acq; size_t acqcap; int acqlen;
	float *buf; size_t bufcap; int buflen;
	double t, omega, prev_re, prev_im, level, evm;
	double coh_re, coh_im, coh_mag;
	long symbol_count, burst_syms, vox_off_syms, coherent_run, unlocked_symbols;
	float *out; size_t outcap;
};

void c_demod_reset(c_demod_t *d) {
	d->phase = 0; d->freq = 0; d->acquired = 0; d->vox_active = 0;
	d->have_noise = 0; d->frame_synced = 0; d->ever_locked = 0;
	d->env_pwr = 0; d->sig_pwr = 0; d->noise_pwr = 0;
	d->acqlen = 0; d->buflen = 0;
	d->t = 2.0 * d->sps + 2.0; d->omega = d->sps;
	d->prev_re = d->prev_im = 0; d->level = 1; d->evm = 1;
	d->coh_re = d->coh_im = 0; d->coh_mag = 1e-9;
	d->symbol_count = 0; d->burst_syms = 0; d->vox_off_syms = 0;
	d->coherent_run = 0; d->unlocked_symbols = 0;
}

void c_demod_notify_sync(c_demod_t *d) {
	if (!d) return;
	d->frame_synced = 1;
	d->ever_locked = 1;
	d->unlocked_symbols = 0;
}

c_demod_t *c_demod_new(double in_rate_hz) {
	c_demod_t *d = calloc(1, sizeof *d);
	d->rate = in_rate_hz;
	d->sps = in_rate_hz / C_BAUD;
	int n;
	// Classic Aero 8.4 kbps C-channel OQPSK uses alpha = 0.6 (JAERO oqpskdemodulator.cpp),
	// keeping the matched filter inside +-3.36 kHz to reject adjacent 5.0 kHz-spaced C-channels.
	float *h = dsp_rrc(0.6, d->sps, 10, &n);
	d->channel = fir_new(h, n);
	// Fast pull-in during burst acquisition, then narrow OQPSK tracking (0.0035) for low-SNR stability.
	d->carrier_acq = c_loop_gains(0.015);
	d->carrier_track = c_loop_gains(0.0035);
	d->timing = c_loop_gains(0.006);
	c_demod_reset(d);
	return d;
}

void c_demod_free(c_demod_t *d) {
	if (!d) return;
	fir_free(d->channel);
	free(d->acq); free(d->buf); free(d->out); free(d);
}

static void acquire(c_demod_t *d, const float *iq, int n) {
	d->acq = dsp_reserve(d->acq, &d->acqcap, (size_t)2 * (d->acqlen + n), sizeof(float));
	memcpy(d->acq + 2 * d->acqlen, iq, (size_t)2 * n * sizeof(float));
	d->acqlen += n;
	const int N = C_ACQ_FFT;
	const int need = (int)fmax(d->rate * C_ACQ_SECONDS, N);
	if (d->acqlen < need) return;

	// Pre-filter acquisition buffer (~+-3.8 kHz) so strong adjacent C-channels at +-5 kHz cannot
	// dominate the x^4 coarse carrier line.
	int ntaps = 0;
	float *lph = dsp_lowpass(3800.0, d->rate, 1800.0, 129, &ntaps);
	fir_t *lp = fir_new(lph, ntaps);
	float *pw = malloc((size_t)2 * d->acqlen * sizeof(float));
	for (int i = 0; i < d->acqlen; i++) {
		float fr = 0.0f, fi = 0.0f;
		fir_push(lp, d->acq[2 * i], d->acq[2 * i + 1], &fr, &fi);
		double r0 = fr, i0 = fi;
		// x^4 for QPSK/OQPSK carrier line at 4 * offset.
		double r2 = r0 * r0 - i0 * i0, i2 = 2 * r0 * i0;
		double re = r2 * r2 - i2 * i2, im = 2 * r2 * i2;
		double m = hypot(re, im); if (m == 0) m = 1;
		pw[2 * i] = (float)(re / m); pw[2 * i + 1] = (float)(im / m);
	}
	fir_free(lp);
	double *power = calloc(N, sizeof *power), *seg = malloc(N * sizeof *seg);
	for (int start = 0; start + N <= d->acqlen; start += N / 2) {
		dsp_power_spectrum(pw + 2 * start, N, seg);
		for (int i = 0; i < N; i++) power[i] += seg[i];
	}
	int span = (int)floor(C_SEARCH_HZ * 4.0 / d->rate * N);
	if (span > N / 2 - 1) span = N / 2 - 1;
	int best = N / 2;
	double psum = 0.0;
	int pcnt = 0;
	for (int i = N / 2 - span; i <= N / 2 + span; i++) {
		psum += power[i];
		pcnt++;
		if (power[i] > power[best]) best = i;
	}
	double pmean = pcnt > 0 ? psum / pcnt : 1e-12;
	double peak_ratio = power[best] / fmax(pmean, 1e-12);
	free(pw); free(power); free(seg);

	// During silent VOX lead-in (pure noise), avoid locking onto a random frequency bin;
	// slide the acquisition buffer forward so real carrier key-up acquires immediately.
	if (peak_ratio < C_ACQ_PEAK_RATIO) {
		int keep = need / 2;
		if (keep < d->acqlen) {
			memmove(d->acq, d->acq + 2 * (d->acqlen - keep), (size_t)2 * keep * sizeof(float));
			d->acqlen = keep;
		}
		return;
	}

	double offset = (double)(best - N / 2) / N * d->rate / 4.0;
	d->freq = 2 * M_PI * offset / d->rate;
	d->acquired = 1;
	d->vox_active = 1;
}

// 4-point Catmull-Rom cubic interpolation at fractional sample index t (component k in {0, 1}).
static inline double interp_cubic(const float *buf, int buflen, double t, int k) {
	int idx = (int)floor(t);
	double mu = t - idx;
	if (idx < 1 || idx + 2 >= buflen) {
		if (idx < 0) idx = 0;
		if (idx + 1 >= buflen) return buf[2 * (buflen - 1) + k];
		return buf[2 * idx + k] + (buf[2 * (idx + 1) + k] - buf[2 * idx + k]) * mu;
	}
	double y0 = buf[2 * (idx - 1) + k];
	double y1 = buf[2 * idx + k];
	double y2 = buf[2 * (idx + 1) + k];
	double y3 = buf[2 * (idx + 2) + k];
	double a0 = -0.5 * y0 + 1.5 * y1 - 1.5 * y2 + 0.5 * y3;
	double a1 = y0 - 2.5 * y1 + 2.0 * y2 - 0.5 * y3;
	double a2 = -0.5 * y0 + 0.5 * y2;
	return ((a0 * mu + a1) * mu + a2) * mu + y1;
}

static void step_symbol(c_demod_t *d, float *out) {
	double lag = d->omega / 2.0;
	double y_re = interp_cubic(d->buf, d->buflen, d->t - lag, 0);
	double y_im = interp_cubic(d->buf, d->buflen, d->t, 1);
	double mid = d->t - d->omega / 2.0;
	double m_re = interp_cubic(d->buf, d->buflen, mid - lag, 0);
	double m_im = interp_cubic(d->buf, d->buflen, mid, 1);

	double pwr = y_re * y_re + y_im * y_im;
	if (d->env_pwr == 0.0) {
		d->env_pwr = pwr;
		d->sig_pwr = pwr;
		d->noise_pwr = pwr * 0.20;
	} else if (d->vox_active) {
		d->env_pwr += 0.04 * (pwr - d->env_pwr);
		if (d->env_pwr > 0.65 * d->sig_pwr) d->sig_pwr += 0.005 * (d->env_pwr - d->sig_pwr);
		// Never creep noise_pwr upward during active speech; only allow downward refinement.
		if (pwr < d->noise_pwr) d->noise_pwr += 0.002 * (pwr - d->noise_pwr);
		if (d->burst_syms > C_LOCK_HOLDOFF) {
			int drop_sig = d->env_pwr < C_VOX_OFF_SIG_FRAC * d->sig_pwr;
			int drop_noise = d->have_noise && d->env_pwr <= C_VOX_OFF_NOISE_RATIO * d->noise_pwr;
			if (drop_sig || drop_noise) {
				d->vox_active = 0;
				d->frame_synced = 0;
				d->vox_off_syms = 0;
				d->noise_pwr = d->env_pwr;
				d->have_noise = 1;
			}
		}
	} else {
		d->env_pwr += 0.06 * (pwr - d->env_pwr);
		d->noise_pwr += (d->vox_off_syms < C_VOX_OFF_HOLDOFF ? 0.05 : 0.005) * (pwr - d->noise_pwr);
		d->have_noise = 1;
		d->vox_off_syms++;
		if (d->noise_pwr < 1e-12) d->noise_pwr = 1e-12;
		if (d->vox_off_syms >= C_VOX_OFF_HOLDOFF && d->env_pwr >= C_VOX_ON_RATIO * d->noise_pwr) {
			d->vox_active = 1;
			d->sig_pwr = d->env_pwr;
			d->burst_syms = 0;
			d->unlocked_symbols = 0;
		}
	}
	if (d->noise_pwr < 1e-12) d->noise_pwr = 1e-12;
	if (d->sig_pwr < 1e-12) d->sig_pwr = 1e-12;

	double te = (d->prev_re - y_re) * m_re + (d->prev_im - y_im) * m_im;
	d->prev_re = y_re; d->prev_im = y_im;

	double mag = hypot(y_re, y_im);
	if (d->vox_active) d->level += 0.02 * (mag - d->level);
	double g = 1.0 / fmax(d->level, 1e-9), s_re = y_re * g, s_im = y_im * g;
	out[0] = (float)s_re; out[1] = (float)s_im;

	if (d->vox_active) {
		double terr = fmax(-1, fmin(1, te * g * g));
		d->omega = fmin(d->sps * 1.01, fmax(d->sps * 0.99, d->omega + d->timing.beta * terr * d->sps));
		d->t += d->omega + d->timing.alpha * terr * d->sps;
		double d_re = s_re >= 0 ? M_SQRT1_2 : -M_SQRT1_2;
		double d_im = s_im >= 0 ? M_SQRT1_2 : -M_SQRT1_2;
		double cerr = fmax(-1, fmin(1, s_im * d_re - s_re * d_im));
		c_gains_t cg = d->burst_syms >= C_LOCK_HOLDOFF ? d->carrier_track : d->carrier_acq;
		d->phase += cg.alpha * cerr;
		d->freq += cg.beta * cerr / d->sps;
		double e_re = s_re - d_re, e_im = s_im - d_im;
		d->evm += 0.01 * ((e_re * e_re + e_im * e_im) - d->evm);
		// Unit-phasor 4th-power coherence prevents noise amplitude outliers from dominating |s|^4 at low SNR.
		double sm = hypot(s_re, s_im);
		double u_re = sm > 1e-9 ? s_re / sm : 0.0, u_im = sm > 1e-9 ? s_im / sm : 0.0;
		double r2 = u_re * u_re - u_im * u_im, i2 = 2.0 * u_re * u_im;
		double p_re = r2 * r2 - i2 * i2, p_im = 2.0 * r2 * i2;
		d->coh_re += C_COH_ALPHA * (p_re - d->coh_re);
		d->coh_im += C_COH_ALPHA * (p_im - d->coh_im);
		d->coh_mag += C_COH_ALPHA * (1.0 - d->coh_mag);
		d->symbol_count++;
		d->burst_syms++;
		int coh = hypot(d->coh_re, d->coh_im) >= C_COH_THRESH * d->coh_mag;
		d->coherent_run = coh && d->burst_syms >= C_LOCK_HOLDOFF ? d->coherent_run + 1 : 0;
	} else {
		// VOX pause: freeze carrier frequency and symbol timing rate warm for instant burst re-lock.
		d->t += d->omega;
		d->coherent_run = 0;
	}
}

int c_demod_process(c_demod_t *d, const float *iq, int n, const float **symbols) {
	*symbols = d->out;
	if (n <= 0) return 0;
	const float *x = iq;
	int m = n, count = 0;
	if (!d->acquired) {
		acquire(d, x, m);
		if (!d->acquired) return 0;
		x = d->acq; m = d->acqlen; d->acqlen = 0;
	}
	d->buf = dsp_reserve(d->buf, &d->bufcap, (size_t)2 * (d->buflen + m), sizeof(float));
	d->out = dsp_reserve(d->out, &d->outcap, (size_t)2 * (m / (d->sps * 0.98) + 4), sizeof(float));
	if (d->t < 1.5 * d->omega + 2.0) d->t = 1.5 * d->omega + 2.0;
	for (int i = 0; i < m; i++) {
		double c = cos(d->phase), s = sin(d->phase), re = x[2 * i], im = x[2 * i + 1];
		d->phase += d->freq;
		if (d->phase > M_PI) d->phase -= 2 * M_PI; else if (d->phase < -M_PI) d->phase += 2 * M_PI;
		fir_push(d->channel, (float)(re * c + im * s), (float)(im * c - re * s),
			&d->buf[2 * d->buflen], &d->buf[2 * d->buflen + 1]);
		d->buflen++;
		while (d->t + 2.0 < d->buflen) {
			d->out = dsp_reserve(d->out, &d->outcap, (size_t)2 * count + 2, sizeof(float));
			step_symbol(d, d->out + 2 * count++);
		}
	}
	int keep = (int)floor(d->t - 1.5 * d->omega - 3.0);
	if (keep < 0) keep = 0;
	if (keep > d->buflen) keep = d->buflen;
	memmove(d->buf, d->buf + 2 * keep, (size_t)2 * (d->buflen - keep) * sizeof(float));
	d->buflen -= keep; d->t -= keep;
	*symbols = d->out;
	// Only re-search if carrier is active yet fails to achieve coherent or superframe lock for 2.5 s.
	c_demod_status_t st = c_demod_status(d);
	if (st.locked) d->ever_locked = 1;
	if (st.locked || d->frame_synced || !d->vox_active) d->unlocked_symbols = 0;
	else d->unlocked_symbols += count;
	long reset_lim = d->ever_locked ? (long)(2.5 * C_BAUD) : (long)(1.8 * C_BAUD);
	if (d->unlocked_symbols > reset_lim) c_demod_reset(d);
	return count;
}

c_demod_status_t c_demod_status(const c_demod_t *d) {
	return (c_demod_status_t){
		.acquired = d->acquired,
		.locked = d->acquired && d->vox_active && (d->coherent_run >= C_LOCK_SUSTAIN || d->frame_synced),
		.vox_active = d->vox_active,
		.snr_db = 10.0 * log10(1.0 / fmax(d->evm, 1e-6)),
		.offset_hz = d->freq * d->rate / (2 * M_PI),
		.baud_hz = C_BAUD * d->sps / d->omega,
	};
}
