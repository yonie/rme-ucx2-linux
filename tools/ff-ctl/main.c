/*
 * ff-ctl — Stage 2 first-round-trip probe.
 *
 * Claims interface 1 on the UCX II (the bulk register channel), sends a
 * REFRESH command to make the device dump its full register state, and
 * reads back whatever shows up on EP 0x8d (synchronous response) and
 * EP 0x85 (async event stream) for a short window.
 *
 * The hypothesis: in non-CC mode, the bulk EP carries the same 4-byte
 * commands that oscmix wraps in SysEx on MIDI Port 2 in CC mode, but
 * stripped of the SysEx envelope and base128 packing. So a single
 * 4-byte payload is the smallest valid write.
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

/* IF 1 endpoints (see docs/descriptor-dump.txt). */
#define IF_REGCMD        1
#define EP_CMD_OUT       0x0c   /* host -> device, register writes */
#define EP_CMD_REPLY_IN  0x8d   /* device -> host, synchronous reply */
#define EP_CMD_EVENT_IN  0x85   /* device -> host, async event/notify */

/* UCX II's REFRESH command — write `refresh sentinel` to reg `refresh trigger`
 * and the device dumps its complete register state back. Both values
 * straight from vendor/oscmix/device_ffucxii.c.
 */
#define REG_REFRESH      0x3E04
#define VAL_REFRESH      0x67CD

/* Build a 4-byte little-endian RME register-write command.
 * Same parity calculation as vendor/oscmix/oscmix.c:setreg() so the device
 * accepts it. Resulting popcount of the 32-bit word is always odd. */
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

/* Decode an incoming 4-byte command-word back to (reg, val).
 * Matches vendor/oscmix/oscmix.c:handleregs() — reg in bits 16..30, val in
 * bits 0..15 (sign-extended), bit 31 is parity. */
static void
unpack_cmd(const unsigned char buf[4], uint16_t *reg, int16_t *val)
{
	uint32_t w = (uint32_t)buf[0] |
	             ((uint32_t)buf[1] << 8) |
	             ((uint32_t)buf[2] << 16) |
	             ((uint32_t)buf[3] << 24);
	*reg = (uint16_t)((w >> 16) & 0x7fff);
	*val = (int16_t)(w & 0xffff);   /* sign-extends naturally on assignment */
}

static void
hexdump(const unsigned char *p, int n)
{
	for (int i = 0; i < n; i++) {
		printf("%02x%s",
		       p[i],
		       (i % 16 == 15 || i == n - 1) ? "\n" : " ");
	}
}

static int
drain_in(libusb_device_handle *h, uint8_t ep, const char *label,
         int timeout_ms, int max_reads)
{
	unsigned char buf[1024];
	int reads = 0;
	int total_bytes = 0;

	while (reads < max_reads) {
		int got = 0;
		int rc = libusb_bulk_transfer(h, ep, buf, sizeof buf, &got, timeout_ms);
		if (rc == LIBUSB_ERROR_TIMEOUT) {
			if (reads == 0)
				printf("[%s EP 0x%02x] no data (timeout after %d ms)\n",
				       label, ep, timeout_ms);
			break;
		}
		if (rc != 0) {
			printf("[%s EP 0x%02x] error: %s\n", label, ep, ff_err(rc));
			return rc;
		}
		printf("[%s EP 0x%02x] %d bytes:\n", label, ep, got);
		hexdump(buf, got);

		/* If the payload looks like a stream of 4-byte commands, decode. */
		if (got > 0 && (got % 4) == 0) {
			printf("    as register updates:\n");
			for (int i = 0; i < got; i += 4) {
				uint16_t reg;
				int16_t val;
				unpack_cmd(buf + i, &reg, &val);
				printf("      reg=0x%04x val=0x%04x (%d)\n",
				       reg, (uint16_t)val, val);
			}
		}
		total_bytes += got;
		reads++;
	}
	return total_bytes;
}

static int
do_probe(struct ff_dev *d)
{
	int rc;

	/* IF 2 (USB-MIDI) is bound by the kernel; auto-detach as we touch IF 1. */
	rc = libusb_claim_interface(d->handle, IF_REGCMD);
	if (rc != 0) {
		fprintf(stderr, "claim_interface(%d): %s\n", IF_REGCMD, ff_err(rc));
		return rc;
	}

	/* IF 1 has no alt settings other than 0; no set_interface_alt_setting call
	 * is required — but issue one anyway to make sure the device is in a
	 * known state. */
	rc = libusb_set_interface_alt_setting(d->handle, IF_REGCMD, 0);
	if (rc != 0)
		fprintf(stderr, "set_alt(%d,0): %s (continuing)\n", IF_REGCMD, ff_err(rc));

	/* Step 1: drain both IN endpoints first, in case the device pushed
	 * any initial state on attach. Short timeouts — we expect nothing yet. */
	puts("--- step 1: drain IN endpoints before sending anything ---");
	drain_in(d->handle, EP_CMD_REPLY_IN, "reply", 100, 5);
	drain_in(d->handle, EP_CMD_EVENT_IN, "event", 100, 5);

	/* Step 2: send the REFRESH command. */
	unsigned char cmd[4];
	pack_cmd(cmd, REG_REFRESH, VAL_REFRESH);
	printf("\n--- step 2: send REFRESH (reg=0x%04x val=0x%04x) ---\n",
	       REG_REFRESH, VAL_REFRESH);
	printf("wire bytes: ");
	hexdump(cmd, 4);

	int wrote = 0;
	rc = libusb_bulk_transfer(d->handle, EP_CMD_OUT, cmd, sizeof cmd,
	                          &wrote, 1000);
	if (rc != 0) {
		fprintf(stderr, "bulk OUT EP 0x%02x: %s\n", EP_CMD_OUT, ff_err(rc));
		libusb_release_interface(d->handle, IF_REGCMD);
		return rc;
	}
	printf("wrote %d bytes OK\n", wrote);

	/* Step 3: collect everything coming back, for ~1 second. */
	puts("\n--- step 3: drain IN endpoints after REFRESH ---");
	drain_in(d->handle, EP_CMD_REPLY_IN, "reply", 500, 50);
	drain_in(d->handle, EP_CMD_EVENT_IN, "event", 200, 50);

	libusb_release_interface(d->handle, IF_REGCMD);
	return 0;
}

int main(void)
{
	struct ff_dev d;
	if (ff_open(&d) != 0)
		return 1;
	printf("device: %s %s  serial=%s  bcd=0x%04x\n\n",
	       d.manufacturer, d.product, d.serial, d.bcd_device);

	int rc = do_probe(&d);
	ff_close(&d);
	return rc == 0 ? 0 : 1;
}
