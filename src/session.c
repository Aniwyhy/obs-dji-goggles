#include "session.h"

#include <ctype.h>
#include <string.h>

static const uint8_t HEARTBEAT_PAYLOAD[] = {0x00, 0x00, 0x20, 0x00, 0x00, 0x00};
static const uint8_t DEVINFO_PAYLOAD[] = {0x00};
static const uint8_t SIMMODE_PAYLOAD[] = {0x01, 0x01, 0x00, 0x00};

void ses_init(goggles_session *s)
{
	memset(s, 0, sizeof(*s));
	s->state = SES_HEARTBEAT;
	s->next_seq = 1;
}

uint16_t ses_next_seq(goggles_session *s)
{
	for (;;) {
		uint16_t seq = s->next_seq++;
		if (s->hb_outstanding && seq == s->hb_seq)
			continue;
		if (s->req.active && seq == s->req.seq)
			continue;
		return seq;
	}
}

static void fail(goggles_session *s, ses_fail why, uint8_t status)
{
	if (s->state == SES_FAILED)
		return;
	s->state = SES_FAILED;
	s->fail = why;
	s->fail_status = status;
	s->hb_outstanding = false;
	s->req.active = false;
}

static void queue_request(goggles_session *s, uint8_t set, uint8_t id, uint8_t receiver_index,
			  const uint8_t *payload, size_t len)
{
	s->req.active = true;
	s->req.send_now = true;
	s->req.cmd_set = set;
	s->req.cmd_id = id;
	s->req.receiver_index = receiver_index;
	memcpy(s->req.payload, payload, len);
	s->req.payload_len = len;
	s->req.attempts = 0;
	s->req.seq = ses_next_seq(s);
}

static size_t emit(uint8_t set, uint8_t id, uint8_t receiver_index, uint16_t seq, const uint8_t *payload,
		   size_t len, uint8_t *out, size_t cap)
{
	duml_packet p = {
		.sender_type = DUML_TYPE_PC,
		.sender_index = DUML_INDEX_PC,
		.receiver_type = DUML_TYPE_GOGGLES,
		.receiver_index = receiver_index,
		.seq = seq,
		.is_response = 0,
		.ack = DUML_ACK_AFTER_EXEC,
		.cmd_set = set,
		.cmd_id = id,
		.payload = payload,
		.payload_len = len,
	};
	return duml_build(&p, out, cap);
}

size_t ses_poll(goggles_session *s, uint64_t now_ms, uint8_t *out, size_t cap)
{
	size_t n = 0;

	if (s->state == SES_FAILED)
		return 0;

	if (!s->started) {
		s->started = true;
		s->started_ms = now_ms;
		s->next_heartbeat_ms = now_ms;
	}

	if (s->state != SES_READY && now_ms - s->started_ms >= SES_HANDSHAKE_TIMEOUT_MS) {
		fail(s, s->state == SES_SIMULATOR ? SES_FAIL_NOT_IN_VIRTUAL_FLIGHT : SES_FAIL_HANDSHAKE_TIMEOUT, 0);
		return 0;
	}

	if (now_ms >= s->next_heartbeat_ms) {
		if (s->hb_outstanding && ++s->hb_missed >= SES_MAX_MISSED_HEARTBEATS) {
			fail(s, SES_FAIL_HEARTBEAT_LOST, 0);
			return 0;
		}
		s->hb_outstanding = false;
		s->hb_seq = ses_next_seq(s);
		s->hb_outstanding = true;
		n += emit(DUML_CMD_HEARTBEAT_SET, DUML_CMD_HEARTBEAT_ID, 0, s->hb_seq, HEARTBEAT_PAYLOAD,
			  sizeof(HEARTBEAT_PAYLOAD), out + n, cap - n);
		s->next_heartbeat_ms = now_ms + SES_HEARTBEAT_MS;
	}

	if (s->req.active && (s->req.send_now || now_ms - s->req.sent_ms >= SES_RETRY_MS)) {
		if (s->req.attempts >= SES_MAX_ATTEMPTS) {
			bool sim = s->req.cmd_set == DUML_CMD_SIMMODE_SET && s->req.cmd_id == DUML_CMD_SIMMODE_ID;
			fail(s, sim ? SES_FAIL_NOT_IN_VIRTUAL_FLIGHT : SES_FAIL_HANDSHAKE_TIMEOUT, 0);
			return 0;
		}
		s->req.attempts++;
		s->req.send_now = false;
		s->req.sent_ms = now_ms;
		n += emit(s->req.cmd_set, s->req.cmd_id, s->req.receiver_index, s->req.seq, s->req.payload,
			  s->req.payload_len, out + n, cap - n);
	}

	return n;
}

static bool reply_matches(const duml_packet *p, uint16_t seq, uint8_t set, uint8_t id, uint8_t goggles_index)
{
	return p->is_response && p->seq == seq && p->cmd_set == set && p->cmd_id == id &&
	       p->sender_type == DUML_TYPE_GOGGLES && p->sender_index == goggles_index &&
	       p->receiver_type == DUML_TYPE_PC && p->receiver_index == DUML_INDEX_PC;
}

static uint8_t status_of(const duml_packet *p)
{
	return p->payload_len ? p->payload[0] : 0xFF;
}

void ses_on_packet(goggles_session *s, const duml_packet *p)
{
	if (s->state == SES_FAILED || !p->is_response)
		return;

	if (s->hb_outstanding &&
	    reply_matches(p, s->hb_seq, DUML_CMD_HEARTBEAT_SET, DUML_CMD_HEARTBEAT_ID, 0)) {
		s->hb_outstanding = false;
		s->hb_missed = 0;
		if (status_of(p) != 0) {
			fail(s, SES_FAIL_REJECTED, status_of(p));
			return;
		}
		if (s->state == SES_HEARTBEAT) {
			s->state = SES_IDENTITY;
			queue_request(s, DUML_CMD_DEVINFO_SET, DUML_CMD_DEVINFO_ID, 1, DEVINFO_PAYLOAD,
				      sizeof(DEVINFO_PAYLOAD));
		}
		return;
	}

	if (!s->req.active ||
	    !reply_matches(p, s->req.seq, s->req.cmd_set, s->req.cmd_id, s->req.receiver_index))
		return;

	s->req.active = false;
	uint8_t status = status_of(p);

	if (s->state == SES_IDENTITY) {
		if (status != 0) {
			fail(s, SES_FAIL_REJECTED, status);
			return;
		}
		size_t len = p->payload_len - 1;
		if (len >= sizeof(s->identity))
			len = sizeof(s->identity) - 1;
		memcpy(s->identity, p->payload + 1, len);
		s->identity[len] = 0;
		for (size_t i = 0; i < len; i++) /* keep it printable */
			if (!s->identity[i] || !isprint((unsigned char)s->identity[i]))
				s->identity[i] = s->identity[i] ? '?' : 0;
		s->state = SES_SIMULATOR;
		queue_request(s, DUML_CMD_SIMMODE_SET, DUML_CMD_SIMMODE_ID, 0, SIMMODE_PAYLOAD,
			      sizeof(SIMMODE_PAYLOAD));
	} else if (s->state == SES_SIMULATOR) {
		if (status != 0) {
			fail(s, SES_FAIL_NOT_IN_VIRTUAL_FLIGHT, status);
			return;
		}
		s->state = SES_READY;
	}
}

const char *ses_state_name(ses_state st)
{
	switch (st) {
	case SES_HEARTBEAT:
		return "heartbeat";
	case SES_IDENTITY:
		return "identity";
	case SES_SIMULATOR:
		return "simulator";
	case SES_READY:
		return "ready";
	case SES_FAILED:
		return "failed";
	}
	return "?";
}

const char *ses_fail_reason(const goggles_session *s)
{
	switch (s->fail) {
	case SES_FAIL_NONE:
		return "none";
	case SES_FAIL_HANDSHAKE_TIMEOUT:
		return "goggles did not answer the control handshake";
	case SES_FAIL_HEARTBEAT_LOST:
		return "goggles stopped answering heartbeats";
	case SES_FAIL_NOT_IN_VIRTUAL_FLIGHT:
		return "goggles ignored simulator mode - open More > DJI Virtual Flight on the goggles";
	case SES_FAIL_REJECTED:
		return "goggles rejected a control request";
	}
	return "?";
}

const char *ses_model_name(const goggles_session *s)
{
	if (!strncmp(s->identity, "E3T ZV900", 9))
		return "DJI Goggles 2";
	if (!strncmp(s->identity, "E3T ZV901", 9))
		return "DJI Goggles Integra";
	return NULL;
}
