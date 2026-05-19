/*
 * ff-play — Stage 5: drive the UCX II's outputs.
 *
 * Two modes:
 *   ff-play -t SECS [-c CH] [-d DBFS] [-f HZ]
 *       generate a sine tone on a single channel
 *   ff-play -i FILE [-d DBFS]
 *       decode an audio file via gstreamer to float32 stereo @ 48 kHz and
 *       play on channels 0+1 (Analog 1+2 main monitors)
 *
 * Output is iso OUT on EP 0x0e (interface 0 alt 1), per-microframe layout:
 *   4-byte header (zero)
 *   ch0 sample 0..5  ch1 sample 0..5 ... ch19 sample 0..5     (block-interleaved)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE

#include "ff-usb.h"

#include <math.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define IF_AUDIO        0
#define AUDIO_ALT       1
#define EP_AUDIO_OUT    0x0e

#define NUM_TRANSFERS    8
#define PACKETS_PER_XFER 8
/* Match the IN layout: 4-byte header + 20 channels × 6 samples × 4 bytes
 * block-interleaved = 484 bytes per microframe. The IN max was 564 (=4 +
 * 7*80) but at 48 kHz we observed 99.9% of packets are 484 (6 samples).
 * OUT's higher max (588 vs 564) is probably for occasional 7-sample
 * microframes the host may need to send. */
#define OUT_CHANNELS     20
#define HDR_BYTES        4
#define BYTES_PER_FRAME  (OUT_CHANNELS * 4)
#define FRAMES_PER_PACKET 6
#define PKT_BYTES        (HDR_BYTES + FRAMES_PER_PACKET * BYTES_PER_FRAME)

static volatile sig_atomic_t got_sig = 0;
static void on_sig(int sig) { (void)sig; got_sig = 1; }

/* ---- audio source: tone generator OR pre-decoded music buffer ---- */

struct source {
	int   tone_mode;        /* 1 = generate tone, 0 = playback music */
	/* tone */
	int   channel;
	float freq_hz;
	double phase;
	/* music: stereo, float32, 48 kHz */
	float *music;
	size_t music_frames;
	size_t music_cursor;
	/* shared */
	float amp;
	float sample_rate;
	/* Per-microframe counter (RME UC-style: starts at 0x16, increments by
	 * the number of sample frames in each microframe sent). */
	uint32_t unk_id;
};

static struct source src;

static atomic_long packets_sent;
static atomic_long packets_error;
static atomic_int  running;

/* Decode a file with gstreamer to float32 stereo at the requested rate. */
static size_t
load_music(const char *path, int rate, float **out_buf)
{
	char cmd[2048];
	char esc[1024]; size_t e = 0;
	for (size_t i = 0; path[i] && e + 4 < sizeof esc; i++) {
		if (path[i] == '\'') { esc[e++]='\''; esc[e++]='\\'; esc[e++]='\''; esc[e++]='\''; }
		else esc[e++] = path[i];
	}
	esc[e] = 0;
	snprintf(cmd, sizeof cmd,
		"gst-launch-1.0 -q "
		"filesrc location='%s' "
		"! decodebin "
		"! audioconvert "
		"! audioresample "
		"! 'audio/x-raw,format=F32LE,channels=2,rate=%d' "
		"! fdsink fd=1 2>/dev/null",
		esc, rate);

	fprintf(stderr, "decoding via gstreamer at %d Hz: %s\n", rate, path);
	FILE *p = popen(cmd, "r");
	if (!p) { perror("popen gstreamer"); return 0; }

	size_t cap = (size_t)rate * 2 * 30;
	size_t n = 0;
	float *buf = malloc(cap * sizeof(float));
	if (!buf) { pclose(p); return 0; }
	while (1) {
		if (n == cap) {
			cap *= 2;
			float *nb = realloc(buf, cap * sizeof(float));
			if (!nb) { free(buf); pclose(p); return 0; }
			buf = nb;
		}
		size_t got = fread(buf + n, sizeof(float), cap - n, p);
		if (got == 0) break;
		n += got;
	}
	int rc = pclose(p);
	if (rc != 0) fprintf(stderr, "warning: gst-launch-1.0 exited %d\n", rc);

	size_t frames = n / 2;       /* stereo */
	fprintf(stderr, "loaded %zu stereo frames (%.2f s of audio at %d Hz)\n",
	        frames, (double)frames / rate, rate);
	*out_buf = buf;
	return frames;
}

/* Fill one iso OUT transfer's buffer. */
static void
fill_transfer(unsigned char *buf)
{
	float dphase = 2.0f * (float)M_PI * src.freq_hz / src.sample_rate;

	for (int p = 0; p < PACKETS_PER_XFER; p++) {
		unsigned char *pkt = buf + p * PKT_BYTES;
		/* Header = 4-byte counter LE32, incrementing by frames_per_packet.
		 * RME UC convention; UCX II may treat it the same way. */
		uint32_t id = src.unk_id;
		pkt[0] = (uint8_t)id;
		pkt[1] = (uint8_t)(id >> 8);
		pkt[2] = (uint8_t)(id >> 16);
		pkt[3] = (uint8_t)(id >> 24);
		src.unk_id += FRAMES_PER_PACKET;
		float *audio = (float *)(pkt + HDR_BYTES);
		memset(audio, 0, FRAMES_PER_PACKET * BYTES_PER_FRAME);

		/* Hypothesis: device expects 32-bit signed int audio, not float32 LE.
		 * The user reports distorted/hipassed/clipping playback when we
		 * send float — exactly the symptoms of float-as-int misread (small
		 * float deltas → huge int swings via IEEE 754 exponent).
		 *
		 * Convert each float sample to int32 with full-scale clamp. The
		 * iso buffer is uint8_t but we treat aliased uint32_t slots as
		 * int32 LE. */
		uint32_t *audio_i32 = (uint32_t *)audio;
		if (src.tone_mode) {
			uint32_t *cb = audio_i32 + src.channel * FRAMES_PER_PACKET;
			for (int s = 0; s < FRAMES_PER_PACKET; s++) {
				float v = src.amp * sinf((float)src.phase);
				if (v > 1.0f) v = 1.0f;
				if (v < -1.0f) v = -1.0f;
				int32_t iv = (int32_t)(v * 2147483647.0f);
				cb[s] = (uint32_t)iv;
				src.phase += dphase;
				if (src.phase > 2.0 * M_PI) src.phase -= 2.0 * M_PI;
			}
		} else {
			uint32_t *ch0 = audio_i32 + 0 * FRAMES_PER_PACKET;
			uint32_t *ch1 = audio_i32 + 1 * FRAMES_PER_PACKET;
			for (int s = 0; s < FRAMES_PER_PACKET; s++) {
				if (src.music_cursor < src.music_frames) {
					float vL = src.amp * src.music[src.music_cursor * 2 + 0];
					float vR = src.amp * src.music[src.music_cursor * 2 + 1];
					if (vL > 1.0f) vL = 1.0f; if (vL < -1.0f) vL = -1.0f;
					if (vR > 1.0f) vR = 1.0f; if (vR < -1.0f) vR = -1.0f;
					ch0[s] = (uint32_t)(int32_t)(vL * 2147483647.0f);
					ch1[s] = (uint32_t)(int32_t)(vR * 2147483647.0f);
					src.music_cursor++;
				} else {
					if (atomic_load(&running))
						atomic_store(&running, 0);
				}
			}
		}
	}
}

static void
out_cb(struct libusb_transfer *t)
{
	for (int p = 0; p < t->num_iso_packets; p++) {
		if (t->iso_packet_desc[p].status != LIBUSB_TRANSFER_COMPLETED)
			atomic_fetch_add(&packets_error, 1);
		atomic_fetch_add(&packets_sent, 1);
	}
	if (atomic_load(&running)) {
		fill_transfer(t->buffer);
		libusb_submit_transfer(t);
	}
}

static void
usage(void)
{
	fputs("usage: ff-play [options]\n"
	      "  -i FILE     decode FILE via gstreamer and play on ch 0+1 (stereo)\n"
	      "  -d DBFS     attenuation in dBFS (default -10)\n"
	      "  -c CH       channel for tone mode (default 0 = Analog 1)\n"
	      "  -f HZ       tone frequency (default 1000)\n"
	      "  -t SECS     duration for tone mode (default 5; ignored with -i)\n"
	      "  -r RATE     target device sample rate; gstreamer resamples to this\n"
	      "              and we send accordingly (default 48000)\n",
	      stderr);
}

int main(int argc, char *argv[])
{
	int   secs       = 5;
	int   channel    = 0;
	float dbfs       = -10.0f;
	float freq       = 1000.0f;
	int   rate       = 48000;
	const char *infile = NULL;

	int ai = 1;
	while (ai < argc) {
		if      (!strcmp(argv[ai], "-i") && ai + 1 < argc) infile = argv[++ai];
		else if (!strcmp(argv[ai], "-c") && ai + 1 < argc) channel = atoi(argv[++ai]);
		else if (!strcmp(argv[ai], "-d") && ai + 1 < argc) dbfs    = atof(argv[++ai]);
		else if (!strcmp(argv[ai], "-f") && ai + 1 < argc) freq    = atof(argv[++ai]);
		else if (!strcmp(argv[ai], "-t") && ai + 1 < argc) secs    = atoi(argv[++ai]);
		else if (!strcmp(argv[ai], "-r") && ai + 1 < argc) rate    = atoi(argv[++ai]);
		else if (!strcmp(argv[ai], "-h")) { usage(); return 0; }
		ai++;
	}
	if (channel < 0 || channel >= OUT_CHANNELS) {
		fprintf(stderr, "channel %d out of range 0..%d\n", channel, OUT_CHANNELS - 1);
		return 1;
	}

	src.tone_mode    = (infile == NULL);
	src.channel      = channel;
	src.freq_hz      = freq;
	src.amp          = powf(10.0f, dbfs / 20.0f);
	src.sample_rate  = (float)rate;
	src.phase        = 0.0;
	src.unk_id       = 0x16;       /* RME UC convention; matches agfline's reverse-engineered value. */

	if (infile) {
		src.music_frames = load_music(infile, rate, &src.music);
		if (src.music_frames == 0) {
			fprintf(stderr, "failed to decode %s\n", infile);
			return 1;
		}
		secs = (int)(src.music_frames / rate) + 2;
	}

	atomic_init(&packets_sent, 0);
	atomic_init(&packets_error, 0);
	atomic_init(&running, 1);

	struct ff_dev d;
	if (ff_open(&d) != 0) return 1;
	fprintf(stderr, "device: %s\n", d.product);
	if (src.tone_mode)
		fprintf(stderr, "tone: %.1f Hz at %.1f dBFS on ch %d for %d s\n",
		        freq, dbfs, channel, secs);
	else
		fprintf(stderr, "music: %s at %.1f dBFS on ch 0+1 (Analog 1+2)\n",
		        infile, dbfs);

	int rc = libusb_claim_interface(d.handle, IF_AUDIO);
	if (rc != 0) { fprintf(stderr, "claim: %s\n", ff_err(rc)); return 1; }
	rc = libusb_set_interface_alt_setting(d.handle, IF_AUDIO, AUDIO_ALT);
	if (rc != 0) { fprintf(stderr, "set_alt: %s\n", ff_err(rc)); return 1; }

	/* Init sequence ported from agfline's reverse-engineered UC driver.
	 * UCX II responds to the same vendor control transfers (confirmed:
	 * bRequest 0x1c returns firmware version, 0x10 returns rate setting,
	 * etc.) so the init flow should also work.
	 *
	 * Sequence:
	 *  1. hwInitHardware — 36 channel-enable transfers + SPDIF + global enable
	 *  2. hwSetSampleRate(48000) — two transfers with computed wValue/wIndex
	 *  3. hwMuteChannels(unmute) — open the playback path
	 *
	 * Each transfer is fire-and-forget; we print error counts and
	 * read back the rate setting at the end to verify. */
	fprintf(stderr, "sending init sequence (UC-style)...\n");
	int init_ok = 0, init_fail = 0;
	int rc2;
	#define CT(rt, req, val, idx) do { \
		rc2 = libusb_control_transfer(d.handle, (rt), (req), (val), (idx), NULL, 0, 500); \
		if (rc2 >= 0) init_ok++; else { init_fail++; \
			fprintf(stderr, "  ctrl(0x%02x,0x%02x,0x%04x,0x%04x) = %s\n", \
				(rt), (req), (val), (idx), ff_err(rc2)); } \
	} while (0)
	/* hwInitHardware: loop i=0..0x11, two transfers each (channel + channel+0x20) */
	for (int i = 0; i < 0x12; i++) {
		CT(0x40, 0x16, 0x0001, i);
		CT(0x40, 0x16, 0x0001, i + 0x20);
	}
	CT(0x40, 0x10, 0x0800, 0xb800);   /* SPDIF init */
	CT(0x40, 0x20, 0x0001, 0x0000);   /* global enable */

	/* hwSetSampleRate per UC formula. xRate is passthrough.
	 * Branch by rate: 32k/64k → flag=0 p2_wValue=0; 44.1k/88.2k/176.4k →
	 * flag=1 p2_wValue=0x10/0x10/0x10; 48k/96k/192k → flag=2 p2_wValue=0x20.
	 * productId 0x3f82 → p2_wIndex=0x30 (per UC product-id branch math).
	 * p1_wIwV = 0x5f5e10000000 / rate (integer division). */
	uint64_t p1 = 0x5f5e10000000ULL / (uint64_t)rate;
	uint16_t flag = 0x2;
	uint16_t p2_wValue = 0x20;
	uint16_t p2_wIndex = 0x30;
	if (rate == 44100 || rate == 88200 || rate == 176400) {
		flag = 1; p2_wValue = 0x10;
	} else if (rate == 32000 || rate == 64000 || rate == 128000) {
		flag = 0; p2_wValue = 0;
	}
	uint16_t sr_wValue = (uint16_t)((p1 & 0xffffffff) >> 16);
	uint16_t sr_wIndex = (uint16_t)((p1 & 0xff00) | flag);
	fprintf(stderr, "set sample rate 48000 -> p1=0x%08llx wValue=0x%04x wIndex=0x%04x\n",
	        (unsigned long long)p1, sr_wValue, sr_wIndex);
	CT(0x40, 0x1b, sr_wValue, sr_wIndex);
	CT(0x40, 0x10, p2_wValue, p2_wIndex);

	/* hwMuteChannels(unmute=1) per UC formula:
	 *   value=0x3ffff → wValue=0xf, wIndex=value*4=0xfffc, bRequest=0x14 */
	CT(0x40, 0x14, 0x000f, 0xfffc);

	fprintf(stderr, "init: %d ok, %d failed\n", init_ok, init_fail);

	/* Read back the rate to confirm something stuck. */
	unsigned char rb[4] = {0};
	int gr = libusb_control_transfer(d.handle, 0xc0, 0x10, 0x0000, 0x0000, rb, 4, 500);
	if (gr >= 0)
		fprintf(stderr, "post-init rate readback: %02x %02x %02x %02x\n",
		        rb[0], rb[1], rb[2], rb[3]);
	#undef CT

	signal(SIGINT, on_sig);
	signal(SIGTERM, on_sig);

	struct libusb_transfer *transfers[NUM_TRANSFERS] = {0};
	for (int i = 0; i < NUM_TRANSFERS; i++) {
		transfers[i] = libusb_alloc_transfer(PACKETS_PER_XFER);
		unsigned char *buf = malloc(PACKETS_PER_XFER * PKT_BYTES);
		if (!buf) { perror("malloc"); return 1; }
		fill_transfer(buf);
		libusb_fill_iso_transfer(transfers[i], d.handle, EP_AUDIO_OUT,
		                         buf, PACKETS_PER_XFER * PKT_BYTES,
		                         PACKETS_PER_XFER, out_cb, NULL, 1000);
		for (int p = 0; p < PACKETS_PER_XFER; p++)
			transfers[i]->iso_packet_desc[p].length = PKT_BYTES;
		rc = libusb_submit_transfer(transfers[i]);
		if (rc != 0) {
			fprintf(stderr, "submit_transfer[%d]: %s\n", i, ff_err(rc));
			atomic_store(&running, 0);
			break;
		}
	}

	struct timespec start;
	clock_gettime(CLOCK_MONOTONIC, &start);
	while (atomic_load(&running) && !got_sig) {
		struct timespec now;
		clock_gettime(CLOCK_MONOTONIC, &now);
		double elapsed = (now.tv_sec - start.tv_sec) +
		                 (now.tv_nsec - start.tv_nsec) / 1e9;
		if (elapsed >= secs) break;
		struct timeval tv = {0, 100 * 1000};
		libusb_handle_events_timeout_completed(d.ctx, &tv, NULL);
	}

	atomic_store(&running, 0);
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
	long sent = atomic_load(&packets_sent);
	long errs = atomic_load(&packets_error);
	fprintf(stderr, "%.3f s wall, %ld packets sent (%.0f Hz), %ld errors\n",
	        elapsed, sent, sent / elapsed, errs);

	libusb_set_interface_alt_setting(d.handle, IF_AUDIO, 0);
	libusb_release_interface(d.handle, IF_AUDIO);
	if (src.music) free(src.music);
	ff_close(&d);
	return 0;
}
