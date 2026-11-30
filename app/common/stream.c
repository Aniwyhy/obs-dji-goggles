#include "stream.h"

#include <x264.h>

#include "h264.h"

#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define FORCE_IDR_MIN_INTERVAL_NS 250000000LL /* don't force keyframes back to back */

struct stream {
	stream_config cfg;
	pthread_t thread;
	atomic_bool stop;
	goggles_t *goggles;

	pthread_mutex_t lock; /* frame + stats */
	pthread_cond_t cond;
	uint8_t *frame; /* NV12 */
	bool have_frame;
	stream_stats stats;
	char detail[160];

	x264_t *enc;
	x264_picture_t pic;
	uint8_t *au; /* filtered access unit */
	size_t au_cap;
};

static int64_t now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static void slog(stream_t *s, goggles_log_level level, const char *fmt, ...)
{
	if (!s->cfg.log)
		return;
	char msg[256];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(msg, sizeof(msg), fmt, ap);
	va_end(ap);
	s->cfg.log(level, msg, s->cfg.userdata);
}

static void on_goggles_log(goggles_log_level level, const char *msg, void *userdata)
{
	stream_t *s = userdata;
	if (s->cfg.log)
		s->cfg.log(level, msg, s->cfg.userdata);
}

static void on_goggles_status(goggles_status status, const char *detail, void *userdata)
{
	stream_t *s = userdata;
	pthread_mutex_lock(&s->lock);
	s->stats.status = status;
	snprintf(s->detail, sizeof(s->detail), "%s", detail ? detail : "");
	pthread_mutex_unlock(&s->lock);
}

static void x264_log_cb(void *userdata, int level, const char *fmt, va_list ap)
{
	stream_t *s = userdata;
	if (!s->cfg.log || level > X264_LOG_WARNING)
		return;
	char msg[256];
	vsnprintf(msg, sizeof(msg), fmt, ap);
	size_t n = strlen(msg);
	while (n && (msg[n - 1] == '\n' || msg[n - 1] == '\r'))
		msg[--n] = 0;
	s->cfg.log(level == X264_LOG_ERROR ? GOGGLES_LOG_ERROR : GOGGLES_LOG_WARNING, msg, s->cfg.userdata);
}

static bool open_encoder(stream_t *s)
{
	const stream_config *c = &s->cfg;
	x264_param_t p;
	if (x264_param_default_preset(&p, c->preset, "zerolatency") < 0)
		x264_param_default_preset(&p, "superfast", "zerolatency");

	p.i_width = c->width;
	p.i_height = c->height;
	p.i_csp = X264_CSP_NV12;
	p.i_fps_num = (uint32_t)c->fps;
	p.i_fps_den = 1;
	p.i_timebase_num = 1;
	p.i_timebase_den = (uint32_t)c->fps;
	p.b_vfr_input = 0;
	p.i_keyint_max = c->fps * c->keyint_sec;
	p.i_bframe = 0;
	p.b_annexb = 1;
	p.b_repeat_headers = 1; /* SPS/PPS in front of every keyframe */
	p.b_aud = 0;

	/* CBR-ish with a VBV buffer small enough that no frame - keyframes
	 * included - can exceed ~90% of the goggles' frame limit. */
	int vbv_kbits = (int)(c->max_frame_bytes * 8 * 9 / 10 / 1000);
	p.rc.i_rc_method = X264_RC_ABR;
	p.rc.i_bitrate = c->bitrate_kbps;
	p.rc.i_vbv_max_bitrate = c->bitrate_kbps;
	p.rc.i_vbv_buffer_size = vbv_kbits;

	/* BT.709 limited range, matching the capture conversion */
	p.vui.i_colorprim = 1;
	p.vui.i_transfer = 1;
	p.vui.i_colmatrix = 1;
	p.vui.b_fullrange = 0;

	p.pf_log = x264_log_cb;
	p.p_log_private = s;
	p.i_log_level = X264_LOG_WARNING;

	if (x264_param_apply_profile(&p, "high") < 0)
		return false;
	s->enc = x264_encoder_open(&p);
	if (!s->enc)
		return false;
	if (x264_picture_alloc(&s->pic, X264_CSP_NV12, c->width, c->height) < 0) {
		x264_encoder_close(s->enc);
		s->enc = NULL;
		return false;
	}
	slog(s, GOGGLES_LOG_INFO, "x264 %s, %dx%d@%d, %d kbps, VBV %d kbit, keyframe every %d s", c->preset, c->width,
	     c->height, c->fps, c->bitrate_kbps, vbv_kbits, c->keyint_sec);
	return true;
}

static void copy_frame_into_pic(stream_t *s)
{
	const int w = s->cfg.width, h = s->cfg.height;
	const uint8_t *src = s->frame;
	for (int r = 0; r < h; r++)
		memcpy(s->pic.img.plane[0] + (size_t)r * s->pic.img.i_stride[0], src + (size_t)r * w, (size_t)w);
	src += (size_t)w * h;
	for (int r = 0; r < h / 2; r++)
		memcpy(s->pic.img.plane[1] + (size_t)r * s->pic.img.i_stride[1], src + (size_t)r * w, (size_t)w);
}

static void wait_until(stream_t *s, int64_t deadline_ns)
{
	int64_t wait = deadline_ns - now_ns();
	if (wait <= 0)
		return;
	struct timespec ts;
	clock_gettime(CLOCK_REALTIME, &ts);
	int64_t t = (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec + wait;
	ts.tv_sec = (time_t)(t / 1000000000LL);
	ts.tv_nsec = (long)(t % 1000000000LL);
	pthread_mutex_lock(&s->lock);
	if (!atomic_load(&s->stop))
		pthread_cond_timedwait(&s->cond, &s->lock, &ts);
	pthread_mutex_unlock(&s->lock);
}

static void *encode_main(void *arg)
{
	stream_t *s = arg;
	const int64_t period = 1000000000LL / s->cfg.fps;
	int64_t next = now_ns();
	int64_t pts = 0;
	int64_t last_forced = 0;

	int64_t window_start = now_ns();
	uint64_t window_frames = 0, window_bytes = 0;
	uint64_t sent_before = 0;

	while (!atomic_load(&s->stop)) {
		wait_until(s, next);
		next += period;
		int64_t now = now_ns();
		if (now - next > 4 * period) /* fell far behind (sleep, debugger): resync */
			next = now + period;

		bool streaming = goggles_get_status(s->goggles) == GOGGLES_STREAMING;

		pthread_mutex_lock(&s->lock);
		bool have = s->have_frame;
		if (have && streaming)
			copy_frame_into_pic(s);
		pthread_mutex_unlock(&s->lock);

		if (have && streaming) {
			s->pic.i_pts = pts++;
			s->pic.i_type = X264_TYPE_AUTO;
			if (goggles_needs_keyframe(s->goggles) && now - last_forced >= FORCE_IDR_MIN_INTERVAL_NS) {
				s->pic.i_type = X264_TYPE_IDR;
				last_forced = now;
			}

			x264_nal_t *nals;
			int nnal = 0;
			x264_picture_t out;
			int size = x264_encoder_encode(s->enc, &nals, &nnal, &s->pic, &out);
			if (size > 0) {
				/* x264 lays the NAL payloads out back to back. Normalise to
				 * 4-byte start codes and drop filler, as the OBS plugin does. */
				size_t need = (size_t)size * 2 + 16;
				if (need > s->au_cap) {
					uint8_t *n2 = realloc(s->au, need);
					if (n2) {
						s->au = n2;
						s->au_cap = need;
					}
				}
				size_t len = need <= s->au_cap ? h264_filter_au(nals[0].p_payload, (size_t)size, s->au,
										 s->au_cap, NULL)
							       : 0;
				if (len)
					goggles_submit(s->goggles, s->au, len, out.b_keyframe != 0);
			} else if (size < 0) {
				slog(s, GOGGLES_LOG_ERROR, "x264 encode failed");
			}
		}

		/* stats, refreshed about once a second */
		if (now - window_start >= 1000000000LL) {
			goggles_stats gs;
			goggles_get_stats(s->goggles, &gs);
			window_frames = gs.frames_sent - sent_before;
			double secs = (double)(now - window_start) / 1e9;
			pthread_mutex_lock(&s->lock);
			s->stats.fps = (double)window_frames / secs;
			s->stats.mbps = (double)(gs.bytes_sent - window_bytes) * 8 / 1e6 / secs;
			s->stats.frames_sent = gs.frames_sent;
			s->stats.frames_dropped = gs.frames_dropped;
			pthread_mutex_unlock(&s->lock);
			sent_before = gs.frames_sent;
			window_bytes = gs.bytes_sent;
			window_start = now;
		}
	}
	return NULL;
}

stream_t *stream_start(const stream_config *cfg)
{
	stream_t *s = calloc(1, sizeof(*s));
	if (!s)
		return NULL;
	s->cfg = *cfg;
	if (!s->cfg.width)
		s->cfg.width = 1920;
	if (!s->cfg.height)
		s->cfg.height = 1080;
	if (!s->cfg.fps)
		s->cfg.fps = 60;
	if (!s->cfg.bitrate_kbps)
		s->cfg.bitrate_kbps = 16000;
	if (!s->cfg.keyint_sec)
		s->cfg.keyint_sec = 1;
	if (!s->cfg.max_frame_bytes)
		s->cfg.max_frame_bytes = GOGGLES_DEFAULT_MAX_FRAME;
	if (!s->cfg.preset)
		s->cfg.preset = "superfast";

	pthread_mutex_init(&s->lock, NULL);
	pthread_cond_init(&s->cond, NULL);
	s->frame = calloc(1, (size_t)s->cfg.width * s->cfg.height * 3 / 2);
	s->stats.status = GOGGLES_STOPPED;

	if (!s->frame || !open_encoder(s)) {
		slog(s, GOGGLES_LOG_ERROR, "could not open the H.264 encoder");
		goto fail;
	}
	s->stats.encoder_ok = true;

	goggles_config gc = {
		.max_frame_bytes = s->cfg.max_frame_bytes,
		.log = on_goggles_log,
		.status = on_goggles_status,
		.userdata = s,
	};
	s->goggles = goggles_start(&gc);
	if (!s->goggles)
		goto fail;

	if (pthread_create(&s->thread, NULL, encode_main, s) != 0) {
		goggles_stop(s->goggles);
		goto fail;
	}
	return s;

fail:
	if (s->enc) {
		x264_picture_clean(&s->pic);
		x264_encoder_close(s->enc);
	}
	free(s->frame);
	pthread_mutex_destroy(&s->lock);
	pthread_cond_destroy(&s->cond);
	free(s);
	return NULL;
}

void stream_stop(stream_t *s)
{
	if (!s)
		return;
	pthread_mutex_lock(&s->lock);
	atomic_store(&s->stop, true);
	pthread_cond_broadcast(&s->cond);
	pthread_mutex_unlock(&s->lock);
	pthread_join(s->thread, NULL);

	goggles_stop(s->goggles);
	x264_picture_clean(&s->pic);
	x264_encoder_close(s->enc);
	free(s->au);
	free(s->frame);
	pthread_mutex_destroy(&s->lock);
	pthread_cond_destroy(&s->cond);
	free(s);
}

void stream_put_nv12(stream_t *s, const uint8_t *y, size_t y_stride, const uint8_t *uv, size_t uv_stride)
{
	const int w = s->cfg.width, h = s->cfg.height;
	pthread_mutex_lock(&s->lock);
	uint8_t *dst = s->frame;
	for (int r = 0; r < h; r++)
		memcpy(dst + (size_t)r * w, y + (size_t)r * y_stride, (size_t)w);
	dst += (size_t)w * h;
	for (int r = 0; r < h / 2; r++)
		memcpy(dst + (size_t)r * w, uv + (size_t)r * uv_stride, (size_t)w);
	s->have_frame = true;
	pthread_mutex_unlock(&s->lock);
}

void stream_get_stats(stream_t *s, stream_stats *out)
{
	pthread_mutex_lock(&s->lock);
	*out = s->stats;
	snprintf(out->detail, sizeof(out->detail), "%s", s->detail);
	pthread_mutex_unlock(&s->lock);
	if (out->status != GOGGLES_STREAMING) {
		out->fps = 0;
		out->mbps = 0;
	}
}
