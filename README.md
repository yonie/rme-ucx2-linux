# rme — Linux userspace driver for the RME Fireface UCX II

A userspace Linux driver for the **RME Fireface UCX II** USB audio
interface operating in its native (non-Class-Compliant) mode.

Reverse-engineered from scratch by reading the macOS kernel extension,
the publicly-available [oscmix](https://github.com/michaelforney/oscmix)
project, and the [agfline](https://github.com/agfline/RME-Fireface-UC-Drivers)
notes on the related Fireface UC. Targets the non-CC USB descriptor
(vendor-specific class `0xff`), so it does not require the device's CC
mode toggle and gives access to the full TotalMix-equivalent control
surface plus 20 inputs and 20 (+4 aux) outputs.

> [!WARNING]
> This is an independent reverse-engineering proof-of-concept, **not
> affiliated with or endorsed by RME**. Use at your own risk. The
> author of this repo accepts no liability for damaged equipment,
> hearing loss, or anything else. Lower your monitor volume before
> running anything new.

## Status

| Layer | State |
|---|---|
| USB descriptor enumeration | ✅ |
| Control plane (bulk EP register I/O) | ✅ |
| Audio capture — 20 channels, float32 LE, 44.1 / 48 / 88.2 / 96 / 176.4 / 192 kHz | ✅ |
| Audio playback — 24 channels, float32 LE, same rates | ✅ |
| Implicit feedback sync | partial |
| PipeWire integration — stereo sink + stereo source | ✅ |
| Multi-channel PipeWire (24 OUT × 20 IN) | TODO |
| ALSA SPA plugin (system-wide auto-load) | TODO |
| Mixer matrix / EQ / dynamics control GUI | TODO |
| Sample-rate auto-follow | TODO |

## What works today

Plug in the UCX II in **non-CC mode** (default), run:

```sh
./tools/ff-pw/ff-pw &
```

…and the device appears in `pavucontrol`, `qpwgraph`, `wpctl status`,
etc. as a stereo PipeWire sink (Analog 1+2 main monitors) and a stereo
source (Mic/Line 1+2). Apps using PulseAudio, ALSA, JACK, or PipeWire
all see it through PipeWire's bridges.

Additional tools:

| Tool | What |
|---|---|
| `tools/ff-info` | Print USB descriptor + interfaces + endpoints |
| `tools/ff-ctl` | Send register read/write commands on the bulk control channel; `status`, `dim`, `clock`, `samplerate`, `meter` subcommands |
| `tools/ff-capture` | Record all 20 inputs to a multi-channel WAV |
| `tools/ff-play` | Play a tone or any audio file (via gstreamer) to the device |
| `tools/ff-duplex` | Simultaneous capture + playback under a single interface claim |
| `tools/ff-meters` | Print level-meter stream values from EP 0x85 |
| `tools/ff-pw` | PipeWire client bridging the UCX II to system audio |

## Installation

### Build dependencies

**Fedora:**

```sh
sudo dnf install gcc make pkgconf-pkg-config \
                 libusb1-devel alsa-lib-devel pipewire-devel \
                 git p7zip p7zip-plugins
```

**Ubuntu / Debian:**

```sh
sudo apt install build-essential pkg-config \
                 libusb-1.0-0-dev libasound2-dev libpipewire-0.3-dev \
                 git p7zip-full
```

For decoding compressed audio in `ff-play`, also install
`gstreamer1.0-tools` (or whatever your distribution calls the
`gst-launch-1.0` binary).

### Build

```sh
git clone https://github.com/yonie/rme.git
cd rme
make
```

Binaries land in `tools/*/`.

### Device permissions

The UCX II is a vendor-class USB device, so the kernel won't grant your
user access by default. Install the udev rule once:

```sh
sudo install -m 0644 udev/70-rme-ucx2.rules /etc/udev/rules.d/
sudo udevadm control --reload-rules
sudo udevadm trigger --action=change --subsystem-match=usb --attr-match=idVendor=2a39
```

`scripts/setup.sh` does all of the above plus package installation if
you prefer one command (asks for sudo once).

### First check

```sh
./tools/ff-info/ff-info
```

Should print the device's serial number and full configuration (6
interfaces, with iso, bulk, and standard USB-MIDI endpoints).

## Protocol

Brief summary; the full notes are in [`docs/protocol.md`](docs/protocol.md).

The UCX II in non-CC mode advertises **6 vendor-specific interfaces**:

| IF | Class | Role |
|---:|---|---|
| 0 | 0xff | **Audio isochronous streaming** (alts 1/2/3 for 1×/2×/4× sample rate) |
| 1 | 0xff | **Register/command channel** (bulk EPs 0x0c/0x8d/0x85) |
| 2 | 0x01/0x03 | **Standard USB-MIDI** (DIN MIDI passthrough, handled by the kernel) |
| 3 | 0xff | Firmware / DSP code load (untouched here) |
| 4 | 0xff | Status / clock-state ticker (interrupt EP, 4 B at 1 kHz) |
| 5 | 0xff | DSP / level-meter data stream |

### Register protocol

Bulk EP 0x0c (OUT) and 0x8d (IN) carry raw 4-byte little-endian
commands of the form `parity(31) | reg(30..16) | val(15..0)`. The full
register map is identical to oscmix's `device_ffucxii.c` — every
control oscmix supports works here too, just over a different
transport. Init is via vendor control transfers on EP 0
(`bRequest=0x10..0x20`), encoding cribbed from agfline's reverse-engineered
Fireface UC driver.

### Iso audio

**IN (EP 0x8f)**: 4-byte header + 20 channels × N samples × 4 bytes
float32 LE, **block-interleaved** (each channel's N samples contiguous).
N ∈ {0, 5, 6, 7} per microframe; the device varies it to maintain phase
lock with USB SoF (implicit feedback).

**OUT (EP 0x0e)**: 12-byte leading header (4-byte counter + 8 zero bytes)
+ 24 channels × 6 samples × 4 bytes float32 LE, **standard-interleaved**
(sample-frame-major). Total 588 bytes per microframe. Channels 0–19 map
1:1 to the 20 hardware outputs (Analog 1-6, Phones 7-8, SPDIF L/R, AES L/R,
ADAT 1-8). Channels 20–23 are the "Aux" routing slots referenced by the
kext (likely monitor/loopback bus).

### Init sequence required before audio works

1. `hwInitHardware`: 36 channel-enable control transfers (`bRequest=0x16`)
   + SPDIF init (`0x10`) + global enable (`0x20`)
2. `hwSetSampleRate(rate)`: two transfers (`0x1b` then `0x10`) with
   `wValue`/`wIndex` derived from `p1 = 0x5f5e10000000 / rate`
3. `hwMuteChannels(unmute)`: `bRequest=0x14, wValue=0xffff, wIndex=0xc000`
   for the UCX II's 30-channel mask. This step was the single biggest
   gotcha while reverse-engineering — wrong values cause clipping/
   distortion that's invisible to mic-based measurement.

## How it was reverse-engineered

This isn't a clean-room implementation — the protocol came from reading
the publicly downloadable macOS driver. The legal basis is **17 USC
1201(f)** (US, "necessary to achieve interoperability of an
independently created computer program") and **EU Software Directive
2009/24/EC Article 6** (EU, "necessary to achieve interoperability").
The code in this repo is independently written: no bytes are copied
from RME's binary. The kext was extracted with `7z` from `driver_usb_mac_335.zip`
and disassembled with `capstone` + `lief` on Linux.

## Acknowledgments

- **[oscmix](https://github.com/michaelforney/oscmix)** (Michael Forney, ISC) —
  the UCX II register map, parameter encodings, and SysEx command vocabulary.
  Reused at the protocol layer; only the transport differs (bulk EP vs MIDI).
- **[agfline/RME-Fireface-UC-Drivers](https://github.com/agfline/RME-Fireface-UC-Drivers)** —
  reverse-engineered the closely-related Fireface UC. The vendor-control-transfer
  init sequence and packet header counter convention come straight from agfline's
  work, generalised to the UCX II.
- **RME** for engineering a device that's a joy to use, and for keeping the
  macOS kext binary downloadable so independent driver work on Linux is
  possible.

## License

MIT — see `LICENSE`.

The two `vendor/` submodules retain their original licenses (ISC for
oscmix; agfline's repo is currently unlicensed but is reverse-engineering
documentation that we reference rather than copy). RME's kext binary is
**not** redistributed by this repo; download it yourself from
[rme-audio.de/downloads.html](https://rme-audio.de/downloads.html) if you
want to re-run the disassembly.

## Disclaimer

Reverse-engineered drivers can drive hardware in ways the manufacturer
never intended and never tested. Stuff that could go wrong:

- DAC clipping at full digital scale (and prolonged clipping can stress
  the analog output stage). Always start at low monitor volume.
- Wrong sample rate or buffer sizing producing very loud noise.
- Permanent firmware corruption if you mess with interface 3 (we don't,
  but if you fork this, don't write blindly to it).

The author of this repo is not responsible for damaged equipment,
hearing loss, voided warranties, or any other consequences. Lower your
monitor volume before every experiment.
