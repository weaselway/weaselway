/* See wwdisplay.h. */

#include "wwdisplay.h"

static uint32_t
le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void
put_le32(uint8_t *p, uint32_t v)
{
    p[0] = v;
    p[1] = v >> 8;
    p[2] = v >> 16;
    p[3] = v >> 24;
}

static void
put_le64(uint8_t *p, uint64_t v)
{
    put_le32(p, (uint32_t)v);
    put_le32(p + 4, (uint32_t)(v >> 32));
}

static void
put_header(uint8_t *p, unsigned type, unsigned monitor)
{
    p[0] = type;
    p[1] = type >> 8;
    p[2] = monitor;
    p[3] = monitor >> 8;
}

bool
wwdisplay_parse(const uint8_t *data, size_t length, struct wwdisplay_pdu *pdu)
{
    if (length < 4)
        return false;

    *pdu = (struct wwdisplay_pdu){
        .type = data[0] | data[1] << 8,
        .monitor = data[2] | data[3] << 8,
    };

    switch (pdu->type) {
    case WWDISPLAY_PDU_REFRESH_RATE:
        if (length != 8)
            return false;
        pdu->refresh_mhz = le32(data + 4);
        return true;
    case WWDISPLAY_PDU_PRESENT_TIMING:
        if (length != 12)
            return false;
        pdu->frames = le32(data + 4);
        pdu->slack_us = (int32_t)le32(data + 8);
        return true;
    case WWDISPLAY_PDU_VBLANK_PERIOD:
        if (length != 8)
            return false;
        pdu->period_ns = le32(data + 4);
        return true;
    case WWDISPLAY_PDU_VAIL_CAPS:
        if (length != 8)
            return false;
        pdu->vail_flags = le32(data + 4);
        return true;
    case WWDISPLAY_PDU_CURSOR_CAPS:
        if (length != 8)
            return false;
        pdu->cursor_flags = le32(data + 4);
        return true;
    case WWDISPLAY_PDU_VAIL_ACK:
        if (length != 16)
            return false;
        pdu->present_id = le32(data + 4) | (uint64_t)le32(data + 8) << 32;
        pdu->status = le32(data + 12);
        return true;
    case WWDISPLAY_PDU_HDR_INFO:
        if (length != 40)
            return false;
        pdu->hdr_flags = le32(data + 4);
        pdu->sdr_white = le32(data + 8);
        pdu->max_luminance = le32(data + 12);
        pdu->max_full_frame = le32(data + 16);
        pdu->min_luminance = le32(data + 20);
        for (int i = 0; i < 8; i++)
            pdu->primaries[i] = data[24 + 2 * i] | data[25 + 2 * i] << 8;
        return true;
    case WWDISPLAY_PDU_VAIL_BUFFER:
        if (length != 20)
            return false;
        pdu->generation = le32(data + 4);
        pdu->index = le32(data + 8);
        pdu->token = le32(data + 12) | (uint64_t)le32(data + 16) << 32;
        return true;
    default:
        return true;
    }
}

size_t
wwdisplay_inhibit(uint8_t buf[WWDISPLAY_MAX_PDU], uint32_t flags)
{
    put_header(buf, WWDISPLAY_PDU_INHIBIT, 0);
    put_le32(buf + 4, flags);
    return 8;
}

size_t
wwdisplay_cursor_caps(uint8_t buf[WWDISPLAY_MAX_PDU], uint32_t flags)
{
    put_header(buf, WWDISPLAY_PDU_CURSOR_CAPS, 0);
    put_le32(buf + 4, flags);
    return 8;
}

size_t
wwdisplay_cursor_position(uint8_t buf[WWDISPLAY_MAX_PDU], unsigned monitor, int32_t x, int32_t y,
                          uint32_t flags)
{
    put_header(buf, WWDISPLAY_PDU_CURSOR_POSITION, monitor);
    put_le32(buf + 4, (uint32_t)x);
    put_le32(buf + 8, (uint32_t)y);
    put_le32(buf + 12, flags);
    return 16;
}

size_t
wwdisplay_vail_target(uint8_t buf[WWDISPLAY_MAX_PDU], unsigned monitor, uint32_t generation,
                      uint32_t width, uint32_t height, uint32_t format, uint32_t luid_low,
                      int32_t luid_high)
{
    put_header(buf, WWDISPLAY_PDU_VAIL_TARGET, monitor);
    put_le32(buf + 4, generation);
    put_le32(buf + 8, width);
    put_le32(buf + 12, height);
    put_le32(buf + 16, format);
    put_le32(buf + 20, luid_low);
    put_le32(buf + 24, (uint32_t)luid_high);
    return 28;
}

size_t
wwdisplay_vail_present(uint8_t buf[WWDISPLAY_MAX_PDU], unsigned monitor, uint64_t present_id,
                       uint64_t buffer_id, int32_t x, int32_t y, int32_t width, int32_t height,
                       uint32_t colorspace, uint32_t eotf)
{
    put_header(buf, WWDISPLAY_PDU_VAIL_PRESENT, monitor);
    put_le64(buf + 4, present_id);
    put_le64(buf + 12, buffer_id);
    put_le32(buf + 20, (uint32_t)x);
    put_le32(buf + 24, (uint32_t)y);
    put_le32(buf + 28, (uint32_t)width);
    put_le32(buf + 32, (uint32_t)height);
    put_le32(buf + 36, colorspace);
    put_le32(buf + 40, eotf);
    return 44;
}

size_t
wwdisplay_host_present(uint8_t buf[WWDISPLAY_MAX_PDU], unsigned monitor, uint64_t present_id,
                       uint32_t id, uint32_t texture_width, uint32_t texture_height, int32_t x,
                       int32_t y, int32_t width, int32_t height, uint32_t colorspace,
                       uint32_t eotf)
{
    put_header(buf, WWDISPLAY_PDU_HOST_PRESENT, monitor);
    put_le64(buf + 4, present_id);
    put_le32(buf + 12, id);
    put_le32(buf + 16, texture_width);
    put_le32(buf + 20, texture_height);
    put_le32(buf + 24, (uint32_t)x);
    put_le32(buf + 28, (uint32_t)y);
    put_le32(buf + 32, (uint32_t)width);
    put_le32(buf + 36, (uint32_t)height);
    put_le32(buf + 40, colorspace);
    put_le32(buf + 44, eotf);
    return 48;
}
