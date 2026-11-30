/*
 * Minimal USB link to the goggles' interface 4 (bulk OUT 0x04 / IN 0x85),
 * with interchangeable backends:
 *
 *   - libusb-1.0          macOS, Linux; Windows only if WinUSB is bound
 *                         to the goggles' interface (e.g. via Zadig)
 *   - DJI libusb0 (Win)   DJI's own driver installed by DJI Assistant 2,
 *                         reached through System32\libusb0_device.dll
 *
 * usbl_open() tries the backends in that order of preference for the
 * platform and returns the first that finds and claims the goggles.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define USBL_VID 0x2CA3
#define USBL_PID 0x0020
#define USBL_INTERFACE 4
#define USBL_EP_OUT 0x04
#define USBL_EP_IN 0x85

typedef enum {
	USBL_OK = 0,
	USBL_TIMEOUT = -1,
	USBL_GONE = -2, /* device unplugged */
	USBL_ERROR = -3,
} usbl_result;

typedef enum {
	USBL_LOG_ERROR,
	USBL_LOG_WARNING,
	USBL_LOG_INFO,
	USBL_LOG_DEBUG,
} usbl_log_level;

typedef void (*usbl_log_fn)(usbl_log_level level, const char *msg, void *userdata);

typedef struct usbl_ctx usbl_ctx;
typedef struct usb_link usb_link;

/* One context per long-lived user; loads libraries / starts libusb. */
usbl_ctx *usbl_ctx_create(usbl_log_fn log, void *userdata);
void usbl_ctx_destroy(usbl_ctx *ctx);

/* Find, open and claim the goggles. NULL if not present (or not usable). */
usb_link *usbl_open(usbl_ctx *ctx);
void usbl_close(usb_link *link);
const char *usbl_backend_name(const usb_link *link);

/* Single bulk transfers (callers chunk large writes). Safe to call write and
 * read concurrently from two threads. */
usbl_result usbl_write(usb_link *link, const uint8_t *data, size_t len, unsigned timeout_ms);
usbl_result usbl_read(usb_link *link, uint8_t *buf, size_t cap, size_t *got, unsigned timeout_ms);

/* Is a Goggles 2 / Integra on USB right now? Fills a description. */
bool usbl_probe(usbl_ctx *ctx, char *description, size_t description_len);

/* ---- backend interface (internal) ---------------------------------------- */

typedef struct usbl_backend {
	const char *name;
	void *(*init)(usbl_ctx *ctx); /* NULL = backend unavailable */
	void (*shutdown)(void *state);
	void *(*open)(void *state, usbl_ctx *ctx);
	void (*close)(void *handle);
	usbl_result (*write)(void *handle, const uint8_t *data, size_t len, unsigned timeout_ms);
	usbl_result (*read)(void *handle, uint8_t *buf, size_t cap, size_t *got, unsigned timeout_ms);
	bool (*probe)(void *state, char *description, size_t description_len);
} usbl_backend;

#if defined(__MINGW32__)
#define USBL_PRINTF(a, b) __attribute__((format(gnu_printf, a, b)))
#elif defined(__GNUC__)
#define USBL_PRINTF(a, b) __attribute__((format(printf, a, b)))
#else
#define USBL_PRINTF(a, b)
#endif

USBL_PRINTF(3, 4)
void usbl_log(usbl_ctx *ctx, usbl_log_level level, const char *fmt, ...);

extern const usbl_backend usbl_backend_libusb;
#ifdef _WIN32
extern const usbl_backend usbl_backend_dji_libusb0;
#endif

#ifdef __cplusplus
}
#endif
