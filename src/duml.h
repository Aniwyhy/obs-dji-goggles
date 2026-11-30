/*
 * DJI DUML v1 packet layer, as used by DJI Goggles 2 / Goggles Integra in
 * "DJI Virtual Flight" mode to receive H.264 video from a PC over USB.
 *
 * Wire layout of a v1 packet (all multi-byte fields little-endian):
 *
 *   0      SOF 0x55
 *   1..2   total length (10 bits) | version 1 << 10
 *   3      CRC8 of bytes 0..2           (init 0x77, reflected poly 0x8C)
 *   4      sender   type (bits 0-4) | index << 5
 *   5      receiver type (bits 0-4) | index << 5
 *   6..7   sequence number
 *   8      is_response << 7 | ack << 5  (bits 0-4: encryption, must be 0)
 *   9      command set
 *   10     command id
 *   11..   payload
 *   n-2    CRC16 of everything before it (init 0x3692, reflected poly 0x8408)
 *
 * Protocol facts are from the community reverse engineering in
 * https://github.com/Ammaar-Alam/g2-bridge (and forks); this file is an
 * independent C implementation.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DUML_SOF 0x55
#define DUML_V1_OVERHEAD 13
#define DUML_V1_MAX 1023
#define DUML_VIDEO_HEADER 32
#define DUML_VIDEO_CHUNK (DUML_V1_MAX - DUML_V1_OVERHEAD - DUML_VIDEO_HEADER) /* 978 */

/* Addresses (device type / index) */
#define DUML_TYPE_PC 10
#define DUML_INDEX_PC 1
#define DUML_TYPE_GOGGLES 0x1C /* 28 */

/* Commands (set, id) */
#define DUML_CMD_HEARTBEAT_SET 0x00
#define DUML_CMD_HEARTBEAT_ID 0x00
#define DUML_CMD_DEVINFO_SET 0x00
#define DUML_CMD_DEVINFO_ID 0xFF
#define DUML_CMD_SIMMODE_SET 0x0B
#define DUML_CMD_SIMMODE_ID 0x1A
#define DUML_CMD_VIDEO_SET 0x0B
#define DUML_CMD_VIDEO_ID 0x53

#define DUML_ACK_NONE 0
#define DUML_ACK_AFTER_EXEC 2

typedef struct duml_packet {
	uint8_t sender_type;
	uint8_t sender_index;
	uint8_t receiver_type;
	uint8_t receiver_index;
	uint16_t seq;
	uint8_t is_response;
	uint8_t ack;
	uint8_t cmd_set;
	uint8_t cmd_id;
	const uint8_t *payload;
	size_t payload_len;
} duml_packet;

uint8_t duml_crc8(const uint8_t *data, size_t len);
uint16_t duml_crc16(const uint8_t *data, size_t len);

/* Serialize a packet into out. Returns bytes written, or 0 if it doesn't fit
 * in cap or exceeds the 10-bit length field. */
size_t duml_build(const duml_packet *p, uint8_t *out, size_t cap);

/* Parse exactly one complete packet. Returns true on success; out->payload
 * points into data. */
bool duml_parse(const uint8_t *data, size_t len, duml_packet *out);

/* Incremental parser for the IN endpoint byte stream. */
typedef void (*duml_packet_cb)(const duml_packet *p, void *userdata);

typedef struct duml_stream {
	uint8_t buf[8192];
	size_t len;
} duml_stream;

void duml_stream_reset(duml_stream *s);
void duml_stream_feed(duml_stream *s, const uint8_t *data, size_t len, duml_packet_cb cb, void *userdata);

/* The 32-byte metadata header that precedes each video chunk. */
void duml_video_header(uint8_t out[DUML_VIDEO_HEADER], bool multi_fragment, bool last_fragment, bool first_fragment,
		       uint32_t fragment_counter, int64_t timestamp, uint32_t chunk_len);

/* Low 32 bits of unix milliseconds, read as signed and sign-extended. */
int64_t duml_video_timestamp(uint64_t unix_ms);

typedef uint16_t (*duml_seq_fn)(void *userdata);

/* Bytes needed by duml_video_packets for a frame of frame_len bytes. */
size_t duml_video_wire_size(size_t frame_len);

/* Split one H.264 access unit (Annex-B) into v1 video packets and serialize
 * them back to back into out. *fragment_counter is advanced per fragment.
 * Returns bytes written, or 0 on error (empty frame or cap too small). */
size_t duml_video_packets(const uint8_t *frame, size_t frame_len, uint32_t *fragment_counter, uint64_t unix_ms,
			  duml_seq_fn next_seq, void *seq_userdata, uint8_t *out, size_t cap);

#ifdef __cplusplus
}
#endif
