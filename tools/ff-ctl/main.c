/*
 * ff-ctl — control-plane CLI for the RME UCX II in non-CC mode.
 *
 * Talks to the device's register protocol over the vendor-specific bulk
 * endpoints on interface 1:
 *   EP 0x0c OUT — register writes (4-byte LE32 commands with parity bit)
 *   EP 0x8d IN  — synchronous reply / register-state stream
 *   EP 0x85 IN  — level meter stream (268-byte packets, sequence-tagged)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "ff-usb.h"

#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define IF_REGCMD        1
#define EP_CMD_OUT       0x0c
#define EP_CMD_REPLY_IN  0x8d
#define EP_METER_IN      0x85

#define REG_REFRESH      0x3E04
#define VAL_REFRESH      0x67CD
#define REG_CTLROOM_DIM  0x3055

/* ----- known registers + value formatters ----- */

struct reg_info {
	uint16_t reg;
	const char *name;
	const char *(*fmt)(uint16_t val, char *buf, size_t buflen);
};

static const char *fmt_samplerate(uint16_t val, char *buf, size_t n)
{
	/* CLOCK_SAMPLERATE value: hypothesized to be raw rate Hz / some unit,
	 * or an enum. Will be confirmed by writing & observing OLED. For now
	 * we print raw + best-effort interpretation as Hz/10 (UCX II OLED shows
	 * up to 192 kHz). */
	snprintf(buf, n, "0x%04x", val);
	return buf;
}

static const char *fmt_clocksource(uint16_t val, char *buf, size_t n)
{
	static const char *src[] = {"Internal", "WordClk", "SPDIF",
	                            "AES", "Optical", "?5", "?6", "?7"};
	snprintf(buf, n, "%s (0x%04x)", val < 8 ? src[val] : "?", val);
	return buf;
}

static const char *fmt_dspverload(uint16_t val, char *buf, size_t n)
{
	snprintf(buf, n, "v%u load=%u%%", val >> 8, val & 0xff);
	return buf;
}

static const char *fmt_hex(uint16_t val, char *buf, size_t n)
{
	snprintf(buf, n, "0x%04x (%d)", val, (int16_t)val);
	return buf;
}

static const char *fmt_bool(uint16_t val, char *buf, size_t n)
{
	snprintf(buf, n, "%s", val ? "on" : "off");
	return buf;
}

static const struct reg_info known_regs[] = {
	{0x3050, "CTLROOM_MAINOUT",        fmt_hex},
	{0x3051, "CTLROOM_MAINMONO",       fmt_bool},
	{0x3053, "CTLROOM_MUTEENABLE",     fmt_bool},
	{0x3054, "CTLROOM_DIMREDUCTION",   fmt_hex},
	{0x3055, "CTLROOM_DIM",            fmt_bool},
	{0x3056, "CTLROOM_RECALLVOLUME",   fmt_hex},
	{0x3064, "CLOCK_SOURCE",           fmt_clocksource},
	{0x3065, "CLOCK_SAMPLERATE",       fmt_samplerate},
	{0x3066, "CLOCK_WCKOUT",           fmt_bool},
	{0x3067, "CLOCK_WCKSINGLE",        fmt_bool},
	{0x3068, "CLOCK_WCKTERM",          fmt_bool},
	{0x3078, "HARDWARE_OPTICALOUT",    fmt_hex},
	{0x3079, "HARDWARE_SPDIFOUT",      fmt_hex},
	{0x307A, "HARDWARE_CCMODE",        fmt_bool},
	{0x3080, "HARDWARE_DSPVERLOAD",    fmt_dspverload},
	{0x3081, "HARDWARE_DSPAVAIL",      fmt_hex},
	{0x3082, "HARDWARE_DSPSTATUS",     fmt_hex},
	{0x3083, "HARDWARE_ARCDELTA",      fmt_hex},
	{0x3E04, "REFRESH",                fmt_hex},
	{0x3F00, "HEARTBEAT_SERIAL",       fmt_hex},
};

static const struct reg_info *lookup_reg(uint16_t reg)
{
	for (size_t i = 0; i < sizeof known_regs / sizeof *known_regs; i++)
		if (known_regs[i].reg == reg)
			return &known_regs[i];
	return NULL;
}

/* ----- wire format ----- */

static void
pack_cmd(unsigned char buf[4], uint16_t reg, uint16_t val)
{
	uint32_t regval = ((uint32_t)(reg & 0x7fff) << 16) | val;
	uint32_t par = (regval >> 16) ^ regval;
	par ^= par >> 8;
	par ^= par >> 4;
	par ^= par >> 2;
	par ^= par >> 1;
	regval |= (uint32_t)(~par & 1u) << 31;
	buf[0] = (unsigned char)(regval & 0xff);
	buf[1] = (unsigned char)((regval >> 8) & 0xff);
	buf[2] = (unsigned char)((regval >> 16) & 0xff);
	buf[3] = (unsigned char)((regval >> 24) & 0xff);
}

static void
unpack_cmd(const unsigned char buf[4], uint16_t *reg, int16_t *val)
{
	uint32_t w = (uint32_t)buf[0] |
	             ((uint32_t)buf[1] << 8) |
	             ((uint32_t)buf[2] << 16) |
	             ((uint32_t)buf[3] << 24);
	*reg = (uint16_t)((w >> 16) & 0x7fff);
	*val = (int16_t)(w & 0xffff);
}

static int
send_cmd(libusb_device_handle *h, uint16_t reg, uint16_t val)
{
	unsigned char cmd[4];
	int wrote = 0;
	pack_cmd(cmd, reg, val);
	int rc = libusb_bulk_transfer(h, EP_CMD_OUT, cmd, sizeof cmd, &wrote, 1000);
	if (rc != 0) {
		fprintf(stderr, "bulk OUT 0x%02x: %s\n", EP_CMD_OUT, ff_err(rc));
		return rc;
	}
	if (wrote != 4) {
		fprintf(stderr, "short write: %d/4\n", wrote);
		return -1;
	}
	return 0;
}

/* ----- interface management ----- */

static int
claim(struct ff_dev *d)
{
	int rc = libusb_claim_interface(d->handle, IF_REGCMD);
	if (rc != 0)
		fprintf(stderr, "claim_interface(%d): %s\n", IF_REGCMD, ff_err(rc));
	return rc;
}

static void
release(struct ff_dev *d)
{
	libusb_release_interface(d->handle, IF_REGCMD);
}

/* ----- register dump / decode ----- */

struct reg_state {
	uint16_t reg;
	uint16_t val;
};

/* Drain EP 0x8d for `total_ms` and collect every (reg,val) seen — last
 * value wins per reg (most-recent state). Caller passes a buffer; we return
 * the number of unique regs filled. Filters obvious framing markers
 * (`reg == val` with both being 0x1111/0x2222/etc.) and zero-zero padding. */
static int
collect_state(libusb_device_handle *h, struct reg_state *out, int out_cap,
              int total_ms)
{
	unsigned char buf[2048];
	int total = 0;
	int unique = 0;
	time_t deadline_s = time(NULL) + (total_ms + 999) / 1000;
	while (time(NULL) < deadline_s) {
		int got = 0;
		int rc = libusb_bulk_transfer(h, EP_CMD_REPLY_IN, buf, sizeof buf,
		                              &got, 200);
		if (rc == LIBUSB_ERROR_TIMEOUT)
			continue;
		if (rc != 0)
			return -1;
		total += got;
		for (int i = 0; i + 4 <= got; i += 4) {
			uint16_t reg;
			int16_t sval;
			unpack_cmd(buf + i, &reg, &sval);
			uint16_t val = (uint16_t)sval;
			if (reg == 0 && val == 0)
				continue;
			/* Framing markers like 0x1111/0x2222/...: reg == val with
			 * nibble-repeated pattern. Conservative filter: drop only
			 * the exact known markers. */
			if (reg == val && (reg == 0x1111 || reg == 0x2222 ||
			                   reg == 0x3333 || reg == 0x4444 ||
			                   reg == 0x5555 || reg == 0x6666 ||
			                   reg == 0x7777))
				continue;
			int found = -1;
			for (int j = 0; j < unique; j++) {
				if (out[j].reg == reg) {
					found = j;
					break;
				}
			}
			if (found >= 0) {
				out[found].val = val;
			} else if (unique < out_cap) {
				out[unique].reg = reg;
				out[unique].val = val;
				unique++;
			}
		}
	}
	(void)total;
	return unique;
}

static int
cmp_reg(const void *a, const void *b)
{
	const struct reg_state *ra = a, *rb = b;
	return (int)ra->reg - (int)rb->reg;
}

/* ----- subcommands ----- */

static int
cmd_status(struct ff_dev *d)
{
	if (claim(d) != 0)
		return 1;

	puts("requesting REFRESH...");
	send_cmd(d->handle, REG_REFRESH, VAL_REFRESH);

	puts("collecting state (~3 s)...");
	struct reg_state state[1024];
	int n = collect_state(d->handle, state, 1024, 3000);
	if (n < 0) {
		release(d);
		return 1;
	}
	qsort(state, n, sizeof *state, cmp_reg);

	int known_hits = 0;
	puts("\n--- known registers ---");
	for (int i = 0; i < n; i++) {
		const struct reg_info *k = lookup_reg(state[i].reg);
		if (!k)
			continue;
		char fmt[64];
		printf("  %-22s [0x%04x] = %s\n",
		       k->name, state[i].reg, k->fmt(state[i].val, fmt, sizeof fmt));
		known_hits++;
	}
	if (!known_hits)
		puts("  (none — device may have all defaults)");

	puts("\n--- per-channel state (rough decode) ---");
	int per_chan = 0;
	for (int i = 0; i < n; i++) {
		uint16_t r = state[i].reg;
		if (r >= 0x1000)
			continue;
		int idx = r >> 6;
		int param = r & 0x3F;
		const char *side = (idx < 20) ? "in" : "out";
		int side_idx = (idx < 20) ? idx + 1 : idx - 20 + 1;
		printf("  %s %2d  param 0x%02x = 0x%04x (%d)\n",
		       side, side_idx, param, state[i].val, (int16_t)state[i].val);
		if (++per_chan >= 30) {
			printf("  ... (%d more per-channel entries truncated)\n",
			       n - i - 1);
			break;
		}
	}

	puts("\n--- other registers ---");
	int others = 0;
	for (int i = 0; i < n; i++) {
		if (state[i].reg < 0x1000)
			continue;
		if (lookup_reg(state[i].reg))
			continue;
		printf("  0x%04x = 0x%04x (%d)\n",
		       state[i].reg, state[i].val, (int16_t)state[i].val);
		if (++others >= 20) {
			printf("  ... truncated\n");
			break;
		}
	}

	printf("\ntotal unique registers seen: %d\n", n);
	release(d);
	return 0;
}

/* Just dump raw bytes from EP 0x8d for `secs`, no filtering, no decode.
 * Useful for ground-truthing what the device actually pushes. */
static int
cmd_raw(struct ff_dev *d, int secs)
{
	if (claim(d) != 0)
		return 1;
	puts("issuing REFRESH...");
	send_cmd(d->handle, REG_REFRESH, VAL_REFRESH);

	unsigned char buf[2048];
	time_t deadline = time(NULL) + secs;
	int total = 0, reads = 0, timeouts = 0;
	while (time(NULL) < deadline) {
		int got = 0;
		int rc = libusb_bulk_transfer(d->handle, EP_CMD_REPLY_IN,
		                              buf, sizeof buf, &got, 100);
		if (rc == LIBUSB_ERROR_TIMEOUT) {
			timeouts++;
			continue;
		}
		if (rc != 0) {
			printf("error: %s\n", ff_err(rc));
			break;
		}
		printf("[%d] %d bytes:", reads, got);
		for (int i = 0; i < got && i < 32; i++)
			printf(" %02x", buf[i]);
		if (got > 32) printf(" ...");
		printf("\n");
		total += got;
		reads++;
	}
	printf("\n%d reads, %d timeouts, %d total bytes\n", reads, timeouts, total);
	release(d);
	return 0;
}

static int
cmd_meter(struct ff_dev *d, int secs)
{
	if (claim(d) != 0)
		return 1;
	printf("reading meter stream from EP 0x%02x for %d s...\n",
	       EP_METER_IN, secs);
	unsigned char buf[2048];
	time_t deadline = time(NULL) + secs;
	int packets = 0;
	uint32_t seqs_seen[32] = {0};
	int seqs_n = 0;
	int sizes[16] = {0};
	int sizes_n = 0;
	while (time(NULL) < deadline) {
		int got = 0;
		int rc = libusb_bulk_transfer(d->handle, EP_METER_IN, buf,
		                              sizeof buf, &got, 200);
		if (rc == LIBUSB_ERROR_TIMEOUT)
			continue;
		if (rc != 0)
			break;
		if (got >= 4) {
			uint32_t seq = (uint32_t)buf[got - 4] |
			               ((uint32_t)buf[got - 3] << 8) |
			               ((uint32_t)buf[got - 2] << 16) |
			               ((uint32_t)buf[got - 1] << 24);
			if (seqs_n < 32)
				seqs_seen[seqs_n++] = seq;
		}
		int found = 0;
		for (int i = 0; i < sizes_n; i++)
			if (sizes[i] == got) { found = 1; break; }
		if (!found && sizes_n < 16)
			sizes[sizes_n++] = got;
		packets++;
	}
	printf("got %d packets in %d s (~%.1f Hz)\n",
	       packets, secs, packets / (double)secs);
	printf("packet sizes seen: ");
	for (int i = 0; i < sizes_n; i++) printf("%d ", sizes[i]);
	printf("\n");
	printf("first 8 sequence markers: ");
	for (int i = 0; i < seqs_n && i < 8; i++) printf("0x%08x ", seqs_seen[i]);
	printf("\n");
	release(d);
	return 0;
}

/* Drain pre-write so our echo (if any) stands out. */
static int
quiesce_reply(libusb_device_handle *h)
{
	unsigned char buf[2048];
	int total = 0;
	for (int i = 0; i < 50; i++) {
		int got = 0;
		int rc = libusb_bulk_transfer(h, EP_CMD_REPLY_IN, buf, sizeof buf,
		                              &got, 100);
		if (rc == LIBUSB_ERROR_TIMEOUT)
			break;
		if (rc != 0)
			return rc;
		total += got;
	}
	return total;
}

static int
cmd_write(struct ff_dev *d, uint16_t reg, uint16_t val)
{
	if (claim(d) != 0)
		return 1;
	int q = quiesce_reply(d->handle);
	if (q > 0)
		printf("(quiesced %d pre-write bytes)\n", q);
	int rc = send_cmd(d->handle, reg, val);
	if (rc == 0) {
		unsigned char buf[4];
		pack_cmd(buf, reg, val);
		printf("wrote reg=0x%04x val=0x%04x (wire: %02x %02x %02x %02x)\n",
		       reg, val, buf[0], buf[1], buf[2], buf[3]);
	}
	release(d);
	return rc == 0 ? 0 : 1;
}

static int
cmd_refresh(struct ff_dev *d)
{
	if (claim(d) != 0)
		return 1;
	int rc = send_cmd(d->handle, REG_REFRESH, VAL_REFRESH);
	if (rc == 0)
		puts("REFRESH sent");
	release(d);
	return rc == 0 ? 0 : 1;
}

static int
cmd_dim(struct ff_dev *d, int on)
{
	return cmd_write(d, REG_CTLROOM_DIM, on ? 1 : 0);
}

/* Map a clock source name to its enum int. */
static int
parse_clocksource(const char *s)
{
	if (!strcmp(s, "internal")) return 0;
	if (!strcmp(s, "wordclk") || !strcmp(s, "wc")) return 1;
	if (!strcmp(s, "spdif")) return 2;
	if (!strcmp(s, "aes")) return 3;
	if (!strcmp(s, "optical") || !strcmp(s, "adat")) return 4;
	return -1;
}

static int
cmd_clock(struct ff_dev *d, const char *src)
{
	int v = parse_clocksource(src);
	if (v < 0) {
		fprintf(stderr, "unknown clock source: %s\n", src);
		fprintf(stderr, "  valid: internal, wordclk, spdif, aes, optical\n");
		return 1;
	}
	return cmd_write(d, 0x3064, (uint16_t)v);
}

/* Sample rate as an enum. The exact encoding is TBD — first guess: index
 * by rate. Refine after observing OLED. */
static int
parse_samplerate(int hz)
{
	switch (hz) {
	case 32000:  return 0;
	case 44100:  return 1;
	case 48000:  return 2;
	case 64000:  return 3;
	case 88200:  return 4;
	case 96000:  return 5;
	case 128000: return 6;
	case 176400: return 7;
	case 192000: return 8;
	default: return -1;
	}
}

static int
cmd_samplerate(struct ff_dev *d, int hz)
{
	int v = parse_samplerate(hz);
	if (v < 0) {
		fprintf(stderr, "unknown sample rate: %d\n", hz);
		return 1;
	}
	return cmd_write(d, 0x3065, (uint16_t)v);
}

static void
usage(void)
{
	fputs("usage:\n"
	      "  ff-ctl status                    # REFRESH + collect + decode state\n"
	      "  ff-ctl meter [secs]              # read EP 0x85 meter stream\n"
	      "  ff-ctl refresh                   # send REFRESH only\n"
	      "  ff-ctl write REG VAL             # raw register write (hex ok)\n"
	      "  ff-ctl dim on|off                # toggle CTLROOM_DIM (LED on device)\n"
	      "  ff-ctl clock SRC                 # internal|wordclk|spdif|aes|optical\n"
	      "  ff-ctl samplerate HZ             # 44100|48000|88200|96000|176400|192000\n",
	      stderr);
}

int main(int argc, char *argv[])
{
	if (argc < 2) { usage(); return 1; }

	struct ff_dev d;
	if (ff_open(&d) != 0)
		return 1;
	printf("device: %s  serial=%s\n", d.product, d.serial);

	int rc;
	const char *sub = argv[1];

	if (!strcmp(sub, "status")) {
		rc = cmd_status(&d);
	} else if (!strcmp(sub, "meter")) {
		rc = cmd_meter(&d, argc == 3 ? atoi(argv[2]) : 2);
	} else if (!strcmp(sub, "refresh")) {
		rc = cmd_refresh(&d);
	} else if (!strcmp(sub, "write") && argc == 4) {
		uint16_t reg = (uint16_t)strtoul(argv[2], NULL, 0);
		uint16_t val = (uint16_t)strtoul(argv[3], NULL, 0);
		rc = cmd_write(&d, reg, val);
	} else if (!strcmp(sub, "dim") && argc == 3) {
		rc = cmd_dim(&d, !strcmp(argv[2], "on"));
	} else if (!strcmp(sub, "clock") && argc == 3) {
		rc = cmd_clock(&d, argv[2]);
	} else if (!strcmp(sub, "samplerate") && argc == 3) {
		rc = cmd_samplerate(&d, atoi(argv[2]));
	} else if (!strcmp(sub, "raw")) {
		rc = cmd_raw(&d, argc == 3 ? atoi(argv[2]) : 2);
	} else {
		usage();
		rc = 1;
	}

	ff_close(&d);
	return rc ? 1 : 0;
}
