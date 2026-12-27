/*
 * Weaselway::Display, the viewer's own channel (wwdisplay in weaselway's
 * FreeRDP): what RDP has no field for, about each monitor of the client's.
 * Every PDU is UINT16 type, UINT16 monitor, then the body, little endian.
 * The monitor is the index into the client's layout, which is the dxgdrm
 * output that shows it.
 *
 *   REFRESH_RATE    UINT32 refresh rate in millihertz
 *   PRESENT_TIMING  UINT32 frame count, INT32 slack in microseconds: how long
 *                   before the monitor's vblank the last frames were ready
 *   VAIL_CAPS       monitor 0, UINT32 WWDISPLAY_VAIL_* flags: the client can
 *                   make textures of its own for the frames and share them
 *                   with the VM (D3DKMTDuplicateHandle, see dxgdrm's
 *                   DXGDRM_CLAIM_HOST_RESOURCE)
 *   VAIL_ACK        UINT64 present id, UINT32 status: the client shows that
 *                   VAIL_PRESENT's texture now and reads the monitor's other
 *                   one no more, so it may be drawn to. A status other than
 *                   0: it could not, and wants gfxredir from now on.
 *   VAIL_BUFFER     UINT32 generation, UINT32 index, UINT64 token: texture
 *                   @index (0 or 1) of that VAIL_TARGET, shared with the VM as
 *                   @token. Token 0: it could not be made or shared.
 *   VBLANK_PERIOD   UINT32 nanoseconds from one vblank of the monitor to the
 *                   next, as the client measured it; 0 when it has no
 *                   measurement it trusts. Sent when that changes.
 *   CURSOR_CAPS     monitor 0, UINT32 WWDISPLAY_CURSOR_* flags:
 *                   WWDISPLAY_CURSOR_DRAWN, the client wants to draw the
 *                   cursor itself, where CURSOR_POSITION puts it
 *   HDR_INFO        UINT32 WWDISPLAY_HDR_* flags, UINT32 SDR white level,
 *                   peak and full-frame peak in nits, UINT32 minimum in
 *                   0.0001 nits, 8 x UINT16 red, green, blue and white x, y
 *                   in 0.00002: the Windows monitor the client's window is
 *                   on. WWDISPLAY_HDR_ON, Windows HDR is on there. Sent when
 *                   the channel opens and on every change.
 *
 * The PDUs the server sends:
 *
 *   INHIBIT         monitor 0, UINT32 WWDISPLAY_INHIBIT_* flags: what the
 *                   session asks Windows to hold off, sent on every change
 *   VAIL_TARGET     UINT32 generation, UINT32 width, UINT32 height, UINT32 DRM
 *                   fourcc, UINT32 LUID low part, INT32 LUID high part: make
 *                   two textures of that size and format on that adapter for
 *                   the monitor, and send them back with VAIL_BUFFER. They
 *                   replace those of every earlier generation.
 *   VAIL_PRESENT    UINT64 present id, UINT64 buffer id, INT32 x, y, width,
 *                   height, UINT32 colorspace, UINT32 EOTF: show the texture
 *                   (buffer id = generation << 8 | index), whose part x, y,
 *                   width, height changed. Colorspace and EOTF say how to
 *                   read its pixels, as dxgdrm's GET_FRAME has them (0 and 0
 *                   sRGB, 9 and 2 HDR10, 9 and 0 BT.2020 gamma 2.2). The ids
 *                   come from the sequence gfxredir's presents use, so the
 *                   client can tell which of the two is newer. There is one
 *                   in flight at a time per monitor.
 *   HOST_PRESENT    UINT64 present id, UINT32 id, UINT32 width, height, INT32
 *                   x, y, width, height, UINT32 colorspace, UINT32 EOTF: like
 *                   VAIL_PRESENT, for a texture of wulkan-host.exe that the
 *                   compositor drew into. The client opens it by its name,
 *                   "Local\wulkan-<id>"; an id is never used again while the
 *                   channel is open. Only for a client with the VAIL_CAPS flag
 *                   WWDISPLAY_VAIL_HOST.
 *   CURSOR_CAPS     monitor 0, UINT32 flags: the client's CURSOR_CAPS flags
 *                   the server takes, sent back in answer to them. Only then
 *                   does the client draw the cursor.
 *   CURSOR_POSITION INT32 x, y, UINT32 flags: the pointer, in the monitor's
 *                   pixels, hotspot included, on every move while the client
 *                   draws the cursor. The pointer image's hotspot goes there.
 *                   WWDISPLAY_CURSOR_FRAME_FOLLOWS: the same commit changed
 *                   the picture, and a frame for the monitor is on its way.
 */

#ifndef WEASELWAY_WWDISPLAY_H
#define WEASELWAY_WWDISPLAY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define WWDISPLAY_DVC_CHANNEL_NAME "Weaselway::Display"
#define WWDISPLAY_PDU_REFRESH_RATE 1
#define WWDISPLAY_PDU_PRESENT_TIMING 2
#define WWDISPLAY_PDU_INHIBIT 3
#define WWDISPLAY_PDU_VAIL_CAPS 4
#define WWDISPLAY_PDU_VAIL_TARGET 5
#define WWDISPLAY_PDU_VAIL_PRESENT 6
#define WWDISPLAY_PDU_VAIL_ACK 7
#define WWDISPLAY_PDU_VAIL_BUFFER 8
#define WWDISPLAY_PDU_VBLANK_PERIOD 9
#define WWDISPLAY_PDU_CURSOR_CAPS 10
#define WWDISPLAY_PDU_CURSOR_POSITION 11
#define WWDISPLAY_PDU_HDR_INFO 12
#define WWDISPLAY_PDU_HOST_PRESENT 13
#define WWDISPLAY_INHIBIT_SYSTEM 1  /* sleep */
#define WWDISPLAY_INHIBIT_DISPLAY 2 /* turning the display off */
#define WWDISPLAY_VAIL_ACTIVE 1
#define WWDISPLAY_VAIL_HOST 2 /* takes HOST_PRESENT */
#define WWDISPLAY_CURSOR_DRAWN 1         /* CURSOR_CAPS */
#define WWDISPLAY_CURSOR_FRAME_FOLLOWS 1 /* CURSOR_POSITION */
#define WWDISPLAY_HDR_ON 1               /* HDR_INFO */
#define WWDISPLAY_MAX_PDU 64

struct wwdisplay_pdu {
    unsigned type;
    unsigned monitor;
    uint32_t refresh_mhz;
    uint32_t frames;
    int32_t slack_us;
    /* VAIL_CAPS */
    uint32_t vail_flags;
    /* VAIL_ACK */
    uint64_t present_id;
    uint32_t status;
    /* VAIL_BUFFER */
    uint32_t generation;
    uint32_t index;
    uint64_t token;
    /* VBLANK_PERIOD */
    uint32_t period_ns;
    /* CURSOR_CAPS */
    uint32_t cursor_flags;
    /* HDR_INFO */
    uint32_t hdr_flags;
    uint32_t sdr_white;
    uint32_t max_luminance;
    uint32_t max_full_frame;
    uint32_t min_luminance;
    uint16_t primaries[8];
};

/* False for a PDU that is too short, or a known type of the wrong length. An
 * unknown type parses, with only @type and @monitor set: it is for a newer
 * client, and skipped. */
bool wwdisplay_parse(const uint8_t *data, size_t length, struct wwdisplay_pdu *pdu);

/* The PDUs the server sends, written to @buf: their length. */
size_t wwdisplay_inhibit(uint8_t buf[WWDISPLAY_MAX_PDU], uint32_t flags);
size_t wwdisplay_cursor_caps(uint8_t buf[WWDISPLAY_MAX_PDU], uint32_t flags);
size_t wwdisplay_cursor_position(uint8_t buf[WWDISPLAY_MAX_PDU], unsigned monitor, int32_t x,
                                 int32_t y, uint32_t flags);
size_t wwdisplay_vail_target(uint8_t buf[WWDISPLAY_MAX_PDU], unsigned monitor, uint32_t generation,
                             uint32_t width, uint32_t height, uint32_t format, uint32_t luid_low,
                             int32_t luid_high);
size_t wwdisplay_vail_present(uint8_t buf[WWDISPLAY_MAX_PDU], unsigned monitor,
                              uint64_t present_id, uint64_t buffer_id, int32_t x, int32_t y,
                              int32_t width, int32_t height, uint32_t colorspace, uint32_t eotf);
size_t wwdisplay_host_present(uint8_t buf[WWDISPLAY_MAX_PDU], unsigned monitor,
                              uint64_t present_id, uint32_t id, uint32_t texture_width,
                              uint32_t texture_height, int32_t x, int32_t y, int32_t width,
                              int32_t height, uint32_t colorspace, uint32_t eotf);

#endif
