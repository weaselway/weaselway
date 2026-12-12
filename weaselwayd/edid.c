/*
 * See edid.h. The layout is EDID 1.4 with a CTA-861.3 extension.
 */

#include <math.h>
#include <string.h>

#include "edid.h"

/* sRGB's red, green, blue and white x, y, in 0.00002. */
static const uint16_t srgb_primaries[8] = { 32000, 16500, 15000, 30000,
                                            7500,  3000,  15635, 16450 };

/* A 1920x1080 at 60 Hz timing (CTA-861 VIC 16). Compositors take the mode
 * from dxgdrm's connector; EDID 1.4 just requires one. */
static const uint8_t timing_1080p[18] = { 0x02, 0x3a, 0x80, 0x18, 0x71, 0x38, 0x2d, 0x40, 0x58,
                                          0x2c, 0x45, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x1e };

uint8_t
edid_luminance_code(uint32_t nits)
{
    double code;

    if (nits <= 50)
        return 0;
    code = round(32.0 * log2(nits / 50.0));
    return code > 255 ? 255 : (uint8_t)code;
}

uint8_t
edid_min_luminance_code(uint32_t min, uint32_t max_nits)
{
    double code;

    if (!max_nits)
        return 0;
    /* min is in 0.0001 nits: 100 * min / max over nits is min / 100 / max. */
    code = round(255.0 * sqrt(min / 100.0 / max_nits));
    return code > 255 ? 255 : (uint8_t)code;
}

static void
checksum(uint8_t block[128])
{
    uint8_t sum = 0;

    for (int i = 0; i < 127; i++)
        sum += block[i];
    block[127] = (uint8_t)(256 - sum);
}

/* Bytes 25-34: 10 bits per coordinate, the low two of each packed first. */
static void
put_primaries(uint8_t *p, const uint16_t primaries[8])
{
    unsigned v[8];

    for (int i = 0; i < 8; i++) {
        v[i] = (primaries[i] * 1024u + 25000) / 50000;
        if (v[i] > 1023)
            v[i] = 1023;
    }
    p[0] = (uint8_t)((v[0] & 3) << 6 | (v[1] & 3) << 4 | (v[2] & 3) << 2 | (v[3] & 3));
    p[1] = (uint8_t)((v[4] & 3) << 6 | (v[5] & 3) << 4 | (v[6] & 3) << 2 | (v[7] & 3));
    for (int i = 0; i < 8; i++)
        p[2 + i] = (uint8_t)(v[i] >> 2);
}

/* An 18-byte display descriptor with @tag and 13 bytes of @data. */
static void
put_descriptor(uint8_t *p, uint8_t tag, const char data[13])
{
    memset(p, 0, 18);
    p[3] = tag;
    memcpy(p + 5, data, 13);
}

size_t
edid_build(uint8_t edid[EDID_MAX_SIZE], int index, const struct hdr_info *hdr)
{
    static const uint8_t header[8] = { 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00 };
    static const char none[13] = { 0 };
    uint8_t *base = edid, *cta = edid + 128;
    uint32_t serial = (uint32_t)index + 1;

    memset(edid, 0, EDID_MAX_SIZE);
    memcpy(base, header, sizeof(header));
    /* "WWY": three letters of 5 bits each, A = 1. */
    base[8] = ('W' - '@') << 2 | ('W' - '@') >> 3;
    base[9] = (uint8_t)(('W' - '@') << 5 | ('Y' - '@'));
    base[10] = 1;
    base[12] = (uint8_t)serial;
    base[13] = (uint8_t)(serial >> 8);
    base[14] = (uint8_t)(serial >> 16);
    base[15] = (uint8_t)(serial >> 24);
    base[16] = 1;
    base[17] = 2026 - 1990;
    base[18] = 1;
    base[19] = 4;
    base[20] = 0xb5; /* digital, 10 bits per colour, DisplayPort */
    base[23] = 0x78; /* gamma 2.2 */
    /* sRGB is the default colour space; the preferred timing is native. */
    base[24] = hdr ? 0x02 : 0x06;
    put_primaries(base + 25, hdr ? hdr->primaries : srgb_primaries);
    for (int i = 38; i < 54; i++)
        base[i] = 0x01;
    memcpy(base + 54, timing_1080p, sizeof(timing_1080p));
    put_descriptor(base + 72, 0xfc, "Weaselway\n   ");
    put_descriptor(base + 90, 0x10, none);
    put_descriptor(base + 108, 0x10, none);
    base[126] = hdr ? 1 : 0;
    checksum(base);
    if (!hdr)
        return 128;

    cta[0] = 0x02;
    cta[1] = 0x03;
    cta[2] = 15; /* the data blocks end here; no timings follow */
    /* Colorimetry: BT.2020 RGB. */
    cta[4] = 7 << 5 | 3;
    cta[5] = 0x05;
    cta[6] = 0x80;
    /* HDR static metadata: SDR and PQ, metadata type 1, the luminance. */
    cta[8] = 7 << 5 | 6;
    cta[9] = 0x06;
    cta[10] = 0x05;
    cta[11] = 0x01;
    cta[12] = edid_luminance_code(hdr->max_luminance);
    cta[13] = edid_luminance_code(hdr->max_full_frame);
    cta[14] = edid_min_luminance_code(hdr->min_luminance, hdr->max_luminance);
    checksum(cta);
    return 256;
}
