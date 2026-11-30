#include "h264.h"

#include <string.h>

/* Returns the index of the first byte after the next 00 00 01 at or after
 * from, or len if none. *sc_start receives where the start code begins
 * (including a leading 00 of a 4-byte code). */
static size_t find_start(const uint8_t *d, size_t len, size_t from, size_t *sc_start)
{
	for (size_t i = from; i + 2 < len; i++) {
		if (d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1) {
			*sc_start = (i > 0 && d[i - 1] == 0) ? i - 1 : i;
			return i + 3;
		}
	}
	*sc_start = len;
	return len;
}

bool h264_next_nal(const uint8_t *data, size_t len, size_t *pos, const uint8_t **nal, size_t *nal_len)
{
	size_t sc;
	size_t begin = find_start(data, len, *pos, &sc);
	if (begin >= len)
		return false;
	size_t next_sc;
	find_start(data, len, begin, &next_sc);
	size_t end = next_sc;
	while (end > begin && data[end - 1] == 0) /* trailing_zero_8bits */
		end--;
	*nal = data + begin;
	*nal_len = end - begin;
	*pos = next_sc;
	return true;
}

static void note(h264_info *info, uint8_t type)
{
	if (!info)
		return;
	switch (type) {
	case H264_NAL_SPS:
		info->has_sps = true;
		break;
	case H264_NAL_PPS:
		info->has_pps = true;
		break;
	case H264_NAL_IDR:
		info->has_idr = true;
		break;
	case H264_NAL_AUD:
		info->has_aud = true;
		break;
	}
}

void h264_scan(const uint8_t *in, size_t len, h264_info *info)
{
	memset(info, 0, sizeof(*info));
	size_t pos = 0;
	const uint8_t *nal;
	size_t n;
	while (h264_next_nal(in, len, &pos, &nal, &n))
		if (n)
			note(info, nal[0] & 0x1F);
}

size_t h264_filter_au(const uint8_t *in, size_t len, uint8_t *out, size_t cap, h264_info *info)
{
	if (info)
		memset(info, 0, sizeof(*info));
	size_t pos = 0, w = 0;
	const uint8_t *nal;
	size_t n;
	while (h264_next_nal(in, len, &pos, &nal, &n)) {
		if (!n)
			continue;
		uint8_t type = nal[0] & 0x1F;
		note(info, type);
		if (type == H264_NAL_AUD || type == H264_NAL_FILLER)
			continue;
		if (w + 4 + n > cap)
			return 0;
		out[w++] = 0;
		out[w++] = 0;
		out[w++] = 0;
		out[w++] = 1;
		memcpy(out + w, nal, n);
		w += n;
	}
	return w;
}
