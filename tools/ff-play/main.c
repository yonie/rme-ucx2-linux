/*
 * ff-play — Stage 5: drive the UCX II's outputs with implicit-feedback sync.
 *
 * Modes:
 *   ff-play -t SECS [-c CH] [-d DBFS] [-f HZ]  generate sine tone on a channel
 *   ff-play -i FILE [-d DBFS]                  decode an audio file via gstreamer
 *
 * Output: iso OUT on EP 0x0e (interface 0 alt 1). Packet format:
 *   12-byte header (counter LE32 + 8 zero bytes)
 *   24 channels × N samples × 4 bytes float32 LE, STANDARD interleaving
 *
 * Implicit feedback: also opens iso IN on EP 0x8f alongside OUT. The IN
 * packet sizes reflect the device's true clock (5/6/7 samples per
 * microframe). We track the imbalance between samples received and sent,
 * and adjust OUT packet sample count between 5 and 6 to keep them
 * matched. (OUT can't go to 7: max packet 588 = 12 + 24×6×4.)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE

#include "ff-usb.h"
#include "ff-channels.h"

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
#define EP_AUDIO_IN     0x8f

/* Default sizes — overridable via -b which sets PACKETS_PER_XFER. */
static int g_num_transfers   = 8;
static int g_packets_per_xfer = 8;
static int g_implicit_fb     = 0;   /* off by default; -F enables */
#define NUM_TRANSFERS    g_num_transfers
#define PACKETS_PER_XFER g_packets_per_xfer

/* OUT packet shape — chosen by command-line: */
/*   --fmt 24x12  : 12-byte header + 24 channels × 6 samples × 4 = 588 bytes  */
/*   --fmt 20x4   : 4-byte header + 20 channels × N samples × 4 = up to 564   */
static int g_out_channels = 24;
static int g_out_hdr      = 12;
static int g_trailing_hdr = 0;  /* leading default — trailing caused clipping in music */
#define OUT_CHANNELS      g_out_channels
#define OUT_HDR           g_out_hdr
#define OUT_FRAME_BYTES   (OUT_CHANNELS * 4)
#define OUT_NOMINAL_FRAMES 6
/* Allocate max possible packet size = 588 bytes regardless of format */
#define OUT_BUFFER_MAX    588

/* IN packet shape — 564-byte max */
#define IN_CHANNELS      20
#define IN_HDR           4
#define IN_FRAME_BYTES   (IN_CHANNELS * 4)
#define IN_MAX_FRAMES    7
#define IN_MAX_PKT       (IN_HDR + IN_MAX_FRAMES * IN_FRAME_BYTES)         /* 564 */

static volatile sig_atomic_t got_sig = 0;
static void on_sig(int sig) { (void)sig; got_sig = 1; }

struct source {
	int   tone_mode;
	int   channel;
	float freq_hz;
	double phase;
	float *music;
	size_t music_frames;
	size_t music_cursor;
	float amp;
	float sample_rate;
	uint32_t unk_id;
	int   layout;           /* 0=block, 1=standard (default) */
};

static struct source src;

static atomic_long out_packets;
static atomic_long out_errors;
static atomic_long in_packets;
static atomic_long in_errors;
static atomic_long in_total_samples;
static atomic_long out_total_samples;
static atomic_int  running;

/* Capture-to-WAV state (optional, enabled by -o). Writes block→standard
 * transposed float32 LE mono of IN ch 0 (Mic/Line 1) since that's the
 * common diagnostic channel. */
static FILE *g_cap_wav = NULL;
static atomic_long g_cap_frames;

/* Choose how many frames to put in the next OUT packet, using IN-vs-OUT
 * imbalance to track the device's true clock.
 *
 * If we've sent fewer samples than IN has produced, the device wants
 * more from us — send 6. If we're slightly ahead, send 5 to slow down.
 * The "slightly ahead" threshold is small (a fraction of a frame's worth)
 * so the loop reacts quickly but doesn't oscillate.
 */
static int
choose_out_frames(void)
{
	if (!g_implicit_fb)
		return OUT_NOMINAL_FRAMES;
	long in_n  = atomic_load(&in_total_samples);
	long out_n = atomic_load(&out_total_samples);
	long diff  = out_n - in_n;
	/* Wider threshold so we don't oscillate (each change is a sub-sample
	 * timing perturbation; too many of them sound like coloration). */
	if (diff > 48) return 5;
	return OUT_NOMINAL_FRAMES;
}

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

	size_t frames = n / 2;
	fprintf(stderr, "loaded %zu stereo frames (%.2f s at %d Hz)\n",
	        frames, (double)frames / rate, rate);
	*out_buf = buf;
	return frames;
}

/* Fill one iso OUT transfer (PACKETS_PER_XFER microframes). Returns
 * the per-packet sample counts used so the caller can update transfer
 * iso_packet_desc[p].length. */
static void
fill_out_transfer(struct libusb_transfer *t)
{
	float dphase = 2.0f * (float)M_PI * src.freq_hz / src.sample_rate;
	unsigned char *buf = t->buffer;

	int total_buf_off = 0;
	for (int p = 0; p < t->num_iso_packets; p++) {
		int n_frames = choose_out_frames();
		int pkt_bytes = OUT_HDR + n_frames * OUT_FRAME_BYTES;

		unsigned char *pkt = buf + total_buf_off;
		memset(pkt, 0, pkt_bytes);

		/* Header position: bytes [0..OUT_HDR) for leading (default), or
		 * bytes [pkt_bytes-OUT_HDR..pkt_bytes) for trailing. */
		int hdr_off = g_trailing_hdr ? (pkt_bytes - OUT_HDR) : 0;
		uint32_t id = src.unk_id;
		pkt[hdr_off + 0] = (uint8_t)id;
		pkt[hdr_off + 1] = (uint8_t)(id >> 8);
		pkt[hdr_off + 2] = (uint8_t)(id >> 16);
		pkt[hdr_off + 3] = (uint8_t)(id >> 24);
		src.unk_id += n_frames;

		float *audio = (float *)(pkt + (g_trailing_hdr ? 0 : OUT_HDR));
		if (src.tone_mode) {
			for (int s = 0; s < n_frames; s++) {
				float v = src.amp * sinf((float)src.phase);
				int idx = src.layout == 1
				          ? s * OUT_CHANNELS + src.channel
				          : src.channel * n_frames + s;
				audio[idx] = v;
				src.phase += dphase;
				if (src.phase > 2.0 * M_PI) src.phase -= 2.0 * M_PI;
			}
		} else {
			for (int s = 0; s < n_frames; s++) {
				if (src.music_cursor < src.music_frames) {
					float vL = src.amp * src.music[src.music_cursor * 2];
					float vR = src.amp * src.music[src.music_cursor * 2 + 1];
					int il = src.layout == 1
					         ? s * OUT_CHANNELS + 0
					         : 0 * n_frames + s;
					int ir = src.layout == 1
					         ? s * OUT_CHANNELS + 1
					         : 1 * n_frames + s;
					audio[il] = vL;
					audio[ir] = vR;
					src.music_cursor++;
				} else {
					if (atomic_load(&running))
						atomic_store(&running, 0);
				}
			}
		}

		/* Pre-set the iso packet length for THIS submission's accounting.
		 * (Not the per-packet "actual_length" — that's set by the kernel
		 * on completion.) The host-side length must be set before submit. */
		t->iso_packet_desc[p].length = pkt_bytes;
		total_buf_off += pkt_bytes;
		atomic_fetch_add(&out_total_samples, n_frames);
	}
	t->length = total_buf_off;
}

static void
out_cb(struct libusb_transfer *t)
{
	for (int p = 0; p < t->num_iso_packets; p++) {
		if (t->iso_packet_desc[p].status != LIBUSB_TRANSFER_COMPLETED)
			atomic_fetch_add(&out_errors, 1);
		atomic_fetch_add(&out_packets, 1);
	}
	if (atomic_load(&running)) {
		fill_out_transfer(t);
		libusb_submit_transfer(t);
	}
}

static void
in_cb(struct libusb_transfer *t)
{
	for (int p = 0; p < t->num_iso_packets; p++) {
		struct libusb_iso_packet_descriptor *pd = &t->iso_packet_desc[p];
		atomic_fetch_add(&in_packets, 1);
		if (pd->status != LIBUSB_TRANSFER_COMPLETED) {
			atomic_fetch_add(&in_errors, 1);
			continue;
		}
		int len = pd->actual_length;
		if (len >= IN_HDR && ((len - IN_HDR) % IN_FRAME_BYTES) == 0) {
			int frames = (len - IN_HDR) / IN_FRAME_BYTES;
			atomic_fetch_add(&in_total_samples, frames);
			if (g_cap_wav && frames > 0) {
				/* IN is block-interleaved: ch0 samples 0..N-1 are at the
				 * start of the audio payload. */
				unsigned char *data = libusb_get_iso_packet_buffer_simple(t, p);
				float *audio = (float *)(data + IN_HDR);
				/* Write ch 0's N samples (first N floats). */
				fwrite(audio, sizeof(float), frames, g_cap_wav);
				atomic_fetch_add(&g_cap_frames, frames);
			}
		}
	}
	if (atomic_load(&running))
		libusb_submit_transfer(t);
}

static void
write_wav_header_mono(FILE *f, int rate)
{
	uint8_t h[44] = {0};
	uint32_t byte_rate = rate * 4;
	memcpy(h + 0, "RIFF", 4);
	memcpy(h + 8, "WAVE", 4);
	memcpy(h + 12, "fmt ", 4);
	h[16] = 16; h[20] = 3;       /* IEEE float */
	h[22] = 1;                   /* mono */
	h[24] = rate; h[25] = rate >> 8; h[26] = rate >> 16; h[27] = rate >> 24;
	h[28] = byte_rate; h[29] = byte_rate >> 8;
	h[30] = byte_rate >> 16; h[31] = byte_rate >> 24;
	h[32] = 4;                   /* block_align mono float = 4 */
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

static void
usage(void)
{
	fputs("usage: ff-play [options]\n"
	      "  -i FILE     decode FILE via gstreamer and play on ch 0+1 (stereo)\n"
	      "  -d DBFS     attenuation in dBFS (default -10)\n"
	      "  -c CH       channel for tone mode (default 0 = Analog 1)\n"
	      "  -f HZ       tone frequency (default 1000)\n"
	      "  -t SECS     duration for tone mode (default 5; ignored with -i)\n"
	      "  -r RATE     target sample rate (default 48000)\n"
	      "  -l LAYOUT   block | standard (default standard)\n"
	      "  -b N        packets per iso transfer (default 8; 32→~32ms buffer)\n"
	      "  -F          enable implicit feedback (default off — fixed 6/microframe)\n"
	      "  -o WAV      capture IN ch 0 (Mic 1) to mono WAV for analysis\n"
	      "  --fmt FMT   OUT packet format: 24x12 (default) or 20x4 (mirrors IN)\n"
	      "  --leading-hdr / --trailing-hdr   where to place the 12-byte header\n"
	      "                                   (default: trailing — per spectral measurement)\n",
	      stderr);
}

int main(int argc, char *argv[])
{
	int   secs       = 5;
	int   channel    = 0;
	float dbfs       = -10.0f;
	float freq       = 1000.0f;
	int   rate       = 48000;
	int   layout     = 1;          /* default standard — block caused worse audio per user listening */
	const char *infile = NULL;
	const char *capwav = NULL;

	int ai = 1;
	while (ai < argc) {
		if      (!strcmp(argv[ai], "-i") && ai + 1 < argc) infile = argv[++ai];
		else if (!strcmp(argv[ai], "-c") && ai + 1 < argc) channel = atoi(argv[++ai]);
		else if (!strcmp(argv[ai], "-d") && ai + 1 < argc) dbfs    = atof(argv[++ai]);
		else if (!strcmp(argv[ai], "-f") && ai + 1 < argc) freq    = atof(argv[++ai]);
		else if (!strcmp(argv[ai], "-t") && ai + 1 < argc) secs    = atoi(argv[++ai]);
		else if (!strcmp(argv[ai], "-r") && ai + 1 < argc) rate    = atoi(argv[++ai]);
		else if (!strcmp(argv[ai], "-l") && ai + 1 < argc) {
			const char *L = argv[++ai];
			layout = (!strcmp(L, "standard") || !strcmp(L, "std")) ? 1 : 0;
		}
		else if (!strcmp(argv[ai], "-b") && ai + 1 < argc) g_packets_per_xfer = atoi(argv[++ai]);
		else if (!strcmp(argv[ai], "-F")) g_implicit_fb = 1;
		else if (!strcmp(argv[ai], "-o") && ai + 1 < argc) capwav = argv[++ai];
		else if (!strcmp(argv[ai], "--fmt") && ai + 1 < argc) {
			const char *fmt = argv[++ai];
			if (!strcmp(fmt, "24x12")) { g_out_channels = 24; g_out_hdr = 12; }
			else if (!strcmp(fmt, "20x4"))  { g_out_channels = 20; g_out_hdr = 4; }
			else fprintf(stderr, "unknown --fmt %s; use 24x12 or 20x4\n", fmt);
		}
		else if (!strcmp(argv[ai], "--trailing-hdr")) g_trailing_hdr = 1;
		else if (!strcmp(argv[ai], "--leading-hdr"))  g_trailing_hdr = 0;
		else if (!strcmp(argv[ai], "-h")) { usage(); return 0; }
		ai++;
	}
	if (g_packets_per_xfer < 1) g_packets_per_xfer = 8;
	if (g_packets_per_xfer > 256) g_packets_per_xfer = 256;

	src.tone_mode = (infile == NULL);
	src.channel = channel;
	src.freq_hz = freq;
	src.amp = powf(10.0f, dbfs / 20.0f);
	src.sample_rate = (float)rate;
	src.phase = 0.0;
	src.unk_id = 0x16;
	src.layout = layout;

	if (infile) {
		src.music_frames = load_music(infile, rate, &src.music);
		if (src.music_frames == 0) return 1;
		secs = (int)(src.music_frames / rate) + 2;
	}

	if (capwav) {
		g_cap_wav = fopen(capwav, "wb+");
		if (!g_cap_wav) { perror(capwav); return 1; }
		write_wav_header_mono(g_cap_wav, rate);
		atomic_init(&g_cap_frames, 0);
		fprintf(stderr, "capturing IN ch 0 (mic) to %s (mono float32 @ %d Hz)\n",
		        capwav, rate);
	}

	atomic_init(&out_packets, 0);
	atomic_init(&out_errors, 0);
	atomic_init(&in_packets, 0);
	atomic_init(&in_errors, 0);
	atomic_init(&in_total_samples, 0);
	atomic_init(&out_total_samples, 0);
	atomic_init(&running, 1);

	struct ff_dev d;
	if (ff_open(&d) != 0) return 1;
	fprintf(stderr, "device: %s\n", d.product);
	if (src.tone_mode)
		fprintf(stderr, "tone: %.1f Hz at %.1f dBFS on ch %d (%s) for %d s (layout=%s)\n",
		        freq, dbfs, channel, ff_out_names[channel], secs,
		        layout == 1 ? "standard" : "block");
	else
		fprintf(stderr, "music: %s at %.1f dBFS on ch 0+1 (%s + %s) (layout=%s)\n",
		        infile, dbfs, ff_out_names[0], ff_out_names[1],
		        layout == 1 ? "standard" : "block");

	int rc = libusb_claim_interface(d.handle, IF_AUDIO);
	if (rc != 0) { fprintf(stderr, "claim: %s\n", ff_err(rc)); return 1; }
	rc = libusb_set_interface_alt_setting(d.handle, IF_AUDIO, AUDIO_ALT);
	if (rc != 0) { fprintf(stderr, "set_alt: %s\n", ff_err(rc)); return 1; }

	/* UC-style init sequence */
	fprintf(stderr, "sending init...\n");
	int init_ok = 0, init_fail = 0;
	#define CT(rt, req, val, idx) do { \
		int r = libusb_control_transfer(d.handle, (rt), (req), (val), (idx), NULL, 0, 500); \
		if (r >= 0) init_ok++; else init_fail++; \
	} while (0)
	for (int i = 0; i < 0x12; i++) {
		CT(0x40, 0x16, 0x0001, i);
		CT(0x40, 0x16, 0x0001, i + 0x20);
	}
	CT(0x40, 0x10, 0x0800, 0xb800);
	CT(0x40, 0x20, 0x0001, 0x0000);
	uint64_t p1 = 0x5f5e10000000ULL / (uint64_t)rate;
	uint16_t flag = 0x2, p2_wValue = 0x20, p2_wIndex = 0x30;
	if (rate == 44100 || rate == 88200 || rate == 176400) { flag = 1; p2_wValue = 0x10; }
	else if (rate == 32000 || rate == 64000 || rate == 128000) { flag = 0; p2_wValue = 0; }
	CT(0x40, 0x1b, (uint16_t)((p1 & 0xffffffff) >> 16), (uint16_t)((p1 & 0xff00) | flag));
	CT(0x40, 0x10, p2_wValue, p2_wIndex);
	/* UCX II uses unmute mask 0x3fffffff. Apply UC's hwMuteChannels
	 * second-branch encoding (which is the branch UC and UCX II both
	 * take per kext disassembly):
	 *   wIndex = (value << 14) & 0xffff
	 *   wValue = (value >> 2)  & 0xffff
	 * For 0x3fffffff:
	 *   wIndex = 0xc000  (NOT 0xfffc — that was the first branch's formula
	 *                     applied wrongly to the wrong value)
	 *   wValue = 0xffff
	 * Re-verified 2026-05-19 vs agfline's hwMuteChannels.c lines 70-95 +
	 * disassembly of UCX II kext branch at performAudioEngineStart 0xa7a8. */
	CT(0x40, 0x14, 0xffff, 0xc000);
	#undef CT
	fprintf(stderr, "init: %d ok, %d failed\n", init_ok, init_fail);

	signal(SIGINT, on_sig);
	signal(SIGTERM, on_sig);

	/* Allocate IN and OUT transfer rings. */
	struct libusb_transfer *out_x[NUM_TRANSFERS];
	struct libusb_transfer *in_x[NUM_TRANSFERS];
	memset(out_x, 0, sizeof out_x);
	memset(in_x, 0, sizeof in_x);
	for (int i = 0; i < NUM_TRANSFERS; i++) {
		out_x[i] = libusb_alloc_transfer(PACKETS_PER_XFER);
		unsigned char *ob = malloc(PACKETS_PER_XFER * OUT_BUFFER_MAX);
		libusb_fill_iso_transfer(out_x[i], d.handle, EP_AUDIO_OUT,
		                         ob, PACKETS_PER_XFER * OUT_BUFFER_MAX,
		                         PACKETS_PER_XFER, out_cb, NULL, 1000);
		fill_out_transfer(out_x[i]);
		rc = libusb_submit_transfer(out_x[i]);
		if (rc != 0) { fprintf(stderr, "OUT submit: %s\n", ff_err(rc)); break; }

		in_x[i] = libusb_alloc_transfer(PACKETS_PER_XFER);
		unsigned char *ib = malloc(PACKETS_PER_XFER * IN_MAX_PKT);
		libusb_fill_iso_transfer(in_x[i], d.handle, EP_AUDIO_IN,
		                         ib, PACKETS_PER_XFER * IN_MAX_PKT,
		                         PACKETS_PER_XFER, in_cb, NULL, 1000);
		libusb_set_iso_packet_lengths(in_x[i], IN_MAX_PKT);
		rc = libusb_submit_transfer(in_x[i]);
		if (rc != 0) { fprintf(stderr, "IN submit: %s\n", ff_err(rc)); break; }
	}

	struct timespec start;
	clock_gettime(CLOCK_MONOTONIC, &start);
	while (atomic_load(&running) && !got_sig) {
		struct timespec now;
		clock_gettime(CLOCK_MONOTONIC, &now);
		double elapsed = (now.tv_sec - start.tv_sec) +
		                 (now.tv_nsec - start.tv_nsec) / 1e9;
		if (elapsed >= secs) break;
		struct timeval tv = {0, 50 * 1000};
		libusb_handle_events_timeout_completed(d.ctx, &tv, NULL);
	}
	atomic_store(&running, 0);
	for (int i = 0; i < NUM_TRANSFERS; i++) {
		if (out_x[i]) libusb_cancel_transfer(out_x[i]);
		if (in_x[i]) libusb_cancel_transfer(in_x[i]);
	}
	for (int n = 0; n < 100; n++) {
		struct timeval tv = {0, 50 * 1000};
		libusb_handle_events_timeout_completed(d.ctx, &tv, NULL);
	}
	for (int i = 0; i < NUM_TRANSFERS; i++) {
		if (out_x[i]) { free(out_x[i]->buffer); libusb_free_transfer(out_x[i]); }
		if (in_x[i])  { free(in_x[i]->buffer);  libusb_free_transfer(in_x[i]); }
	}

	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	double elapsed = (now.tv_sec - start.tv_sec) +
	                 (now.tv_nsec - start.tv_nsec) / 1e9;
	long o_n = atomic_load(&out_packets);
	long i_n = atomic_load(&in_packets);
	long o_s = atomic_load(&out_total_samples);
	long i_s = atomic_load(&in_total_samples);
	fprintf(stderr, "%.3f s wall  OUT: %ld pkts (%ld errs), %ld samples\n",
	        elapsed, o_n, atomic_load(&out_errors), o_s);
	fprintf(stderr, "                  IN:  %ld pkts (%ld errs), %ld samples  diff=%ld\n",
	        i_n, atomic_load(&in_errors), i_s, o_s - i_s);

	libusb_set_interface_alt_setting(d.handle, IF_AUDIO, 0);
	libusb_release_interface(d.handle, IF_AUDIO);
	if (g_cap_wav) {
		long n = atomic_load(&g_cap_frames);
		patch_wav_header(g_cap_wav, (uint32_t)(n * 4));
		fclose(g_cap_wav);
		fprintf(stderr, "captured %ld frames to mono WAV\n", n);
	}
	if (src.music) free(src.music);
	ff_close(&d);
	return 0;
}
