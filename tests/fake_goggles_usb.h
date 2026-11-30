/* Simulated goggles + fake libusb for tests (see fake_goggles_usb.c). */
#pragma once

#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "duml.h"

typedef struct fake_goggles_state {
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
	size_t max_frame_seen;
} fake_goggles_state;

/* Lock G.lock when reading counters while the transport runs. */
extern fake_goggles_state G;
