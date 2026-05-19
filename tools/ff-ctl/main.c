/*
 * ff-ctl — control-plane CLI for the RME UCX II in non-CC mode.
 *
 * Talks to the device's register protocol over the vendor-specific bulk
 * endpoints on interface 1 (EP 0x0c OUT for writes, EP 0x8d IN for the
 * synchronous reply/state stream, EP 0x85 IN for async events).
 *
 * Subcommands:
 *   probe           drain IN endpoints, send REFRESH, drain again
 *   read REG        write zero to REG (no-op), then read the reply stream
 *   write REG VAL   write VAL to REG, then read the reply stream
 *   dim on|off      toggle CTLROOM_DIM (reg 0x3055) — visible LED on front panel
 *   refresh         send REFRESH (reg=0x3e04 val=0x67cd) — full state dump
 *   watch [secs]    just print decoded incoming register updates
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
#define EP_CMD_EVENT_IN  0x85

#define REG_REFRESH      0x3E04
#define VAL_REFRESH      0x67CD
#define REG_CTLROOM_DIM  0x3055

/* Encode (reg,val) into the 4-byte LE32 form the device expects.
 * Bit 31 is set if needed to make the 32-bit popcount odd, matching
 * vendor/oscmix/oscmix.c:setreg. */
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

/* Send a single 4-byte register write. */
static int
send_cmd(libusb_device_handle *h, uint16_t reg, uint16_t val)
{
	unsigned char cmd[4];
	int wrote = 0;
	pack_cmd(cmd, reg, val);
	int rc = libusb_bulk_transfer(h, EP_CMD_OUT, cmd, sizeof cmd, &wrote, 1000);
	if (rc != 0) {
		fprintf(stderr, "bulk OUT EP 0x%02x: %s\n", EP_CMD_OUT, ff_err(rc));
		return rc;
	}
	if (wrote != 4) {
		fprintf(stderr, "short write on EP 0x%02x: %d/4\n", EP_CMD_OUT, wrote);
		return -1;
	}
	return 0;
}

/* Drain an IN endpoint until it times out, decoding 4-byte commands.
 * Returns total bytes received. */
static int
drain_in(libusb_device_handle *h, uint8_t ep, const char *label,
         int per_read_timeout_ms, int max_reads, int verbose)
{
	unsigned char buf[2048];
	int reads = 0;
	int total = 0;

	for (; reads < max_reads; reads++) {
		int got = 0;
		int rc = libusb_bulk_transfer(h, ep, buf, sizeof buf, &got,
		                              per_read_timeout_ms);
		if (rc == LIBUSB_ERROR_TIMEOUT)
			break;
		if (rc != 0) {
			fprintf(stderr, "[%s EP 0x%02x] error: %s\n",
			        label, ep, ff_err(rc));
			return rc;
		}
		total += got;
		if (verbose && got > 0 && (got % 4) == 0) {
			for (int i = 0; i < got; i += 4) {
				uint16_t reg;
				int16_t val;
				unpack_cmd(buf + i, &reg, &val);
				/* Filter out the rampant 0x0000 padding — keep real updates. */
				if (reg == 0 && val == 0)
					continue;
				printf("  [%s] reg=0x%04x val=0x%04x (%d)\n",
				       label, reg, (uint16_t)val, val);
			}
		}
	}
	return total;
}

/* Claim IF 1, kick out any kernel driver if present. */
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

/* --- subcommands ------------------------------------------------------- */

static int
cmd_probe(struct ff_dev *d)
{
	if (claim(d) != 0)
		return 1;
	puts("draining IN endpoints (pre-write)...");
	int a = drain_in(d->handle, EP_CMD_REPLY_IN, "reply", 100, 20, 1);
	int b = drain_in(d->handle, EP_CMD_EVENT_IN, "event", 100, 20, 1);
	printf("  pre-write totals: reply=%d bytes, event=%d bytes\n\n", a, b);

	printf("sending REFRESH reg=0x%04x val=0x%04x\n", REG_REFRESH, VAL_REFRESH);
	if (send_cmd(d->handle, REG_REFRESH, VAL_REFRESH) != 0) {
		release(d);
		return 1;
	}

	puts("draining IN endpoints (post-REFRESH)...");
	a = drain_in(d->handle, EP_CMD_REPLY_IN, "reply", 500, 200, 1);
	b = drain_in(d->handle, EP_CMD_EVENT_IN, "event", 200, 50, 1);
	printf("  post-REFRESH totals: reply=%d bytes, event=%d bytes\n", a, b);
	release(d);
	return 0;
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

/* Drain pre-write state for a moment so the post-write echo stands out. */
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

/* Drain EP 0x8d for `timeout_ms` and look for a register matching `reg`.
 * Returns 1 if found (and writes the seen value to *seen_val), 0 if not. */
static int
look_for_reg(libusb_device_handle *h, uint16_t reg, uint16_t *seen_val,
             int timeout_ms)
{
	unsigned char buf[2048];
	time_t start = time(NULL);
	while (time(NULL) - start < timeout_ms / 1000 + 1) {
		int got = 0;
		int rc = libusb_bulk_transfer(h, EP_CMD_REPLY_IN, buf, sizeof buf,
		                              &got, 100);
		if (rc == LIBUSB_ERROR_TIMEOUT)
			continue;
		if (rc != 0)
			return rc;
		for (int i = 0; i + 4 <= got; i += 4) {
			uint16_t r;
			int16_t v;
			unpack_cmd(buf + i, &r, &v);
			if (r == reg) {
				*seen_val = (uint16_t)v;
				return 1;
			}
		}
	}
	return 0;
}

static int
cmd_write(struct ff_dev *d, uint16_t reg, uint16_t val)
{
	if (claim(d) != 0)
		return 1;

	/* Drain the pre-write state so our echo stands out. */
	int q = quiesce_reply(d->handle);
	if (q > 0)
		printf("(quiesced %d pre-write bytes)\n", q);

	int rc = send_cmd(d->handle, reg, val);
	if (rc == 0) {
		unsigned char buf[4];
		pack_cmd(buf, reg, val);
		printf("wrote reg=0x%04x val=0x%04x (wire: %02x %02x %02x %02x)\n",
		       reg, val, buf[0], buf[1], buf[2], buf[3]);

		/* Look for the device echoing our register back with its new value. */
		uint16_t seen = 0;
		int hit = look_for_reg(d->handle, reg, &seen, 500);
		if (hit > 0) {
			printf("verify: device echoed reg=0x%04x val=0x%04x (%s)\n",
			       reg, seen,
			       seen == val ? "MATCH" : "MISMATCH");
		} else if (hit == 0) {
			printf("verify: reg=0x%04x not echoed within 500 ms "
			       "(it may be read-only or rate-throttled)\n", reg);
		} else {
			printf("verify: error reading reply stream: %s\n", ff_err(hit));
		}
	}
	release(d);
	return rc == 0 ? 0 : 1;
}

static int
cmd_dim(struct ff_dev *d, int on)
{
	return cmd_write(d, REG_CTLROOM_DIM, on ? 1 : 0);
}

static int
cmd_watch(struct ff_dev *d, int secs)
{
	if (claim(d) != 0)
		return 1;
	printf("watching reg stream for %d s (Ctrl-C to stop early)...\n", secs);
	time_t deadline = time(NULL) + secs;
	while (time(NULL) < deadline) {
		drain_in(d->handle, EP_CMD_REPLY_IN, "reply", 200, 50, 1);
		drain_in(d->handle, EP_CMD_EVENT_IN, "event", 100, 5, 1);
	}
	release(d);
	return 0;
}

static void
usage(void)
{
	fputs("usage:\n"
	      "  ff-ctl probe           # drain IN, send REFRESH, drain again\n"
	      "  ff-ctl refresh         # send REFRESH command only\n"
	      "  ff-ctl read REG        # read REG by writing zero (placeholder)\n"
	      "  ff-ctl write REG VAL   # write VAL to REG (hex, e.g. 0x3055 0x1)\n"
	      "  ff-ctl dim on|off      # toggle CTLROOM_DIM (front-panel LED)\n"
	      "  ff-ctl watch [secs]    # print decoded register stream\n",
	      stderr);
}

int main(int argc, char *argv[])
{
	if (argc < 2) {
		usage();
		return 1;
	}

	struct ff_dev d;
	if (ff_open(&d) != 0)
		return 1;
	printf("device: %s  serial=%s\n", d.product, d.serial);

	int rc;
	const char *sub = argv[1];

	if (strcmp(sub, "probe") == 0) {
		rc = cmd_probe(&d);
	} else if (strcmp(sub, "refresh") == 0) {
		rc = cmd_refresh(&d);
	} else if (strcmp(sub, "write") == 0 && argc == 4) {
		uint16_t reg = (uint16_t)strtoul(argv[2], NULL, 0);
		uint16_t val = (uint16_t)strtoul(argv[3], NULL, 0);
		rc = cmd_write(&d, reg, val);
	} else if (strcmp(sub, "dim") == 0 && argc == 3) {
		int on = (strcmp(argv[2], "on") == 0);
		rc = cmd_dim(&d, on);
	} else if (strcmp(sub, "watch") == 0) {
		int secs = (argc == 3) ? atoi(argv[2]) : 5;
		rc = cmd_watch(&d, secs);
	} else {
		usage();
		rc = 1;
	}

	ff_close(&d);
	return rc ? 1 : 0;
}
