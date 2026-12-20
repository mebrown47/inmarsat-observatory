# Inmarsat Observatory

Receive and decode what Inmarsat satellites send down on L-band (1.5 GHz), with a small antenna and
an SDR:

- **Aero**: ACARS to and from aircraft over the oceans and remote areas, with CPDLC (pilot–controller
  messages) and ADS-C (position reports) decoded. Aero-H+ (10.5 kbit/s) and Aero-L (600/1200 bit/s).
- **STD-C**: maritime safety broadcasts (SafetyNET navigation and weather warnings, FleetNET), plus
  ship-traffic signalling, recorded as metadata only (see [STD-C ship traffic](#std-c-ship-traffic)).

It runs as a service with a **live page** (what the receiver hears now) and an **Observatory**
(history: traffic, aircraft, channel health). The decoder, `inmarsat-rx`, also works on its own:
JSON records to stdout or UDP, from an SDR, a network source or a recording.

**Status: pre-release.** It runs at several stations in North America and Europe; expect rough edges,
and please report them ([Getting help](#getting-help)).

## Getting started

### What you need

- **An L-band antenna with an LNA.** A small active patch (for example the RTL-SDR Blog L-band patch)
  is enough: stations decode at 8–17 dB SNR with one. It must see the satellite: outdoors or behind
  plain glass works; roof tiles, insulation and coated (low-E) glass cost a lot.
- **Power for the LNA.** Most active patches take it up the coax from the SDR's bias-tee (`-b`).
  Never switch a bias-tee on into an antenna that is a DC short.
- **An SDR.** How wide it tunes decides what one receiver can cover:

| SDR | Rate | Covers on one satellite |
|---|---|---|
| RTL-SDR (via `rtl_tcp`) | up to 2.4 MS/s | STD-C signalling channel, **or** the land earth station channels, **or** Aero |
| Airspy Mini | 3 or 6 MS/s | Aero, or STD-C (not both: on Alphasat they are 8 MHz apart) |
| Airspy R2 | 2.5 or 10 MS/s | at 10 MS/s: everything (STD-C signalling and LES channels, and Aero) |
| HackRF | up to 20 MS/s | as the R2 (supported, but not yet tried on a live Inmarsat signal) |

  Two cheaper receivers (say one for STD-C, one for Aero) do the same job as one wide one.
- **A Linux computer** (Debian or Ubuntu; ARM boards are untested), or **Windows 10/11** for the
  decoder and live page alone. What we have measured:

| Setup | Computer | Load |
|---|---|---|
| 3 MS/s, Aero only (6 carriers) | 2011 laptop, i5-2520M (2 cores) | ~1.7 of 4 threads |
| 2.5 MS/s, STD-C only | Intel N100 (4 cores) | ~0.2 of a core |
| 10 MS/s, everything, `--scan` (25 channels) | i5-10500T (6 cores) | ~3 cores |
| 10 MS/s, everything, `--scan` | Intel N100 | **too much**: samples dropped |

  At 10 MS/s an Airspy also needs ~40 MB/s over USB, which some machines' USB controllers do not
  deliver. The receiver warns about this within 40 seconds (see [Checking it works](#checking-it-works)).

### Which satellite

Point the antenna at one of these (the plans the decoder knows; `inmarsat-rx --plans`):

| Plan | Satellite | Covers | Example look angle (azimuth, elevation) |
|---|---|---|---|
| `alphasat` | Alphasat, 25°E | Europe, Africa, Middle East | London 149°, 27°; Dublin 143°, 23°; Madrid 140°, 35° |
| `i4f3` | Inmarsat-4 F3, 98°W | Americas | New York 214°, 37°; Denver 169°, 43°; Atlanta 204°, 48° |
| `i3f5` | Inmarsat-3 F5, 54°W | Atlantic | Lisbon 238°, 26°; Rio 334°, 61° |

Any satellite look-angle calculator gives yours. Aim the **face** of the patch at the satellite: for
26° of elevation it stands nearly upright, tilted back about 26°, not lying flat. The plans list only
the carriers we know; `--scan` finds the rest.

### Install (Linux)

```bash
git clone https://github.com/mebrown47/inmarsat-observatory.git
cd inmarsat-observatory && ./install.sh
```

It installs the packages, builds, runs the tests, and asks for the source, satellite, gain, bias-tee,
scanning, UDP feeds and a station name. It then starts the receiver and the Observatory as services:
the live page on `http://HOST:8892/`, the Observatory on `:8893`. Settings are in
`/etc/inmarsat-observatory.conf` (the `RX_ARGS` line); after editing, `sudo systemctl restart
inmarsat-rx`. `./install.sh --update` updates.

- **Airspy or HackRF**: plugged in on USB. With more than one Airspy (say another for Iridium), name
  this one by serial: `-i airspy:SERIAL` (`grep -h "AIRSPY SN" /sys/bus/usb/devices/*/serial`).
- **RTL-SDR**: run `rtl_tcp -a 127.0.0.1` beside the dongle (`sudo apt install rtl-sdr`) and give the
  source `rtl_tcp:127.0.0.1:1234`. `-b` reaches the dongle's bias-tee only through an `rtl_tcp` that
  supports it (RTL-SDR Blog's does).
- One SDR serves one program at a time.

Settings lines for common setups (put your station name in; `-b` only if your LNA takes power from
the SDR):

```bash
# Airspy R2, Alphasat, everything: STD-C signalling and LES channels, and Aero
RX_ARGS="-i airspy -s 10000000 -F 1541.6 --plan alphasat -g 18 -b --scan --station NAME"
# Airspy Mini or R2, Alphasat, Aero only
RX_ARGS="-i airspy -s 3000000 -F 1545.5 --plan alphasat -g 18 -b --scan --station NAME"
# STD-C signalling channel only (safety broadcasts); for an RTL-SDR, -i rtl_tcp:127.0.0.1:1234
RX_ARGS="-i airspy --plan alphasat -g 18 -b --scan --station NAME"
```

SDR clocks are rarely exact (one Airspy Mini here reads 6 kHz high at 1.5 GHz), so keep `--scan` on:
it finds carriers wherever they appear.

### Windows

Download the zip from [Releases](https://github.com/mebrown47/inmarsat-observatory/releases), unzip
it, and read `README-Windows.txt`. It is one `inmarsat-rx.exe` with the live page, `rtl_tcp` for an
RTL-SDR, and a one-click STD-C script. Airspy and HackRF over USB, CPDLC/ADS-C decoding and the
Observatory are not in the Windows build yet (an Airspy works through SpyServer).

### Checking it works

On the live page, each channel should show **in sync**, an SNR of roughly 8 dB or more, and low BER.
STD-C safety broadcasts arrive a few times an hour; Aero traffic within minutes. Then, after half an
hour:

```bash
journalctl -u inmarsat-rx | grep -E "WARNING|Dropped|No samples"
```

Nothing printed is good. **WARNING … delivers … MS/s** means the USB cannot keep up at that rate (try
another port or controller, or a lower rate); **Dropped** means the computer cannot (fewer channels,
a lower rate, or a faster machine); **No samples** means the SDR was unplugged or taken by something
else.

### Getting help

[Open an issue](https://github.com/mebrown47/inmarsat-observatory/issues/new/choose). The form asks for
the version (`cat /opt/inmarsat-observatory/VERSION`, or `VERSION.txt` on Windows), your SDR,
antenna and computer, the `RX_ARGS` line, the start of `journalctl -u inmarsat-rx`, and a screenshot
of the live page.

## Building by hand

```bash
sudo apt install build-essential cmake pkg-config libairspy-dev libhackrf-dev
# libacars-2 (optional, for CPDLC/ADS-C): https://github.com/szpajder/libacars
cmake -S . -B build && cmake --build build -j
```

libacars, libairspy and libhackrf are each optional; CMake reports what it found. Without
libacars, ACARS text still decodes but CPDLC/ADS-C payloads are not expanded. RTL-SDR is reached
through `rtl_tcp` (start `rtl_tcp -a 127.0.0.1` next to the dongle).

### Windows (MSYS2, MinGW-w64)

Recordings, `rtl_tcp` and SpyServer sources, stdout, UDP, the archive and both web pages work
natively; Airspy and HackRF over USB do not yet. In an MSYS2 **UCRT64** shell (not the MSYS one,
whose compiler builds against its POSIX emulation DLL instead; CMake warns if so):

```bash
pacman -S --needed git diffutils mingw-w64-ucrt-x86_64-{gcc,cmake,ninja,pkgconf,python}
cmake -S . -B build -G Ninja && cmake --build build
tests/run_tests.sh build
```

The `.exe` is linked statically (`-DSTATIC=OFF` to change that), so it runs on any 64-bit Windows
10 or 11 without MSYS2. `packaging/package-windows.sh` builds the zip to hand out: the `.exe`, the
test recording as a sample, `README-Windows.txt` (how to run it there), LICENSE and NOTICE. The mobile-number key lives in
`%APPDATA%\inmarsat-rx\mobile.key`, in your own profile; Windows has no file modes, so the STD-C
message folder (`--stdc-content`) should also be inside your profile, where other users cannot
read it.

## Run

```bash
# Aero-L and Aero-H+ on Inmarsat I-4 F3 (98°W) from an Airspy R2 with an LNA on the coax
inmarsat-rx -i airspy -b -c 1545.1697:aerol600 -c 1545.0745:aerol1200 -c 1546.005:aero -c 1546.020:aero

# STD-C from Alphasat over a SpyServer node
inmarsat-rx -i spyserver:HOST:PORT -c 1537.1000:stdc

# A recording (SigMF metadata supplies rate, centre and format)
inmarsat-rx -i capture.sigmf-meta -c 1545.1697:aerol600

# A raw capture: the extension gives the format, a name like this the rate and centre;
# --start sets the time of its first sample (otherwise records are timed from now)
inmarsat-rx -i i4f3-1546.04M-2.5Msps.ci16 --plan i4f3 --start 2026-10-04T23:38:16

# Feed collectors over UDP (up to 8: comma-separated or -u again), nothing on stdout
inmarsat-rx -i airspy -b -c 1545.1697:aerol600 -u 127.0.0.1:5555,collector.example:5555 --station-id XX-INMR -q
```

A UDP destination whose name does not resolve yet, at boot say, is tried again every 10 s; the
others are fed meanwhile. The feed carries ACARS and EGC records (and Aero user data and bulletins
when asked for), never STD-C ship signalling or message content.

Channel types:

| Type | Signal | Width | Tune within |
|---|---|---|---|
| `aero` | Aero-H+ P-channel, 10.5 kbit/s OQPSK | ~10 kHz | ±2.5 kHz |
| `aerol1200` | Aero-L P-channel, 1200 bit/s MSK | ~1.8 kHz | ±1.2 kHz |
| `aerol600` | Aero-L P-channel, 600 bit/s MSK | ~0.9 kHz | ±1.2 kHz |
| `stdc` | STD-C NCS TDM, 1200 Bd BPSK | ~2.5 kHz | ±2.5 kHz |

Aero-L carriers often sit 5 kHz apart, so their carrier search is narrower. For live sources the
program picks the centre (midway between the channels, kept off every carrier) and the lowest
sample rate that covers them; `-F` and `-s` override. `inmarsat-rx -h` lists every option.

Status per channel goes to stderr every 30 s of samples (`--stats`): lock, carrier offset, SNR,
frames, channel BER, signal units or packets, messages.

## Dashboard

Like iridium-observatory and vdl2-observatory, inmarsat-rx comes with two pages:

| Port | What | Shows |
|---|---|---|
| 8892 | **Live** (`inmarsat-rx --web 8892`) | what the receiver hears now: every channel by satellite and service (sync, SNR, BER, units OK), ACARS with CPDLC/ADS-C decoded, aircraft, ground stations, STD-C EGC |
| 8893 | **Observatory** (`observatory/server.py`) | history from the archive: Overview (traffic by service, channel health per satellite, ground stations, busiest aircraft, channels `--scan` added), Aviation (per-aircraft history, CPDLC and ADS-C logs), Maritime (EGC by priority, STD-C ship traffic as metadata) |
| 8894 | **STD-C messages**, opt-in (`--stdc-content DIR`) | messages to individual ships, on 127.0.0.1 only: see [STD-C ship traffic](#std-c-ship-traffic) |

Every record carries a satellite and a service (Aero-H+, Aero-L 600/1200, STD-C), and both pages
filter by either. The Observatory reads a database that `observatory/rollup.py` folds from the
archive (`--archive DIR`), once a minute under systemd.

```bash
./install.sh          # packages, build, tests, then the three services; asks a few questions
```

It asks for the source (`airspy`, `hackrf`, `rtl_tcp:HOST:PORT`, `spyserver:HOST:PORT`), the
satellite plans, gain, bias-tee, whether to scan for more carriers, UDP feeds and a station name,
and writes them to `/etc/inmarsat-observatory.conf`. `./install.sh --update`, `--reconfigure`,
`--uninstall` and `--dry-run` work as vdl2-observatory's do. One SDR serves one program: on a box
where iridium-sniffer already has the Airspy, give inmarsat-rx its own SDR.

## Channels

`--plan i4f3` (or `i3f5`, `alphasat`, several comma-separated, or `all`) takes a satellite's known
carriers; those outside the tuned band are skipped. `--plans` lists them. `--scan` averages the
spectrum, tries every carrier above the noise as the types its width allows (0.9 kHz: Aero-L 600;
1.5–2.5 kHz: Aero-L 1200 or STD-C; ~10 kHz: Aero-H+), keeps those that reach frame sync, and drops
them again after 15 minutes without frames. On the 120 s I-4 F3 test recording it found 1545.195
and 1545.205, two Aero-L 600 carriers missing from the plan.

### Land earth station names

STD-C pages show an LES by name where this receiver has seen the name: LES 2 on I-4 F3 is Stratos
CSAT and LES 12 NL Burum on both satellites (each from the header of a message the station sent),
and LES 44 is the NCS. Others show as "LES n". To add or correct names, put a `les_names.json`
beside the Observatory database, e.g. `{"i3f5:4": "Name"}` (satellite id, colon, LES number); the
Observatory reads it again when it changes.

## STD-C ship traffic

Besides EGC broadcasts, the STD-C channels carry signalling for individual ships: messages
announced to a ship, logical channel assignments, acknowledgements, polls. These carry the ship's
mobile number, so inmarsat-rx never records it as such:

- **Metadata** (the archive, the live page and the Observatory's Maritime page) shows each ship as a
  keyed hash: HMAC-SHA256 of its mobile number with a secret key, `~/.config/inmarsat-rx/mobile.key`
  (made on first use, mode 600; `--mobile-key FILE` to choose another). The same ship keeps the same
  hash on one receiver, but the number cannot be recovered or matched without the key, so keep the
  key out of anything you share. Without a key, packets that carry a mobile number are not
  recorded at all.
- **Message content** is off unless asked for. `--stdc-content DIR` rebuilds the messages to ships
  from the land earth stations' channels for a page served on **127.0.0.1 only**
  (`--content-port`, default 8894; reach it through an SSH tunnel). Deliveries are kept 24 hours in
  `DIR` (mode 700, files 600) and are never archived, sent over UDP, written to stdout or shown on
  the shared pages. Ships appear as the same keyed hash. Text is shown as sent; binary content is
  described (size, how random the bytes are, keyed hashes to group identical payloads and those that
  open alike) but no byte of it is shown or kept. Each delivery shows whether the ship sent
  something soon after (a channel assignment and an acknowledged message).

## Output

One JSON object per line, the SDR Workbench message-log record (v1):

```json
{"v":1,"key":"aero:C051E6:A6:J:…","decoder":"aero","type":"acars","link":false,
 "firstSeen":1791…,"lastSeen":1791…,"count":1,"source":{"kind":"sdr","name":"Airspy "},
 "freqHz":1545169700,"aircraft":{"reg":"C-GFAJ","flight":null,"address":"C051E6"},
 "ground":{"id":"D0","name":null},"from":"GES D0","to":"C-GFAJ","label":"A6","block":"J",
 "app":{"kind":"ADS-C","summary":"…","error":false},"position":{"lat":…,"lon":…,"alt":…},
 "text":"/YQXE2YA.ADS.C-GFAJ07010BCC…","decode":{"tree":{…libacars JSON…},"text":"…"},
 "meta":{"mode":"2","tak":"\u0015","rate":600,"more":false}}
```

- `link: true` marks ACARS link acknowledgements (label `_d`) and blocks with no text; leave them
  out with `--hide-acks`.
- STD-C records have `type: "egc"` with `service`, `priority`, `egcId`, `parts`, `complete`. An EGC
  message is written once, when its last part arrives, or after 10 minutes with
  `complete: false` and `[…]` where parts are missing.
- `--data` adds non-ACARS Aero user data (hex), `--bulletins` the STD-C bulletin board of every
  frame.
- `meta.sat` and `meta.channel` name the satellite and service of every record.
- `--blocks` writes one record per ACARS block instead of joining multi-block messages
  (`meta.more` is true on blocks that end with ETB), as acarsdec-style feeds do.
- Record times count from the first sample: SigMF `core:datetime`, else `--start TIME` for a raw
  recording, else the moment the program started.

## Tests

On the SDR Workbench's 120 s I-4 F3 recording (Airspy R2, 1546.04 MHz, 2.5 MS/s), with every
carrier listed: eleven Aero-L carriers (ten 600, one 1200 bit/s) at 0.0 % channel BER, 41 ACARS
blocks, identical to the workbench decoder carrier by carrier; four Aero-H+ channels, ~235 frames
each at 0.4–1.3 % BER. Thirteen channels decode about 10× faster than real time on 6 cores. On the
live I-4 F3 STD-C recording: 12 frames, 28 packets, as the workbench logged. Live over a SpyServer
node: Alphasat STD-C, 0.0 % BER.

The carrier and timing loops act sample by sample, so results do not depend on how the input is
blocked (`--block`).

## Credits

See NOTICE. GNU General Public License v3.0 or later.
