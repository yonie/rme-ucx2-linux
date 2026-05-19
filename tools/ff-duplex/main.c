/*
 * ff-duplex — Stage 5: simultaneous iso IN + iso OUT on interface 0.
 *
 * Claims interface 0 alt 1 once, then submits both iso OUT (on EP 0x0e,
 * carrying a generated test tone) and iso IN (on EP 0x8f, capturing all
 * 20 input channels to WAV). This proves we can drive playback while
 * recording, and lets us check for any internal device loopback paths
 * (e.g., where outputting on Analog 1 also shows up on an input channel
 * via TotalMix routing).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#define _POSIX_C_SOURCE 200809L

#include "ff-usb.h"

#include <math.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define IF_AUDIO         0
#define AUDIO_ALT        1
#define EP_AUDIO_OUT     0x0e
#define EP_AUDIO_IN      0x8f

#define NUM_TRANSFERS    8
#define PACKETS_PER_XFER 8

#define IN_CHANNELS      20
#define OUT_CHANNELS     20
#define HDR_BYTES        4
#define BYTES_PER_FRAME  (OUT_CHANNELS * 4)
#define FRAMES_PER_PACKET 6
#define OUT_PKT_BYTES    (HDR_BYTES + FRAMES_PER_PACKET * BYTES_PER_FRAME)
#define IN_MAX_PKT       564

static volatile sig_atomic_t got_sig = 0;
static void on_sig(int sig) { (void)sig; got_sig = 1; }

struct state {
	/* OUT */
	int   out_channel;
	float freq_hz;
	float amp;
	float sample_rate;
	double phase;
	/* IN */
	FILE *wav;
	double sumsq[IN_CHANNELS];
	atomic_long in_frames;
	atomic_long in_bad;
	/* shared */
	atomic_long out_pkts;
	atomic_long in_pkts;
	atomic_long out_errs;
	atomic_long in_errs;
	atomic_int  running;
};

static struct state s;

/* Block interleaving: 6 contiguous samples per channel within each microframe. */
static void
fill_out(unsigned char *buf)
{
	float dphase = 2.0f * (float)M_PI * s.freq_hz / s.sample_rate;
	for (int p = 0; p < PACKETS_PER_XFER; p++) {
		unsigned char *pkt = buf + p * OUT_PKT_BYTES;
		memset(pkt, 0, OUT_PKT_BYTES);
		float *audio = (float *)(pkt + HDR_BYTES);
		float *ch_block = audio + s.out_channel * FRAMES_PER_PACKET;
		for (int sm = 0; sm < FRAMES_PER_PACKET; sm++) {
			ch_block[sm] = s.amp * sinf((float)s.phase);
			s.phase += dphase;
			if (s.phase > 2.0 * M_PI) s.phase -= 2.0 * M_PI;
		}
	}
}

static void
out_cb(struct libusb_transfer *t)
{
	for (int p = 0; p < t->num_iso_packets; p++) {
		if (t->iso_packet_desc[p].status != LIBUSB_TRANSFER_COMPLETED)
			atomic_fetch_add(&s.out_errs, 1);
		atomic_fetch_add(&s.out_pkts, 1);
	}
	if (atomic_load(&s.running)) {
		fill_out(t->buffer);
		libusb_submit_transfer(t);
	}
}

static void
in_cb(struct libusb_transfer *t)
{
	for (int p = 0; p < t->num_iso_packets; p++) {
		struct libusb_iso_packet_descriptor *pd = &t->iso_packet_desc[p];
		atomic_fetch_add(&s.in_pkts, 1);
		if (pd->status != LIBUSB_TRANSFER_COMPLETED) {
			atomic_fetch_add(&s.in_errs, 1);
			continue;
		}
		int len = pd->actual_length;
		if (len < HDR_BYTES || ((len - HDR_BYTES) % BYTES_PER_FRAME) != 0) {
			atomic_fetch_add(&s.in_bad, 1);
			continue;
		}
		int n_frames = (len - HDR_BYTES) / BYTES_PER_FRAME;
		if (n_frames == 0) continue;

		unsigned char *data = libusb_get_iso_packet_buffer_simple(t, p);
		float *audio = (float *)(data + HDR_BYTES);
		/* Block interleaving: each channel's n_frames samples are contiguous. */
		for (int c = 0; c < IN_CHANNELS; c++) {
			for (int f = 0; f < n_frames; f++) {
				float v = audio[c * n_frames + f];
				s.sumsq[c] += (double)v * v;
			}
		}
		/* Transpose to standard interleaving for the WAV. */
		if (s.wav) {
			float tmp[IN_CHANNELS];
			for (int f = 0; f < n_frames; f++) {
				for (int c = 0; c < IN_CHANNELS; c++)
					tmp[c] = audio[c * n_frames + f];
				fwrite(tmp, 4, IN_CHANNELS, s.wav);
			}
		}
		atomic_fetch_add(&s.in_frames, n_frames);
	}
	if (atomic_load(&s.running))
		libusb_submit_transfer(t);
}

static void
write_wav_header(FILE *f, int sample_rate, int channels)
{
	uint8_t h[44] = {0};
	uint32_t byte_rate = sample_rate * channels * 4;
	uint16_t block_align = channels * 4;
	memcpy(h + 0, "RIFF", 4);
	memcpy(h + 8, "WAVE", 4);
	memcpy(h + 12, "fmt ", 4);
	h[16] = 16; h[20] = 3; h[22] = (uint8_t)channels;
	h[23] = (uint8_t)(channels >> 8);
	h[24] = (uint8_t)sample_rate; h[25] = (uint8_t)(sample_rate >> 8);
	h[26] = (uint8_t)(sample_rate >> 16); h[27] = (uint8_t)(sample_rate >> 24);
	h[28] = (uint8_t)byte_rate; h[29] = (uint8_t)(byte_rate >> 8);
	h[30] = (uint8_t)(byte_rate >> 16); h[31] = (uint8_t)(byte_rate >> 24);
	h[32] = (uint8_t)block_align; h[33] = (uint8_t)(block_align >> 8);
	h[34] = 32;
	memcpy(h + 36, "data", 4);
	fwrite(h, 1, 44, f);
}

static void
patch_wav_header(FILE *f, uint32_t data_bytes)
{
	uint32_t riff = 36 + data_bytes;
	uint8_t b[4];
	b[0] = riff; b[1] = riff >> 8; b[2] = riff >> 16; b[3] = riff >> 24;
	fseek(f, 4, SEEK_SET); fwrite(b, 1, 4, f);
	b[0] = data_bytes; b[1] = data_bytes >> 8;
	b[2] = data_bytes >> 16; b[3] = data_bytes >> 24;
	fseek(f, 40, SEEK_SET); fwrite(b, 1, 4, f);
}

int main(int argc, char *argv[])
{
	int   secs       = 3;
	int   channel    = 0;
	float dbfs       = -10.0f;
	float freq       = 1000.0f;
	const char *wav_path = NULL;

	int ai = 1;
	while (ai < argc) {
		if      (!strcmp(argv[ai], "-c") && ai + 1 < argc) channel = atoi(argv[++ai]);
		else if (!strcmp(argv[ai], "-d") && ai + 1 < argc) dbfs    = atof(argv[++ai]);
		else if (!strcmp(argv[ai], "-f") && ai + 1 < argc) freq    = atof(argv[++ai]);
		else if (!strcmp(argv[ai], "-t") && ai + 1 < argc) secs    = atoi(argv[++ai]);
		else if (!strcmp(argv[ai], "-o") && ai + 1 < argc) wav_path = argv[++ai];
		else if (!strcmp(argv[ai], "-h")) {
			fputs("usage: ff-duplex [-c CH] [-d DBFS] [-f HZ] [-t SECS] [-o WAV]\n",
			      stderr); return 0;
		}
		ai++;
	}

	s.out_channel = channel;
	s.freq_hz = freq;
	s.amp = powf(10.0f, dbfs / 20.0f);
	s.sample_rate = 48000.0f;
	atomic_init(&s.running, 1);

	if (wav_path) {
		s.wav = fopen(wav_path, "wb+");
		if (!s.wav) { perror(wav_path); return 1; }
		write_wav_header(s.wav, 48000, IN_CHANNELS);
	}

	struct ff_dev d;
	if (ff_open(&d) != 0) return 1;
	fprintf(stderr, "device: %s\n", d.product);
	fprintf(stderr, "play %.1f Hz @ %.1f dBFS on ch %d  |  capture 20ch%s for %d s\n",
	        freq, dbfs, channel, wav_path ? wav_path : " (no WAV)", secs);

	int rc = libusb_claim_interface(d.handle, IF_AUDIO);
	if (rc != 0) { fprintf(stderr, "claim: %s\n", ff_err(rc)); return 1; }
	rc = libusb_set_interface_alt_setting(d.handle, IF_AUDIO, AUDIO_ALT);
	if (rc != 0) { fprintf(stderr, "set_alt: %s\n", ff_err(rc)); return 1; }

	signal(SIGINT, on_sig); signal(SIGTERM, on_sig);

	struct libusb_transfer *out_x[NUM_TRANSFERS] = {0};
	struct libusb_transfer *in_x[NUM_TRANSFERS]  = {0};

	for (int i = 0; i < NUM_TRANSFERS; i++) {
		/* OUT */
		out_x[i] = libusb_alloc_transfer(PACKETS_PER_XFER);
		unsigned char *ob = malloc(PACKETS_PER_XFER * OUT_PKT_BYTES);
		fill_out(ob);
		libusb_fill_iso_transfer(out_x[i], d.handle, EP_AUDIO_OUT,
		                         ob, PACKETS_PER_XFER * OUT_PKT_BYTES,
		                         PACKETS_PER_XFER, out_cb, NULL, 1000);
		for (int p = 0; p < PACKETS_PER_XFER; p++)
			out_x[i]->iso_packet_desc[p].length = OUT_PKT_BYTES;
		rc = libusb_submit_transfer(out_x[i]);
		if (rc != 0) { fprintf(stderr, "OUT submit[%d]: %s\n", i, ff_err(rc)); break; }

		/* IN */
		in_x[i] = libusb_alloc_transfer(PACKETS_PER_XFER);
		unsigned char *ib = malloc(PACKETS_PER_XFER * IN_MAX_PKT);
		libusb_fill_iso_transfer(in_x[i], d.handle, EP_AUDIO_IN,
		                         ib, PACKETS_PER_XFER * IN_MAX_PKT,
		                         PACKETS_PER_XFER, in_cb, NULL, 1000);
		libusb_set_iso_packet_lengths(in_x[i], IN_MAX_PKT);
		rc = libusb_submit_transfer(in_x[i]);
		if (rc != 0) { fprintf(stderr, "IN submit[%d]: %s\n", i, ff_err(rc)); break; }
	}

	struct timespec start; clock_gettime(CLOCK_MONOTONIC, &start);
	while (atomic_load(&s.running) && !got_sig) {
		struct timespec now; clock_gettime(CLOCK_MONOTONIC, &now);
		double elapsed = (now.tv_sec - start.tv_sec) +
		                 (now.tv_nsec - start.tv_nsec) / 1e9;
		if (elapsed >= secs) break;
		struct timeval tv = {0, 50 * 1000};
		libusb_handle_events_timeout_completed(d.ctx, &tv, NULL);
	}
	atomic_store(&s.running, 0);
	for (int i = 0; i < NUM_TRANSFERS; i++) {
		if (out_x[i]) libusb_cancel_transfer(out_x[i]);
		if (in_x[i])  libusb_cancel_transfer(in_x[i]);
	}
	for (int n = 0; n < 100; n++) {
		struct timeval tv = {0, 50 * 1000};
		libusb_handle_events_timeout_completed(d.ctx, &tv, NULL);
	}
	for (int i = 0; i < NUM_TRANSFERS; i++) {
		if (out_x[i]) { free(out_x[i]->buffer); libusb_free_transfer(out_x[i]); }
		if (in_x[i])  { free(in_x[i]->buffer);  libusb_free_transfer(in_x[i]); }
	}

	long in_frames = atomic_load(&s.in_frames);
	long in_pkts   = atomic_load(&s.in_pkts);
	long out_pkts  = atomic_load(&s.out_pkts);
	struct timespec now; clock_gettime(CLOCK_MONOTONIC, &now);
	double elapsed = (now.tv_sec - start.tv_sec) +
	                 (now.tv_nsec - start.tv_nsec) / 1e9;
	(void)elapsed;
	static const char *names[IN_CHANNELS] = {
		"Mic/Line 1","Mic/Line 2","Inst/Line 3","Inst/Line 4",
		"Analog 5","Analog 6","Analog 7","Analog 8",
		"SPDIF L","SPDIF R","AES L","AES R",
		"ADAT 1","ADAT 2","ADAT 3","ADAT 4","ADAT 5","ADAT 6","ADAT 7","ADAT 8",
	};
	fprintf(stderr, "\nOUT: %ld pkts (%ld errs)   IN: %ld pkts (%ld errs, %ld bad)\n",
	        out_pkts, atomic_load(&s.out_errs),
	        in_pkts, atomic_load(&s.in_errs), atomic_load(&s.in_bad));
	fprintf(stderr, "captured %ld sample frames\n\n", in_frames);
	fprintf(stderr, "per-channel input RMS / dBFS:\n");
	for (int c = 0; c < IN_CHANNELS; c++) {
		double rms = in_frames ? sqrt(s.sumsq[c] / in_frames) : 0;
		double db = 20.0 * log10(rms + 1e-30);
		fprintf(stderr, "  ch%2d %-14s  rms=%.9f  dBFS=%7.2f%s\n",
		        c, names[c], rms, db, db > -60 ? "  <-- signal" : "");
	}

	if (s.wav) {
		uint32_t data_bytes = (uint32_t)(in_frames * IN_CHANNELS * 4);
		patch_wav_header(s.wav, data_bytes);
		fclose(s.wav);
	}

	libusb_set_interface_alt_setting(d.handle, IF_AUDIO, 0);
	libusb_release_interface(d.handle, IF_AUDIO);
	ff_close(&d);
	return 0;
}
