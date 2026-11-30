/*
 * Windows backend using DJI's own USB driver: DJI Assistant 2 (Consumer
 * Drones Series) installs DJI's libusb-win32 build ("DJI USB driver
 * 5.0.0.7") and puts its x64 user-mode library in System32 as
 * libusb0_device.dll. It is loaded at runtime, so nothing DJI-specific is
 * shipped or needed at build time.
 *
 * DJI's build differs from upstream libusb-win32: struct usb_device has an
 * extra char location[512] after filename (descriptor at offset 1048,
 * sizeof 1092 on x64). Layout per goggles-cast / g2-bridge.
 */
#ifdef _WIN32

#include "usb_link.h"

#include <windows.h>

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#pragma pack(push, 1)
typedef struct dji_device_descriptor {
	uint8_t bLength, bDescriptorType;
	uint16_t bcdUSB;
	uint8_t bDeviceClass, bDeviceSubClass, bDeviceProtocol, bMaxPacketSize0;
	uint16_t idVendor, idProduct, bcdDevice;
	uint8_t iManufacturer, iProduct, iSerialNumber, bNumConfigurations;
} dji_device_descriptor;

struct dji_bus;
typedef struct dji_device {
	struct dji_device *next, *prev;
	char filename[512];
	char location[512]; /* DJI addition */
	struct dji_bus *bus;
	dji_device_descriptor descriptor;
	void *config, *dev;
	uint8_t devnum, num_children;
	struct dji_device **children;
} dji_device;

typedef struct dji_bus {
	struct dji_bus *next, *prev;
	char dirname[512];
	dji_device *devices;
	uint32_t location;
	dji_device *root_dev;
} dji_bus;
#pragma pack(pop)

#ifdef _WIN64
_Static_assert(offsetof(dji_device, descriptor) == 1048 && sizeof(dji_device) == 1092,
	       "DJI libusb0 usb_device layout");
#endif

#define LIBUSB0_TIMEOUT (-116) /* what DJI's libusb0 returns for a timed-out transfer */

typedef struct dji_state {
	HMODULE dll;
	void (*init)(void);
	int (*find_busses)(void);
	int (*find_devices)(void);
	dji_bus *(*get_busses)(void);
	void *(*open)(dji_device *);
	int (*close)(void *);
	int (*claim_interface)(void *, int);
	int (*release_interface)(void *, int);
	int (*bulk_write)(void *, int, char *, int, int);
	int (*bulk_read)(void *, int, char *, int, int);
	SRWLOCK enum_lock; /* usb_find_* / usb_get_busses share global state */
	bool warned_claim;
} dji_state;

typedef struct dji_handle {
	dji_state *s;
	void *h;
} dji_handle;

static FARPROC sym(HMODULE m, const char *name, bool *ok)
{
	FARPROC p = GetProcAddress(m, name);
	if (!p)
		*ok = false;
	return p;
}

static void *dji_init(usbl_ctx *ctx)
{
	wchar_t path[MAX_PATH];
	UINT n = GetSystemDirectoryW(path, MAX_PATH);
	if (!n || n + 24 >= MAX_PATH)
		return NULL;
	wcscat(path, L"\\libusb0_device.dll");

	HMODULE m = LoadLibraryW(path);
	if (!m) {
		usbl_log(ctx, USBL_LOG_INFO,
			 "DJI USB driver not found (System32\\libusb0_device.dll); install DJI Assistant 2 "
			 "(Consumer Drones Series) to get it");
		return NULL;
	}

	dji_state *s = calloc(1, sizeof(*s));
	if (!s) {
		FreeLibrary(m);
		return NULL;
	}
	bool ok = true;
	s->dll = m;
	*(FARPROC *)&s->init = sym(m, "usb_init", &ok);
	*(FARPROC *)&s->find_busses = sym(m, "usb_find_busses", &ok);
	*(FARPROC *)&s->find_devices = sym(m, "usb_find_devices", &ok);
	*(FARPROC *)&s->get_busses = sym(m, "usb_get_busses", &ok);
	*(FARPROC *)&s->open = sym(m, "usb_open", &ok);
	*(FARPROC *)&s->close = sym(m, "usb_close", &ok);
	*(FARPROC *)&s->claim_interface = sym(m, "usb_claim_interface", &ok);
	*(FARPROC *)&s->bulk_write = sym(m, "usb_bulk_write", &ok);
	*(FARPROC *)&s->bulk_read = sym(m, "usb_bulk_read", &ok);
	bool optional_ok = true;
	*(FARPROC *)&s->release_interface = sym(m, "usb_release_interface", &optional_ok);
	if (!ok) {
		usbl_log(ctx, USBL_LOG_WARNING, "DJI libusb0_device.dll is missing expected functions; ignoring it");
		FreeLibrary(m);
		free(s);
		return NULL;
	}
	InitializeSRWLock(&s->enum_lock);
	s->init();
	usbl_log(ctx, USBL_LOG_INFO, "using DJI USB driver (libusb0_device.dll)");
	return s;
}

static void dji_shutdown(void *state)
{
	dji_state *s = state;
	FreeLibrary(s->dll);
	free(s);
}

static dji_device *find_goggles(dji_state *s, dji_device *after)
{
	bool past = after == NULL;
	for (dji_bus *b = s->get_busses(); b; b = b->next)
		for (dji_device *d = b->devices; d; d = d->next) {
			if (!past) {
				past = d == after;
				continue;
			}
			if (d->descriptor.idVendor == USBL_VID && d->descriptor.idProduct == USBL_PID)
				return d;
		}
	return NULL;
}

static void *dji_open(void *state, usbl_ctx *ctx)
{
	dji_state *s = state;
	void *h = NULL;

	AcquireSRWLockExclusive(&s->enum_lock);
	s->find_busses();
	s->find_devices();
	for (dji_device *d = find_goggles(s, NULL); d && !h; d = find_goggles(s, d)) {
		void *cand = s->open(d);
		if (!cand)
			continue;
		if (s->claim_interface(cand, USBL_INTERFACE) < 0) {
			if (!s->warned_claim)
				usbl_log(ctx, USBL_LOG_WARNING,
					 "found the goggles but could not claim USB interface %d through the DJI "
					 "driver (is DJI Assistant or another app using them?)",
					 USBL_INTERFACE);
			s->warned_claim = true;
			s->close(cand);
			continue;
		}
		s->warned_claim = false;
		h = cand;
	}
	ReleaseSRWLockExclusive(&s->enum_lock);

	if (!h)
		return NULL;
	dji_handle *dh = calloc(1, sizeof(*dh));
	if (!dh) {
		s->close(h);
		return NULL;
	}
	dh->s = s;
	dh->h = h;
	return dh;
}

static void dji_close(void *handle)
{
	dji_handle *dh = handle;
	if (dh->s->release_interface)
		dh->s->release_interface(dh->h, USBL_INTERFACE);
	dh->s->close(dh->h);
	free(dh);
}

static usbl_result dji_write(void *handle, const uint8_t *data, size_t len, unsigned timeout_ms)
{
	dji_handle *dh = handle;
	int r = dh->s->bulk_write(dh->h, USBL_EP_OUT, (char *)data, (int)len, (int)timeout_ms);
	if (r == (int)len)
		return USBL_OK;
	return r == LIBUSB0_TIMEOUT ? USBL_TIMEOUT : USBL_ERROR;
}

static usbl_result dji_read(void *handle, uint8_t *buf, size_t cap, size_t *got, unsigned timeout_ms)
{
	dji_handle *dh = handle;
	int r = dh->s->bulk_read(dh->h, USBL_EP_IN, (char *)buf, (int)cap, (int)timeout_ms);
	*got = r > 0 ? (size_t)r : 0;
	if (r >= 0)
		return r > 0 ? USBL_OK : USBL_TIMEOUT;
	return r == LIBUSB0_TIMEOUT ? USBL_TIMEOUT : USBL_ERROR;
}

static bool dji_probe(void *state, char *description, size_t description_len)
{
	dji_state *s = state;
	AcquireSRWLockExclusive(&s->enum_lock);
	s->find_busses();
	s->find_devices();
	dji_device *d = find_goggles(s, NULL);
	if (d && description && description_len)
		snprintf(description, description_len, "%04x:%04x DJI goggles (DJI USB driver, %s)", USBL_VID,
			 USBL_PID, d->filename);
	ReleaseSRWLockExclusive(&s->enum_lock);
	return d != NULL;
}

const usbl_backend usbl_backend_dji_libusb0 = {
	.name = "DJI USB driver",
	.init = dji_init,
	.shutdown = dji_shutdown,
	.open = dji_open,
	.close = dji_close,
	.write = dji_write,
	.read = dji_read,
	.probe = dji_probe,
};

#endif /* _WIN32 */
