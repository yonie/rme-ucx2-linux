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
#include "ff-channels.h"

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
 * PACKETS_PER_XFER microframe-sized packets. 8 × 8 packets = 64 microframes
 * = 8 ms of headroom — enough to keep the kernel from underrunning while
 * we process callbacks. */
#define NUM_TRANSFERS    8
#define PACKETS_PER_XFER 8

/* Max packet size at alt 1, per our descriptor dump. */
#define MAX_PKT_BYTES   564

/* Per-microframe layout at alt 1 (1x rate, 44.1/48 kHz):
 *   4-byte header (frame counter? status?)  +
 *   N sample-frames of 20 channels x 4 bytes (float32 LE)
 * Total = 4 + N*80, where N ∈ {0, 5, 6, 7}. Observed packet sizes 4, 404,
 * 484, 564 all match this. The device varies N per microframe to maintain
 * phase lock with USB SoF (implicit feedback). */
#define IN_CHANNELS    20
#define HDR_BYTES      4
/* one "frame" = one sample across all channels, 4 bytes per channel */
#define BYTES_PER_FRAME (IN_CHANNELS * 4)

struct capture {
	FILE *out;
	int wav_mode;                  /* 1 = write WAV; 0 = raw bytes */
	atomic_long packets_total;
	atomic_long bytes_total;
	atomic_long packets_error;
	atomic_long audio_frames;      /* sample frames written (across channels) */
	atomic_long bad_size;          /* packets with size not matching 4 + N*80 */
	atomic_int  running;
	atomic_long size_hist[2048];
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
		int len = pd->actual_length;

		if (cap.wav_mode) {
			/* Validate packet shape: must be 4 + N*80 with N in {0,5,6,7}. */
			if (len >= HDR_BYTES && ((len - HDR_BYTES) % BYTES_PER_FRAME) == 0) {
				int n_frames = (len - HDR_BYTES) / BYTES_PER_FRAME;
				if (n_frames > 0 && cap.out) {
					/* Iso payload is block-interleaved: per microframe,
					 * ch0 s0..s(N-1), ch1 s0..s(N-1), ..., ch19 s0..s(N-1).
					 * Transpose to standard interleaving before writing
					 * to WAV. */
					float *src = (float *)(data + HDR_BYTES);
					float tmp[IN_CHANNELS];
					for (int f = 0; f < n_frames; f++) {
						for (int c = 0; c < IN_CHANNELS; c++)
							tmp[c] = src[c * n_frames + f];
						fwrite(tmp, 4, IN_CHANNELS, cap.out);
					}
				}
				atomic_fetch_add(&cap.audio_frames, n_frames);
			} else if (len > 0) {
				atomic_fetch_add(&cap.bad_size, 1);
			}
		} else if (len > 0 && cap.out) {
			fwrite(data, 1, len, cap.out);
		}

		atomic_fetch_add(&cap.bytes_total, len);
		atomic_fetch_add(&cap.packets_total, 1);
		if (len < 2048)
			atomic_fetch_add(&cap.size_hist[len], 1);
	}
	if (atomic_load(&cap.running)) {
		int rc = libusb_submit_transfer(t);
		if (rc != 0) {
			fprintf(stderr, "resubmit: %s\n", ff_err(rc));
			atomic_store(&cap.running, 0);
		}
	}
}

/* Write a 44-byte WAV header. We patch in the data length after capture
 * by seeking back. Float32 LE, 20 channels, 48 kHz (TBD for alt 2/3). */
static void
write_wav_header(FILE *f, int sample_rate, int channels)
{
	uint8_t h[44] = {0};
	uint32_t byte_rate = sample_rate * channels * 4;
	uint16_t block_align = channels * 4;
	memcpy(h + 0,  "RIFF", 4);
	/* h[4..7] = file size - 8, patched at end */
	memcpy(h + 8,  "WAVE", 4);
	memcpy(h + 12, "fmt ", 4);
	h[16] = 16; h[17] = 0; h[18] = 0; h[19] = 0;   /* fmt chunk size = 16 */
	h[20] = 3;  h[21] = 0;                         /* format = IEEE float */
	h[22] = (uint8_t)channels;       h[23] = (uint8_t)(channels >> 8);
	h[24] = (uint8_t)sample_rate;    h[25] = (uint8_t)(sample_rate >> 8);
	h[26] = (uint8_t)(sample_rate >> 16); h[27] = (uint8_t)(sample_rate >> 24);
	h[28] = (uint8_t)byte_rate;      h[29] = (uint8_t)(byte_rate >> 8);
	h[30] = (uint8_t)(byte_rate >> 16); h[31] = (uint8_t)(byte_rate >> 24);
	h[32] = (uint8_t)block_align;    h[33] = (uint8_t)(block_align >> 8);
	h[34] = 32; h[35] = 0;                         /* bits per sample */
	memcpy(h + 36, "data", 4);
	/* h[40..43] = data length, patched at end */
	fwrite(h, 1, 44, f);
}

static void
patch_wav_header(FILE *f, uint32_t data_bytes)
{
	uint32_t riff_size = 36 + data_bytes;
	uint8_t buf[4];
	buf[0] = (uint8_t)riff_size; buf[1] = (uint8_t)(riff_size >> 8);
	buf[2] = (uint8_t)(riff_size >> 16); buf[3] = (uint8_t)(riff_size >> 24);
	fseek(f, 4, SEEK_SET);
	fwrite(buf, 1, 4, f);
	buf[0] = (uint8_t)data_bytes; buf[1] = (uint8_t)(data_bytes >> 8);
	buf[2] = (uint8_t)(data_bytes >> 16); buf[3] = (uint8_t)(data_bytes >> 24);
	fseek(f, 40, SEEK_SET);
	fwrite(buf, 1, 4, f);
}

static void
usage(void)
{
	fputs("usage: ff-capture [--wav | --raw] [seconds] [outfile]\n"
	      "  --wav  write 20-channel 48 kHz float32 WAV (default if outfile ends .wav)\n"
	      "  --raw  write raw bytes as received\n"
	      "  default: 2 seconds, stdout\n",
	      stderr);
}

int main(int argc, char *argv[])
{
	int wav_mode = -1;   /* auto: based on filename */
	int secs = 2;
	const char *outpath = "-";

	int ai = 1;
	while (ai < argc) {
		if (!strcmp(argv[ai], "--wav"))      { wav_mode = 1; ai++; }
		else if (!strcmp(argv[ai], "--raw")) { wav_mode = 0; ai++; }
		else if (!strcmp(argv[ai], "-h"))    { usage(); return 0; }
		else break;
	}
	if (ai < argc) { secs = atoi(argv[ai++]); }
	if (ai < argc) { outpath = argv[ai++]; }
	if (wav_mode == -1) {
		const char *dot = strrchr(outpath, '.');
		wav_mode = (dot && !strcmp(dot, ".wav")) ? 1 : 0;
	}

	atomic_init(&cap.packets_total, 0);
	atomic_init(&cap.bytes_total, 0);
	atomic_init(&cap.packets_error, 0);
	atomic_init(&cap.audio_frames, 0);
	atomic_init(&cap.bad_size, 0);
	atomic_init(&cap.running, 1);
	cap.wav_mode = wav_mode;
	cap.out = strcmp(outpath, "-") == 0 ? stdout : fopen(outpath, "wb+");
	if (!cap.out) {
		perror(outpath);
		return 1;
	}
	if (cap.wav_mode) {
		if (cap.out == stdout) {
			fprintf(stderr, "WAV mode requires a file path (cannot seek stdout)\n");
			return 1;
		}
		write_wav_header(cap.out, 48000, IN_CHANNELS);
		fprintf(stderr, "writing WAV (20ch, 48 kHz, float32 LE) to %s\n", outpath);
	} else {
		fprintf(stderr, "writing raw iso bytes to %s\n", outpath);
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
	long frames = atomic_load(&cap.audio_frames);
	long bad = atomic_load(&cap.bad_size);
	fprintf(stderr, "%.3f s: %ld pkts (%.0f Hz), %ld bytes (%.2f MB/s), %ld errors\n",
	        elapsed, pkts, pkts / elapsed,
	        bytes, bytes / elapsed / 1e6, errs);
	if (cap.wav_mode) {
		fprintf(stderr, "audio: %ld sample frames (%.1f kHz effective), %ld misshaped packets\n",
		        frames, frames / elapsed / 1000.0, bad);
		long data_bytes = frames * IN_CHANNELS * 4;
		patch_wav_header(cap.out, (uint32_t)data_bytes);
	}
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
