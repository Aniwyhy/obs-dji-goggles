/*
 * USB transport to stock DJI Goggles 2 / Goggles Integra (Virtual Flight mode).
 *
 * goggles_start() spawns a worker thread that keeps looking for the goggles,
 * runs the control handshake, and sends submitted H.264 frames while the
 * goggles are in More > DJI Virtual Flight. It reconnects on its own when
 * the cable is replugged or the goggles leave/re-enter Virtual Flight.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define GOGGLES_USB_VID 0x2CA3
#define GOGGLES_USB_PID 0x0020
#define GOGGLES_USB_INTERFACE 4
#define GOGGLES_EP_OUT 0x04
#define GOGGLES_EP_IN 0x85

/* Keyframes of ~65 KB froze Goggles 2 until a power cycle; never send
 * an access unit bigger than this. */
#define GOGGLES_DEFAULT_MAX_FRAME 56000

typedef enum {
	GOGGLES_LOG_ERROR,
	GOGGLES_LOG_WARNING,
	GOGGLES_LOG_INFO,
	GOGGLES_LOG_DEBUG,
} goggles_log_level;

typedef enum {
	GOGGLES_STOPPED,
	GOGGLES_SEARCHING,  /* no goggles on USB */
	GOGGLES_CONNECTING, /* handshake in progress */
	GOGGLES_WAITING_VF, /* connected, but Virtual Flight isn't open */
	GOGGLES_STREAMING,
} goggles_status;

typedef void (*goggles_log_fn)(goggles_log_level level, const char *msg, void *userdata);
typedef void (*goggles_status_fn)(goggles_status status, const char *detail, void *userdata);

typedef struct goggles_config {
	size_t max_frame_bytes;   /* 0 = GOGGLES_DEFAULT_MAX_FRAME */
	size_t usb_write_size;    /* 0 = 16384 */
	goggles_log_fn log;       /* optional */
	goggles_status_fn status; /* optional, called from the worker thread */
	void *userdata;
} goggles_config;

typedef struct goggles_stats {
	uint64_t frames_sent;
	uint64_t frames_dropped;
	uint64_t frames_oversize;
	uint64_t bytes_sent;
} goggles_stats;

typedef struct goggles goggles_t;

goggles_t *goggles_start(const goggles_config *cfg);
void goggles_stop(goggles_t *g); /* joins threads and frees g */

/* Queue one complete access unit (Annex-B, no AUD; keyframes must carry
 * SPS/PPS). Copies the data and never blocks. Returns false if dropped. */
bool goggles_submit(goggles_t *g, const uint8_t *frame, size_t len, bool keyframe);

/* True after a drop or (re)connect until the next keyframe is accepted. */
bool goggles_needs_keyframe(goggles_t *g);

goggles_status goggles_get_status(goggles_t *g);
void goggles_get_stats(goggles_t *g, goggles_stats *out);
const char *goggles_status_name(goggles_status s);

/* One-shot probe: is a DJI Goggles 2/Integra on USB right now? */
bool goggles_probe(char *description, size_t description_len);

#ifdef __cplusplus
}
#endif
