/*
 * Control session with the goggles (no I/O here, so it can be unit tested):
 *
 *   heartbeat 00/00 -> 28/0  (every 500 ms, for the whole session)
 *   identity  00/ff -> 28/1  (reply carries "E3T ZV900..." etc.)
 *   sim mode  0b/1a -> 28/0  payload 01 01 00 00
 *
 * The sim-mode reply only succeeds while the goggles show
 * More > DJI Virtual Flight; after that the session is READY and video
 * (0b/53 -> 28/1) may be sent.
 */
#pragma once

#include "duml.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
	SES_HEARTBEAT, /* waiting for the first heartbeat reply */
	SES_IDENTITY,
	SES_SIMULATOR,
	SES_READY,
	SES_FAILED,
} ses_state;

typedef enum {
	SES_FAIL_NONE,
	SES_FAIL_HANDSHAKE_TIMEOUT,
	SES_FAIL_HEARTBEAT_LOST,
	SES_FAIL_NOT_IN_VIRTUAL_FLIGHT,
	SES_FAIL_REJECTED,
} ses_fail;

#define SES_HEARTBEAT_MS 500
#define SES_RETRY_MS 500
#define SES_MAX_ATTEMPTS 3
#define SES_MAX_MISSED_HEARTBEATS 3
#define SES_HANDSHAKE_TIMEOUT_MS 4000

typedef struct goggles_session {
	ses_state state;
	ses_fail fail;
	uint8_t fail_status; /* status byte for SES_FAIL_REJECTED / NOT_IN_VIRTUAL_FLIGHT */
	bool started;
	uint64_t started_ms;
	uint16_t next_seq;

	uint64_t next_heartbeat_ms;
	bool hb_outstanding;
	uint16_t hb_seq;
	int hb_missed;

	struct {
		bool active;
		bool send_now;
		uint16_t seq;
		uint8_t cmd_set, cmd_id;
		uint8_t receiver_index;
		uint8_t payload[8];
		size_t payload_len;
		uint64_t sent_ms;
		int attempts;
	} req;

	char identity[64];
} goggles_session;

void ses_init(goggles_session *s);

/* Allocate a sequence number that doesn't collide with an outstanding request. */
uint16_t ses_next_seq(goggles_session *s);

/* Advance timers. Serializes any control packets that are due into out and
 * returns the number of bytes to write to the goggles. */
size_t ses_poll(goggles_session *s, uint64_t now_ms, uint8_t *out, size_t cap);

/* Handle a packet received from the goggles. */
void ses_on_packet(goggles_session *s, const duml_packet *p);

const char *ses_state_name(ses_state st);
const char *ses_fail_reason(const goggles_session *s);

/* "DJI Goggles 2", "DJI Goggles Integra", or NULL if not recognised. */
const char *ses_model_name(const goggles_session *s);

#ifdef __cplusplus
}
#endif
