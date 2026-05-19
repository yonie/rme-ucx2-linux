# rme — Linux userspace driver for the RME Fireface UCX II (non-CC mode)

A Linux-only reverse-engineering project to support the RME Fireface UCX II
in its native, vendor-specific USB mode (the mode TotalMix FX uses on
Windows/macOS), without forcing the device into Class-Compliant mode.

End goal: a PipeWire SPA plugin that exposes the UCX II as a duplex audio
source/sink and a `ff-ctl` CLI for the full mixer/router/clock control
surface.

## Status

Stages 0–5 done. Confirmed working on hardware 2026-05-19:

- `tools/ff-info` — descriptor enumeration
- `tools/ff-ctl` — control plane (register I/O, dim, samplerate, clock,
  status, raw, meter)
- `tools/ff-capture` — 20-channel 48 kHz float32 WAV recording from all
  device inputs
- `tools/ff-play` — analog playback (tone or any file via gstreamer);
  audible on the user's monitors
- `tools/ff-duplex` — simultaneous IN + OUT under one interface claim

Stage 6 (PipeWire SPA plugin) pending.

## Build

```
make
```

Requires `libusb-1.0`, `alsa-lib`, `pipewire`, `gcc`, `make`. On Fedora:
```
sudo dnf install libusb1-devel alsa-lib-devel pipewire-devel gcc make pkgconf-pkg-config
```

## First run

After running `scripts/setup.sh` (one-time, needs sudo for udev rule and
usbmon ACL):

```
./tools/ff-info/ff-info
```

Should print the device's serial number, configuration, interfaces, and
endpoints — no sudo required.

## Plan

See `~/.claude/plans/i-just-connected-an-modular-blossom.md` for the full
staged plan, risk register, and verification approach.

## Layout

- `tools/common/` — shared libusb wrappers
- `tools/ff-info/` — descriptor dumper (Stage 0)
- `tools/ff-ctl/` — control-plane CLI (Stages 2–3)
- `tools/ff-capture/` — iso-IN audio capture (Stage 4)
- `tools/ff-play/` — duplex audio (Stage 5)
- `spa/rme-ucx2/` — PipeWire SPA plugin (Stage 6)
- `vendor/` — git submodules: agfline RE repo, oscmix
- `docs/` — protocol notes, descriptor dumps, kext analysis
- `captures/` — usbmon URB traces
- `udev/`, `scripts/`, `tests/` — operational glue

## License

GPL-2.0-or-later. Matches ALSA convention.
