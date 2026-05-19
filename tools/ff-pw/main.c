/*
 * ff-pw — bridge between PipeWire and the RME Fireface UCX II.
 *
 * Runs as a daemon. Registers a stereo audio sink (PipeWire apps play
 * to it → comes out of the device's Analog 1+2 main monitors) and a
 * stereo audio source (Mic/Line 1+2 from the device → visible to
 * PipeWire apps as input).
 *
 * Format: float32 LE, 48 kHz, 2 channels each direction.
 *
 * Threading: PipeWire main loop on the main thread, libusb iso event
 * handling on a worker thread. Lock-free SPSC ring buffers carry audio
 * between them (one in each direction). PipeWire's process_cb fires
 * on the data thread, our libusb callbacks on the worker thread — same
 * SPSC pattern works for both.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#define _POSIX_C_SOURCE 200809L
#define _GNU_SOURCE

#include "ff-usb.h"
#include "ff-channels.h"

#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>

#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define IF_AUDIO        0
#define AUDIO_ALT       1
#define EP_AUDIO_OUT    0x0e
#define EP_AUDIO_IN     0x8f

#define NUM_TRANSFERS    8
#define PACKETS_PER_XFER 8

/* OUT: 24 channels, 12-byte LEADING header, 6 samples/microframe. */
#define OUT_CHANNELS     24
#define OUT_HDR          12
#define OUT_FRAMES_PER_PKT 6
#define OUT_FRAME_BYTES  (OUT_CHANNELS * 4)
#define OUT_PKT_BYTES    (OUT_HDR + OUT_FRAMES_PER_PKT * OUT_FRAME_BYTES)

/* IN: 20 channels, 4-byte header, variable frames per microframe. */
#define IN_CHANNELS      20
#define IN_HDR           4
#define IN_FRAME_BYTES   (IN_CHANNELS * 4)
#define IN_MAX_FRAMES    7
#define IN_MAX_PKT       (IN_HDR + IN_MAX_FRAMES * IN_FRAME_BYTES)

/* Ring buffer for audio frames between PW thread and USB worker.
 * Each "frame" is a stereo pair (L, R) of float32 = 8 bytes. */
#define RING_FRAMES      8192   /* ~170 ms at 48 kHz */

struct ring {
	float           data[RING_FRAMES * 2];   /* interleaved L R */
	atomic_int      write;                   /* next slot to write */
	atomic_int      read;                    /* next slot to read */
};

static int
ring_write_avail(struct ring *r)
{
	int w = atomic_load(&r->write), rd = atomic_load(&r->read);
	int used = (w - rd + RING_FRAMES) % RING_FRAMES;
	return RING_FRAMES - used - 1;
}

static int
ring_read_avail(struct ring *r)
{
	int w = atomic_load(&r->write), rd = atomic_load(&r->read);
	return (w - rd + RING_FRAMES) % RING_FRAMES;
}

static int
ring_write(struct ring *r, const float *src_lr, int n_frames)
{
	int avail = ring_write_avail(r);
	if (n_frames > avail) n_frames = avail;
	int w = atomic_load(&r->write);
	for (int i = 0; i < n_frames; i++) {
		r->data[w * 2 + 0] = src_lr[i * 2 + 0];
		r->data[w * 2 + 1] = src_lr[i * 2 + 1];
		w = (w + 1) % RING_FRAMES;
	}
	atomic_store(&r->write, w);
	return n_frames;
}

static int
ring_read(struct ring *r, float *dst_lr, int n_frames)
{
	int avail = ring_read_avail(r);
	if (n_frames > avail) n_frames = avail;
	int rd = atomic_load(&r->read);
	for (int i = 0; i < n_frames; i++) {
		dst_lr[i * 2 + 0] = r->data[rd * 2 + 0];
		dst_lr[i * 2 + 1] = r->data[rd * 2 + 1];
		rd = (rd + 1) % RING_FRAMES;
	}
	atomic_store(&r->read, rd);
	return n_frames;
}

/* ----- shared state ----- */

struct state {
	/* USB */
	struct ff_dev   dev;
	struct libusb_transfer *out_x[NUM_TRANSFERS];
	struct libusb_transfer *in_x[NUM_TRANSFERS];
	uint32_t        out_counter;   /* leading header field */
	pthread_t       usb_thread;
	atomic_int      running;

	/* PipeWire */
	struct pw_main_loop *loop;
	struct pw_stream *sink;        /* PW → UCX (playback) */
	struct pw_stream *source;      /* UCX → PW (capture) */

	/* Audio rings */
	struct ring     pw_to_ucx;     /* PW writes, USB reads */
	struct ring     ucx_to_pw;     /* USB writes, PW reads */

	/* Stats */
	atomic_long     out_pkts, out_errs;
	atomic_long     in_pkts, in_errs;
	atomic_long     pw_underruns;  /* PW asked for audio, ring was empty */
	atomic_long     pw_overruns;   /* PW had audio but ring was full */
};

static struct state S;

/* ----- USB iso path ----- */

static void
fill_out_packet(unsigned char *pkt, int n_frames)
{
	/* 12-byte leading header: counter at bytes 0-3, zeros at 4-11. */
	memset(pkt, 0, OUT_HDR);
	uint32_t id = S.out_counter;
	pkt[0] = (uint8_t)id; pkt[1] = (uint8_t)(id >> 8);
	pkt[2] = (uint8_t)(id >> 16); pkt[3] = (uint8_t)(id >> 24);
	S.out_counter += n_frames;

	float *audio = (float *)(pkt + OUT_HDR);
	memset(audio, 0, n_frames * OUT_FRAME_BYTES);

	/* Drain 'n_frames' stereo frames from pw_to_ucx and write to ch 0+1
	 * using STANDARD interleaving (s*OUT_CHANNELS + ch). */
	float stereo[OUT_FRAMES_PER_PKT * 2];
	int got = ring_read(&S.pw_to_ucx, stereo, n_frames);
	if (got < n_frames) {
		atomic_fetch_add(&S.pw_underruns, 1);
		/* Zero-fill the missing frames (already memset). */
	}
	for (int s = 0; s < got; s++) {
		audio[s * OUT_CHANNELS + 0] = stereo[s * 2 + 0];
		audio[s * OUT_CHANNELS + 1] = stereo[s * 2 + 1];
	}
}

static void
out_cb(struct libusb_transfer *t)
{
	for (int p = 0; p < t->num_iso_packets; p++) {
		if (t->iso_packet_desc[p].status != LIBUSB_TRANSFER_COMPLETED)
			atomic_fetch_add(&S.out_errs, 1);
		atomic_fetch_add(&S.out_pkts, 1);
	}
	if (!atomic_load(&S.running)) return;
	/* Refill packets and resubmit. */
	for (int p = 0; p < t->num_iso_packets; p++) {
		unsigned char *pkt = t->buffer + p * OUT_PKT_BYTES;
		fill_out_packet(pkt, OUT_FRAMES_PER_PKT);
		t->iso_packet_desc[p].length = OUT_PKT_BYTES;
	}
	libusb_submit_transfer(t);
}

static void
in_cb(struct libusb_transfer *t)
{
	for (int p = 0; p < t->num_iso_packets; p++) {
		struct libusb_iso_packet_descriptor *pd = &t->iso_packet_desc[p];
		atomic_fetch_add(&S.in_pkts, 1);
		if (pd->status != LIBUSB_TRANSFER_COMPLETED) {
			atomic_fetch_add(&S.in_errs, 1);
			continue;
		}
		int len = pd->actual_length;
		if (len < IN_HDR || ((len - IN_HDR) % IN_FRAME_BYTES) != 0)
			continue;
		int n_frames = (len - IN_HDR) / IN_FRAME_BYTES;
		if (n_frames == 0) continue;

		unsigned char *data = libusb_get_iso_packet_buffer_simple(t, p);
		float *audio = (float *)(data + IN_HDR);
		/* IN is block-interleaved: ch0 has its N samples at audio[0..N-1],
		 * ch1's are at audio[n_frames..2n-1], etc. Read ch0 (Mic 1) and
		 * ch1 (Mic 2). */
		float stereo[IN_MAX_FRAMES * 2];
		for (int s = 0; s < n_frames; s++) {
			stereo[s * 2 + 0] = audio[0 * n_frames + s];
			stereo[s * 2 + 1] = audio[1 * n_frames + s];
		}
		int wrote = ring_write(&S.ucx_to_pw, stereo, n_frames);
		if (wrote < n_frames)
			atomic_fetch_add(&S.pw_overruns, 1);
	}
	if (atomic_load(&S.running))
		libusb_submit_transfer(t);
}

static void *
usb_thread_fn(void *arg)
{
	(void)arg;
	while (atomic_load(&S.running)) {
		struct timeval tv = {0, 100 * 1000};
		libusb_handle_events_timeout_completed(S.dev.ctx, &tv, NULL);
	}
	return NULL;
}

/* ----- PipeWire sink (PW → UCX) ----- */

static void
on_sink_process(void *userdata)
{
	(void)userdata;
	struct pw_buffer *b = pw_stream_dequeue_buffer(S.sink);
	if (!b) return;
	struct spa_buffer *buf = b->buffer;

	float *src = buf->datas[0].data;
	if (!src) goto out;

	int n_frames = b->requested ? b->requested
	                            : buf->datas[0].maxsize / 8;
	if (n_frames * 8 > (int)buf->datas[0].maxsize)
		n_frames = buf->datas[0].maxsize / 8;

	int wrote = ring_write(&S.pw_to_ucx, src, n_frames);
	if (wrote < n_frames)
		atomic_fetch_add(&S.pw_overruns, 1);

	buf->datas[0].chunk->offset = 0;
	buf->datas[0].chunk->stride = 8;
	buf->datas[0].chunk->size = n_frames * 8;
out:
	pw_stream_queue_buffer(S.sink, b);
}

static const struct pw_stream_events sink_events = {
	PW_VERSION_STREAM_EVENTS,
	.process = on_sink_process,
};

/* ----- PipeWire source (UCX → PW) ----- */

static void
on_source_process(void *userdata)
{
	(void)userdata;
	struct pw_buffer *b = pw_stream_dequeue_buffer(S.source);
	if (!b) return;
	struct spa_buffer *buf = b->buffer;

	float *dst = buf->datas[0].data;
	if (!dst) goto out;

	int n_frames = b->requested ? b->requested
	                            : buf->datas[0].maxsize / 8;
	if (n_frames * 8 > (int)buf->datas[0].maxsize)
		n_frames = buf->datas[0].maxsize / 8;

	int got = ring_read(&S.ucx_to_pw, dst, n_frames);
	if (got < n_frames) {
		/* Zero-fill missing tail. */
		for (int i = got * 2; i < n_frames * 2; i++) dst[i] = 0.0f;
		atomic_fetch_add(&S.pw_underruns, 1);
	}

	buf->datas[0].chunk->offset = 0;
	buf->datas[0].chunk->stride = 8;
	buf->datas[0].chunk->size = n_frames * 8;
out:
	pw_stream_queue_buffer(S.source, b);
}

static const struct pw_stream_events source_events = {
	PW_VERSION_STREAM_EVENTS,
	.process = on_source_process,
};

/* ----- setup ----- */

static int
init_device(int rate)
{
	if (ff_open(&S.dev) != 0)
		return -1;
	fprintf(stderr, "[ff-pw] device: %s\n", S.dev.product);

	if (libusb_claim_interface(S.dev.handle, IF_AUDIO) != 0)
		return -1;
	if (libusb_set_interface_alt_setting(S.dev.handle, IF_AUDIO, AUDIO_ALT) != 0)
		return -1;

	/* UC-style init sequence */
	#define CT(rt, req, val, idx) \
		libusb_control_transfer(S.dev.handle, (rt), (req), (val), (idx), NULL, 0, 500)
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
	CT(0x40, 0x14, 0xffff, 0xc000);
	#undef CT
	fprintf(stderr, "[ff-pw] device init complete at %d Hz\n", rate);
	return 0;
}

static int
submit_iso_transfers(void)
{
	S.out_counter = 0x16;
	for (int i = 0; i < NUM_TRANSFERS; i++) {
		/* OUT */
		S.out_x[i] = libusb_alloc_transfer(PACKETS_PER_XFER);
		unsigned char *ob = malloc(PACKETS_PER_XFER * OUT_PKT_BYTES);
		libusb_fill_iso_transfer(S.out_x[i], S.dev.handle, EP_AUDIO_OUT,
			ob, PACKETS_PER_XFER * OUT_PKT_BYTES,
			PACKETS_PER_XFER, out_cb, NULL, 1000);
		for (int p = 0; p < PACKETS_PER_XFER; p++) {
			unsigned char *pkt = ob + p * OUT_PKT_BYTES;
			fill_out_packet(pkt, OUT_FRAMES_PER_PKT);
			S.out_x[i]->iso_packet_desc[p].length = OUT_PKT_BYTES;
		}
		if (libusb_submit_transfer(S.out_x[i]) != 0) return -1;

		/* IN */
		S.in_x[i] = libusb_alloc_transfer(PACKETS_PER_XFER);
		unsigned char *ib = malloc(PACKETS_PER_XFER * IN_MAX_PKT);
		libusb_fill_iso_transfer(S.in_x[i], S.dev.handle, EP_AUDIO_IN,
			ib, PACKETS_PER_XFER * IN_MAX_PKT,
			PACKETS_PER_XFER, in_cb, NULL, 1000);
		libusb_set_iso_packet_lengths(S.in_x[i], IN_MAX_PKT);
		if (libusb_submit_transfer(S.in_x[i]) != 0) return -1;
	}
	return 0;
}

static void
do_quit(void *userdata, int signal_number)
{
	(void)userdata; (void)signal_number;
	pw_main_loop_quit(S.loop);
}

int
main(int argc, char *argv[])
{
	int rate = 48000;
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-r") && i + 1 < argc) rate = atoi(argv[++i]);
		else if (!strcmp(argv[i], "-h")) {
			fputs("usage: ff-pw [-r RATE]\n  -r RATE  sample rate (default 48000)\n",
			      stderr);
			return 0;
		}
	}

	atomic_init(&S.running, 1);
	atomic_init(&S.out_pkts, 0); atomic_init(&S.out_errs, 0);
	atomic_init(&S.in_pkts, 0);  atomic_init(&S.in_errs, 0);
	atomic_init(&S.pw_underruns, 0); atomic_init(&S.pw_overruns, 0);
	atomic_init(&S.pw_to_ucx.write, 0); atomic_init(&S.pw_to_ucx.read, 0);
	atomic_init(&S.ucx_to_pw.write, 0); atomic_init(&S.ucx_to_pw.read, 0);

	if (init_device(rate) != 0) {
		fprintf(stderr, "[ff-pw] device init failed\n");
		return 1;
	}
	if (submit_iso_transfers() != 0) {
		fprintf(stderr, "[ff-pw] iso submit failed\n");
		return 1;
	}

	pthread_create(&S.usb_thread, NULL, usb_thread_fn, NULL);

	pw_init(&argc, &argv);
	S.loop = pw_main_loop_new(NULL);
	pw_loop_add_signal(pw_main_loop_get_loop(S.loop), SIGINT,  do_quit, &S);
	pw_loop_add_signal(pw_main_loop_get_loop(S.loop), SIGTERM, do_quit, &S);

	uint8_t pod_buf[1024];
	struct spa_pod_builder pb = SPA_POD_BUILDER_INIT(pod_buf, sizeof pod_buf);
	const struct spa_pod *sink_params[1] = {
		spa_format_audio_raw_build(&pb, SPA_PARAM_EnumFormat,
			&SPA_AUDIO_INFO_RAW_INIT(
				.format   = SPA_AUDIO_FORMAT_F32_LE,
				.channels = 2,
				.rate     = rate)),
	};
	S.sink = pw_stream_new_simple(
		pw_main_loop_get_loop(S.loop),
		"RME UCX II — Sink",
		pw_properties_new(
			PW_KEY_MEDIA_TYPE,     "Audio",
			PW_KEY_MEDIA_CATEGORY, "Duplex",
			PW_KEY_MEDIA_CLASS,    "Audio/Sink",
			PW_KEY_MEDIA_ROLE,     "Music",
			PW_KEY_NODE_NAME,      "ff-pw.sink",
			PW_KEY_NODE_DESCRIPTION, "RME Fireface UCX II (Analog 1+2 out)",
			"audio.position",      "FL,FR",
			NULL),
		&sink_events, &S);
	pw_stream_connect(S.sink, PW_DIRECTION_INPUT, PW_ID_ANY,
		PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS |
		PW_STREAM_FLAG_RT_PROCESS, sink_params, 1);

	struct spa_pod_builder pb2 = SPA_POD_BUILDER_INIT(pod_buf, sizeof pod_buf);
	const struct spa_pod *src_params[1] = {
		spa_format_audio_raw_build(&pb2, SPA_PARAM_EnumFormat,
			&SPA_AUDIO_INFO_RAW_INIT(
				.format   = SPA_AUDIO_FORMAT_F32_LE,
				.channels = 2,
				.rate     = rate)),
	};
	S.source = pw_stream_new_simple(
		pw_main_loop_get_loop(S.loop),
		"RME UCX II — Source",
		pw_properties_new(
			PW_KEY_MEDIA_TYPE,     "Audio",
			PW_KEY_MEDIA_CATEGORY, "Duplex",
			PW_KEY_MEDIA_CLASS,    "Audio/Source",
			PW_KEY_MEDIA_ROLE,     "Music",
			PW_KEY_NODE_NAME,      "ff-pw.source",
			PW_KEY_NODE_DESCRIPTION, "RME Fireface UCX II (Mic 1+2 in)",
			"audio.position",      "FL,FR",
			NULL),
		&source_events, &S);
	pw_stream_connect(S.source, PW_DIRECTION_OUTPUT, PW_ID_ANY,
		PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS |
		PW_STREAM_FLAG_RT_PROCESS, src_params, 1);

	fprintf(stderr,
	    "[ff-pw] ready — RME UCX II is now a PipeWire sink + source.\n"
	    "         play to    'ff-pw.sink'   → outputs on Analog 1 (L) + Analog 2 (R)\n"
	    "         record from 'ff-pw.source' ← inputs from Mic/Line 1 (L) + Mic/Line 2 (R)\n"
	    "         Ctrl-C to quit.\n");

	pw_main_loop_run(S.loop);

	fprintf(stderr, "[ff-pw] shutting down...\n");
	atomic_store(&S.running, 0);
	for (int i = 0; i < NUM_TRANSFERS; i++) {
		if (S.out_x[i]) libusb_cancel_transfer(S.out_x[i]);
		if (S.in_x[i])  libusb_cancel_transfer(S.in_x[i]);
	}
	pthread_join(S.usb_thread, NULL);
	for (int i = 0; i < NUM_TRANSFERS; i++) {
		if (S.out_x[i]) { free(S.out_x[i]->buffer); libusb_free_transfer(S.out_x[i]); }
		if (S.in_x[i])  { free(S.in_x[i]->buffer);  libusb_free_transfer(S.in_x[i]); }
	}
	pw_stream_destroy(S.sink);
	pw_stream_destroy(S.source);
	pw_main_loop_destroy(S.loop);
	pw_deinit();

	libusb_set_interface_alt_setting(S.dev.handle, IF_AUDIO, 0);
	libusb_release_interface(S.dev.handle, IF_AUDIO);
	ff_close(&S.dev);

	fprintf(stderr, "[ff-pw] OUT %ld pkts (%ld errs)  IN %ld pkts (%ld errs)\n",
	        atomic_load(&S.out_pkts), atomic_load(&S.out_errs),
	        atomic_load(&S.in_pkts),  atomic_load(&S.in_errs));
	fprintf(stderr, "[ff-pw] ring under=%ld over=%ld\n",
	        atomic_load(&S.pw_underruns), atomic_load(&S.pw_overruns));
	return 0;
}
