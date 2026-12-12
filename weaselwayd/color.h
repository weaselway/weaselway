/*
 * Colour conversions for the cursor image, which a compositor in HDR mode
 * renders in PQ with BT.2020 primaries, and which Windows takes as sRGB.
 */

#ifndef WEASELWAY_COLOR_H
#define WEASELWAY_COLOR_H

#include <stddef.h>
#include <stdint.h>

/* Converts @count pixels, B G R A with straight alpha, from PQ with BT.2020
 * primaries to sRGB, with @sdr_white nits as white. Alpha stays. */
void color_pq_to_srgb(uint8_t *pixels, size_t count, float sdr_white);

/* The white level to convert a PQ cursor image with while the compositor's
 * is unknown: its brightest channel in nits, or 203 if that is outside 80 to
 * 1000. Pixels with alpha 0 do not count. */
float color_cursor_white(const uint8_t *pixels, size_t count);

#endif
