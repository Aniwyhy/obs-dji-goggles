/* libusb-1.0 backend (macOS, Linux; Windows with WinUSB bound to MI_04). */
#include "usb_link.h"

#include <libusb.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct lu_state {
	libusb_context *ctx;
	int last_warning; /* libusb error last reported, to avoid log spam on retries */
} lu_state;

typedef struct lu_handle {
	libusb_device_handle *h;
} lu_handle;

static void *lu_init(usbl_ctx *ctx)
{
	lu_state *s = calloc(1, sizeof(*s));
	if (!s)
		return NULL;
	int r = libusb_init(&s->ctx);
	if (r != 0) {
		usbl_log(ctx, USBL_LOG_WARNING, "libusb_init failed: %s", libusb_error_name(r));
		free(s);
		return NULL;
	}
	return s;
}

static void lu_shutdown(void *state)
{
	lu_state *s = state;
	libusb_exit(s->ctx);
	free(s);
}

/* Check interface 4 has bulk endpoints 0x04/0x85; warn on full speed. */
static bool check_interface(usbl_ctx *ctx, libusb_device *dev)
{
	struct libusb_config_descriptor *cfg = NULL;
	if (libusb_get_active_config_descriptor(dev, &cfg) != 0 || !cfg)
		return false;

	bool ok = false;
	for (int i = 0; i < cfg->bNumInterfaces && !ok; i++) {
		const struct libusb_interface *itf = &cfg->interface[i];
		for (int a = 0; a < itf->num_altsetting && !ok; a++) {
			const struct libusb_interface_descriptor *d = &itf->altsetting[a];
			if (d->bInterfaceNumber != USBL_INTERFACE)
				continue;
			bool out = false, in = false;
			int mps = 0;
			for (int e = 0; e < d->bNumEndpoints; e++) {
				const struct libusb_endpoint_descriptor *ep = &d->endpoint[e];
				if (ep->bEndpointAddress == USBL_EP_OUT) {
					out = true;
					mps = ep->wMaxPacketSize;
				}
				if (ep->bEndpointAddress == USBL_EP_IN)
					in = true;
			}
			ok = out && in;
			if (ok && mps && mps < 512)
				usbl_log(ctx, USBL_LOG_WARNING,
					 "goggles are connected at USB full speed (12 Mbit/s); video needs a "
					 "USB 2.0 high-speed data cable/port");
		}
	}
	libusb_free_config_descriptor(cfg);
	return ok;
}

static void *lu_open(void *state, usbl_ctx *ctx)
{
	lu_state *s = state;
	libusb_device_handle *h = libusb_open_device_with_vid_pid(s->ctx, USBL_VID, USBL_PID);
	if (!h)
		return NULL;

	if (!check_interface(ctx, libusb_get_device(h))) {
		if (s->last_warning != 1)
			usbl_log(ctx, USBL_LOG_WARNING,
				 "DJI device %04x:%04x found but interface %d with endpoints 0x%02x/0x%02x is "
				 "missing",
				 USBL_VID, USBL_PID, USBL_INTERFACE, USBL_EP_OUT, USBL_EP_IN);
		s->last_warning = 1;
		libusb_close(h);
		return NULL;
	}

	libusb_set_auto_detach_kernel_driver(h, 1); /* Linux only; harmless elsewhere */
	int r = libusb_claim_interface(h, USBL_INTERFACE);
	if (r != 0) {
		if (s->last_warning != r)
			usbl_log(ctx, USBL_LOG_WARNING, "cannot claim goggles USB interface %d: %s%s", USBL_INTERFACE,
				 libusb_error_name(r),
				 r == LIBUSB_ERROR_ACCESS ? " (on Linux install the udev rule from the README)" : "");
		s->last_warning = r;
		libusb_close(h);
		return NULL;
	}
	s->last_warning = 0;
	libusb_clear_halt(h, USBL_EP_OUT);
	libusb_clear_halt(h, USBL_EP_IN);

	lu_handle *lh = calloc(1, sizeof(*lh));
	if (!lh) {
		libusb_release_interface(h, USBL_INTERFACE);
		libusb_close(h);
		return NULL;
	}
	lh->h = h;
	return lh;
}

static void lu_close(void *handle)
{
	lu_handle *lh = handle;
	libusb_release_interface(lh->h, USBL_INTERFACE);
	libusb_close(lh->h);
	free(lh);
}

static usbl_result map_error(int r)
{
	switch (r) {
	case 0:
		return USBL_OK;
	case LIBUSB_ERROR_TIMEOUT:
	case LIBUSB_ERROR_INTERRUPTED:
		return USBL_TIMEOUT;
	case LIBUSB_ERROR_NO_DEVICE:
		return USBL_GONE;
	default:
		return USBL_ERROR;
	}
}

static usbl_result lu_write(void *handle, const uint8_t *data, size_t len, unsigned timeout_ms)
{
	lu_handle *lh = handle;
	int done = 0;
	int r = libusb_bulk_transfer(lh->h, USBL_EP_OUT, (unsigned char *)data, (int)len, &done, timeout_ms);
	if (r == 0 && (size_t)done != len)
		return USBL_ERROR;
	return map_error(r);
}

static usbl_result lu_read(void *handle, uint8_t *buf, size_t cap, size_t *got, unsigned timeout_ms)
{
	lu_handle *lh = handle;
	int n = 0;
	int r = libusb_bulk_transfer(lh->h, USBL_EP_IN, buf, (int)cap, &n, timeout_ms);
	*got = n > 0 ? (size_t)n : 0;
	if (*got) /* data may arrive together with a timeout */
		return USBL_OK;
	return map_error(r);
}

static bool lu_probe(void *state, char *description, size_t description_len)
{
	lu_state *s = state;
	bool found = false;
	libusb_device **list = NULL;
	ssize_t count = libusb_get_device_list(s->ctx, &list);
	for (ssize_t i = 0; i < count && !found; i++) {
		struct libusb_device_descriptor d;
		if (libusb_get_device_descriptor(list[i], &d) != 0)
			continue;
		if (d.idVendor != USBL_VID || d.idProduct != USBL_PID)
			continue;
		found = true;
		if (description && description_len) {
			char product[128] = "";
			libusb_device_handle *h = NULL;
			if (libusb_open(list[i], &h) == 0) {
				if (d.iProduct)
					libusb_get_string_descriptor_ascii(h, d.iProduct, (unsigned char *)product,
									   sizeof(product));
				libusb_close(h);
			}
			snprintf(description, description_len, "%04x:%04x %s (libusb, bus %u, address %u)",
				 d.idVendor, d.idProduct, product[0] ? product : "DJI goggles",
				 libusb_get_bus_number(list[i]), libusb_get_device_address(list[i]));
		}
	}
	if (list)
		libusb_free_device_list(list, 1);
	return found;
}

const usbl_backend usbl_backend_libusb = {
	.name = "libusb",
	.init = lu_init,
	.shutdown = lu_shutdown,
	.open = lu_open,
	.close = lu_close,
	.write = lu_write,
	.read = lu_read,
	.probe = lu_probe,
};
