/*
 * Screen image -> encoder input: scales a BGRA desktop image of any size
 * into a W x H NV12 picture (BT.709 limited range), keeping the aspect
 * ratio with black bars. Used on Windows; on macOS ScreenCaptureKit does
 * this in hardware.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct converter converter;

converter *converter_create(int dst_width, int dst_height);
void converter_destroy(converter *c);

/* Convert; returns pointers to the converter's NV12 planes (stride = width). */
void converter_run(converter *c, const uint8_t *bgra, int src_width, int src_height, size_t src_stride,
		   const uint8_t **y, const uint8_t **uv);

#ifdef __cplusplus
}
#endif
