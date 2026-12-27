// Copyright (c) 2026 Mike Brown
// SPDX-License-Identifier: GPL-3.0-or-later
// Control-plane UDP emitter for aero-voice-rx (inmarsat.voice.v1). Opt-in via --voice-udp;
// non-blocking (MSG_DONTWAIT) so a stalled or dead sidecar never delays inmarsat-rx.
#ifndef VOICE_BUS_H
#define VOICE_BUS_H

#include "events.h"
#include "out.h"

// Parse HOST:PORT (or [IPv6]:PORT) and open a non-blocking UDP socket. Returns 0 on success.
int voice_bus_open(const char *host_port);
int voice_bus_enabled(void);
// Record the receiver's tuned band so c_channel_assign events accurately report in_passband.
void voice_bus_set_band(double center_hz, double usable_half_bw);
int voice_bus_in_passband(double freq_hz);
// Format an inmarsat.voice.v1 c_channel_assign JSON record into b.
void voice_bus_format_assign(jbuf_t *b, const ev_c_assign_t *ev, unsigned long seq);
// Emit a c_channel_assign UDP datagram (no-op if --voice-udp is not configured).
void voice_bus_emit_assign(const ev_c_assign_t *ev);
void voice_bus_close(void);

#endif
