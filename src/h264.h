/* Minimal H.264 Annex-B helpers. */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
	H264_NAL_SLICE = 1,
	H264_NAL_IDR = 5,
	H264_NAL_SEI = 6,
	H264_NAL_SPS = 7,
	H264_NAL_PPS = 8,
	H264_NAL_AUD = 9,
	H264_NAL_FILLER = 12,
};

typedef struct h264_info {
	bool has_sps;
	bool has_pps;
	bool has_idr;
	bool has_aud;
} h264_info;

/* Iterate NAL units. Call with *pos = 0; returns false when done.
 * nal/nal_len exclude the start code. */
bool h264_next_nal(const uint8_t *data, size_t len, size_t *pos, const uint8_t **nal, size_t *nal_len);

/* Copy an access unit, dropping AUD and filler NALs and normalising start
 * codes to 00 00 00 01. Returns bytes written (0 if out is too small or no
 * NAL survives). out needs at most len + 4 * nal_count bytes; len * 2 + 4 is
 * always enough. */
size_t h264_filter_au(const uint8_t *in, size_t len, uint8_t *out, size_t cap, h264_info *info);

void h264_scan(const uint8_t *in, size_t len, h264_info *info);

#ifdef __cplusplus
}
#endif
