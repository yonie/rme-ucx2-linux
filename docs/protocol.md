# RME UCX II non-CC control protocol

Distilled from `vendor/oscmix/` (which talks to the device in **CC mode** over
SysEx-tunneled MIDI Port 2). In non-CC mode, the same inner 4-byte commands
flow on the vendor-specific bulk endpoints on IF 1 instead. The SysEx
envelope and the 7-bit base128 packing exist purely to fit RME's protocol
through USB-MIDI; on bulk EPs we (hypothesis) send raw 4-byte commands.

## The 4-byte command

The fundamental protocol unit, used in both directions. 32-bit little-endian
word:

```
bit  31    30 .. 16   15 .. 0
     [par]  [  reg  ]  [ val ]
```

- `reg` — 15-bit register address (oscmix masks `>> 16 & 0x7fff`).
- `val` — 16-bit value. Sign-extended on read: `(val ^ 0x8000) - 0x8000`.
- `par` — even-parity bit over the 31 lower bits, inverted (`~par & 1`),
  i.e. set so that the total population count of the 32-bit word is **even**.

Byte order on the wire (little-endian):

```
buf[0] = val & 0xff
buf[1] = (val >> 8) & 0xff
buf[2] = reg & 0xff
buf[3] = ((reg >> 8) & 0x7f) | (parity << 7)
```

Source: `vendor/oscmix/oscmix.c:setreg()` lines 132–153.

## SysEx envelope (CC-mode tunnel — what we **strip** in non-CC)

```
F0 00 20 0D 10 <subid> <base128-encoded 4 bytes (= 5 bytes)> F7
```

- `F0 ... F7` — SysEx start/end.
- `00 20 0D` — RME's 3-byte MIDI manufacturer ID (`mfrid = 0x200d`).
- `10` — RME device ID (`devid = 0x10`).
- `subid` — message type (see below).
- base128 = 7-bit packing for tunneling 8-bit data through MIDI; not needed
  on bulk EP.

Source: `vendor/oscmix/oscmix.c:writesysex()` and `vendor/oscmix/sysex.c`.

## Sub-IDs (subid byte)

| subid | direction | meaning |
|---|---|---|
| 0 | host → device | register write (4-byte command in payload) |
| 0 | device → host | register state update (stream of 4-byte commands) |
| 2 | host → device | level subscription / heartbeat (zero-byte payload) |
| 2 | device → host | level meter data stream |
| 3 | host → device | output loopback config (4-byte command) |
| 4 | host → device | EQ-during-record toggle (4-byte command) |

In bulk-EP world we may or may not need a subid byte — could be implicit by
endpoint (e.g. EP 0x0c for writes, separate framing for meter data on IF 5).
First-probe assumption: **just send the raw 4 bytes** to EP 0x0c.

## Heartbeat

`vendor/oscmix/oscmix.c:handletimer()` runs at 10 Hz and writes:
- one zero-length `subid=2` "give me levels" packet (if levels enabled), and
- `setreg(0x3F00, serial)` where `serial` cycles 0..15.

`0x3F00` is the keepalive register. Without writes to it the device probably
stops pushing meter/state updates. We'll need an equivalent timer in our
driver once we get past initial probing.

## Register map (UCX II)

Lives in `vendor/oscmix/device_ffucxii.c`. 20 inputs × 20 outputs, with
address ranges:

| Range | Meaning |
|---|---|
| `0x0000`–`0x07FF` | Per-input parameters: `(channel_idx << 6) \| param` |
| `0x0500`–`0x0FFF` | Per-output parameters: `((20 + output_idx) << 6 \| 0x500) \| param` (decoded by reg-to-ctl mapper) |
| `0x2000`–`0x24FF` | Mixer matrix: `0x2000 \| (output_idx << 6) \| input_idx` |
| `0x3000`–`0x300D` | Reverb |
| `0x3014`–`0x301A` | Echo |
| `0x3050`–`0x3056` | Control-room (main out, dim, mute, recall) |
| `0x3064`–`0x3068` | Clock (source, sample rate, WC out, single, term) |
| `0x3078`–`0x3083` | Hardware (optical/SPDIF out fmt, CC mode, lock keys, DSP status) |
| `0x3180`–`0x3193` | Dynamics meters (read-only) |
| `0x3380`–`0x3393` | Autolevel meters (read-only) |
| `0x3580`–`0x3590` | DURec status |
| `0x35D0`–`0x37FF` | Room EQ per output: `0x35D0 + (output_idx << 5) + band_reg` |
| `0x3E04` | REFRESH — write `device.refresh` (0x67CD) to trigger full state dump |
| `0x3E9A`–`0x3EA0` | DURec controls (start/stop/seek/playmode) |
| `0x3F00` | Heartbeat / keepalive serial |
| `0x67CD` | Refresh sentinel (the value to write to `0x3E04`) |

## Confirmed by live device (Stage 2)

- Bulk OUT EP 0x0c accepts raw 4-byte commands. Tested with REFRESH
  (reg=0x3E04, val=0x67CD, wire bytes `CD 67 04 BE`) — device accepted
  the write and responded with a state dump.
- Bulk IN EP 0x8d carries the synchronous reply stream as a sequence of
  4-byte register-write commands, in exactly the same wire format as
  outbound — `LE32(val | reg<<16 | parity<<31)`. No SysEx envelope.
- Bulk IN EP 0x85 carries level-meter data in a different binary format
  (268-byte packets ending in a 4-byte sequence marker `11 11 11 11`,
  `22 22 22 22`, ...). Decoding TBD in Stage 3.
- The device starts pushing state immediately after `claim_interface`,
  before any write — useful for cheap connectivity check, but means we
  cannot rely on "fresh stream after our write" semantics.
- The device pushes **only changing / live state**: DSP load (`0x3080`),
  DSP status (`0x3082`), dynamics meters (`0x3180`), autolevel meters
  (`0x3380`), DUREC status (`0x3580`+), per-channel config that has
  changed since boot, etc. Registers at their **default value** (such
  as `0x3055` CTLROOM_DIM = 0) are not in the dump.
- Even after REFRESH, the dump excludes default-valued registers, so a
  newly written register may or may not appear in the reply stream. For
  verification of static-config writes we'll need either an explicit
  per-register read command (TBD — kext reverse-engineering target) or
  physical observation (LED/OLED).

## Safe initial probes (Stage 2)

In order from safest to most informative:

1. **Drain EP 0x85 IN** with short timeout right after `claim_interface`.
   Most RME devices push a "hello" or initial state stream on attach.
   Pure read, no side effects.

2. **Refresh** (read-only effect): `setreg(0x3E04, 0x67CD)` →
   `bytes = 41 02 CD 67` with parity adjusted. Device should reply with a
   stream of register state on EP 0x8d (or 0x85).

3. **Read firmware/DSP version**: `0x3080` (HARDWARE_DSPVERLOAD) — read-only.
   Format: lower byte = DSP load %, upper byte = firmware version.

4. **Toggle a visible LED**: `setreg(0x3055, 1)` (CTLROOM_DIM) — dims the
   main output and lights the DIM LED on the front panel.
