/*
 * App engine end to end: synthetic NV12 frames -> x264 -> goggles transport
 * -> simulated Goggles 2 (fake libusb). Checks frame pacing, the frame-size
 * cap (including on random noise, the worst case for the encoder), and that
 * a keyframe is forced as soon as the goggles reconnect.
 */
#include "fake_goggles_usb.h"
#include "stream.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int failures, checks;
#define CHECK(cond)                                                                              \
	do {                                                                                     \
		checks++;                                                                        \
		if (!(cond)) {                                                                   \
			failures++;                                                              \
			fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
		}                                                                                \
	} while (0)

enum { W = 1920, H = 1080 };

static atomic_bool feeding;
static atomic_int pattern; /* 0 = moving gradient, 1 = random noise */
static stream_t *g_stream;

static void *feeder(void *arg)
{
	(void)arg;
	uint8_t *y = malloc((size_t)W * H), *uv = malloc((size_t)W * H / 2);
	unsigned seed = 1;
	for (int t = 0; atomic_load(&feeding); t++) {
		if (atomic_load(&pattern) == 0) {
			for (int r = 0; r < H; r++)
				for (int c = 0; c < W; c++)
					y[(size_t)r * W + c] = (uint8_t)(16 + ((c + r + 4 * t) & 0xFF) * 219 / 255);
			memset(uv, 128, (size_t)W * H / 2);
			/* a moving block of "text" */
			for (int r = 300; r < 400; r++)
				for (int c = 0; c < 400; c++)
					y[(size_t)r * W + ((c + 8 * t) % W)] = ((c / 3 + r / 3) & 1) ? 235 : 16;
		} else {
			for (size_t i = 0; i < (size_t)W * H; i++) {
				seed = seed * 1103515245u + 12345u;
				y[i] = (uint8_t)(16 + (seed >> 16) % 220);
			}
			for (size_t i = 0; i < (size_t)W * H / 2; i++) {
				seed = seed * 1103515245u + 12345u;
				uv[i] = (uint8_t)(16 + (seed >> 16) % 225);
			}
		}
		stream_put_nv12(g_stream, y, W, uv, W);
		usleep(16000);
	}
	free(y);
	free(uv);
	return NULL;
}

static void log_cb(goggles_log_level level, const char *msg, void *ud)
{
	(void)ud;
	if (level <= GOGGLES_LOG_INFO)
		fprintf(stderr, "  [app] %s\n", msg);
}

static int frames(void)
{
	pthread_mutex_lock(&G.lock);
	int n = G.frames;
	pthread_mutex_unlock(&G.lock);
	return n;
}

static int keyframes(void)
{
	pthread_mutex_lock(&G.lock);
	int n = G.keyframes;
	pthread_mutex_unlock(&G.lock);
	return n;
}

static bool wait_status(goggles_status want, int timeout_ms)
{
	stream_stats st;
	for (int t = 0; t < timeout_ms; t += 10) {
		stream_get_stats(g_stream, &st);
		if (st.status == want)
			return true;
		usleep(10000);
	}
	return false;
}

int main(void)
{
	atomic_store(&G.present, true);
	atomic_store(&G.in_virtual_flight, true);

	stream_config cfg = {.fps = 60, .bitrate_kbps = 16000, .log = log_cb};
	g_stream = stream_start(&cfg);
	CHECK(g_stream != NULL);
	if (!g_stream)
		return 1;

	pthread_t th;
	atomic_store(&feeding, true);
	pthread_create(&th, NULL, feeder, NULL);

	/* 1. connects, first frame is a keyframe, ~60 fps */
	CHECK(wait_status(GOGGLES_STREAMING, 5000));
	usleep(2000000);
	int n = frames();
	CHECK(n >= 100 && n <= 130); /* 2 s at 60 fps */
	CHECK(keyframes() >= 2);     /* the forced first IDR + GOP keyframes */
	stream_stats st;
	stream_get_stats(g_stream, &st);
	fprintf(stderr, "  gradient: %d frames, %.1f fps, %.1f Mbit/s, largest frame %zu bytes\n", n, st.fps, st.mbps,
		G.max_frame_seen);
	CHECK(st.fps > 50 && st.fps < 70);
	CHECK(st.mbps > 1 && st.mbps < 20);
	CHECK(st.encoder_ok);
	CHECK(strstr(st.detail, "Goggles 2") != NULL);

	/* 2. random noise: VBV keeps every frame under the cap, few or none dropped */
	atomic_store(&pattern, 1);
	int before = frames();
	usleep(1500000);
	int noise_frames = frames() - before;
	stream_get_stats(g_stream, &st);
	fprintf(stderr, "  noise: %d frames, %.1f Mbit/s, largest frame %zu bytes, %llu dropped in total\n",
		noise_frames, st.mbps, G.max_frame_seen, (unsigned long long)st.frames_dropped);
	CHECK(noise_frames >= 75);
	CHECK(G.max_frame_seen <= GOGGLES_DEFAULT_MAX_FRAME);
	CHECK(st.mbps < 20);
	atomic_store(&pattern, 0);

	/* 3. leave Virtual Flight and come back: a keyframe arrives right away */
	atomic_store(&G.in_virtual_flight, false);
	atomic_store(&G.stall_writes, true); /* goggles stop taking video */
	usleep(800000);
	atomic_store(&G.stall_writes, false);
	CHECK(wait_status(GOGGLES_WAITING_VF, 6000));
	int k_before = keyframes();
	atomic_store(&G.in_virtual_flight, true);
	CHECK(wait_status(GOGGLES_STREAMING, 6000));
	usleep(150000); /* well under the 1 s GOP */
	CHECK(keyframes() > k_before);

	pthread_mutex_lock(&G.lock);
	CHECK(G.bad_fragments == 0);
	/* every NAL on the wire uses a 4-byte start code, as with the OBS plugin */
	int short_codes = 0;
	for (size_t i = 3; i + 3 < G.last_frame_len; i++)
		if (!memcmp(G.last_frame + i, "\0\0\1", 3) && G.last_frame[i - 1] != 0)
			short_codes++;
	CHECK(G.last_frame_len > 4 && !memcmp(G.last_frame, "\0\0\0\1", 4));
	CHECK(short_codes == 0);
	pthread_mutex_unlock(&G.lock);

	atomic_store(&feeding, false);
	pthread_join(th, NULL);
	stream_stop(g_stream);

	printf("%d checks, %d failures\n", checks, failures);
	return failures ? 1 : 0;
}
