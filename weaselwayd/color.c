/*
 * See color.h.
 */

#include <math.h>

#include "color.h"

/* SMPTE ST 2084, code value 0-1 to nits. */
static float
pq_to_nits(float e)
{
    const float m1 = 2610.0f / 16384, m2 = 2523.0f / 4096 * 128;
    const float c1 = 3424.0f / 4096, c2 = 2413.0f / 4096 * 32, c3 = 2392.0f / 4096 * 32;
    float p = powf(e, 1 / m2);

    return 10000 * powf(fmaxf(p - c1, 0) / (c2 - c3 * p), 1 / m1);
}

static uint8_t
srgb_encode(float v)
{
    v = fminf(fmaxf(v, 0), 1);
    v = v <= 0.0031308f ? 12.92f * v : 1.055f * powf(v, 1 / 2.4f) - 0.055f;
    return (uint8_t)(v * 255 + 0.5f);
}

void
color_pq_to_srgb(uint8_t *pixels, size_t count, float sdr_white)
{
    /* BT.2020 to BT.709 primaries, in linear light (ITU-R BT.2087). */
    static const float m[3][3] = {
        { 1.6605f, -0.5876f, -0.0728f },
        { -0.1246f, 1.1329f, -0.0083f },
        { -0.0182f, -0.1006f, 1.1187f },
    };
    float linear[256];

    for (int i = 0; i < 256; i++)
        linear[i] = pq_to_nits(i / 255.0f) / sdr_white;

    for (size_t i = 0; i < count; i++) {
        uint8_t *px = pixels + i * 4;
        float rgb[3] = { linear[px[2]], linear[px[1]], linear[px[0]] };

        for (int c = 0; c < 3; c++)
            px[2 - c] = srgb_encode(m[c][0] * rgb[0] + m[c][1] * rgb[1] + m[c][2] * rgb[2]);
    }
}

float
color_cursor_white(const uint8_t *pixels, size_t count)
{
    uint8_t brightest = 0;
    float nits;

    for (size_t i = 0; i < count; i++) {
        const uint8_t *px = pixels + i * 4;

        if (!px[3])
            continue;
        for (int c = 0; c < 3; c++)
            brightest = px[c] > brightest ? px[c] : brightest;
    }
    nits = pq_to_nits(brightest / 255.0f);
    if (nits > 1000)
        return 0;
    return nits >= 80 ? nits : 203;
}
