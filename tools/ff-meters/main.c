/*
 * ff-meters — print the UCX II's level meters from the EP 0x85 stream.
 *
 * No audio I/O. Just reads the 268-byte meter packets on interface 1,
 * decodes them per packet-type (5-state round-robin), and prints values
 * at the suspected output-meter positions so we can verify output levels
 * without playback.
 *
 * Per-packet layout (working hypothesis from earlier captures):
 *   bytes [0..263]  = 66 × 32-bit words (most positions zero in steady
 *                     state; specific positions hold meter values)
 *   bytes [264..267] = 4-byte sequence marker (0x11/0x22/0x33/0x55/0x66)
 *
 * Suspected positions (to verify):
 *   seq=0x11, positions 0,2,4,6,8,10,12,14 → input meters (input 0..7? RMS?)
 *   seq=0x11, positions 44..51             → output meters (analog 1..6 + phones 7..8)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#define _POSIX_C_SOURCE 200809L

#include "ff-usb.h"

#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <time.h>
#include <math.h>

static volatile sig_atomic_t stop = 0;
static void on_sig(int s) { (void)s; stop = 1; }

#define EP_METER  0x85
#define PKT_BYTES 268
#define HDR_WORDS 66

static const char *out_names[] = {
	"An1","An2","An3","An4","An5","An6","Ph7","Ph8",
};

int main(int argc, char *argv[])
{
	int hz = argc > 1 ? atoi(argv[1]) : 4;        /* update Hz */
	if (hz < 1) hz = 1;
	if (hz > 30) hz = 30;
	const int interval_ms = 1000 / hz;

	struct ff_dev d;
	if (ff_open(&d) != 0) return 1;
	if (libusb_claim_interface(d.handle, 1) != 0) {
		fprintf(stderr, "claim if1 failed\n");
		return 1;
	}
	signal(SIGINT, on_sig); signal(SIGTERM, on_sig);

	uint32_t latest_out[8] = {0};
	uint32_t latest_in[8] = {0};
	struct timespec last_print;
	clock_gettime(CLOCK_MONOTONIC, &last_print);

	unsigned char buf[1024];
	printf("\033[2J");   /* clear screen */
	while (!stop) {
		int got = 0;
		int rc = libusb_bulk_transfer(d.handle, EP_METER, buf, sizeof buf, &got, 100);
		if (rc != 0 && rc != LIBUSB_ERROR_TIMEOUT) break;
		if (got >= PKT_BYTES) {
			uint32_t seq = buf[264] | (buf[265]<<8) | (buf[266]<<16) | (buf[267]<<24);
			if (seq == 0x11111111) {
				/* Pull suspected output meter positions 44..51 and
				 * input meter positions 0,2,4,6,8,10,12,14. */
				for (int i = 0; i < 8; i++) {
					int w = 44 + i;
					latest_out[i] = (uint32_t)buf[w*4]      |
					                ((uint32_t)buf[w*4+1]<<8) |
					                ((uint32_t)buf[w*4+2]<<16) |
					                ((uint32_t)buf[w*4+3]<<24);
				}
				for (int i = 0; i < 8; i++) {
					int w = 2 + i*2;   /* 2,4,6,8,10,12,14,16 */
					latest_in[i] = (uint32_t)buf[w*4]      |
					               ((uint32_t)buf[w*4+1]<<8) |
					               ((uint32_t)buf[w*4+2]<<16) |
					               ((uint32_t)buf[w*4+3]<<24);
				}
			}
		}

		struct timespec now;
		clock_gettime(CLOCK_MONOTONIC, &now);
		long elapsed_ms = (now.tv_sec - last_print.tv_sec) * 1000 +
		                  (now.tv_nsec - last_print.tv_nsec) / 1000000;
		if (elapsed_ms >= interval_ms) {
			printf("\033[H\033[K");   /* home + clear-line */
			printf("UCX II meters (seq=0x11 packets)\n\n");
			printf("OUT  (pos 44..51, hypothesized analog 1..6 + phones 7..8):\n");
			for (int i = 0; i < 8; i++) {
				/* Try interpretations: int32 magnitude → dBFS */
				double v_abs = (double)latest_out[i];
				double db_int32 = v_abs > 0 ? 20.0 * log10(v_abs / 2147483648.0) : -INFINITY;
				printf("  %s  raw=0x%08x  (%10u)  as-int32-dB=%7.2f\n",
				       out_names[i], latest_out[i], latest_out[i], db_int32);
			}
			printf("\nIN   (pos 0,2,..,14, hypothesized input 0..7):\n");
			for (int i = 0; i < 8; i++) {
				printf("  in%d raw=0x%08x  (%10u)\n",
				       i, latest_in[i], latest_in[i]);
			}
			fflush(stdout);
			last_print = now;
		}
	}

	libusb_release_interface(d.handle, 1);
	ff_close(&d);
	printf("\n");
	return 0;
}
