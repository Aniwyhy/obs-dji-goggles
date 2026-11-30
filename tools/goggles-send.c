/*
 * goggles-send: pipe a raw H.264 (Annex-B) stream into DJI Goggles 2 /
 * Integra over USB, without OBS. Example (macOS screen capture):
 *
 *   ffmpeg -f avfoundation -capture_cursor 1 -framerate 60 -i "1:none" \
 *     -vf scale=1920:1080 -c:v libx264 -preset superfast -tune zerolatency \
 *     -profile:v high -bf 0 -g 60 -b:v 16M -maxrate 16M -bufsize 400k \
 *     -f h264 - | goggles-send
 */
#include "goggles.h"
#include "h264.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

static volatile sig_atomic_t g_quit;

static void on_signal(int sig)
{
	(void)sig;
	g_quit = 1;
}

static void log_cb(goggles_log_level level, const char *msg, void *userdata)
{
	(void)userdata;
	static const char *names[] = {"error", "warning", "info", "debug"};
	if (level <= GOGGLES_LOG_INFO)
		fprintf(stderr, "goggles-send: [%s] %s\n", names[level], msg);
}

/* ---- access-unit assembler ---------------------------------------------- */

typedef struct buf {
	uint8_t *data;
	size_t len, cap;
} buf;

static void buf_append(buf *b, const uint8_t *d, size_t n)
{
	if (!n)
		return;
	if (b->len + n > b->cap) {
		size_t cap = b->cap ? b->cap : 65536;
		while (cap < b->len + n)
			cap *= 2;
		b->data = realloc(b->data, cap);
		if (!b->data) {
			perror("realloc");
			exit(1);
		}
		b->cap = cap;
	}
	memcpy(b->data + b->len, d, n);
	b->len += n;
}

typedef struct assembler {
	buf au;
	bool seen_vcl;
	bool key;
	buf sps_pps; /* last parameter sets seen, prepended to keyframes lacking them */
	bool au_has_sps;
	bool collecting_ps;
} assembler;

static goggles_t *g_goggles;
static size_t g_submitted;

static void flush_au(assembler *a)
{
	if (!a->au.len)
		return;
	if (a->seen_vcl) {
		if (a->key && !a->au_has_sps && a->sps_pps.len) {
			buf tmp = {0};
			buf_append(&tmp, a->sps_pps.data, a->sps_pps.len);
			buf_append(&tmp, a->au.data, a->au.len);
			goggles_submit(g_goggles, tmp.data, tmp.len, true);
			free(tmp.data);
		} else {
			goggles_submit(g_goggles, a->au.data, a->au.len, a->key);
		}
		g_submitted++;
	}
	a->au.len = 0;
	a->seen_vcl = a->key = a->au_has_sps = false;
}

static void on_nal(assembler *a, const uint8_t *nal, size_t n)
{
	static const uint8_t sc[4] = {0, 0, 0, 1};
	if (!n)
		return;
	uint8_t t = nal[0] & 0x1F;
	bool vcl = t == H264_NAL_SLICE || t == H264_NAL_IDR;
	bool first_slice = vcl && n > 1 && (nal[1] & 0x80); /* first_mb_in_slice == 0 */

	if (a->seen_vcl && (t == H264_NAL_AUD || t == H264_NAL_SPS || t == H264_NAL_PPS || t == H264_NAL_SEI ||
			    first_slice))
		flush_au(a);

	if (t == H264_NAL_AUD || t == H264_NAL_FILLER)
		return;

	if (t == H264_NAL_SPS) {
		a->sps_pps.len = 0;
		a->collecting_ps = true;
		a->au_has_sps = true;
	}
	if ((t == H264_NAL_SPS || t == H264_NAL_PPS) && a->collecting_ps) {
		buf_append(&a->sps_pps, sc, 4);
		buf_append(&a->sps_pps, nal, n);
	} else {
		a->collecting_ps = false;
	}

	buf_append(&a->au, sc, 4);
	buf_append(&a->au, nal, n);
	if (vcl)
		a->seen_vcl = true;
	if (t == H264_NAL_IDR)
		a->key = true;
}

/* Feed raw bytes; emits every NAL that is followed by another start code. */
static void feed(assembler *a, buf *pending, const uint8_t *d, size_t n, bool eof)
{
	buf_append(pending, d, n);
	uint8_t *p = pending->data;
	size_t len = pending->len;

	size_t first = len, i;
	for (i = 0; i + 2 < len; i++)
		if (p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1) {
			first = i + 3;
			break;
		}
	if (first >= len) {
		if (eof) {
			flush_au(a);
			pending->len = 0;
		}
		return;
	}

	size_t nal_start = first;
	for (i = first; i + 2 < len; i++) {
		if (p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1) {
			size_t end = i;
			while (end > nal_start && p[end - 1] == 0)
				end--;
			on_nal(a, p + nal_start, end - nal_start);
			nal_start = i + 3;
			i += 2;
		}
	}
	if (eof) {
		size_t end = len;
		while (end > nal_start && p[end - 1] == 0)
			end--;
		on_nal(a, p + nal_start, end - nal_start);
		flush_au(a);
		pending->len = 0;
		return;
	}
	/* keep the incomplete NAL (with its start code) */
	size_t keep_from = nal_start - 3;
	memmove(p, p + keep_from, len - keep_from);
	pending->len = len - keep_from;
}

static void usage(void)
{
	fprintf(stderr, "usage: goggles-send [--probe] [--max-frame BYTES]\n"
			"  Reads raw H.264 Annex-B from stdin and sends it to DJI Goggles 2/Integra\n"
			"  (open More > DJI Virtual Flight on the goggles).\n");
}

int main(int argc, char **argv)
{
	size_t max_frame = 0;
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--probe")) {
			char desc[256];
			if (goggles_probe(desc, sizeof(desc))) {
				printf("found: %s\n", desc);
				return 0;
			}
			printf("no DJI Goggles 2/Integra (2ca3:0020) on USB\n");
			return 1;
		} else if (!strcmp(argv[i], "--max-frame") && i + 1 < argc) {
			max_frame = (size_t)strtoul(argv[++i], NULL, 10);
		} else {
			usage();
			return 2;
		}
	}
	if (isatty(STDIN_FILENO)) {
		usage();
		return 2;
	}

#ifdef _WIN32
	_setmode(_fileno(stdin), _O_BINARY); /* H.264 is binary: no CRLF translation */
	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);
#else
	struct sigaction sa = {0};
	sa.sa_handler = on_signal; /* no SA_RESTART: let read() return EINTR */
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);
	signal(SIGPIPE, SIG_IGN);
#endif

	goggles_config cfg = {.max_frame_bytes = max_frame, .log = log_cb};
	g_goggles = goggles_start(&cfg);
	if (!g_goggles)
		return 1;

	assembler a = {0};
	buf pending = {0};
	uint8_t chunk[65536];
	while (!g_quit) {
		ssize_t r = read(STDIN_FILENO, chunk, sizeof(chunk));
		if (r < 0 && errno == EINTR)
			continue;
		if (r <= 0) {
			feed(&a, &pending, NULL, 0, true);
			break;
		}
		feed(&a, &pending, chunk, (size_t)r, false);
	}

	goggles_stop(g_goggles);
	fprintf(stderr, "goggles-send: %zu access units read\n", g_submitted);
	free(a.au.data);
	free(a.sps_pps.data);
	free(pending.data);
	return 0;
}
