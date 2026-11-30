/*
 * End-to-end test of goggles.c (threads, handshake, reconnects, keyframe
 * gating, size limit) against a simulated Goggles 2. The simulator replaces
 * libusb: it answers control requests like the real goggles and reassembles
 * and checks the video it receives.
 */
#include "duml.h"
#include "goggles.h"

#include <libusb.h>

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int failures, checks;
#define CHECK(cond)                                                                                \
	do {                                                                                       \
		checks++;                                                                          \
		if (!(cond)) {                                                                     \
			failures++;                                                                \
			fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond);   \
		}                                                                                  \
	} while (0)

/* ======================================================================== */
/* Simulated goggles behind a fake libusb                                    */
/* ======================================================================== */

struct libusb_context {
	int unused;
};
struct libusb_device {
	int unused;
};
struct libusb_device_handle {
	int unused;
};

static struct {
	pthread_mutex_t lock;
	pthread_cond_t cond;
	atomic_bool present;
	atomic_bool in_virtual_flight;
	atomic_bool stall_writes;
	bool claimed;
	duml_stream rx;
	uint8_t in[65536];
	size_t in_len;
	/* video reassembly */
	uint8_t frame[200000];
	size_t frame_len;
	uint32_t last_counter;
	bool have_counter;
	int frames;
	int keyframes;
	int bad_fragments;
	size_t last_frame_len;
	uint8_t last_frame[200000];
	int sim_requests;
} G = {.lock = PTHREAD_MUTEX_INITIALIZER, .cond = PTHREAD_COND_INITIALIZER};

static struct libusb_context fake_ctx;
static struct libusb_device fake_dev;
static struct libusb_device_handle fake_handle;

static void queue_reply(const duml_packet *req, const uint8_t *payload, size_t len)
{
	duml_packet r = {req->receiver_type, req->receiver_index, req->sender_type, req->sender_index,
			 req->seq, 1, 0, req->cmd_set, req->cmd_id, payload, len};
	G.in_len += duml_build(&r, G.in + G.in_len, sizeof(G.in) - G.in_len);
	pthread_cond_broadcast(&G.cond);
}

static void sim_on_packet(const duml_packet *p, void *ud)
{
	(void)ud;
	static const uint8_t ok[] = {0};
	if (p->cmd_set == DUML_CMD_HEARTBEAT_SET && p->cmd_id == DUML_CMD_HEARTBEAT_ID) {
		queue_reply(p, ok, 1);
	} else if (p->cmd_set == DUML_CMD_DEVINFO_SET && p->cmd_id == DUML_CMD_DEVINFO_ID) {
		static const uint8_t ident[] = "\0E3T ZV900 AC\0";
		queue_reply(p, ident, sizeof(ident) - 1);
	} else if (p->cmd_set == DUML_CMD_SIMMODE_SET && p->cmd_id == DUML_CMD_SIMMODE_ID) {
		G.sim_requests++;
		static const uint8_t e0[] = {0xE0};
		queue_reply(p, atomic_load(&G.in_virtual_flight) ? ok : e0, 1);
	} else if (p->cmd_set == DUML_CMD_VIDEO_SET && p->cmd_id == DUML_CMD_VIDEO_ID) {
		const uint8_t *h = p->payload;
		uint32_t counter = h[4] | h[5] << 8 | h[6] << 16 | (uint32_t)h[7] << 24;
		uint32_t clen = h[20] | h[21] << 8;
		bool first = h[24], last = h[2];
		if (p->receiver_index != 1 || p->ack != 0 || clen + 32 != p->payload_len ||
		    (G.have_counter && counter != G.last_counter + 1))
			G.bad_fragments++;
		G.last_counter = counter;
		G.have_counter = true;
		if (first)
			G.frame_len = 0;
		memcpy(G.frame + G.frame_len, p->payload + 32, clen);
		G.frame_len += clen;
		if (last) {
			G.frames++;
			for (size_t i = 0; i + 4 < G.frame_len; i++)
				if (!memcmp(G.frame + i, "\0\0\0\1", 4) && (G.frame[i + 4] & 0x1F) == 5) {
					G.keyframes++;
					break;
				}
			memcpy(G.last_frame, G.frame, G.frame_len);
			G.last_frame_len = G.frame_len;
		}
	}
}

int LIBUSB_CALL libusb_init(libusb_context **ctx)
{
	*ctx = &fake_ctx;
	return 0;
}
void LIBUSB_CALL libusb_exit(libusb_context *ctx)
{
	(void)ctx;
}
const char *LIBUSB_CALL libusb_error_name(int code)
{
	return code == LIBUSB_ERROR_TIMEOUT ? "LIBUSB_ERROR_TIMEOUT" : "LIBUSB_ERROR";
}

libusb_device_handle *LIBUSB_CALL libusb_open_device_with_vid_pid(libusb_context *ctx, uint16_t vid, uint16_t pid)
{
	(void)ctx;
	if (vid != GOGGLES_USB_VID || pid != GOGGLES_USB_PID || !atomic_load(&G.present))
		return NULL;
	pthread_mutex_lock(&G.lock);
	duml_stream_reset(&G.rx);
	G.in_len = 0;
	G.have_counter = false;
	pthread_mutex_unlock(&G.lock);
	return &fake_handle;
}
libusb_device *LIBUSB_CALL libusb_get_device(libusb_device_handle *h)
{
	(void)h;
	return &fake_dev;
}

static struct libusb_endpoint_descriptor eps[2] = {
	{.bEndpointAddress = GOGGLES_EP_OUT, .bmAttributes = 2, .wMaxPacketSize = 512},
	{.bEndpointAddress = GOGGLES_EP_IN, .bmAttributes = 2, .wMaxPacketSize = 512},
};
static struct libusb_interface_descriptor alts[5];
static struct libusb_interface itfs[5];
static struct libusb_config_descriptor config;

int LIBUSB_CALL libusb_get_active_config_descriptor(libusb_device *dev, struct libusb_config_descriptor **out)
{
	(void)dev;
	for (int i = 0; i < 5; i++) {
		alts[i] = (struct libusb_interface_descriptor){.bInterfaceNumber = (uint8_t)i};
		if (i == GOGGLES_USB_INTERFACE) {
			alts[i].bInterfaceClass = 0xFF;
			alts[i].bInterfaceSubClass = 0x43;
			alts[i].bInterfaceProtocol = 0x01;
			alts[i].bNumEndpoints = 2;
			alts[i].endpoint = eps;
		}
		itfs[i] = (struct libusb_interface){.altsetting = &alts[i], .num_altsetting = 1};
	}
	config = (struct libusb_config_descriptor){.bNumInterfaces = 5, .interface = itfs};
	*out = &config;
	return 0;
}
void LIBUSB_CALL libusb_free_config_descriptor(struct libusb_config_descriptor *c)
{
	(void)c;
}
int LIBUSB_CALL libusb_set_auto_detach_kernel_driver(libusb_device_handle *h, int enable)
{
	(void)h;
	(void)enable;
	return LIBUSB_ERROR_NOT_SUPPORTED;
}
int LIBUSB_CALL libusb_claim_interface(libusb_device_handle *h, int itf)
{
	(void)h;
	G.claimed = itf == GOGGLES_USB_INTERFACE;
	return G.claimed ? 0 : LIBUSB_ERROR_NOT_FOUND;
}
int LIBUSB_CALL libusb_release_interface(libusb_device_handle *h, int itf)
{
	(void)h;
	(void)itf;
	G.claimed = false;
	return 0;
}
int LIBUSB_CALL libusb_clear_halt(libusb_device_handle *h, unsigned char ep)
{
	(void)h;
	(void)ep;
	return 0;
}
void LIBUSB_CALL libusb_close(libusb_device_handle *h)
{
	(void)h;
}

int LIBUSB_CALL libusb_bulk_transfer(libusb_device_handle *h, unsigned char ep, unsigned char *data, int len, int *transferred,
			 unsigned int timeout)
{
	(void)h;
	*transferred = 0;
	if (!atomic_load(&G.present))
		return LIBUSB_ERROR_NO_DEVICE;

	if (ep == GOGGLES_EP_OUT) {
		if (atomic_load(&G.stall_writes)) {
			usleep(timeout * 1000);
			return LIBUSB_ERROR_TIMEOUT;
		}
		pthread_mutex_lock(&G.lock);
		duml_stream_feed(&G.rx, data, (size_t)len, sim_on_packet, NULL);
		pthread_mutex_unlock(&G.lock);
		*transferred = len;
		return 0;
	}

	pthread_mutex_lock(&G.lock);
	if (!G.in_len) {
		struct timespec ts;
		clock_gettime(CLOCK_REALTIME, &ts);
		ts.tv_nsec += (long)timeout * 1000000L;
		ts.tv_sec += ts.tv_nsec / 1000000000L;
		ts.tv_nsec %= 1000000000L;
		pthread_cond_timedwait(&G.cond, &G.lock, &ts);
	}
	int r = LIBUSB_ERROR_TIMEOUT;
	if (G.in_len) {
		size_t n = G.in_len < (size_t)len ? G.in_len : (size_t)len;
		memcpy(data, G.in, n);
		memmove(G.in, G.in + n, G.in_len - n);
		G.in_len -= n;
		*transferred = (int)n;
		r = 0;
	}
	pthread_mutex_unlock(&G.lock);
	return r;
}

/* goggles_probe() isn't exercised here, but must link */
ssize_t LIBUSB_CALL libusb_get_device_list(libusb_context *ctx, libusb_device ***list)
{
	(void)ctx;
	*list = NULL;
	return 0;
}
void LIBUSB_CALL libusb_free_device_list(libusb_device **list, int unref)
{
	(void)list;
	(void)unref;
}
int LIBUSB_CALL libusb_get_device_descriptor(libusb_device *dev, struct libusb_device_descriptor *d)
{
	(void)dev;
	(void)d;
	return LIBUSB_ERROR_NOT_SUPPORTED;
}
int LIBUSB_CALL libusb_open(libusb_device *dev, libusb_device_handle **h)
{
	(void)dev;
	(void)h;
	return LIBUSB_ERROR_NOT_SUPPORTED;
}
int LIBUSB_CALL libusb_get_string_descriptor_ascii(libusb_device_handle *h, uint8_t i, unsigned char *d, int l)
{
	(void)h;
	(void)i;
	(void)d;
	(void)l;
	return LIBUSB_ERROR_NOT_SUPPORTED;
}
uint8_t LIBUSB_CALL libusb_get_bus_number(libusb_device *dev)
{
	(void)dev;
	return 0;
}
uint8_t LIBUSB_CALL libusb_get_device_address(libusb_device *dev)
{
	(void)dev;
	return 0;
}

/* ======================================================================== */
/* Test                                                                      */
/* ======================================================================== */

static void log_cb(goggles_log_level level, const char *msg, void *ud)
{
	(void)ud;
	if (level <= GOGGLES_LOG_INFO)
		fprintf(stderr, "  [goggles] %s\n", msg);
}

static bool wait_status(goggles_t *g, goggles_status want, int timeout_ms)
{
	for (int t = 0; t < timeout_ms; t += 10) {
		if (goggles_get_status(g) == want)
			return true;
		usleep(10000);
	}
	fprintf(stderr, "  timed out waiting for '%s' (now '%s')\n", goggles_status_name(want),
		goggles_status_name(goggles_get_status(g)));
	return false;
}

static int sim_frames(void)
{
	pthread_mutex_lock(&G.lock);
	int n = G.frames;
	pthread_mutex_unlock(&G.lock);
	return n;
}

static bool wait_frames(int n, int timeout_ms)
{
	for (int t = 0; t < timeout_ms; t += 5) {
		if (sim_frames() >= n)
			return true;
		usleep(5000);
	}
	return false;
}

static size_t make_frame(uint8_t *out, size_t size, bool key, uint8_t fill)
{
	size_t n = 0;
	if (key) {
		static const uint8_t ps[] = {0, 0, 0, 1, 0x67, 0x64, 0, 0x2A, 0, 0, 0, 1, 0x68, 0xEE, 0x3C, 0x80};
		memcpy(out, ps, sizeof(ps));
		n = sizeof(ps);
	}
	static const uint8_t sc[] = {0, 0, 0, 1};
	memcpy(out + n, sc, 4);
	n += 4;
	out[n++] = key ? 0x65 : 0x41;
	while (n < size)
		out[n++] = fill; /* no zero bytes, so no fake start codes */
	return n;
}

int main(void)
{
	static uint8_t buf[100000];
	goggles_config cfg = {.log = log_cb};

	/* 1. nothing plugged in */
	atomic_store(&G.present, false);
	goggles_t *g = goggles_start(&cfg);
	CHECK(g != NULL);
	CHECK(wait_status(g, GOGGLES_SEARCHING, 1000));
	CHECK(!goggles_submit(g, buf, make_frame(buf, 1000, true, 0x11), true));

	/* 2. plugged in, but not on the Virtual Flight screen */
	atomic_store(&G.present, true);
	CHECK(wait_status(g, GOGGLES_WAITING_VF, 4000));
	CHECK(G.sim_requests >= 1);

	/* 3. user opens Virtual Flight */
	atomic_store(&G.in_virtual_flight, true);
	CHECK(wait_status(g, GOGGLES_STREAMING, 5000));

	/* 4. P-frames are held back until a keyframe arrives */
	CHECK(!goggles_submit(g, buf, make_frame(buf, 500, false, 0x22), false));
	size_t klen = make_frame(buf, 30000, true, 0x33); /* 31 fragments */
	CHECK(goggles_submit(g, buf, klen, true));
	CHECK(wait_frames(1, 1000));
	CHECK(G.keyframes == 1);
	CHECK(G.last_frame_len == klen && !memcmp(G.last_frame, buf, klen));
	for (int i = 0; i < 20; i++) {
		size_t n = make_frame(buf, 2000 + (size_t)i * 300, false, (uint8_t)(0x40 + i));
		goggles_submit(g, buf, n, false);
		usleep(4000);
	}
	CHECK(wait_frames(21, 2000));
	CHECK(G.bad_fragments == 0);

	/* 5. an oversize frame is never sent; stream resumes at the next keyframe */
	int before = sim_frames();
	CHECK(!goggles_submit(g, buf, make_frame(buf, 60000, true, 0x55), true));
	CHECK(!goggles_submit(g, buf, make_frame(buf, 800, false, 0x56), false));
	CHECK(goggles_submit(g, buf, make_frame(buf, 40000, true, 0x57), true));
	CHECK(wait_frames(before + 1, 1000));
	usleep(100000);
	CHECK(sim_frames() == before + 1);
	goggles_stats st;
	goggles_get_stats(g, &st);
	CHECK(st.frames_oversize == 1);

	/* 6. user leaves Virtual Flight: video writes stall -> reconnect -> waiting */
	atomic_store(&G.in_virtual_flight, false);
	atomic_store(&G.stall_writes, true);
	goggles_submit(g, buf, make_frame(buf, 5000, true, 0x60), true);
	usleep(800000);
	atomic_store(&G.stall_writes, false);
	CHECK(wait_status(g, GOGGLES_WAITING_VF, 6000));

	/* 7. ...and comes back */
	atomic_store(&G.in_virtual_flight, true);
	CHECK(wait_status(g, GOGGLES_STREAMING, 6000));
	before = sim_frames();
	CHECK(goggles_submit(g, buf, make_frame(buf, 3000, true, 0x70), true));
	CHECK(wait_frames(before + 1, 1000));

	/* 8. cable unplugged */
	atomic_store(&G.present, false);
	CHECK(wait_status(g, GOGGLES_SEARCHING, 3000));

	goggles_stop(g);
	CHECK(G.bad_fragments == 0);

	printf("%d checks, %d failures\n", checks, failures);
	return failures ? 1 : 0;
}
