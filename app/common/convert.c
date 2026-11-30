#include "convert.h"

#include <stdlib.h>
#include <string.h>

struct converter {
	int dw, dh;
	uint8_t *nv12;  /* dw*dh*3/2 */
	uint8_t *half;  /* scratch for 2x box downscales */
	size_t half_cap;
	uint8_t *half2;
	size_t half2_cap;
	uint8_t *scaled; /* BGRA, fit rectangle */
	size_t scaled_cap;
	int last_rect[4];
};

converter *converter_create(int dst_width, int dst_height)
{
	converter *c = calloc(1, sizeof(*c));
	if (!c)
		return NULL;
	c->dw = dst_width & ~1;
	c->dh = dst_height & ~1;
	c->nv12 = malloc((size_t)c->dw * c->dh * 3 / 2);
	if (!c->nv12) {
		free(c);
		return NULL;
	}
	memset(c->nv12, 16, (size_t)c->dw * c->dh);
	memset(c->nv12 + (size_t)c->dw * c->dh, 128, (size_t)c->dw * c->dh / 2);
	return c;
}

void converter_destroy(converter *c)
{
	if (!c)
		return;
	free(c->nv12);
	free(c->half);
	free(c->half2);
	free(c->scaled);
	free(c);
}

static uint8_t *ensure(uint8_t **buf, size_t *cap, size_t need)
{
	if (need > *cap) {
		uint8_t *n = realloc(*buf, need);
		if (!n)
			return NULL;
		*buf = n;
		*cap = need;
	}
	return *buf;
}

/* 2x2 box average: keeps text readable when shrinking 4K/1440p screens. */
static void box_half(const uint8_t *src, int sw, int sh, size_t sstride, uint8_t *dst, int *ow, int *oh)
{
	int w = sw / 2, h = sh / 2;
	for (int y = 0; y < h; y++) {
		const uint8_t *r0 = src + (size_t)(2 * y) * sstride;
		const uint8_t *r1 = r0 + sstride;
		uint8_t *d = dst + (size_t)y * w * 4;
		for (int x = 0; x < w; x++) {
			const uint8_t *a = r0 + 8 * x, *b = r1 + 8 * x;
			d[0] = (uint8_t)((a[0] + a[4] + b[0] + b[4] + 2) >> 2);
			d[1] = (uint8_t)((a[1] + a[5] + b[1] + b[5] + 2) >> 2);
			d[2] = (uint8_t)((a[2] + a[6] + b[2] + b[6] + 2) >> 2);
			d += 4;
		}
	}
	*ow = w;
	*oh = h;
}

/* Bilinear resample BGRA (alpha ignored), 16.16 fixed point. */
static void bilinear(const uint8_t *src, int sw, int sh, size_t sstride, uint8_t *dst, int dw, int dh)
{
	if (sw == dw && sh == dh) {
		for (int y = 0; y < dh; y++)
			memcpy(dst + (size_t)y * dw * 4, src + (size_t)y * sstride, (size_t)dw * 4);
		return;
	}
	int64_t sx_step = ((int64_t)sw << 16) / dw;
	int64_t sy_step = ((int64_t)sh << 16) / dh;
	for (int y = 0; y < dh; y++) {
		int64_t fy = (int64_t)y * sy_step + sy_step / 2 - 32768;
		if (fy < 0)
			fy = 0;
		int y0 = (int)(fy >> 16);
		int wy = (int)(fy & 0xFFFF) >> 8; /* 0..255 */
		int y1 = y0 + 1 < sh ? y0 + 1 : y0;
		const uint8_t *r0 = src + (size_t)y0 * sstride;
		const uint8_t *r1 = src + (size_t)y1 * sstride;
		uint8_t *d = dst + (size_t)y * dw * 4;
		for (int x = 0; x < dw; x++) {
			int64_t fx = (int64_t)x * sx_step + sx_step / 2 - 32768;
			if (fx < 0)
				fx = 0;
			int x0 = (int)(fx >> 16);
			int wx = (int)(fx & 0xFFFF) >> 8;
			int x1 = x0 + 1 < sw ? x0 + 1 : x0;
			const uint8_t *p00 = r0 + 4 * x0, *p01 = r0 + 4 * x1;
			const uint8_t *p10 = r1 + 4 * x0, *p11 = r1 + 4 * x1;
			for (int ch = 0; ch < 3; ch++) {
				int top = p00[ch] * (256 - wx) + p01[ch] * wx;
				int bot = p10[ch] * (256 - wx) + p11[ch] * wx;
				d[ch] = (uint8_t)((top * (256 - wy) + bot * wy + 32768) >> 16);
			}
			d += 4;
		}
	}
}

/* BT.709 limited range */
static inline uint8_t luma(int b, int g, int r)
{
	return (uint8_t)(((47 * r + 157 * g + 16 * b + 128) >> 8) + 16);
}

void converter_run(converter *c, const uint8_t *bgra, int sw, int sh, size_t sstride, const uint8_t **y_out,
		   const uint8_t **uv_out)
{
	const int dw = c->dw, dh = c->dh;
	uint8_t *Y = c->nv12, *UV = c->nv12 + (size_t)dw * dh;

	/* fit rectangle (even sizes/offsets for 4:2:0) */
	int rw = dw, rh = dh;
	if ((int64_t)sw * dh > (int64_t)sh * dw)
		rh = (int)((int64_t)dw * sh / sw);
	else
		rw = (int)((int64_t)dh * sw / sh);
	rw &= ~1;
	rh &= ~1;
	if (rw < 2)
		rw = 2;
	if (rh < 2)
		rh = 2;
	int rx = ((dw - rw) / 2) & ~1, ry = ((dh - rh) / 2) & ~1;

	if (c->last_rect[0] != rx || c->last_rect[1] != ry || c->last_rect[2] != rw || c->last_rect[3] != rh) {
		memset(Y, 16, (size_t)dw * dh); /* black bars */
		memset(UV, 128, (size_t)dw * dh / 2);
		c->last_rect[0] = rx;
		c->last_rect[1] = ry;
		c->last_rect[2] = rw;
		c->last_rect[3] = rh;
	}

	/* shrink by halves while the source is at least twice the target */
	const uint8_t *src = bgra;
	size_t stride = sstride;
	int w = sw, h = sh;
	uint8_t **bufs[2] = {&c->half, &c->half2};
	size_t *caps[2] = {&c->half_cap, &c->half2_cap};
	int which = 0;
	while (w >= 2 * rw && h >= 2 * rh) {
		uint8_t *dst = ensure(bufs[which], caps[which], (size_t)(w / 2) * (h / 2) * 4);
		if (!dst)
			break;
		box_half(src, w, h, stride, dst, &w, &h);
		src = dst;
		stride = (size_t)w * 4;
		which ^= 1;
	}

	uint8_t *scaled = ensure(&c->scaled, &c->scaled_cap, (size_t)rw * rh * 4);
	if (!scaled)
		return;
	bilinear(src, w, h, stride, scaled, rw, rh);

	for (int y = 0; y < rh; y += 2) {
		const uint8_t *s0 = scaled + (size_t)y * rw * 4;
		const uint8_t *s1 = s0 + (size_t)rw * 4;
		uint8_t *y0 = Y + (size_t)(ry + y) * dw + rx;
		uint8_t *y1 = y0 + dw;
		uint8_t *uv = UV + (size_t)((ry + y) / 2) * dw + rx;
		for (int x = 0; x < rw; x += 2) {
			const uint8_t *a = s0 + 4 * x, *b = a + 4, *cc = s1 + 4 * x, *d = cc + 4;
			y0[x] = luma(a[0], a[1], a[2]);
			y0[x + 1] = luma(b[0], b[1], b[2]);
			y1[x] = luma(cc[0], cc[1], cc[2]);
			y1[x + 1] = luma(d[0], d[1], d[2]);
			int B = a[0] + b[0] + cc[0] + d[0];
			int G = a[1] + b[1] + cc[1] + d[1];
			int R = a[2] + b[2] + cc[2] + d[2];
			uv[x] = (uint8_t)(((-26 * R - 86 * G + 112 * B + 512) >> 10) + 128);
			uv[x + 1] = (uint8_t)(((112 * R - 102 * G - 10 * B + 512) >> 10) + 128);
		}
	}

	*y_out = Y;
	*uv_out = UV;
}
