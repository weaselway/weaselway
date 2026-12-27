/*
 * The monitor layout math and the Weaselway::Display parser, which need
 * nothing to run. `make check` runs it.
 */

#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "layout.h"
#include "wwdisplay.h"

static void
test_normalize(void)
{
    /* Primary at 0,0 and one to its left, as Windows numbers them. */
    struct monitor m[2] = {
        { .x = 0, .y = 0, .width = 1920, .height = 1080 },
        { .x = -1280, .y = 200, .width = 1280, .height = 720 },
    };
    struct monitor none = { .width = 0, .height = 100 };
    int w, h;

    assert(layout_normalize(m, 2));
    assert(m[0].x == 1280 && m[0].y == 0);
    assert(m[1].x == 0 && m[1].y == 200);
    layout_extent(m, 2, &w, &h);
    assert(w == 3200 && h == 1080);

    assert(!layout_normalize(m, 0));
    assert(!layout_normalize(m, LAYOUT_MAX_MONITORS + 1));
    assert(!layout_normalize(&none, 1));
}

static void
test_monitor_at(void)
{
    struct monitor m[2] = {
        { .x = 0, .y = 0, .width = 100, .height = 100 },
        { .x = 100, .y = 0, .width = 50, .height = 50 },
    };

    assert(layout_monitor_at(m, 2, 0, 0) == 0);
    assert(layout_monitor_at(m, 2, 99, 99) == 0);
    assert(layout_monitor_at(m, 2, 100, 0) == 1);
    assert(layout_monitor_at(m, 2, 149, 49) == 1);
    /* Below the small one, in the corner of the bounding box: nearest. */
    assert(layout_monitor_at(m, 2, 145, 70) == 1);
    assert(layout_monitor_at(m, 2, -5, 50) == 0);
    assert(layout_monitor_at(m, 0, 0, 0) == -1);
}

static void
test_map_point(void)
{
    struct monitor m[2] = {
        { .x = 0, .y = 0, .width = 1000, .height = 500 },
        { .x = 1000, .y = 0, .width = 500, .height = 500 },
    };
    /* The second screen has not followed a resize yet: twice as large. */
    struct monitor s[2] = {
        { .x = 0, .y = 0, .width = 1000, .height = 500 },
        { .x = 1000, .y = 0, .width = 1000, .height = 1000 },
    };
    int x, y;

    /* Same size: the point stays where it is. */
    assert(layout_map_point(m, m, 2, 1200, 300, &x, &y) == 1);
    assert(x == 1200 && y == 300);
    assert(layout_map_point(m, s, 2, 10, 20, &x, &y) == 0);
    assert(x == 10 && y == 20);

    /* Scaled onto the larger screen, last pixel to last pixel. */
    assert(layout_map_point(m, s, 2, 1499, 499, &x, &y) == 1);
    assert(x == 1999 && y == 999);
    assert(layout_map_point(m, s, 2, 1000, 0, &x, &y) == 1);
    assert(x == 1000 && y == 0);

    assert(layout_map_point(m, s, 0, 1, 1, &x, &y) == -1);

    /* The compositor's logical layout, with the second output at scale 4/3. */
    struct monitor mm[2] = {
        { .x = 0, .y = 0, .width = 1280, .height = 768 },
        { .x = 1280, .y = 0, .width = 1280, .height = 768 },
    };
    struct monitor logical[2] = {
        { .x = 0, .y = 0, .width = 1280, .height = 768 },
        { .x = 1280, .y = 0, .width = 960, .height = 576 },
    };
    assert(layout_map_point(mm, logical, 2, 1580, 400, &x, &y) == 1);
    assert(x == 1504 && y == 299);
    layout_extent(logical, 2, &x, &y);
    assert(x == 2240 && y == 768);
}

static void
test_wwdisplay(void)
{
    const uint8_t refresh[] = { 1, 0, 2, 0, 0xa0, 0xea, 0x02, 0x00 }; /* 191 Hz, monitor 2 */
    const uint8_t timing[] = { 2, 0, 1, 0, 60, 0, 0, 0, 0x18, 0xfc, 0xff, 0xff };
    const uint8_t unknown[] = { 99, 0, 0, 0, 1, 2, 3 };
    const uint8_t period[] = { 9, 0, 1, 0, 0x15, 0x28, 0x7f, 0 };
    const uint8_t caps[] = { 4, 0, 0, 0, 1, 0, 0, 0 };
    const uint8_t cursor[] = { 10, 0, 0, 0, 1, 0, 0, 0 };
    const uint8_t ack[] = { 7, 0, 3, 0, 0x2a, 0, 0, 0, 1, 0, 0, 0, 5, 0, 0, 0 };
    const uint8_t buffer[] = { 8, 0, 1, 0, 3, 0, 0, 0, 1, 0, 0, 0, 0xef, 0xbe, 0xad, 0xde,
                               0x78, 0x56, 0x34, 0x12 };
    /* Monitor 1, HDR on, SDR white 240, peak 1000, full frame 600, min
     * 0.0005 nits, BT.2020 primaries and D65 white. */
    const uint8_t hdr[] = { 12, 0, 1, 0, 1, 0, 0, 0, 240, 0, 0, 0, 0xe8, 0x03, 0, 0,
                            0x58, 0x02, 0, 0, 5, 0, 0, 0, 0x48, 0x8a, 0x08, 0x39,
                            0x34, 0x21, 0xaa, 0x9b, 0x96, 0x19, 0xfc, 0x08,
                            0x13, 0x3d, 0x42, 0x40 };
    struct wwdisplay_pdu pdu;

    assert(wwdisplay_parse(hdr, sizeof(hdr), &pdu));
    assert(pdu.type == WWDISPLAY_PDU_HDR_INFO && pdu.monitor == 1);
    assert(pdu.hdr_flags == WWDISPLAY_HDR_ON && pdu.sdr_white == 240);
    assert(pdu.max_luminance == 1000 && pdu.max_full_frame == 600 && pdu.min_luminance == 5);
    assert(pdu.primaries[0] == 35400 && pdu.primaries[1] == 14600); /* 0.708, 0.292 */
    assert(pdu.primaries[6] == 15635 && pdu.primaries[7] == 16450); /* 0.3127, 0.329 */
    assert(!wwdisplay_parse(hdr, 36, &pdu));

    assert(wwdisplay_parse(caps, sizeof(caps), &pdu));
    assert(pdu.type == WWDISPLAY_PDU_VAIL_CAPS && pdu.vail_flags == WWDISPLAY_VAIL_ACTIVE);
    assert(wwdisplay_parse(ack, sizeof(ack), &pdu));
    assert(pdu.type == WWDISPLAY_PDU_VAIL_ACK && pdu.monitor == 3);
    assert(pdu.present_id == 0x10000002aull && pdu.status == 5);
    assert(!wwdisplay_parse(ack, 12, &pdu));
    assert(!wwdisplay_parse(caps, 4, &pdu));
    assert(wwdisplay_parse(buffer, sizeof(buffer), &pdu));
    assert(pdu.type == WWDISPLAY_PDU_VAIL_BUFFER && pdu.monitor == 1);
    assert(pdu.generation == 3 && pdu.index == 1 && pdu.token == 0x12345678deadbeefull);
    assert(!wwdisplay_parse(buffer, 16, &pdu));

    assert(wwdisplay_parse(refresh, sizeof(refresh), &pdu));
    assert(pdu.type == WWDISPLAY_PDU_REFRESH_RATE && pdu.monitor == 2);
    assert(pdu.refresh_mhz == 191136);

    assert(wwdisplay_parse(timing, sizeof(timing), &pdu));
    assert(pdu.type == WWDISPLAY_PDU_PRESENT_TIMING && pdu.monitor == 1);
    assert(pdu.frames == 60 && pdu.slack_us == -1000);

    assert(wwdisplay_parse(unknown, sizeof(unknown), &pdu));
    assert(pdu.type == 99);

    assert(wwdisplay_parse(period, sizeof(period), &pdu));
    assert(pdu.type == WWDISPLAY_PDU_VBLANK_PERIOD && pdu.monitor == 1);
    assert(pdu.period_ns == 8333333);
    assert(!wwdisplay_parse(period, 7, &pdu));

    assert(wwdisplay_parse(cursor, sizeof(cursor), &pdu));
    assert(pdu.type == WWDISPLAY_PDU_CURSOR_CAPS && pdu.cursor_flags == WWDISPLAY_CURSOR_DRAWN);
    assert(!wwdisplay_parse(cursor, 7, &pdu));

    assert(!wwdisplay_parse(refresh, 3, &pdu));
    assert(!wwdisplay_parse(refresh, 7, &pdu));
    assert(!wwdisplay_parse(timing, 8, &pdu));
}

static void
test_wwdisplay_write(void)
{
    const uint8_t inhibit[] = { 3, 0, 0, 0, 3, 0, 0, 0 };
    const uint8_t target[] = { 5, 0, 1, 0, 7, 0, 0, 0, 0x00, 0x0a, 0, 0, 0xa0, 0x05, 0, 0,
                               'A', 'R', '2', '4', 0x78, 0x56, 0x34, 0x12, 0xff, 0xff, 0xff, 0xff };
    const uint8_t present[] = { 6, 0, 2, 0, 0x2a, 0, 0, 0, 1, 0, 0, 0, 0x01, 0x07, 0, 0,
                                0, 0, 0, 0, 64, 0, 0, 0, 0, 1, 0, 0, 0x80, 0, 0, 0,
                                0x40, 0, 0, 0, 9, 0, 0, 0, 2, 0, 0, 0 };
    const uint8_t host[] = { 13, 0, 1, 0, 0x2a, 0, 0, 0, 1, 0, 0, 0, 0x2c, 1, 0, 0,
                             0x40, 0x0b, 0, 0, 8, 7, 0, 0, 64, 0, 0, 0, 0, 1, 0, 0,
                             128, 0, 0, 0, 64, 0, 0, 0, 9, 0, 0, 0, 2, 0, 0, 0 };
    const uint8_t cursor_caps[] = { 10, 0, 0, 0, 1, 0, 0, 0 };
    const uint8_t position[] = { 11, 0, 1, 0, 0x2c, 1, 0, 0, 0xfe, 0xff, 0xff, 0xff,
                                 1, 0, 0, 0 };
    uint8_t buf[WWDISPLAY_MAX_PDU];

    assert(wwdisplay_inhibit(buf, 3) == sizeof(inhibit));
    assert(!memcmp(buf, inhibit, sizeof(inhibit)));
    assert(wwdisplay_vail_target(buf, 1, 7, 2560, 1440, 0x34325241, 0x12345678, -1) ==
           sizeof(target));
    assert(!memcmp(buf, target, sizeof(target)));
    assert(wwdisplay_vail_present(buf, 2, 0x10000002aull, 7 << 8 | 1, 64, 256, 128, 64, 9, 2) ==
           sizeof(present));
    assert(!memcmp(buf, present, sizeof(present)));
    assert(wwdisplay_host_present(buf, 1, 0x10000002aull, 300, 2880, 1800, 64, 256, 128, 64, 9,
                                  2) == sizeof(host));
    assert(!memcmp(buf, host, sizeof(host)));
    assert(wwdisplay_cursor_caps(buf, WWDISPLAY_CURSOR_DRAWN) == sizeof(cursor_caps));
    assert(!memcmp(buf, cursor_caps, sizeof(cursor_caps)));
    assert(wwdisplay_cursor_position(buf, 1, 300, -2, WWDISPLAY_CURSOR_FRAME_FOLLOWS) ==
           sizeof(position));
    assert(!memcmp(buf, position, sizeof(position)));
}

int
main(void)
{
    test_normalize();
    test_monitor_at();
    test_map_point();
    test_wwdisplay();
    test_wwdisplay_write();
    printf("test-layout: ok\n");
    return 0;
}
