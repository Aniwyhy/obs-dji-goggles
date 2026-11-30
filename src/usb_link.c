#include "usb_link.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

/* Preference order. On Windows DJI's own driver comes first: it is what a
 * stock PC with DJI Assistant 2 installed has bound to the goggles. */
static const usbl_backend *const BACKENDS[] = {
#ifdef _WIN32
	&usbl_backend_dji_libusb0,
#endif
	&usbl_backend_libusb,
};
#define NUM_BACKENDS (sizeof(BACKENDS) / sizeof(*BACKENDS))

struct usbl_ctx {
	usbl_log_fn log;
	void *userdata;
	void *state[NUM_BACKENDS];
};

struct usb_link {
	const usbl_backend *backend;
	void *handle;
};

void usbl_log(usbl_ctx *ctx, usbl_log_level level, const char *fmt, ...)
{
	if (!ctx || !ctx->log)
		return;
	char msg[512];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(msg, sizeof(msg), fmt, ap);
	va_end(ap);
	ctx->log(level, msg, ctx->userdata);
}

usbl_ctx *usbl_ctx_create(usbl_log_fn log, void *userdata)
{
	usbl_ctx *ctx = calloc(1, sizeof(*ctx));
	if (!ctx)
		return NULL;
	ctx->log = log;
	ctx->userdata = userdata;
	bool any = false;
	for (size_t i = 0; i < NUM_BACKENDS; i++) {
		ctx->state[i] = BACKENDS[i]->init(ctx);
		any |= ctx->state[i] != NULL;
	}
	if (!any) {
		usbl_log(ctx, USBL_LOG_ERROR, "no USB backend could be initialised");
		free(ctx);
		return NULL;
	}
	return ctx;
}

void usbl_ctx_destroy(usbl_ctx *ctx)
{
	if (!ctx)
		return;
	for (size_t i = 0; i < NUM_BACKENDS; i++)
		if (ctx->state[i])
			BACKENDS[i]->shutdown(ctx->state[i]);
	free(ctx);
}

usb_link *usbl_open(usbl_ctx *ctx)
{
	for (size_t i = 0; i < NUM_BACKENDS; i++) {
		if (!ctx->state[i])
			continue;
		void *h = BACKENDS[i]->open(ctx->state[i], ctx);
		if (!h)
			continue;
		usb_link *link = calloc(1, sizeof(*link));
		if (!link) {
			BACKENDS[i]->close(h);
			return NULL;
		}
		link->backend = BACKENDS[i];
		link->handle = h;
		return link;
	}
	return NULL;
}

void usbl_close(usb_link *link)
{
	if (!link)
		return;
	link->backend->close(link->handle);
	free(link);
}

const char *usbl_backend_name(const usb_link *link)
{
	return link ? link->backend->name : "none";
}

usbl_result usbl_write(usb_link *link, const uint8_t *data, size_t len, unsigned timeout_ms)
{
	return link->backend->write(link->handle, data, len, timeout_ms);
}

usbl_result usbl_read(usb_link *link, uint8_t *buf, size_t cap, size_t *got, unsigned timeout_ms)
{
	return link->backend->read(link->handle, buf, cap, got, timeout_ms);
}

bool usbl_probe(usbl_ctx *ctx, char *description, size_t description_len)
{
	for (size_t i = 0; i < NUM_BACKENDS; i++)
		if (ctx->state[i] && BACKENDS[i]->probe(ctx->state[i], description, description_len))
			return true;
	return false;
}
