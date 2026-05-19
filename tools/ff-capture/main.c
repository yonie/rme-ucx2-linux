/*
 * ff-capture — Stage 4: dump raw isochronous audio from the UCX II.
 *
 * Claims interface 0 alt 1 (the 1x sample rate audio setting, 588 B OUT /
 * 564 B IN per microframe), submits a ring of isochronous IN transfers on
 * EP 0x8f, and writes the received bytes to stdout (or to a file). Prints
 * timing/throughput stats to stderr.
 *
 * Designed for protocol analysis: just observe what the device sends.
 * Per-microframe framing, sample format, and channel layout are decoded
 * offline from the capture.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#define _POSIX_C_SOURCE 200809L

#include "ff-usb.h"

#include <errno.h>
#include <inttypes.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define IF_AUDIO        0
#define AUDIO_ALT       1
#define EP_AUDIO_IN     0x8f

/* Iso ring shape. NUM_TRANSFERS outstanding transfers, each carrying
 * PACKETS_PER_XFER microframe-sized packets. 4 × 8 packets = 32 microframes
 * = 4 ms of headroom — enough to keep the kernel from underrunning while
 * we process callbacks. */
#define NUM_TRANSFERS    8
#define PACKETS_PER_XFER 8

/* Max packet size at alt 1, per our descriptor dump. */
#define MAX_PKT_BYTES   564

struct capture {
	FILE *out;
	atomic_long packets_total;
	atomic_long bytes_total;
	atomic_long packets_error;
	atomic_int  running;
	atomic_long size_hist[2048];   /* count of packets at each byte size */
};

static struct capture cap;
static volatile sig_atomic_t got_sig = 0;

static void on_sig(int sig) { (void)sig; got_sig = 1; }

static void
iso_cb(struct libusb_transfer *t)
{
	for (int p = 0; p < t->num_iso_packets; p++) {
		struct libusb_iso_packet_descriptor *pd = &t->iso_packet_desc[p];
		if (pd->status != LIBUSB_TRANSFER_COMPLETED) {
			atomic_fetch_add(&cap.packets_error, 1);
			continue;
		}
		unsigned char *data = libusb_get_iso_packet_buffer_simple(t, p);
		if (pd->actual_length > 0 && cap.out)
			fwrite(data, 1, pd->actual_length, cap.out);
		atomic_fetch_add(&cap.bytes_total, pd->actual_length);
		atomic_fetch_add(&cap.packets_total, 1);
		if (pd->actual_length < 2048)
			atomic_fetch_add(&cap.size_hist[pd->actual_length], 1);
	}
	if (atomic_load(&cap.running)) {
		int rc = libusb_submit_transfer(t);
		if (rc != 0) {
			fprintf(stderr, "resubmit: %s\n", ff_err(rc));
			atomic_store(&cap.running, 0);
		}
	}
}

int main(int argc, char *argv[])
{
	int secs = (argc > 1) ? atoi(argv[1]) : 1;
	const char *outpath = (argc > 2) ? argv[2] : "-";

	atomic_init(&cap.packets_total, 0);
	atomic_init(&cap.bytes_total, 0);
	atomic_init(&cap.packets_error, 0);
	atomic_init(&cap.running, 1);
	cap.out = strcmp(outpath, "-") == 0 ? stdout : fopen(outpath, "wb");
	if (!cap.out) {
		perror(outpath);
		return 1;
	}

	struct ff_dev d;
	if (ff_open(&d) != 0)
		return 1;
	fprintf(stderr, "device: %s  serial=%s\n", d.product, d.serial);

	int rc = libusb_claim_interface(d.handle, IF_AUDIO);
	if (rc != 0) {
		fprintf(stderr, "claim_interface(%d): %s\n", IF_AUDIO, ff_err(rc));
		ff_close(&d);
		return 1;
	}
	rc = libusb_set_interface_alt_setting(d.handle, IF_AUDIO, AUDIO_ALT);
	if (rc != 0) {
		fprintf(stderr, "set_alt(%d, %d): %s\n", IF_AUDIO, AUDIO_ALT, ff_err(rc));
		libusb_release_interface(d.handle, IF_AUDIO);
		ff_close(&d);
		return 1;
	}
	fprintf(stderr, "interface %d alt %d active; EP 0x%02x maxpkt=%d\n",
	        IF_AUDIO, AUDIO_ALT, EP_AUDIO_IN, MAX_PKT_BYTES);

	signal(SIGINT, on_sig);
	signal(SIGTERM, on_sig);

	struct libusb_transfer *transfers[NUM_TRANSFERS] = {0};
	for (int i = 0; i < NUM_TRANSFERS; i++) {
		transfers[i] = libusb_alloc_transfer(PACKETS_PER_XFER);
		if (!transfers[i]) {
			fprintf(stderr, "alloc_transfer: out of memory\n");
			return 1;
		}
		unsigned char *buf = malloc(PACKETS_PER_XFER * MAX_PKT_BYTES);
		if (!buf) { perror("malloc"); return 1; }
		libusb_fill_iso_transfer(transfers[i], d.handle, EP_AUDIO_IN,
		                         buf, PACKETS_PER_XFER * MAX_PKT_BYTES,
		                         PACKETS_PER_XFER, iso_cb, NULL, 1000);
		libusb_set_iso_packet_lengths(transfers[i], MAX_PKT_BYTES);
		rc = libusb_submit_transfer(transfers[i]);
		if (rc != 0) {
			fprintf(stderr, "submit_transfer[%d]: %s\n", i, ff_err(rc));
			atomic_store(&cap.running, 0);
			break;
		}
	}

	struct timespec start;
	clock_gettime(CLOCK_MONOTONIC, &start);
	fprintf(stderr, "capturing for ~%d s (Ctrl-C to stop early)...\n", secs);

	while (atomic_load(&cap.running) && !got_sig) {
		struct timespec now;
		clock_gettime(CLOCK_MONOTONIC, &now);
		double elapsed = (now.tv_sec - start.tv_sec) +
		                 (now.tv_nsec - start.tv_nsec) / 1e9;
		if (elapsed >= secs)
			break;
		struct timeval tv = {0, 100 * 1000};
		libusb_handle_events_timeout_completed(d.ctx, &tv, NULL);
	}

	atomic_store(&cap.running, 0);
	fprintf(stderr, "stopping; draining %d outstanding transfers...\n",
	        NUM_TRANSFERS);

	/* Cancel and wait for completion. */
	for (int i = 0; i < NUM_TRANSFERS; i++)
		if (transfers[i])
			libusb_cancel_transfer(transfers[i]);
	/* Pump events until all transfers have called back. */
	for (int n = 0; n < 100; n++) {
		struct timeval tv = {0, 50 * 1000};
		libusb_handle_events_timeout_completed(d.ctx, &tv, NULL);
	}
	for (int i = 0; i < NUM_TRANSFERS; i++) {
		if (transfers[i]) {
			free(transfers[i]->buffer);
			libusb_free_transfer(transfers[i]);
		}
	}

	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	double elapsed = (now.tv_sec - start.tv_sec) +
	                 (now.tv_nsec - start.tv_nsec) / 1e9;
	long pkts = atomic_load(&cap.packets_total);
	long bytes = atomic_load(&cap.bytes_total);
	long errs = atomic_load(&cap.packets_error);
	fprintf(stderr, "%.3f s: %ld pkts (%.0f Hz), %ld bytes (%.2f MB/s), %ld errors\n",
	        elapsed, pkts, pkts / elapsed,
	        bytes, bytes / elapsed / 1e6, errs);
	fprintf(stderr, "packet size distribution (size: count):\n");
	for (int s = 0; s < 2048; s++) {
		long c = atomic_load(&cap.size_hist[s]);
		if (c > 0)
			fprintf(stderr, "  %4d: %ld\n", s, c);
	}

	/* Restore alt 0 (idle) so we leave the device in a clean state. */
	libusb_set_interface_alt_setting(d.handle, IF_AUDIO, 0);
	libusb_release_interface(d.handle, IF_AUDIO);
	if (cap.out && cap.out != stdout)
		fclose(cap.out);
	ff_close(&d);
	return 0;
}
