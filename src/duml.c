#include "duml.h"

#include <pthread.h>
#include <string.h>

static uint8_t crc8_table[256];
static uint16_t crc16_table[256];
static pthread_once_t tables_once = PTHREAD_ONCE_INIT;

static void build_tables(void)
{
	for (unsigned i = 0; i < 256; i++) {
		unsigned c8 = i, c16 = i;
		for (int b = 0; b < 8; b++) {
			c8 = (c8 >> 1) ^ ((c8 & 1) ? 0x8C : 0);
			c16 = (c16 >> 1) ^ ((c16 & 1) ? 0x8408 : 0);
		}
		crc8_table[i] = (uint8_t)c8;
		crc16_table[i] = (uint16_t)c16;
	}
}

static void init_tables(void)
{
	pthread_once(&tables_once, build_tables);
}

uint8_t duml_crc8(const uint8_t *data, size_t len)
{
	init_tables();
	uint8_t crc = 0x77;
	for (size_t i = 0; i < len; i++)
		crc = crc8_table[crc ^ data[i]];
	return crc;
}

uint16_t duml_crc16(const uint8_t *data, size_t len)
{
	init_tables();
	uint16_t crc = 0x3692;
	for (size_t i = 0; i < len; i++)
		crc = (uint16_t)((crc >> 8) ^ crc16_table[(crc ^ data[i]) & 0xFF]);
	return crc;
}

static void put_le16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
}

static void put_le32(uint8_t *p, uint32_t v)
{
	for (int i = 0; i < 4; i++)
		p[i] = (uint8_t)(v >> (8 * i));
}

static uint16_t get_le16(const uint8_t *p)
{
	return (uint16_t)(p[0] | (p[1] << 8));
}

size_t duml_build(const duml_packet *p, uint8_t *out, size_t cap)
{
	size_t total = p->payload_len + DUML_V1_OVERHEAD;
	if (total > DUML_V1_MAX || total > cap)
		return 0;
	if (p->sender_type > 31 || p->receiver_type > 31 || p->sender_index > 7 || p->receiver_index > 7 ||
	    p->ack > 3 || p->is_response > 1)
		return 0;

	out[0] = DUML_SOF;
	put_le16(out + 1, (uint16_t)(total | 0x400));
	out[3] = duml_crc8(out, 3);
	out[4] = (uint8_t)(p->sender_type | (p->sender_index << 5));
	out[5] = (uint8_t)(p->receiver_type | (p->receiver_index << 5));
	put_le16(out + 6, p->seq);
	out[8] = (uint8_t)((p->is_response << 7) | (p->ack << 5));
	out[9] = p->cmd_set;
	out[10] = p->cmd_id;
	if (p->payload_len)
		memcpy(out + 11, p->payload, p->payload_len);
	put_le16(out + total - 2, duml_crc16(out, total - 2));
	return total;
}

static bool header_ok(const uint8_t *d, size_t *size_out)
{
	uint16_t sv = get_le16(d + 1);
	size_t size = sv & 0x3FF;
	if (d[0] != DUML_SOF || (sv >> 10) != 1 || size < DUML_V1_OVERHEAD)
		return false;
	if (duml_crc8(d, 3) != d[3])
		return false;
	*size_out = size;
	return true;
}

bool duml_parse(const uint8_t *data, size_t len, duml_packet *out)
{
	size_t size;
	if (len < DUML_V1_OVERHEAD || !header_ok(data, &size) || size != len)
		return false;
	if (duml_crc16(data, len - 2) != get_le16(data + len - 2))
		return false;
	if (data[8] & 0x1F) /* encrypted / reserved */
		return false;

	out->sender_type = data[4] & 0x1F;
	out->sender_index = data[4] >> 5;
	out->receiver_type = data[5] & 0x1F;
	out->receiver_index = data[5] >> 5;
	out->seq = get_le16(data + 6);
	out->is_response = data[8] >> 7;
	out->ack = (data[8] >> 5) & 3;
	out->cmd_set = data[9];
	out->cmd_id = data[10];
	out->payload = data + 11;
	out->payload_len = len - DUML_V1_OVERHEAD;
	return true;
}

void duml_stream_reset(duml_stream *s)
{
	s->len = 0;
}

static void drop(duml_stream *s, size_t n)
{
	memmove(s->buf, s->buf + n, s->len - n);
	s->len -= n;
}

void duml_stream_feed(duml_stream *s, const uint8_t *data, size_t len, duml_packet_cb cb, void *userdata)
{
	while (len) {
		size_t room = sizeof(s->buf) - s->len;
		if (!room) { /* garbage filled the buffer: start over */
			s->len = 0;
			room = sizeof(s->buf);
		}
		size_t n = len < room ? len : room;
		memcpy(s->buf + s->len, data, n);
		s->len += n;
		data += n;
		len -= n;

		for (;;) {
			uint8_t *sof = memchr(s->buf, DUML_SOF, s->len);
			if (!sof) {
				s->len = 0;
				break;
			}
			if (sof != s->buf)
				drop(s, (size_t)(sof - s->buf));
			if (s->len < 4)
				break;
			size_t size;
			if (!header_ok(s->buf, &size)) {
				drop(s, 1);
				continue;
			}
			if (s->len < size)
				break;
			duml_packet p;
			if (!duml_parse(s->buf, size, &p)) {
				drop(s, 1);
				continue;
			}
			if (cb)
				cb(&p, userdata);
			drop(s, size);
		}
	}
}

int64_t duml_video_timestamp(uint64_t unix_ms)
{
	return (int64_t)(int32_t)(uint32_t)unix_ms;
}

void duml_video_header(uint8_t out[DUML_VIDEO_HEADER], bool multi_fragment, bool last_fragment, bool first_fragment,
		       uint32_t fragment_counter, int64_t timestamp, uint32_t chunk_len)
{
	memset(out, 0, DUML_VIDEO_HEADER);
	out[1] = multi_fragment ? 1 : 0;
	out[2] = last_fragment ? 1 : 0;
	put_le32(out + 4, fragment_counter);
	uint64_t ts = (uint64_t)timestamp;
	put_le32(out + 8, (uint32_t)ts);
	put_le32(out + 12, (uint32_t)(ts >> 32));
	put_le32(out + 16, DUML_VIDEO_HEADER);
	put_le32(out + 20, chunk_len);
	out[24] = first_fragment ? 1 : 0;
}

size_t duml_video_wire_size(size_t frame_len)
{
	size_t fragments = (frame_len + DUML_VIDEO_CHUNK - 1) / DUML_VIDEO_CHUNK;
	return frame_len + fragments * (DUML_V1_OVERHEAD + DUML_VIDEO_HEADER);
}

size_t duml_video_packets(const uint8_t *frame, size_t frame_len, uint32_t *fragment_counter, uint64_t unix_ms,
			  duml_seq_fn next_seq, void *seq_userdata, uint8_t *out, size_t cap)
{
	if (!frame_len || cap < duml_video_wire_size(frame_len))
		return 0;

	uint8_t payload[DUML_VIDEO_HEADER + DUML_VIDEO_CHUNK];
	int64_t ts = duml_video_timestamp(unix_ms);
	bool multi = frame_len > DUML_VIDEO_CHUNK;
	size_t written = 0;

	for (size_t off = 0; off < frame_len; off += DUML_VIDEO_CHUNK) {
		size_t chunk = frame_len - off;
		if (chunk > DUML_VIDEO_CHUNK)
			chunk = DUML_VIDEO_CHUNK;

		duml_video_header(payload, multi, off + chunk == frame_len, off == 0, (*fragment_counter)++, ts,
				  (uint32_t)chunk);
		memcpy(payload + DUML_VIDEO_HEADER, frame + off, chunk);

		duml_packet p = {
			.sender_type = DUML_TYPE_PC,
			.sender_index = DUML_INDEX_PC,
			.receiver_type = DUML_TYPE_GOGGLES,
			.receiver_index = 1,
			.seq = next_seq(seq_userdata),
			.is_response = 0,
			.ack = DUML_ACK_NONE,
			.cmd_set = DUML_CMD_VIDEO_SET,
			.cmd_id = DUML_CMD_VIDEO_ID,
			.payload = payload,
			.payload_len = DUML_VIDEO_HEADER + chunk,
		};
		size_t n = duml_build(&p, out + written, cap - written);
		if (!n)
			return 0;
		written += n;
	}
	return written;
}
