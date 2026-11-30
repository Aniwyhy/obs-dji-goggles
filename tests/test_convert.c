/* BGRA -> NV12 scaling/conversion (BT.709 limited range) and letterboxing. */
#include "convert.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures, checks;
#define CHECK(cond)                                                                              \
	do {                                                                                     \
		checks++;                                                                        \
		if (!(cond)) {                                                                   \
			failures++;                                                              \
			fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
		}                                                                                \
	} while (0)

#define NEAR(a, b) (abs((int)(a) - (int)(b)) <= 1)

static uint8_t *solid(int w, int h, uint8_t b, uint8_t g, uint8_t r)
{
	uint8_t *p = malloc((size_t)w * h * 4);
	for (int i = 0; i < w * h; i++) {
		p[4 * i] = b;
		p[4 * i + 1] = g;
		p[4 * i + 2] = r;
		p[4 * i + 3] = 255;
	}
	return p;
}

int main(void)
{
	enum { W = 1920, H = 1080 };
	converter *c = converter_create(W, H);
	const uint8_t *y, *uv;

	/* 2:1 white source -> full width, 960 rows, 60-row black bars */
	uint8_t *img = solid(200, 100, 255, 255, 255);
	converter_run(c, img, 200, 100, 200 * 4, &y, &uv);
	CHECK(y[(size_t)540 * W + 960] == 235);
	CHECK(uv[(size_t)270 * W + 960] == 128 && uv[(size_t)270 * W + 961] == 128);
	CHECK(y[(size_t)10 * W + 960] == 16);   /* top bar */
	CHECK(y[(size_t)1075 * W + 960] == 16); /* bottom bar */
	CHECK(y[(size_t)60 * W + 960] == 235);  /* picture starts at row 60 */
	free(img);

	/* pure red, 4K (box-halved then copied): Y 63, Cb 102, Cr 240 */
	img = solid(3840, 2160, 0, 0, 255);
	converter_run(c, img, 3840, 2160, 3840 * 4, &y, &uv);
	CHECK(NEAR(y[(size_t)500 * W + 500], 63));
	CHECK(NEAR(uv[(size_t)250 * W + 500], 102));
	CHECK(NEAR(uv[(size_t)250 * W + 501], 240));
	CHECK(y[0] != 16); /* 16:9 source: no bars left over from the previous call */
	free(img);

	/* black, odd 4:3 size with padded rows -> pillarbox */
	int sw = 1023, sh = 767;
	size_t stride = (size_t)sw * 4 + 64;
	img = calloc(1, stride * sh);
	converter_run(c, img, sw, sh, stride, &y, &uv);
	CHECK(y[(size_t)540 * W + 960] == 16);
	CHECK(uv[(size_t)270 * W + 960] == 128);
	free(img);

	/* half-white / half-black split stays sharp-ish and in range */
	img = solid(2560, 1440, 0, 0, 0);
	for (int r = 0; r < 1440; r++)
		memset(img + (size_t)r * 2560 * 4 + 1280 * 4, 255, 1280 * 4);
	converter_run(c, img, 2560, 1440, 2560 * 4, &y, &uv);
	CHECK(y[(size_t)540 * W + 100] == 16 && y[(size_t)540 * W + 1800] == 235);
	free(img);

	converter_destroy(c);
	printf("%d checks, %d failures\n", checks, failures);
	return failures ? 1 : 0;
}
