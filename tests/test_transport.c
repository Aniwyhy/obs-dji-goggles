/*
 * End-to-end test of goggles.c (threads, handshake, reconnects, keyframe
 * gating, size limit) against a simulated Goggles 2. The simulator replaces
 * libusb: it answers control requests like the real goggles and reassembles
 * and checks the video it receives.
 */
#include "duml.h"
#include "goggles.h"

#include "fake_goggles_usb.h"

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
