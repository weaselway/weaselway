/*
 * weaselwayd's RDP side: a FreeRDP 3 server on a vsock that hands the
 * Windows client the screens, and puts the client's mouse and keyboard on the
 * uinput devices. Frames go into textures of the client's (VAIL, below) while
 * it can take them, and through gfxredir shared memory otherwise.
 *
 * Every monitor of the client's is an output: output i shows monitor i of the
 * client's layout, in a gfxredir window of its own, with a pool or two
 * textures for its frames.
 *
 * Ported from mutter's src/backends/rdp/meta-rdp-server.c. The server is a
 * source of the main context it was created under, and everything here runs
 * on that context's thread, except the channels' own reader threads, which
 * only leave notes for it.
 */

#ifndef WEASELWAY_RDP_H
#define WEASELWAY_RDP_H

#include <stdbool.h>
#include <stdint.h>

#include <glib.h>

#include "edid.h"
#include "layout.h"

#define RDP_MAX_OUTPUTS LAYOUT_MAX_MONITORS

struct input;
struct rdp_server;
struct selection;
struct wayland_screens;

struct rdp_config {
    /* The vsock port to listen on. */
    int vsock_port;
    /* For debugging without a vsock: listen on 127.0.0.1:tcp_port instead.
     * There is no authentication on either. */
    int tcp_port;
    /* The virtio-fs/DAX share the client maps the frames from. */
    const char *shm_dir;
    /* Where the client's input goes; NULL for none. */
    struct input *input;
    /* The session's clipboard, which the client's is kept in step with; NULL
     * for none. */
    struct selection *selection;
    /* Where the compositor put the outputs, which the pointer is mapped onto;
     * NULL, or while it has not said, the client's layout is used. */
    struct wayland_screens *screens;
    bool verbose;
    /* Called whenever the server has dispatched: the client's state, the
     * size it wants, or whether it wants the whole screen may be another. */
    void (*changed)(void *data);
    void *changed_data;
};

struct rdp_rect {
    int x, y, width, height;
};

/* Grow @into to the bounding box of itself and @rect. */
void rdp_rect_union(struct rdp_rect *into, const struct rdp_rect *rect);

/* A buffer in an output's pool that a frame is being written to. */
struct rdp_frame {
    uint64_t generation;
    int output;
    int index;
};

enum rdp_state {
    /* Nobody to present to: no client, one whose window is minimised, or one
     * with fewer monitors than the output's number. Damage need not be kept;
     * whoever looks next asks for the whole screen. */
    RDP_NO_CLIENT,
    /* A client is there but not ready for frames yet: still connecting, or
     * being resized. Damage has to be kept. */
    RDP_CONNECTING,
    /* The client cannot take a frame right now: it holds every buffer, or one
     * is being written. Damage has to be kept, and the compositor should
     * wait. */
    RDP_BUSY,
    RDP_READY,
};

/* Starts listening, on the thread-default main context. */
struct rdp_server *rdp_server_new(const struct rdp_config *config, GError **error);
void rdp_server_free(struct rdp_server *server);

/* The size of the screen @output is presenting; 0x0 while there is none. */
void rdp_server_set_screen_size(struct rdp_server *server, int output, int width, int height);

/* True, once, when the client wants other screens: the monitors it connected
 * with, or the ones its windows were resized to. @monitors[i] is what output
 * i should be, positioned so the layout starts at 0,0. The screens are given
 * a few seconds to follow; a client whose desktop still differs from them
 * after that is resized to them instead. Also true when only the refresh rate
 * of a monitor changed; a monitor's refresh_mhz is 0 until the client has
 * said. */
bool rdp_server_take_layout_request(struct rdp_server *server,
                                    struct monitor monitors[RDP_MAX_OUTPUTS], int *count);

/* True, once, when the client has said where the last @frames frames of
 * @output were ready relative to its monitor's vblank: @slack_us before it,
 * the 10th percentile. */
bool rdp_server_take_present_timing(struct rdp_server *server, int output, uint32_t *frames,
                                    int32_t *slack_us);

/* True, once, when the client has measured @output's monitor's vblank period
 * anew: @period_ns, or 0 when it has no measurement it trusts. */
bool rdp_server_take_vblank_period(struct rdp_server *server, int output, uint32_t *period_ns);

/* What Windows reports for the monitor of @output; false and all 0 while
 * HDR is off there or the client has not said. A layout request follows
 * when HDR turns on or off, or the colours change. */
bool rdp_server_hdr_info(struct rdp_server *server, int output, struct hdr_info *info);

/* The size the connected client wants @output's screen to have; false while
 * there is no client yet, or it has no such monitor. For a screen the
 * compositor does not give a size to. */
bool rdp_server_client_size(struct rdp_server *server, int output, int *width, int *height);

enum rdp_state rdp_server_state(struct rdp_server *server, int output);

/* True, once, when the client needs the whole of @output's screen rather than
 * the damage: it has just connected, come back from a resize, or shows its
 * windows again. */
bool rdp_server_take_full_request(struct rdp_server *server, int output);

/* What the session asks Windows to hold off, WWDISPLAY_INHIBIT_* flags. The
 * client gets them when it connects and on every change, and holds them for
 * as long as it is connected. */
void rdp_server_set_inhibit(struct rdp_server *server, uint32_t flags);

/*
 * What the client's mouse pointer looks like: @width x @height pixels, B G R A
 * premultiplied, top row first, @stride bytes a row, with the hotspot inside.
 * NULL @pixels hides it. The client draws it at its own mouse position, so
 * moves need nothing from here. One for all outputs. Kept for a client that
 * connects later. @pq: the pixels are PQ with BT.2020 primaries, from an
 * output in HDR mode; Windows takes sRGB, so they are converted.
 */
void rdp_server_set_pointer(struct rdp_server *server, const uint8_t *pixels, int stride, bool pq,
                            int width, int height, int hot_x, int hot_y);

/*
 * Where the pointer is: @x, @y on output @output. Passed on to the client
 * while relative motion or touch input moves the pointer, rather than the
 * client's absolute positions; a client that grabbed the mouse holds its cursor
 * there. A client that draws the cursor itself gets every move, with
 * @frame_follows set when the same commit changed the output's picture.
 */
void rdp_server_set_pointer_position(struct rdp_server *server, int output, int x, int y,
                                     bool frame_follows);

/*
 * Writing a frame, in three steps so that the pixels can arrive later:
 *
 *   begin   picks a buffer the client is not reading and brings it up to date
 *           everywhere except @rect. Only in state RDP_READY; until the frame
 *           is ended or cancelled the state is RDP_BUSY.
 *           @colorspace and @eotf are the frame's colour tag, as dxgdrm's
 *           GET_FRAME has it; see rdp_frame_10bit.
 *   pixels  the buffer, @stride bytes a row, B G R X, or R10G10B10X2 for a
 *           10-bit tag (red in the low bits). NULL if the pool went
 *           away in the meantime (the client left or the screen was resized);
 *           the frame is then over. Valid until the main loop runs again.
 *   end     tells the client to show @rect of it.
 */
bool rdp_server_begin_frame(struct rdp_server *server, int output, const struct rdp_rect *rect,
                            uint32_t colorspace, uint32_t eotf, struct rdp_frame *frame);

/* Frames with this colour tag go to gfxredir with 10 bits per channel: PQ
 * (EOTF 2) or BT.2020 (colorspace 9). Other tags go as 8-bit sRGB. */
static inline bool
rdp_frame_10bit(uint32_t colorspace, uint32_t eotf)
{
    return eotf == 2 || colorspace == 9;
}
uint8_t *rdp_server_frame_pixels(struct rdp_server *server, const struct rdp_frame *frame,
                                 size_t *stride);
void rdp_server_end_frame(struct rdp_server *server, const struct rdp_frame *frame,
                          const struct rdp_rect *rect);
void rdp_server_cancel_frame(struct rdp_server *server, const struct rdp_frame *frame);

/*
 * Frames through textures of the client's instead (the VAIL_* PDUs in
 * wwdisplay.h), while it can make them. Per output it makes two, shares them
 * with the VM and draws straight from them; the frame's damage is copied into
 * the one it does not show, and that one presented.
 *
 * session        non-zero while the client can take frames this way, and
 *                another number for every client: textures made for an
 *                earlier one are gone.
 * target         asks for the output's two textures, as generation
 *                @generation; they replace every earlier one.
 * take_buffers   the tokens of both textures (DXGDRM_CLAIM_HOST_RESOURCE),
 *                once both have come for the last generation asked for.
 * present        in state RDP_READY only, like begin_frame. Until the client
 *                acks, the state is RDP_BUSY: the texture it showed before
 *                must not be drawn to yet.
 * fail           it did not work out; gfxredir for the rest of this client,
 *                from a whole screen.
 */
uint64_t rdp_server_vail_session(struct rdp_server *server);
void rdp_server_vail_target(struct rdp_server *server, int output, uint32_t generation, int width,
                            int height, uint32_t format, uint32_t luid_low, int32_t luid_high);
bool rdp_server_vail_take_buffers(struct rdp_server *server, int output, uint32_t generation,
                                  uint64_t tokens[2]);
bool rdp_server_vail_present(struct rdp_server *server, int output, uint64_t buffer_id,
                             const struct rdp_rect *rect, uint32_t colorspace, uint32_t eotf);
void rdp_server_vail_fail(struct rdp_server *server, const char *reason);

/*
 * wulkan's textures, which the client opens itself (HOST_PRESENT in
 * wwdisplay.h). There is nothing to fall back to.
 *
 * takes_host     whether the client can.
 * present        like rdp_server_vail_present(): until the client acks, the
 *                state is RDP_BUSY, and it may still read the texture before.
 */
bool rdp_server_takes_host(struct rdp_server *server);
bool rdp_server_host_present(struct rdp_server *server, int output, uint32_t id, int width,
                             int height, const struct rdp_rect *rect, uint32_t colorspace,
                             uint32_t eotf);

#endif
