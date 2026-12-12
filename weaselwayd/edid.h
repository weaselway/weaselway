/*
 * The EDID weaselwayd gives each dxgdrm output (DXGDRM_SET_MODE). A
 * compositor reads from it whether the output can do HDR, and with which
 * colours and luminance; the modes come from the mode, not from the EDID.
 */

#ifndef WEASELWAY_EDID_H
#define WEASELWAY_EDID_H

#include <stddef.h>
#include <stdint.h>

#define EDID_MAX_SIZE 256

/* What Windows reports for one monitor; see HDR_INFO in wwdisplay.h. */
struct hdr_info {
    uint32_t flags; /* WWDISPLAY_HDR_* */
    uint32_t sdr_white;      /* nits */
    uint32_t max_luminance;  /* nits */
    uint32_t max_full_frame; /* nits */
    uint32_t min_luminance;  /* 0.0001 nits */
    /* Red, green, blue and white x, y, in 0.00002. */
    uint16_t primaries[8];
};

/* Writes the EDID of output @index to @edid and returns its size: 128 bytes
 * with sRGB colours for SDR (@hdr NULL), or 256 with a CTA-861 extension that
 * offers HDR10 with @hdr's colours and luminance. */
size_t edid_build(uint8_t edid[EDID_MAX_SIZE], int index, const struct hdr_info *hdr);

/* The CTA-861 luminance codes: max and frame average from nits, min from
 * 0.0001 nits relative to @max_nits. */
uint8_t edid_luminance_code(uint32_t nits);
uint8_t edid_min_luminance_code(uint32_t min, uint32_t max_nits);

#endif
