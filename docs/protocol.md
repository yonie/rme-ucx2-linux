# RME Fireface UCX II protocol — non-CC USB mode

The UCX II ships in non-CC mode by default, presenting six vendor-specific
USB interfaces (and one standard USB-MIDI interface). This document is
the operational reference for everything we discovered.

## Device identity

- **VID:PID** `2a39:3f82`
- **iSerial** sample: `2A179DD653B6208`
- **iManufacturer**: `RME`
- **iProduct**: `Fireface UCX II (24265371)` — the trailing number is
  the device's unit serial, also printed on the back panel
- **bDeviceClass**: `0xff` (vendor-specific) in non-CC mode
- **bcdUSB**: `2.00`, High-Speed (480 Mbps)

A frozen `lsusb -v` for our reference device is at `docs/descriptor-dump.txt`.

## Configuration

One configuration, six interfaces:

| IF | Class/Sub | Alt | Endpoints | Purpose |
|---:|---|---:|---|---|
| 0 | 0xff | 0 | iso 0x0e OUT/0, 0x8f IN/0 | **Audio iso, idle** |
| 0 | 0xff | 1 | iso 0x0e OUT/**588**, 0x8f IN/**564** | Audio **1× rate** (44.1 / 48 kHz) |
| 0 | 0xff | 2 | iso 0x0e OUT/884, 0x8f IN/836 | Audio 2× rate (88.2 / 96 kHz) |
| 0 | 0xff | 3 | iso 0x0e OUT/2800, 0x8f IN/2752 | Audio 4× rate (176.4 / 192 kHz) |
| 1 | 0xff | 0 | bulk 0x0c OUT, 0x8d IN, 0x85 IN | **Register / command channel** |
| 2 | 0x01/0x03 | 0 | bulk 0x07 OUT, 0x86 IN | **Standard USB-MIDI class** (kernel-managed) |
| 3 | 0xff | 0 | bulk 0x88 IN, 0x09 OUT | Firmware / DSP code load (untouched here) |
| 4 | 0xff | 0 | interrupt 0x8b IN, 4 B, bInterval=1 | Status / clock-state ticker @ ~1 kHz |
| 5 | 0xff | 0..3 | mixed interrupt + bulk EPs at 0x01, 0x03, 0x82, 0x84 | DSP / level-meter data, alt scales with rate |

## Control channel — interface 1, bulk

### Wire format

Every command on EP 0x0c (host→device, register writes) and EP 0x8d
(device→host, register state) is a **32-bit little-endian word**:

```
bit  31    30 .. 16    15 .. 0
     [par]  [  reg  ]   [ val ]
```

- `reg` is the 15-bit register address (oscmix masks `>> 16 & 0x7fff` on
  decode).
- `val` is the 16-bit value, sign-extended on read.
- `par` is a parity bit set so the total population count of the 32-bit
  word is **odd**. Formula:
  ```c
  uint32_t regval = ((reg & 0x7fff) << 16) | val;
  uint32_t par = (regval >> 16) ^ regval;
  par ^= par >> 8; par ^= par >> 4; par ^= par >> 2; par ^= par >> 1;
  regval |= (uint32_t)(~par & 1u) << 31;
  ```
  (Lifted directly from oscmix's `setreg()` in `oscmix.c`.)

### Register map

The UCX II's register map is identical to what oscmix supports for the
CC-mode device. Use `vendor/oscmix/device_ffucxii.c` as the authoritative
source. Key ranges:

| Range | Meaning |
|---|---|
| `0x0000`–`0x07FF` | Per-input params: `(channel_idx << 6) \| param` |
| `0x0500`–`0x0FFF` | Per-output params: same scheme, output idx = 20+i |
| `0x2000`–`0x24FF` | Mixer matrix: `0x2000 \| (out << 6) \| in` |
| `0x3000`–`0x300D` | Reverb |
| `0x3014`–`0x301A` | Echo |
| `0x3050`–`0x3056` | Control-room (main out, dim, mute, recall) |
| `0x3064`–`0x3068` | Clock (source, sample rate, WC out, single, term) |
| `0x3078`–`0x3083` | Hardware (optical / SPDIF out fmt, CC mode, lock keys, DSP status) |
| `0x3180`–`0x3193` | Dynamics meters (read-only) |
| `0x3380`–`0x3393` | Autolevel meters (read-only) |
| `0x3580`–`0x3590` | DURec status |
| `0x35D0`–`0x37FF` | Room EQ per output |
| `0x3E04` | REFRESH — write `0x67CD` to trigger full state dump |
| `0x3E9A`–`0x3EA0` | DURec controls |
| `0x3F00` | Heartbeat / keepalive serial |

### Behavioural notes

- The bulk channel needs no session setup — just `set_configuration`,
  `claim_interface`, and start sending. The kernel may need detaching;
  use `libusb_set_auto_detach_kernel_driver(handle, 1)`.
- On **first attach** after replug, the device pushes its entire register
  state on EP 0x8d (1024+ bytes in the first read). After that it only
  pushes **deltas** — registers whose values changed.
- `REFRESH` does **not** re-trigger the full dump in steady state. Some
  "set-and-forget" config registers (`CTLROOM_DIM`, `CLOCK_SAMPLERATE`
  etc.) are not echoed in the reply stream at all.
- EP 0x85 IN carries **level meters** in a different binary format —
  268-byte packets at ~14 kHz in a 5-state round-robin (`0x11/0x22/0x33/
  0x55/0x66` seq markers, `0x44` and `0x77` skipped). Per-position
  meaning is still being decoded.

## Audio isochronous channels — interface 0

### Init sequence — required before audio works

The macOS kext does this at `performAudioEngineStart @ 0xa53e` after
setting the alt setting. We replicate it via `libusb_control_transfer`
calls. All `bmRequestType = 0x40` (vendor + device + OUT, zero data).

| bRequest | wValue | wIndex | Purpose |
|:---:|:---:|:---:|---|
| `0x16` | `0x0001` | `i` for `i = 0..0x11` and `i + 0x20` | `hwInitHardware` channel enables, 36 transfers total |
| `0x10` | `0x0800` | `0xb800` | SPDIF stream init |
| `0x20` | `0x0001` | `0x0000` | Global enable |
| `0x1b` | computed | computed | `hwSetSampleRate` — first half |
| `0x10` | computed | computed | `hwSetSampleRate` — second half |
| `0x14` | `0xffff` | `0xc000` | `hwMuteChannels` — unmute all 30 |

`hwSetSampleRate` math:

```c
uint64_t p1 = 0x5f5e10000000ULL / rate;
uint16_t flag, p2_wValue;
if      (rate == 44100 || rate == 88200 || rate == 176400) { flag = 1; p2_wValue = 0x10; }
else if (rate == 32000 || rate == 64000 || rate == 128000) { flag = 0; p2_wValue = 0;    }
else                                                       { flag = 2; p2_wValue = 0x20; }
const uint16_t p2_wIndex = 0x30;
CT(0x40, 0x1b, (uint16_t)((p1 & 0xffffffff) >> 16),
              (uint16_t)((p1 & 0xff00) | flag));
CT(0x40, 0x10, p2_wValue, p2_wIndex);
```

`hwMuteChannels` is the single most fiddly piece. The kext branches on
PID at `performAudioEngineStart @ 0xa7a8`: UCX II (`0x3f82`) takes a
30-channel mask `0x3fffffff`, while UC family takes 18-bit `0x3ffff`.
The 16-bit `wValue`/`wIndex` come out of the formula:

```c
uint32_t value = 0x3fffffff;                    /* UCX II mask */
uint16_t wValue = (value >> 2) & 0xffff;         /* = 0xffff */
uint16_t wIndex = ((value & 0xffff) << 14) & 0xffff; /* = 0xc000 */
CT(0x40, 0x14, wValue, wIndex);
```

Getting any byte of this wrong makes playback sound like clipping/
distortion. The symptom doesn't match the cause — the DAC isn't
actually clipping; the device's internal channel routing is
unmuting/muting the wrong channels and producing summed or scrambled
outputs. Took most of a session to track down.

### IN packet format (EP 0x8f, alt 1)

```
+--------+---------------------------+---------------------------+----+
| hdr 4B | ch0 sample 0..N-1 (4N B)  | ch1 sample 0..N-1 (4N B)  |... | ch19 …
+--------+---------------------------+---------------------------+----+
```

- **Header = 4 bytes.** First microframe header observed is
  `0x05600000`; subsequent are typically zero. Likely a startup marker
  + counter; not parsed by us.
- **Channel layout = block-interleaved**: each channel's N samples are
  contiguous, not sample-frame-major.
- **N samples per microframe** ∈ {0, 5, 6, 7}. Device varies N
  microframe-to-microframe to maintain phase lock with USB SoF
  (implicit feedback from device → host). At 48 kHz a typical packet
  is 6 samples = 484 bytes; 7-sample max-size 564-byte packets appear
  occasionally.
- **Channel order** matches `gChannelNames_UCXII_in` from the kext
  (address `0xe060` in v3.33):

```
0:  Mic/Line 1     8:  SPDIF L       16: ADAT 5
1:  Mic/Line 2     9:  SPDIF R       17: ADAT 6
2:  Inst/Line 3    10: AES L         18: ADAT 7
3:  Inst/Line 4    11: AES R         19: ADAT 8
4:  Analog 5       12: ADAT 1
5:  Analog 6       13: ADAT 2
6:  Analog 7       14: ADAT 3
7:  Analog 8       15: ADAT 4
```

### OUT packet format (EP 0x0e, alt 1)

```
+--------+-----------------+-----------------+-----+-----------------+
| hdr 12B| sample 0 ch0..23| sample 1 ch0..23| ... | sample 5 ch0..23|
+--------+-----------------+-----------------+-----+-----------------+
       12       96 B               96 B             96 B
       └────────────────────────  6×96 = 576 B  ────────────────────┘
total: 12 + 576 = 588 B per microframe at 1× rate (48 kHz).
```

- **Header = 12 bytes**. Bytes 0–3: a 32-bit LE counter starting at
  `0x16` and incrementing by the sample count (so by 6 each microframe
  at 48 kHz). Bytes 4–11: zero — exact semantics still unknown; zero
  works.
- **Channel layout = standard interleaved** (sample-frame-major) —
  opposite to the IN side. Each "sample frame" is 24 floats: channel 0
  through channel 23.
- **N samples per microframe = 6 always** at 48 kHz nominal. The max
  packet size (588) is hit on every microframe; there is no room for 7
  samples (`12 + 24×7×4 = 684 > 588`). For sample-rate-matching with the
  device clock, the host can occasionally send N=5 (=492-byte packet).
  The current driver sends fixed N=6 — close enough to the device's
  clock at 48 kHz that drift isn't audible across an entire song.
- **Channel 0 ↔ Analog 1 (left main), channel 1 ↔ Analog 2 (right main)**,
  matching `gChannelNames_UCXII_out`. Channels 20–23 are the four
  "Aux-Channels" referenced 4× in the kext's `__const` section — no
  user-facing names from RME — most likely TotalMix monitor / loopback
  bus slots. The driver currently fills them with zeros.

```
0:  Analog 1       8:  SPDIF L       16: ADAT 5       20: Aux 1
1:  Analog 2       9:  SPDIF R       17: ADAT 6       21: Aux 2
2:  Analog 3       10: AES L         18: ADAT 7       22: Aux 3
3:  Analog 4       11: AES R         19: ADAT 8       23: Aux 4
4:  Analog 5       12: ADAT 1
5:  Analog 6       13: ADAT 2
6:  Phones 7       14: ADAT 3
7:  Phones 8       15: ADAT 4
```

## Class-Compliant comparison

In CC mode the device renumerates with USB Audio Class descriptors and
the kernel's `snd-usb-audio` driver binds to it transparently. CC mode
gives:

- Working audio I/O via standard ALSA / PulseAudio / PipeWire with no
  custom driver.
- Mixer control still requires [oscmix](https://github.com/michaelforney/oscmix)
  for the TotalMix-equivalent features (oscmix talks the same register
  protocol, just over SysEx-on-MIDI instead of vendor bulk).
- Slightly higher minimum latency, fewer simultaneous channels at 1× rate.

This project targets **non-CC mode** because that's where the device
sits out of the box and to get full feature parity with the macOS /
Windows experience. The CC-mode toggle lives on the front panel under
`SETUP → Options → CC Mode`.

## References

- [oscmix](https://github.com/michaelforney/oscmix) — control protocol
- [agfline RE notes](https://github.com/agfline/RME-Fireface-UC-Drivers) —
  Fireface UC init sequence and packet header counter convention
- macOS `RMEFirefaceUSB.kext` v3.33, extracted from `driver_usb_mac_335.zip`
  on [rme-audio.de/downloads.html](https://rme-audio.de/downloads.html) —
  the disassembled implementation of init + format

## Things still TBD

- OUT header bytes 4–11. Zero works; exact semantics unknown.
- EP 0x85 meter packet layout. Channel mapping per packet-type seq
  marker (`0x11`/`0x22`/`0x33`/`0x55`/`0x66`) not fully decoded.
- Changing sample rate **while streaming** — currently has to be set
  at init time.
- IF 3 firmware load — explicitly out of scope (bricking risk).
