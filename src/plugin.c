/*
 * OBS plugin: stream the OBS program output to DJI Goggles 2 / Goggles
 * Integra over USB (stock firmware, More > DJI Virtual Flight).
 *
 * - Registers an encoded output "dji_goggles_output" that hands H.264
 *   access units to the USB transport in goggles.c.
 * - Adds Tools menu entries and a hotkey to start/stop it, using its own
 *   H.264 encoder tuned for the goggles (independent of Stream/Record).
 * - Settings live in <OBS config>/plugin_config/dji-goggles/config.json.
 */
#include <sys/stat.h> /* before util/platform.h, which declares os_stat(struct stat *) */

#include <obs-module.h>
#include <obs-frontend-api.h>
#include <util/platform.h>
#include <util/dstr.h>
/* not util/threading.h: its Windows half needs MSVC intrinsics MinGW lacks */
#include <pthread.h>

#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>
#else
#include <spawn.h>
#include <sys/wait.h>
#endif

#include "goggles.h"
#include "h264.h"

OBS_DECLARE_MODULE()

#define PLUGIN_NAME "dji-goggles"
#ifndef PLUGIN_VERSION
#define PLUGIN_VERSION "1.0.1"
#endif
#define OUTPUT_ID "dji_goggles_output"

#define plog(level, fmt, ...) blog(level, "[" PLUGIN_NAME "] " fmt, ##__VA_ARGS__)

#if defined(__APPLE__)
#include <crt_externs.h>
#define plugin_environ (*_NSGetEnviron())
#elif !defined(_WIN32)
extern char **environ;
#define plugin_environ environ
#endif

MODULE_EXPORT const char *obs_module_name(void)
{
	return "DJI Goggles USB Output";
}

MODULE_EXPORT const char *obs_module_description(void)
{
	return "Streams the OBS output to DJI Goggles 2 / Goggles Integra over USB (DJI Virtual Flight mode).";
}

/* ======================================================================== */
/* Output                                                                    */
/* ======================================================================== */

struct goggles_output {
	obs_output_t *output;
	goggles_t *goggles;
	size_t max_frame_bytes;

	uint8_t *buf;
	size_t buf_cap;
	uint8_t *header; /* SPS/PPS from the encoder's extra data, filtered */
	size_t header_len;

	volatile bool active;
};

static const char *gout_name(void *type_data)
{
	UNUSED_PARAMETER(type_data);
	return "DJI Goggles (USB)";
}

static void gout_log(goggles_log_level level, const char *msg, void *userdata)
{
	UNUSED_PARAMETER(userdata);
	int l = level == GOGGLES_LOG_ERROR     ? LOG_ERROR
		: level == GOGGLES_LOG_WARNING ? LOG_WARNING
		: level == GOGGLES_LOG_INFO    ? LOG_INFO
					       : LOG_DEBUG;
	plog(l, "%s", msg);
}

static void *gout_create(obs_data_t *settings, obs_output_t *output)
{
	struct goggles_output *g = bzalloc(sizeof(*g));
	g->output = output;
	g->max_frame_bytes = (size_t)obs_data_get_int(settings, "max_frame_bytes");
	return g;
}

static void gout_destroy(void *data)
{
	struct goggles_output *g = data;
	if (g->goggles)
		goggles_stop(g->goggles);
	bfree(g->buf);
	bfree(g->header);
	bfree(g);
}

static void gout_defaults(obs_data_t *settings)
{
	obs_data_set_default_int(settings, "max_frame_bytes", GOGGLES_DEFAULT_MAX_FRAME);
}

static bool ensure_buf(struct goggles_output *g, size_t need)
{
	if (need <= g->buf_cap)
		return true;
	g->buf = brealloc(g->buf, need);
	g->buf_cap = need;
	return g->buf != NULL;
}

static void load_header(struct goggles_output *g, obs_encoder_t *enc)
{
	uint8_t *extra = NULL;
	size_t size = 0;
	if (!enc || !obs_encoder_get_extra_data(enc, &extra, &size) || !size)
		return;
	bfree(g->header);
	g->header = bmalloc(size * 2 + 16);
	g->header_len = h264_filter_au(extra, size, g->header, size * 2 + 16, NULL);
}

static bool gout_start(void *data)
{
	struct goggles_output *g = data;

	if (!obs_output_can_begin_data_capture(g->output, 0))
		return false;
	if (!obs_output_initialize_encoders(g->output, 0))
		return false;

	goggles_config cfg = {
		.max_frame_bytes = g->max_frame_bytes,
		.log = gout_log,
		.userdata = g,
	};
	g->goggles = goggles_start(&cfg);
	if (!g->goggles) {
		obs_output_set_last_error(g->output, "Could not start the USB transport (libusb).");
		return false;
	}

	g->active = true;
	obs_output_begin_data_capture(g->output, 0);
	return true;
}

static void gout_stop(void *data, uint64_t ts)
{
	UNUSED_PARAMETER(ts);
	struct goggles_output *g = data;
	if (!g->active)
		return;
	g->active = false;
	obs_output_end_data_capture(g->output);
	goggles_stop(g->goggles);
	g->goggles = NULL;
}

static void gout_packet(void *data, struct encoder_packet *pkt)
{
	struct goggles_output *g = data;

	if (!pkt) { /* encoder failure */
		obs_output_signal_stop(g->output, OBS_OUTPUT_ENCODE_ERROR);
		return;
	}
	if (!g->active || pkt->type != OBS_ENCODER_VIDEO || !g->goggles)
		return;

	/* While resyncing, skip non-keyframes without doing any work. */
	if (!pkt->keyframe && goggles_needs_keyframe(g->goggles))
		return;

	if (pkt->keyframe && !g->header)
		load_header(g, pkt->encoder);

	size_t cap = g->header_len + pkt->size * 2 + 16;
	if (!ensure_buf(g, cap))
		return;

	h264_info info;
	size_t len = h264_filter_au(pkt->data, pkt->size, g->buf + g->header_len, cap - g->header_len, &info);
	if (!len)
		return;

	uint8_t *frame = g->buf + g->header_len;
	if (pkt->keyframe && !info.has_sps && g->header_len) {
		/* Encoder keeps SPS/PPS out of band: put them in front of the keyframe. */
		memcpy(g->buf, g->header, g->header_len);
		frame = g->buf;
		len += g->header_len;
	}

	goggles_submit(g->goggles, frame, len, pkt->keyframe);
}

static uint64_t gout_total_bytes(void *data)
{
	struct goggles_output *g = data;
	if (!g->goggles)
		return 0;
	goggles_stats st;
	goggles_get_stats(g->goggles, &st);
	return st.bytes_sent;
}

static int gout_dropped(void *data)
{
	struct goggles_output *g = data;
	if (!g->goggles)
		return 0;
	goggles_stats st;
	goggles_get_stats(g->goggles, &st);
	return (int)st.frames_dropped;
}

static struct obs_output_info goggles_output_info = {
	.id = OUTPUT_ID,
	.flags = OBS_OUTPUT_VIDEO | OBS_OUTPUT_ENCODED,
	.encoded_video_codecs = "h264",
	.get_name = gout_name,
	.create = gout_create,
	.destroy = gout_destroy,
	.start = gout_start,
	.stop = gout_stop,
	.encoded_packet = gout_packet,
	.get_defaults = gout_defaults,
	.get_total_bytes = gout_total_bytes,
	.get_dropped_frames = gout_dropped,
};

/* ======================================================================== */
/* Frontend: config, Tools menu, hotkey                                      */
/* ======================================================================== */

static obs_output_t *g_output;
static obs_encoder_t *g_encoder;
static obs_hotkey_id g_hotkey = OBS_INVALID_HOTKEY_ID;
static pthread_mutex_t g_mutex = PTHREAD_MUTEX_INITIALIZER;

static void config_defaults(obs_data_t *c)
{
	obs_data_set_default_string(c, "encoder", "x264");
	obs_data_set_default_int(c, "bitrate_kbps", 16000);
	obs_data_set_default_int(c, "keyint_sec", 1);
	obs_data_set_default_int(c, "width", 1920);
	obs_data_set_default_int(c, "height", 1080);
	obs_data_set_default_int(c, "max_frame_bytes", GOGGLES_DEFAULT_MAX_FRAME);
	obs_data_set_default_string(c, "x264_preset", "superfast");
	obs_data_set_default_string(c, "profile", "high");
	obs_data_set_default_bool(c, "autostart", false);
}

static char *config_path(void)
{
	return obs_module_config_path("config.json");
}

/* Load config.json, filling in defaults, and write it back so users can
 * see every available key. */
static obs_data_t *load_config(void)
{
	char *path = config_path();
	obs_data_t *c = NULL;
	if (path && os_file_exists(path))
		c = obs_data_create_from_json_file_safe(path, "bak");
	if (!c)
		c = obs_data_create();
	config_defaults(c);

	if (path) {
		struct dstr dir = {0};
		dstr_copy(&dir, path);
		char *slash = strrchr(dir.array, '/');
		char *bslash = strrchr(dir.array, '\\');
		if (bslash > slash)
			slash = bslash;
		if (slash)
			*slash = 0;
		os_mkdirs(dir.array);
		dstr_free(&dir);

		/* materialise defaults into the file */
		obs_data_t *full = obs_data_create();
		const char *skeys[] = {"encoder", "x264_preset", "profile"};
		const char *ikeys[] = {"bitrate_kbps", "keyint_sec", "width", "height", "max_frame_bytes"};
		for (size_t i = 0; i < sizeof(skeys) / sizeof(*skeys); i++)
			obs_data_set_string(full, skeys[i], obs_data_get_string(c, skeys[i]));
		for (size_t i = 0; i < sizeof(ikeys) / sizeof(*ikeys); i++)
			obs_data_set_int(full, ikeys[i], obs_data_get_int(c, ikeys[i]));
		obs_data_set_bool(full, "autostart", obs_data_get_bool(c, "autostart"));
		obs_data_save_json_pretty_safe(full, path, "tmp", "bak");
		obs_data_release(full);
	}
	bfree(path);
	return c;
}

static const char *const VT_H264_IDS[] = {
	"com.apple.videotoolbox.videoencoder.ave.avc",  /* Apple Silicon */
	"com.apple.videotoolbox.videoencoder.h264.gva", /* Intel Macs */
	NULL,
};

static bool encoder_exists(const char *id)
{
	return obs_get_encoder_codec(id) != NULL;
}

static obs_encoder_t *create_encoder(obs_data_t *cfg)
{
	const char *pref = obs_data_get_string(cfg, "encoder");
	int bitrate = (int)obs_data_get_int(cfg, "bitrate_kbps");
	int keyint = (int)obs_data_get_int(cfg, "keyint_sec");
	int max_frame = (int)obs_data_get_int(cfg, "max_frame_bytes");
	const char *profile = obs_data_get_string(cfg, "profile");

	/* VBV buffer sized so no frame (keyframes included) can exceed ~90% of the
	 * goggles' frame limit. */
	int vbv_kbits = max_frame * 8 * 9 / 10 / 1000;

	obs_data_t *s = obs_data_create();
	obs_encoder_t *enc = NULL;

	if (astrcmpi(pref, "apple") == 0) {
		for (const char *const *id = VT_H264_IDS; *id && !enc; id++) {
			if (!encoder_exists(*id))
				continue;
			obs_data_set_string(s, "rate_control", "CBR");
			obs_data_set_int(s, "bitrate", bitrate);
			obs_data_set_int(s, "keyint_sec", keyint);
			obs_data_set_string(s, "profile", profile);
			obs_data_set_bool(s, "bframes", false);
			obs_data_set_bool(s, "limit_bitrate", true);
			obs_data_set_int(s, "max_bitrate", bitrate);
			obs_data_set_double(s, "max_bitrate_window", 0.1);
			enc = obs_video_encoder_create(*id, "dji-goggles-encoder", s, NULL);
			if (enc)
				plog(LOG_INFO, "using Apple VideoToolbox encoder %s (experimental: keyframe size is "
					       "not strictly capped)",
				     *id);
		}
		if (!enc)
			plog(LOG_WARNING, "Apple VideoToolbox H.264 encoder not available, falling back to x264");
	}

	if (!enc) {
		obs_data_clear(s);
		obs_data_set_string(s, "rate_control", "CBR");
		obs_data_set_int(s, "bitrate", bitrate);
		obs_data_set_bool(s, "use_bufsize", true);
		obs_data_set_int(s, "buffer_size", vbv_kbits);
		obs_data_set_int(s, "keyint_sec", keyint);
		obs_data_set_string(s, "preset", obs_data_get_string(cfg, "x264_preset"));
		obs_data_set_string(s, "profile", profile);
		obs_data_set_string(s, "tune", "zerolatency");
		obs_data_set_int(s, "bf", 0);
		obs_data_set_bool(s, "repeat_headers", true);
		obs_data_set_string(s, "x264opts", "");
		enc = obs_video_encoder_create("obs_x264", "dji-goggles-encoder", s, NULL);
		if (enc)
			plog(LOG_INFO, "using x264 (%s), %d kbps, VBV %d kbit, keyframe every %d s",
			     obs_data_get_string(cfg, "x264_preset"), bitrate, vbv_kbits, keyint);
	}

	obs_data_release(s);
	return enc;
}

static void release_all(void)
{
	if (g_output) {
		obs_output_release(g_output);
		g_output = NULL;
	}
	if (g_encoder) {
		obs_encoder_release(g_encoder);
		g_encoder = NULL;
	}
}

static bool is_running(void)
{
	return g_output && obs_output_active(g_output);
}

static void start_goggles(void)
{
	pthread_mutex_lock(&g_mutex);
	if (is_running()) {
		pthread_mutex_unlock(&g_mutex);
		return;
	}
	release_all();

	obs_data_t *cfg = load_config();
	g_encoder = create_encoder(cfg);
	if (!g_encoder) {
		plog(LOG_ERROR, "could not create an H.264 encoder");
		obs_data_release(cfg);
		pthread_mutex_unlock(&g_mutex);
		return;
	}

	struct obs_video_info ovi;
	uint32_t w = (uint32_t)obs_data_get_int(cfg, "width");
	uint32_t h = (uint32_t)obs_data_get_int(cfg, "height");
	if (obs_get_video_info(&ovi) && (ovi.output_width != w || ovi.output_height != h))
		obs_encoder_set_scaled_size(g_encoder, w, h);
	if (obs_get_video_info(&ovi) && ovi.output_width * 9 != ovi.output_height * 16)
		plog(LOG_WARNING, "OBS output is %ux%u, not 16:9; the image will be stretched to %ux%u",
		     ovi.output_width, ovi.output_height, w, h);
	if (obs_get_video_info(&ovi) && ovi.fps_den && (ovi.fps_num / ovi.fps_den) < 50)
		plog(LOG_WARNING, "OBS runs at %u/%u fps; the goggles are known to work at 60-100 fps "
				  "(Settings > Video > Common FPS Values)",
		     ovi.fps_num, ovi.fps_den);
	obs_encoder_set_video(g_encoder, obs_get_video());

	obs_data_t *os = obs_data_create();
	obs_data_set_int(os, "max_frame_bytes", obs_data_get_int(cfg, "max_frame_bytes"));
	g_output = obs_output_create(OUTPUT_ID, "dji-goggles-output", os, NULL);
	obs_data_release(os);
	obs_data_release(cfg);

	if (!g_output) {
		plog(LOG_ERROR, "could not create the goggles output");
		release_all();
		pthread_mutex_unlock(&g_mutex);
		return;
	}
	obs_output_set_video_encoder(g_output, g_encoder);

	if (!obs_output_start(g_output)) {
		const char *err = obs_output_get_last_error(g_output);
		plog(LOG_ERROR, "failed to start: %s", err ? err : "unknown error");
		release_all();
	} else {
		plog(LOG_INFO, "started; put on the goggles and open More > DJI Virtual Flight");
	}
	pthread_mutex_unlock(&g_mutex);
}

static void stop_goggles(void)
{
	pthread_mutex_lock(&g_mutex);
	if (g_output) {
		obs_output_stop(g_output);
		plog(LOG_INFO, "stopped");
	}
	release_all();
	pthread_mutex_unlock(&g_mutex);
}

static void toggle_goggles(void)
{
	if (is_running())
		stop_goggles();
	else
		start_goggles();
}

static void menu_toggle(void *data)
{
	UNUSED_PARAMETER(data);
	toggle_goggles();
}

static void menu_settings(void *data)
{
	UNUSED_PARAMETER(data);
	obs_data_release(load_config()); /* make sure the file exists */
	char *path = config_path();
	if (!path)
		return;
#ifdef _WIN32
	/* Open in Notepad: .json often has no handler on Windows. */
	wchar_t wpath[1024];
	bool opened = false;
	if (MultiByteToWideChar(CP_UTF8, 0, path, -1, wpath, (int)(sizeof(wpath) / sizeof(*wpath))) > 0)
		opened = (INT_PTR)ShellExecuteW(NULL, L"open", L"notepad.exe", wpath, NULL, SW_SHOWNORMAL) > 32;
#else
#ifdef __APPLE__
	char *argv[] = {"/usr/bin/open", "-t", path, NULL};
#else
	char *argv[] = {"xdg-open", path, NULL};
#endif
	pid_t pid;
	bool opened = posix_spawnp(&pid, argv[0], NULL, NULL, argv, plugin_environ) == 0;
	if (opened)
		waitpid(pid, NULL, 0); /* open/xdg-open hand off and exit quickly */
#endif
	if (opened)
		plog(LOG_INFO, "opened settings file %s (changes apply on next start)", path);
	else
		plog(LOG_WARNING, "settings file: %s", path);
	bfree(path);
}

static void hotkey_toggle(void *data, obs_hotkey_id id, obs_hotkey_t *hotkey, bool pressed)
{
	UNUSED_PARAMETER(data);
	UNUSED_PARAMETER(id);
	UNUSED_PARAMETER(hotkey);
	if (pressed)
		toggle_goggles();
}

static void save_cb(obs_data_t *save_data, bool saving, void *data)
{
	UNUSED_PARAMETER(data);
	if (g_hotkey == OBS_INVALID_HOTKEY_ID)
		return;
	if (saving) {
		obs_data_array_t *a = obs_hotkey_save(g_hotkey);
		obs_data_set_array(save_data, "dji_goggles_toggle_hotkey", a);
		obs_data_array_release(a);
	} else {
		obs_data_array_t *a = obs_data_get_array(save_data, "dji_goggles_toggle_hotkey");
		if (a) {
			obs_hotkey_load(g_hotkey, a);
			obs_data_array_release(a);
		}
	}
}

static void event_cb(enum obs_frontend_event event, void *data)
{
	UNUSED_PARAMETER(data);
	if (event == OBS_FRONTEND_EVENT_FINISHED_LOADING) {
		obs_data_t *cfg = load_config();
		bool autostart = obs_data_get_bool(cfg, "autostart");
		obs_data_release(cfg);
		if (autostart)
			start_goggles();
	} else if (event == OBS_FRONTEND_EVENT_EXIT) {
		stop_goggles();
	}
}

bool obs_module_load(void)
{
	obs_register_output(&goggles_output_info);

	obs_frontend_add_tools_menu_item("DJI Goggles: Start / Stop", menu_toggle, NULL);
	obs_frontend_add_tools_menu_item("DJI Goggles: Settings…", menu_settings, NULL);
	g_hotkey = obs_hotkey_register_frontend("dji_goggles.toggle", "DJI Goggles: Start / Stop", hotkey_toggle,
						NULL);
	obs_frontend_add_save_callback(save_cb, NULL);
	obs_frontend_add_event_callback(event_cb, NULL);

	plog(LOG_INFO, "loaded (version %s)", PLUGIN_VERSION);
	return true;
}

void obs_module_unload(void)
{
	obs_frontend_remove_event_callback(event_cb, NULL);
	obs_frontend_remove_save_callback(save_cb, NULL);
	stop_goggles();
	if (g_hotkey != OBS_INVALID_HOTKEY_ID)
		obs_hotkey_unregister(g_hotkey);
}
