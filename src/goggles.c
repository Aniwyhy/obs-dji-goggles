#include "goggles.h"
#include "duml.h"
#include "session.h"
#include "usb_link.h"

#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define QUEUE_MAX 3
#define READ_TIMEOUT_MS 100
#define WRITE_TIMEOUT_MS 500
#define RECONNECT_DELAY_MS 1000

typedef struct queued_frame {
	uint8_t *data;
	size_t len;
	bool keyframe;
} queued_frame;

struct goggles {
	goggles_config cfg;
	pthread_t worker;
	atomic_bool stop;

	/* lock protects everything down to stats */
	pthread_mutex_t lock;
	pthread_cond_t cond;
	queued_frame queue[QUEUE_MAX];
	int q_head, q_count;
	bool need_keyframe;
	goggles_status status;
	goggles_stats stats;
	uint64_t last_oversize_log;

	/* ses_lock protects ses and stream (shared with the reader thread) */
	pthread_mutex_t ses_lock;
	goggles_session ses;
	duml_stream stream;

	usbl_ctx *usb;
	usb_link *link;
	pthread_t reader;
	atomic_bool reader_stop;
	atomic_int reader_error; /* usbl_result of a failed read, 0 if none */

	uint32_t fragment_counter;
	uint8_t *wire;
	size_t wire_cap;
};

/* ---- helpers ------------------------------------------------------------ */

static uint64_t mono_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static uint64_t unix_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_REALTIME, &ts);
	return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static struct timespec deadline_in(unsigned ms)
{
	struct timespec ts;
	clock_gettime(CLOCK_REALTIME, &ts);
	ts.tv_sec += ms / 1000;
	ts.tv_nsec += (long)(ms % 1000) * 1000000L;
	if (ts.tv_nsec >= 1000000000L) {
		ts.tv_sec++;
		ts.tv_nsec -= 1000000000L;
	}
	return ts;
}

#if defined(__GNUC__)
__attribute__((format(printf, 3, 4)))
#endif
static void glog(goggles_t *g, goggles_log_level level, const char *fmt, ...)
{
	if (!g->cfg.log)
		return;
	char msg[512];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(msg, sizeof(msg), fmt, ap);
	va_end(ap);
	g->cfg.log(level, msg, g->cfg.userdata);
}

static void set_status(goggles_t *g, goggles_status st, const char *detail)
{
	pthread_mutex_lock(&g->lock);
	bool changed = g->status != st;
	g->status = st;
	if (st != GOGGLES_STREAMING)
		g->need_keyframe = true;
	pthread_mutex_unlock(&g->lock);

	if (!changed)
		return;
	glog(g, GOGGLES_LOG_INFO, "%s%s%s", goggles_status_name(st), detail ? ": " : "", detail ? detail : "");
	if (g->cfg.status)
		g->cfg.status(st, detail, g->cfg.userdata);
}

/* Sleep up to ms, waking early on stop. */
static void nap(goggles_t *g, unsigned ms)
{
	struct timespec ts = deadline_in(ms);
	pthread_mutex_lock(&g->lock);
	if (!atomic_load(&g->stop))
		pthread_cond_timedwait(&g->cond, &g->lock, &ts);
	pthread_mutex_unlock(&g->lock);
}

static void clear_queue_locked(goggles_t *g)
{
	while (g->q_count) {
		free(g->queue[g->q_head].data);
		g->q_head = (g->q_head + 1) % QUEUE_MAX;
		g->q_count--;
		g->stats.frames_dropped++;
	}
	g->q_head = 0;
}

/* ---- USB ---------------------------------------------------------------- */

static const char *usbl_result_name(int r)
{
	switch (r) {
	case USBL_OK:
		return "ok";
	case USBL_TIMEOUT:
		return "timeout";
	case USBL_GONE:
		return "device disconnected";
	default:
		return "USB error";
	}
}

static bool usb_write(goggles_t *g, const uint8_t *data, size_t len)
{
	size_t step = g->cfg.usb_write_size;
	while (len) {
		size_t n = len < step ? len : step;
		usbl_result r = usbl_write(g->link, data, n, WRITE_TIMEOUT_MS);
		if (r != USBL_OK) {
			glog(g, r == USBL_TIMEOUT ? GOGGLES_LOG_INFO : GOGGLES_LOG_WARNING,
			     "USB write failed (%s, %zu bytes)", usbl_result_name(r), n);
			return false;
		}
		data += n;
		len -= n;
	}
	return true;
}

static void on_packet(const duml_packet *p, void *userdata)
{
	goggles_session *ses = userdata;
	ses_on_packet(ses, p);
}

static void *reader_main(void *arg)
{
	goggles_t *g = arg;
	uint8_t buf[4096];
	while (!atomic_load(&g->reader_stop)) {
		size_t got = 0;
		usbl_result r = usbl_read(g->link, buf, sizeof(buf), &got, READ_TIMEOUT_MS);
		if (got) {
			pthread_mutex_lock(&g->ses_lock);
			duml_stream_feed(&g->stream, buf, got, on_packet, &g->ses);
			pthread_mutex_unlock(&g->ses_lock);
		}
		if (r == USBL_OK || r == USBL_TIMEOUT)
			continue;
		atomic_store(&g->reader_error, (int)r);
		break;
	}
	return NULL;
}

static bool open_goggles(goggles_t *g)
{
	g->link = usbl_open(g->usb);
	if (g->link)
		glog(g, GOGGLES_LOG_DEBUG, "opened goggles via %s", usbl_backend_name(g->link));
	return g->link != NULL;
}

static void close_goggles(goggles_t *g)
{
	usbl_close(g->link);
	g->link = NULL;
}

static void usb_log(usbl_log_level level, const char *msg, void *userdata)
{
	goggles_t *g = userdata;
	glog(g, (goggles_log_level)level, "%s", msg);
}

/* ---- session loop -------------------------------------------------------- */

static uint16_t seq_cb(void *userdata)
{
	return ses_next_seq(userdata);
}

static bool pop_frame(goggles_t *g, queued_frame *out, unsigned wait_ms)
{
	bool got = false;
	pthread_mutex_lock(&g->lock);
	if (!g->q_count && !atomic_load(&g->stop)) {
		struct timespec ts = deadline_in(wait_ms);
		pthread_cond_timedwait(&g->cond, &g->lock, &ts);
	}
	if (g->q_count) {
		*out = g->queue[g->q_head];
		g->q_head = (g->q_head + 1) % QUEUE_MAX;
		g->q_count--;
		got = true;
	}
	pthread_mutex_unlock(&g->lock);
	return got;
}

static bool send_frame(goggles_t *g, const queued_frame *f)
{
	size_t need = duml_video_wire_size(f->len);
	if (need > g->wire_cap) {
		uint8_t *w = realloc(g->wire, need);
		if (!w)
			return false;
		g->wire = w;
		g->wire_cap = need;
	}

	pthread_mutex_lock(&g->ses_lock);
	size_t n = duml_video_packets(f->data, f->len, &g->fragment_counter, unix_ms(), seq_cb, &g->ses, g->wire,
				      g->wire_cap);
	pthread_mutex_unlock(&g->ses_lock);
	if (!n)
		return false;

	if (!usb_write(g, g->wire, n))
		return false;

	pthread_mutex_lock(&g->lock);
	g->stats.frames_sent++;
	g->stats.bytes_sent += f->len;
	pthread_mutex_unlock(&g->lock);
	return true;
}

static void run_session(goggles_t *g)
{
	uint8_t ctrl[256];
	bool announced = false;

	pthread_mutex_lock(&g->ses_lock);
	ses_init(&g->ses);
	duml_stream_reset(&g->stream);
	pthread_mutex_unlock(&g->ses_lock);

	atomic_store(&g->reader_stop, false);
	atomic_store(&g->reader_error, 0);
	if (pthread_create(&g->reader, NULL, reader_main, g) != 0) {
		glog(g, GOGGLES_LOG_ERROR, "cannot start USB reader thread");
		return;
	}

	/* While retrying for Virtual Flight, stay in WAITING_VF instead of
	 * flapping through CONNECTING on every attempt. */
	if (goggles_get_status(g) != GOGGLES_WAITING_VF)
		set_status(g, GOGGLES_CONNECTING, NULL);

	while (!atomic_load(&g->stop)) {
		int rerr = atomic_load(&g->reader_error);
		if (rerr) {
			glog(g, GOGGLES_LOG_INFO, "USB read ended: %s", usbl_result_name(rerr));
			break;
		}

		pthread_mutex_lock(&g->ses_lock);
		size_t n = ses_poll(&g->ses, mono_ms(), ctrl, sizeof(ctrl));
		ses_state st = g->ses.state;
		ses_fail why = g->ses.fail;
		uint8_t why_status = g->ses.fail_status;
		const char *why_text = ses_fail_reason(&g->ses);
		pthread_mutex_unlock(&g->ses_lock);

		if (n && !usb_write(g, ctrl, n))
			break;

		if (st == SES_FAILED) {
			if (why == SES_FAIL_NOT_IN_VIRTUAL_FLIGHT)
				set_status(g, GOGGLES_WAITING_VF, "open More > DJI Virtual Flight on the goggles");
			else
				glog(g, GOGGLES_LOG_INFO, "session ended: %s (status 0x%02x)", why_text, why_status);
			break;
		}

		if (st != SES_READY) {
			nap(g, 5);
			continue;
		}

		if (!announced) {
			announced = true;
			const char *model = ses_model_name(&g->ses);
			char detail[128];
			snprintf(detail, sizeof(detail), "%s (%s)", model ? model : "unknown DJI goggles",
				 g->ses.identity);
			if (!model)
				glog(g, GOGGLES_LOG_WARNING,
				     "unrecognised goggles identity '%s'; only Goggles 2 / Integra are known to "
				     "work",
				     g->ses.identity);
			pthread_mutex_lock(&g->lock);
			clear_queue_locked(g);
			g->need_keyframe = true;
			pthread_mutex_unlock(&g->lock);
			set_status(g, GOGGLES_STREAMING, detail);
		}

		queued_frame f;
		if (pop_frame(g, &f, 5)) {
			bool ok = send_frame(g, &f);
			free(f.data);
			if (!ok) {
				glog(g, GOGGLES_LOG_INFO, "video write failed; reconnecting");
				break;
			}
		}
	}

	atomic_store(&g->reader_stop, true);
	pthread_join(g->reader, NULL);
}

static void *worker_main(void *arg)
{
	goggles_t *g = arg;
	bool told_searching = false;

	while (!atomic_load(&g->stop)) {
		if (!open_goggles(g)) {
			if (!told_searching) {
				told_searching = true;
				set_status(g, GOGGLES_SEARCHING,
					   "connect DJI Goggles 2/Integra with a USB-A to USB-C data cable");
			}
			nap(g, RECONNECT_DELAY_MS);
			continue;
		}
		told_searching = false;
		run_session(g);
		close_goggles(g);
		if (!atomic_load(&g->stop)) {
			goggles_status st = goggles_get_status(g);
			if (st == GOGGLES_STREAMING || st == GOGGLES_CONNECTING)
				set_status(g, GOGGLES_SEARCHING, "connection lost, retrying");
			nap(g, RECONNECT_DELAY_MS);
		}
	}
	return NULL;
}

/* ---- public API ---------------------------------------------------------- */

goggles_t *goggles_start(const goggles_config *cfg)
{
	goggles_t *g = calloc(1, sizeof(*g));
	if (!g)
		return NULL;
	if (cfg)
		g->cfg = *cfg;
	if (!g->cfg.max_frame_bytes)
		g->cfg.max_frame_bytes = GOGGLES_DEFAULT_MAX_FRAME;
	if (!g->cfg.usb_write_size)
		g->cfg.usb_write_size = 16384;
	g->need_keyframe = true;
	g->status = GOGGLES_STOPPED;
	pthread_mutex_init(&g->lock, NULL);
	pthread_cond_init(&g->cond, NULL);
	pthread_mutex_init(&g->ses_lock, NULL);

	g->usb = usbl_ctx_create(usb_log, g);
	if (!g->usb) {
		glog(g, GOGGLES_LOG_ERROR, "USB initialisation failed");
		goto fail;
	}
	if (pthread_create(&g->worker, NULL, worker_main, g) != 0) {
		glog(g, GOGGLES_LOG_ERROR, "cannot start goggles worker thread");
		usbl_ctx_destroy(g->usb);
		goto fail;
	}
	return g;

fail:
	pthread_mutex_destroy(&g->lock);
	pthread_cond_destroy(&g->cond);
	pthread_mutex_destroy(&g->ses_lock);
	free(g);
	return NULL;
}

void goggles_stop(goggles_t *g)
{
	if (!g)
		return;
	pthread_mutex_lock(&g->lock);
	atomic_store(&g->stop, true);
	pthread_cond_broadcast(&g->cond);
	pthread_mutex_unlock(&g->lock);
	pthread_join(g->worker, NULL);

	close_goggles(g);
	usbl_ctx_destroy(g->usb);

	pthread_mutex_lock(&g->lock);
	clear_queue_locked(g);
	pthread_mutex_unlock(&g->lock);

	glog(g, GOGGLES_LOG_INFO, "stopped: %llu frames sent, %llu dropped (%llu over the size limit)",
	     (unsigned long long)g->stats.frames_sent, (unsigned long long)g->stats.frames_dropped,
	     (unsigned long long)g->stats.frames_oversize);
	if (g->cfg.status)
		g->cfg.status(GOGGLES_STOPPED, NULL, g->cfg.userdata);

	free(g->wire);
	pthread_mutex_destroy(&g->lock);
	pthread_cond_destroy(&g->cond);
	pthread_mutex_destroy(&g->ses_lock);
	free(g);
}

bool goggles_submit(goggles_t *g, const uint8_t *frame, size_t len, bool keyframe)
{
	if (!g || !frame || !len)
		return false;

	bool log_oversize = false;
	bool accepted = false;

	pthread_mutex_lock(&g->lock);
	if (g->status != GOGGLES_STREAMING) {
		g->need_keyframe = true;
		goto out;
	}
	if (len > g->cfg.max_frame_bytes) {
		g->stats.frames_oversize++;
		g->stats.frames_dropped++;
		g->need_keyframe = true;
		log_oversize = g->stats.frames_oversize == 1 || g->stats.frames_oversize - g->last_oversize_log >= 50;
		if (log_oversize)
			g->last_oversize_log = g->stats.frames_oversize;
		goto out;
	}
	if (g->q_count == QUEUE_MAX) { /* USB can't keep up: drop backlog, resync on a keyframe */
		clear_queue_locked(g);
		g->need_keyframe = true;
	}
	if (g->need_keyframe && !keyframe) {
		g->stats.frames_dropped++;
		goto out;
	}

	uint8_t *copy = malloc(len);
	if (!copy) {
		g->stats.frames_dropped++;
		goto out;
	}
	memcpy(copy, frame, len);
	int idx = (g->q_head + g->q_count) % QUEUE_MAX;
	g->queue[idx] = (queued_frame){copy, len, keyframe};
	g->q_count++;
	g->need_keyframe = false;
	accepted = true;
	pthread_cond_broadcast(&g->cond);

out:
	pthread_mutex_unlock(&g->lock);
	if (log_oversize)
		glog(g, GOGGLES_LOG_WARNING,
		     "dropped a %zu-byte %s (limit %zu bytes; bigger frames freeze the goggles). Lower the "
		     "bitrate if this keeps happening",
		     len, keyframe ? "keyframe" : "frame", g->cfg.max_frame_bytes);
	return accepted;
}

bool goggles_needs_keyframe(goggles_t *g)
{
	pthread_mutex_lock(&g->lock);
	bool v = g->need_keyframe;
	pthread_mutex_unlock(&g->lock);
	return v;
}

goggles_status goggles_get_status(goggles_t *g)
{
	pthread_mutex_lock(&g->lock);
	goggles_status s = g->status;
	pthread_mutex_unlock(&g->lock);
	return s;
}

void goggles_get_stats(goggles_t *g, goggles_stats *out)
{
	pthread_mutex_lock(&g->lock);
	*out = g->stats;
	pthread_mutex_unlock(&g->lock);
}

const char *goggles_status_name(goggles_status s)
{
	switch (s) {
	case GOGGLES_STOPPED:
		return "stopped";
	case GOGGLES_SEARCHING:
		return "waiting for goggles on USB";
	case GOGGLES_CONNECTING:
		return "connecting";
	case GOGGLES_WAITING_VF:
		return "goggles connected, waiting for Virtual Flight";
	case GOGGLES_STREAMING:
		return "streaming";
	}
	return "?";
}

static void probe_log(usbl_log_level level, const char *msg, void *userdata)
{
	(void)userdata;
	if (level <= USBL_LOG_WARNING)
		fprintf(stderr, "%s\n", msg);
}

bool goggles_probe(char *description, size_t description_len)
{
	usbl_ctx *ctx = usbl_ctx_create(probe_log, NULL);
	if (!ctx)
		return false;
	bool found = usbl_probe(ctx, description, description_len);
	usbl_ctx_destroy(ctx);
	return found;
}
