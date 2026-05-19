/*
 * ff-play — Stage 5: drive the UCX II's outputs via iso OUT on EP 0x0e.
 *
 * Generates a 1 kHz sine on a chosen output channel at a chosen level and
 * sends it as 32-bit float on iso OUT EP 0x0e (interface 0 alt 1). All
 * other channels are silenced.
 *
 * Per-microframe layout for OUT (hypothesis, mirroring IN):
 *   4-byte header (zero) + 20 channels x 6 samples x 4 bytes float32 LE
 *   = 484 bytes per microframe at 1x rate. The OUT EP advertises 588 max
 *   per microframe (vs IN's 564); the extra 24 bytes are most likely for
 *   occasional 7-sample microframes to keep sync.
 *
 * Default: -10 dBFS, 1 kHz, channel 0 (Analog 1), 5 seconds.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE

#include "ff-usb.h"

#include <math.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define IF_AUDIO        0
#define AUDIO_ALT       1
#define EP_AUDIO_OUT    0x0e

#define NUM_TRANSFERS    8
#define PACKETS_PER_XFER 8
#define MAX_PKT_BYTES    588

#define OUT_CHANNELS     20
#define HDR_BYTES        4
#define BYTES_PER_FRAME  (OUT_CHANNELS * 4)
#define DEFAULT_FRAMES_PER_PACKET 6      /* 4 + 6*80 = 484 bytes */
#define DEFAULT_PKT_BYTES (HDR_BYTES + DEFAULT_FRAMES_PER_PACKET * BYTES_PER_FRAME)

static volatile sig_atomic_t got_sig = 0;
static void on_sig(int sig) { (void)sig; got_sig = 1; }

struct play_state {
	int   channel;        /* which output channel gets the tone */
	float freq_hz;
	float amp;            /* linear, e.g. 10^(-10/20) */
	float sample_rate;
	double phase;         /* radians, accumulates across microframes */
	atomic_long packets_sent;
	atomic_long packets_error;
	atomic_int  running;
};

static struct play_state ps;

/* Fill one iso OUT transfer's buffer with audio for PACKETS_PER_XFER
 * consecutive microframes, advancing the sine phase as we go.
 *
 * Per-microframe layout (block-interleaved, confirmed empirically from
 * the IN stream):
 *   4-byte header
 *   ch0 sample 0  ch0 sample 1  ch0 sample 2  ch0 sample 3  ch0 sample 4  ch0 sample 5
 *   ch1 sample 0  ...                                                     ch1 sample 5
 *   ...
 *   ch19 sample 0 ...                                                     ch19 sample 5
 */
static void
fill_transfer(unsigned char *buf)
{
	float dphase = 2.0f * (float)M_PI * ps.freq_hz / ps.sample_rate;

	for (int p = 0; p < PACKETS_PER_XFER; p++) {
		unsigned char *pkt = buf + p * DEFAULT_PKT_BYTES;
		pkt[0] = pkt[1] = pkt[2] = pkt[3] = 0;
		float *audio = (float *)(pkt + HDR_BYTES);
		memset(audio, 0, DEFAULT_FRAMES_PER_PACKET * BYTES_PER_FRAME);
		/* Block layout: 6 contiguous samples per channel. Write sine into
		 * the selected channel's 6-sample block; other channels stay zero. */
		float *ch_block = audio + ps.channel * DEFAULT_FRAMES_PER_PACKET;
		for (int s = 0; s < DEFAULT_FRAMES_PER_PACKET; s++) {
			ch_block[s] = ps.amp * sinf((float)ps.phase);
			ps.phase += dphase;
			if (ps.phase > 2.0 * M_PI)
				ps.phase -= 2.0 * M_PI;
		}
	}
}

static void
out_cb(struct libusb_transfer *t)
{
	for (int p = 0; p < t->num_iso_packets; p++) {
		struct libusb_iso_packet_descriptor *pd = &t->iso_packet_desc[p];
		if (pd->status != LIBUSB_TRANSFER_COMPLETED)
			atomic_fetch_add(&ps.packets_error, 1);
		atomic_fetch_add(&ps.packets_sent, 1);
	}
	if (atomic_load(&ps.running)) {
		fill_transfer(t->buffer);
		int rc = libusb_submit_transfer(t);
		if (rc != 0) {
			fprintf(stderr, "resubmit: %s\n", ff_err(rc));
			atomic_store(&ps.running, 0);
		}
	}
}

int main(int argc, char *argv[])
{
	int   secs       = 5;
	int   channel    = 0;
	float dbfs       = -10.0f;
	float freq       = 1000.0f;

	int ai = 1;
	while (ai < argc) {
		if (!strcmp(argv[ai], "-c") && ai + 1 < argc) { channel = atoi(argv[++ai]); }
		else if (!strcmp(argv[ai], "-d") && ai + 1 < argc) { dbfs = atof(argv[++ai]); }
		else if (!strcmp(argv[ai], "-f") && ai + 1 < argc) { freq = atof(argv[++ai]); }
		else if (!strcmp(argv[ai], "-t") && ai + 1 < argc) { secs = atoi(argv[++ai]); }
		else if (!strcmp(argv[ai], "-h")) {
			fputs("usage: ff-play [-c CH] [-d DBFS] [-f HZ] [-t SECS]\n"
			      "  -c CH    channel index 0..19 (default 0 = Analog 1)\n"
			      "  -d DBFS  level in dBFS (default -10)\n"
			      "  -f HZ    sine frequency (default 1000)\n"
			      "  -t SECS  duration (default 5)\n",
			      stderr);
			return 0;
		}
		ai++;
	}
	if (channel < 0 || channel >= OUT_CHANNELS) {
		fprintf(stderr, "channel out of range: %d\n", channel);
		return 1;
	}

	ps.channel    = channel;
	ps.freq_hz    = freq;
	ps.amp        = powf(10.0f, dbfs / 20.0f);
	ps.sample_rate = 48000.0f;
	ps.phase      = 0.0;
	atomic_init(&ps.packets_sent, 0);
	atomic_init(&ps.packets_error, 0);
	atomic_init(&ps.running, 1);

	static const char *channel_names[OUT_CHANNELS] = {
		"Analog 1","Analog 2","Analog 3","Analog 4","Analog 5","Analog 6",
		"Phones 7","Phones 8","SPDIF L","SPDIF R","AES L","AES R",
		"ADAT 1","ADAT 2","ADAT 3","ADAT 4","ADAT 5","ADAT 6","ADAT 7","ADAT 8",
	};

	struct ff_dev d;
	if (ff_open(&d) != 0)
		return 1;
	fprintf(stderr, "device: %s\n", d.product);
	fprintf(stderr, "playing %.1f Hz sine at %.1f dBFS on ch %d (%s) for %d s\n",
	        freq, dbfs, channel, channel_names[channel], secs);
	fprintf(stderr, "press Ctrl-C to stop early\n");

	int rc = libusb_claim_interface(d.handle, IF_AUDIO);
	if (rc != 0) {
		fprintf(stderr, "claim_interface: %s\n", ff_err(rc));
		ff_close(&d); return 1;
	}
	rc = libusb_set_interface_alt_setting(d.handle, IF_AUDIO, AUDIO_ALT);
	if (rc != 0) {
		fprintf(stderr, "set_alt: %s\n", ff_err(rc));
		libusb_release_interface(d.handle, IF_AUDIO);
		ff_close(&d); return 1;
	}

	signal(SIGINT, on_sig);
	signal(SIGTERM, on_sig);

	struct libusb_transfer *transfers[NUM_TRANSFERS] = {0};
	for (int i = 0; i < NUM_TRANSFERS; i++) {
		transfers[i] = libusb_alloc_transfer(PACKETS_PER_XFER);
		unsigned char *buf = malloc(PACKETS_PER_XFER * DEFAULT_PKT_BYTES);
		if (!buf) { perror("malloc"); return 1; }
		fill_transfer(buf);
		libusb_fill_iso_transfer(transfers[i], d.handle, EP_AUDIO_OUT,
		                         buf, PACKETS_PER_XFER * DEFAULT_PKT_BYTES,
		                         PACKETS_PER_XFER, out_cb, NULL, 1000);
		for (int p = 0; p < PACKETS_PER_XFER; p++)
			transfers[i]->iso_packet_desc[p].length = DEFAULT_PKT_BYTES;
		rc = libusb_submit_transfer(transfers[i]);
		if (rc != 0) {
			fprintf(stderr, "submit_transfer[%d]: %s\n", i, ff_err(rc));
			atomic_store(&ps.running, 0);
			break;
		}
	}

	struct timespec start;
	clock_gettime(CLOCK_MONOTONIC, &start);
	while (atomic_load(&ps.running) && !got_sig) {
		struct timespec now;
		clock_gettime(CLOCK_MONOTONIC, &now);
		double elapsed = (now.tv_sec - start.tv_sec) +
		                 (now.tv_nsec - start.tv_nsec) / 1e9;
		if (elapsed >= secs) break;
		struct timeval tv = {0, 100 * 1000};
		libusb_handle_events_timeout_completed(d.ctx, &tv, NULL);
	}

	atomic_store(&ps.running, 0);
	fprintf(stderr, "stopping, draining...\n");
	for (int i = 0; i < NUM_TRANSFERS; i++)
		if (transfers[i]) libusb_cancel_transfer(transfers[i]);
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
	long sent = atomic_load(&ps.packets_sent);
	long errs = atomic_load(&ps.packets_error);
	fprintf(stderr, "%.3f s, %ld packets sent (%.0f Hz), %ld errors\n",
	        elapsed, sent, sent / elapsed, errs);

	libusb_set_interface_alt_setting(d.handle, IF_AUDIO, 0);
	libusb_release_interface(d.handle, IF_AUDIO);
	ff_close(&d);
	return 0;
}
