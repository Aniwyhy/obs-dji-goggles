/*
 * Streaming engine of the standalone app: takes the latest captured frame
 * (NV12), encodes it with x264 at a steady frame rate with the goggles'
 * frame-size cap, and hands the access units to the USB transport.
 *
 * Unlike the OBS plugin it owns its encoder, so it forces an IDR frame as
 * soon as the transport needs one (after connecting or a dropped frame).
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "goggles.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct stream_config {
	int width, height;      /* 1920x1080 */
	int fps;                /* 60 */
	int bitrate_kbps;       /* 16000 */
	int keyint_sec;         /* 1 */
	size_t max_frame_bytes; /* 0 = GOGGLES_DEFAULT_MAX_FRAME */
	const char *preset;     /* x264 preset, NULL = "superfast" */
	goggles_log_fn log;     /* optional, any thread */
	void *userdata;
} stream_config;

typedef struct stream_stats {
	goggles_status status;
	char detail[160];    /* e.g. "DJI Goggles 2 (E3T ZV900 AC)" or a hint */
	double fps;          /* frames sent per second (last ~1 s) */
	double mbps;         /* video bitrate sent (last ~1 s) */
	uint64_t frames_sent;
	uint64_t frames_dropped;
	bool encoder_ok;
} stream_stats;

typedef struct stream stream_t;

stream_t *stream_start(const stream_config *cfg);
void stream_stop(stream_t *s);

/* Copy in the newest captured picture (NV12, cfg->width x cfg->height).
 * Cheap and non-blocking; call from the capture thread. */
void stream_put_nv12(stream_t *s, const uint8_t *y, size_t y_stride, const uint8_t *uv, size_t uv_stride);

void stream_get_stats(stream_t *s, stream_stats *out);

#ifdef __cplusplus
}
#endif
