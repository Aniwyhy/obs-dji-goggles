/* Unit tests for the DUML packet layer, session state machine and H.264
 * helpers. Golden packets come from g2-bridge's tests/fixtures/v1-oracle.json
 * (captured from DJI's own Windows app serializer). */
#include "duml.h"
#include "h264.h"
#include "session.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures, checks;

#define CHECK(cond)                                                                \
	do {                                                                       \
		checks++;                                                          \
		if (!(cond)) {                                                     \
			failures++;                                                \
			fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
		}                                                                  \
	} while (0)

static size_t unhex(const char *hex, uint8_t *out)
{
	size_t n = 0;
	for (; hex[0] && hex[1]; hex += 2) {
		unsigned v;
		sscanf(hex, "%2x", &v);
		out[n++] = (uint8_t)v;
	}
	return n;
}

static void check_hex(const uint8_t *data, size_t len, const char *hex, const char *what)
{
	uint8_t want[2048];
	size_t n = unhex(hex, want);
	checks++;
	if (n != len || memcmp(want, data, n)) {
		failures++;
		fprintf(stderr, "%s mismatch\n  want %s\n  got  ", what, hex);
		for (size_t i = 0; i < len; i++)
			fprintf(stderr, "%02x", data[i]);
		fprintf(stderr, "\n");
	}
}

static void test_golden_packets(void)
{
	uint8_t out[64];
	static const uint8_t hb[] = {0, 0, 0x20, 0, 0, 0}, zero[] = {0}, sim[] = {1, 1, 0, 0};

	duml_packet p = {2, 0, 28, 0, 0x1234, 0, 2, 0x00, 0x00, hb, sizeof(hb)};
	check_hex(out, duml_build(&p, out, sizeof(out)), "55130403021c3412400000000020000000fb6d", "heartbeat");

	p = (duml_packet){2, 0, 28, 1, 0x1234, 0, 2, 0x00, 0xFF, zero, 1};
	check_hex(out, duml_build(&p, out, sizeof(out)), "550e0466023c34124000ff00f8a1", "device_info");

	p = (duml_packet){2, 0, 28, 0, 0x1234, 0, 2, 0x0B, 0x1A, sim, sizeof(sim)};
	check_hex(out, duml_build(&p, out, sizeof(out)), "55110492021c3412400b1a0101000019bd", "sim_mode");

	p = (duml_packet){28, 0, 2, 0, 0x1234, 1, 0, 0x00, 0x00, zero, 1};
	check_hex(out, duml_build(&p, out, sizeof(out)), "550e04661c02341280000000ff5e", "response");
}

static void test_parse_real_packet(void)
{
	uint8_t raw[32];
	size_t n = unhex("550e04660e2ac701000943033039", raw);
	duml_packet p;
	CHECK(duml_parse(raw, n, &p));
	CHECK(p.sender_type == 14 && p.sender_index == 0);
	CHECK(p.receiver_type == 10 && p.receiver_index == 1);
	CHECK(p.seq == 0x01c7);
	CHECK(!p.is_response && p.ack == 0);
	CHECK(p.cmd_set == 0x09 && p.cmd_id == 0x43);
	CHECK(p.payload_len == 1 && p.payload[0] == 0x03);

	raw[7] ^= 1; /* corrupt */
	CHECK(!duml_parse(raw, n, &p));
}

static uint16_t crc16_bitwise(const uint8_t *d, size_t n)
{
	uint16_t v = 0x3692;
	for (size_t i = 0; i < n; i++) {
		v ^= d[i];
		for (int b = 0; b < 8; b++)
			v = (v >> 1) ^ ((v & 1) ? 0x8408 : 0);
	}
	return v;
}

static void test_crc16_reference(void)
{
	uint8_t buf[4096];
	srand(47);
	for (int round = 0; round < 50; round++) {
		size_t n = (size_t)(rand() % (int)sizeof(buf));
		for (size_t i = 0; i < n; i++)
			buf[i] = (uint8_t)rand();
		CHECK(duml_crc16(buf, n) == crc16_bitwise(buf, n));
	}
	CHECK(duml_crc16(buf, 0) == 0x3692);
}

static void test_video_header_oracle(void)
{
	uint8_t h[DUML_VIDEO_HEADER];
	int64_t ts = duml_video_timestamp(1794000000123ULL);

	duml_video_header(h, false, true, true, 0xFFFFFFFEu, ts, 1);
	check_hex(h, sizeof(h), "00000100feffffff7b94bbb2ffffffff20000000010000000100000000000000", "single fragment");

	duml_video_header(h, true, true, false, 0xFFFFFFFFu, ts, 1);
	check_hex(h, sizeof(h), "00010100ffffffff7b94bbb2ffffffff20000000010000000000000000000000",
		  "last of two fragments");
}

static uint16_t test_seq;
static uint16_t next_test_seq(void *ud)
{
	(void)ud;
	return test_seq++;
}

static void collect(const duml_packet *p, void *ud)
{
	int *count = ud;
	(*count)++;
	(void)p;
}

static void test_video_packets(void)
{
	enum { N = 2000 };
	uint8_t frame[N];
	for (int i = 0; i < N; i++)
		frame[i] = (uint8_t)(i * 7);

	uint8_t wire[4096];
	uint32_t counter = 10;
	test_seq = 100;
	size_t n = duml_video_packets(frame, N, &counter, 1700000000000ULL, next_test_seq, NULL, wire, sizeof(wire));
	CHECK(n == duml_video_wire_size(N));
	CHECK(n == 2 * 1023 + (44 + 32 + 13));
	CHECK(counter == 13);

	uint8_t rebuilt[N];
	size_t off = 0, pos = 0;
	for (int frag = 0; frag < 3; frag++) {
		size_t size = (wire[pos + 1] | (wire[pos + 2] << 8)) & 0x3FF;
		duml_packet p;
		CHECK(duml_parse(wire + pos, size, &p));
		CHECK(p.sender_type == 10 && p.sender_index == 1);
		CHECK(p.receiver_type == 28 && p.receiver_index == 1);
		CHECK(p.cmd_set == 0x0B && p.cmd_id == 0x53 && p.ack == 0 && !p.is_response);
		CHECK(p.seq == 100 + frag);
		const uint8_t *h = p.payload;
		CHECK(h[1] == 1);                  /* multi-fragment */
		CHECK(h[2] == (frag == 2));        /* last */
		CHECK(h[24] == (frag == 0));       /* first */
		CHECK(h[4] == 10 + frag);          /* counter */
		uint32_t clen = h[20] | (h[21] << 8);
		CHECK(clen == (frag < 2 ? 978u : 44u));
		memcpy(rebuilt + off, p.payload + 32, clen);
		off += clen;
		pos += size;
	}
	CHECK(off == N && !memcmp(rebuilt, frame, N));

	/* stream parser: garbage + packets fed one byte at a time */
	duml_stream s;
	duml_stream_reset(&s);
	int count = 0;
	const uint8_t junk[] = {0x55, 0x00, 0x12, 0x55, 0x13, 0x04, 0x99, 0xAA};
	duml_stream_feed(&s, junk, sizeof(junk), collect, &count);
	for (size_t i = 0; i < n; i++)
		duml_stream_feed(&s, wire + i, 1, collect, &count);
	CHECK(count == 3);
}

/* ---- session --------------------------------------------------------- */

static size_t reply(const duml_packet *req, const uint8_t *payload, size_t len, uint8_t *out)
{
	duml_packet r = {req->receiver_type, req->receiver_index, req->sender_type, req->sender_index,
			 req->seq, 1, 0, req->cmd_set, req->cmd_id, payload, len};
	return duml_build(&r, out, 256);
}

/* Parse the first packet of a poll result. */
static bool first_packet(const uint8_t *buf, size_t n, duml_packet *p, size_t *size)
{
	if (n < DUML_V1_OVERHEAD)
		return false;
	*size = (buf[1] | (buf[2] << 8)) & 0x3FF;
	return *size <= n && duml_parse(buf, *size, p);
}

static void on_pkt_to_session(const duml_packet *p, void *ud)
{
	ses_on_packet(ud, p);
}

static void give(goggles_session *s, const uint8_t *buf, size_t n)
{
	duml_stream st;
	duml_stream_reset(&st);
	duml_stream_feed(&st, buf, n, on_pkt_to_session, s);
}

static void test_session_happy_path(void)
{
	goggles_session s;
	ses_init(&s);
	uint8_t out[512], rep[256];
	duml_packet p;
	size_t size;
	static const uint8_t ok[] = {0};

	size_t n = ses_poll(&s, 1000, out, sizeof(out));
	CHECK(first_packet(out, n, &p, &size));
	CHECK(p.cmd_set == 0 && p.cmd_id == 0 && p.receiver_type == 28 && p.receiver_index == 0 && p.ack == 2);
	CHECK(p.sender_type == 10 && p.sender_index == 1);
	CHECK(p.payload_len == 6 && p.payload[2] == 0x20);
	give(&s, rep, reply(&p, ok, 1, rep));
	CHECK(s.state == SES_IDENTITY);

	n = ses_poll(&s, 1010, out, sizeof(out));
	CHECK(first_packet(out, n, &p, &size));
	CHECK(p.cmd_set == 0x00 && p.cmd_id == 0xFF && p.receiver_index == 1);
	uint8_t ident[] = "\0E3T ZV900 AC\0\0";
	give(&s, rep, reply(&p, ident, sizeof(ident) - 1, rep));
	CHECK(s.state == SES_SIMULATOR);
	CHECK(!strcmp(s.identity, "E3T ZV900 AC"));
	CHECK(ses_model_name(&s) && !strcmp(ses_model_name(&s), "DJI Goggles 2"));

	n = ses_poll(&s, 1020, out, sizeof(out));
	CHECK(first_packet(out, n, &p, &size));
	CHECK(p.cmd_set == 0x0B && p.cmd_id == 0x1A && p.receiver_index == 0);
	CHECK(p.payload_len == 4 && p.payload[0] == 1 && p.payload[1] == 1);
	give(&s, rep, reply(&p, ok, 1, rep));
	CHECK(s.state == SES_READY);

	/* heartbeats keep going; answered ones keep the session alive */
	for (uint64_t t = 1500; t < 10000; t += 500) {
		n = ses_poll(&s, t, out, sizeof(out));
		CHECK(first_packet(out, n, &p, &size) && p.cmd_set == 0 && p.cmd_id == 0);
		give(&s, rep, reply(&p, ok, 1, rep));
	}
	CHECK(s.state == SES_READY);

	/* then the goggles go silent */
	for (uint64_t t = 10000; t < 12000; t += 500)
		ses_poll(&s, t, out, sizeof(out));
	CHECK(s.state == SES_FAILED && s.fail == SES_FAIL_HEARTBEAT_LOST);
}

static void handshake_to_sim(goggles_session *s, duml_packet *sim_req, uint8_t *keep)
{
	uint8_t out[512], rep[256];
	duml_packet p;
	size_t size = 0;
	static const uint8_t ok[] = {0};
	ses_init(s);
	size_t n = ses_poll(s, 0, out, sizeof(out));
	first_packet(out, n, &p, &size);
	give(s, rep, reply(&p, ok, 1, rep));
	n = ses_poll(s, 1, out, sizeof(out));
	first_packet(out, n, &p, &size);
	uint8_t ident[] = "\0E3T ZV901";
	give(s, rep, reply(&p, ident, sizeof(ident) - 1, rep));
	n = ses_poll(s, 2, out, sizeof(out));
	first_packet(out, n, &p, &size);
	memcpy(keep, out, size);
	duml_parse(keep, size, sim_req);
}

static void test_session_not_in_virtual_flight(void)
{
	goggles_session s;
	duml_packet sim;
	uint8_t keep[64], rep[256], out[512];

	/* rejected with e0 (seen when not on the Virtual Flight screen) */
	handshake_to_sim(&s, &sim, keep);
	CHECK(s.state == SES_SIMULATOR);
	CHECK(ses_model_name(&s) && !strcmp(ses_model_name(&s), "DJI Goggles Integra"));
	static const uint8_t e0[] = {0xE0};
	give(&s, rep, reply(&sim, e0, 1, rep));
	CHECK(s.state == SES_FAILED && s.fail == SES_FAIL_NOT_IN_VIRTUAL_FLIGHT && s.fail_status == 0xE0);

	/* silently ignored: retried, then fails */
	handshake_to_sim(&s, &sim, keep);
	int sim_sends = 1;
	for (uint64_t t = 100; t < 5000 && s.state != SES_FAILED; t += 100) {
		size_t n = ses_poll(&s, t, out, sizeof(out));
		/* answer heartbeats only */
		size_t pos = 0;
		while (pos < n) {
			duml_packet p;
			size_t size = (out[pos + 1] | (out[pos + 2] << 8)) & 0x3FF;
			if (duml_parse(out + pos, size, &p)) {
				if (p.cmd_set == 0 && p.cmd_id == 0) {
					static const uint8_t ok[] = {0};
					give(&s, rep, reply(&p, ok, 1, rep));
				} else if (p.cmd_set == 0x0B) {
					sim_sends++;
					CHECK(p.seq == sim.seq); /* resent with the same sequence */
				}
			}
			pos += size;
		}
	}
	CHECK(s.state == SES_FAILED && s.fail == SES_FAIL_NOT_IN_VIRTUAL_FLIGHT);
	CHECK(sim_sends == SES_MAX_ATTEMPTS);
}

/* ---- h264 ------------------------------------------------------------- */

static void test_h264_filter(void)
{
	static const uint8_t au[] = {
		0, 0, 0, 1, 0x09, 0xF0,                   /* AUD */
		0, 0, 0, 1, 0x67, 0x64, 0x00, 0x2A,       /* SPS */
		0, 0, 1, 0x68, 0xEE, 0x3C, 0x80,          /* PPS (3-byte start code) */
		0, 0, 1, 0x65, 0x88, 0x84, 0x00, 0x33,   /* IDR */
		0, 0, 1, 0x0C, 0xFF, 0xFF, 0xFF, 0x80,    /* filler */
		0, 0, 1, 0x65, 0x08, 0x11,                /* second IDR slice */
	};
	uint8_t out[256];
	h264_info info;
	size_t n = h264_filter_au(au, sizeof(au), out, sizeof(out), &info);
	static const uint8_t want[] = {
		0, 0, 0, 1, 0x67, 0x64, 0x00, 0x2A,
		0, 0, 0, 1, 0x68, 0xEE, 0x3C, 0x80,
		0, 0, 0, 1, 0x65, 0x88, 0x84, 0x00, 0x33,
		0, 0, 0, 1, 0x65, 0x08, 0x11,
	};
	CHECK(n == sizeof(want) && !memcmp(out, want, n));
	CHECK(info.has_sps && info.has_pps && info.has_idr && info.has_aud);

	h264_info scan;
	h264_scan(out, n, &scan);
	CHECK(scan.has_sps && !scan.has_aud);
}

int main(void)
{
	test_golden_packets();
	test_parse_real_packet();
	test_crc16_reference();
	test_video_header_oracle();
	test_video_packets();
	test_session_happy_path();
	test_session_not_in_virtual_flight();
	test_h264_filter();

	printf("%d checks, %d failures\n", checks, failures);
	return failures ? 1 : 0;
}
