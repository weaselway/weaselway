/*
 * What rdp.c, rdp-gfxredir.c and rdp-input.c share: the server's and the
 * peer's state, and the functions they call in each other.
 */

#ifndef WEASELWAY_RDP_PRIVATE_H
#define WEASELWAY_RDP_PRIVATE_H

#include "rdp.h"
#include "audio.h"
#include "clipboard.h"
#include "copy.h"
#include "input.h"
#include "screens-wayland.h"
#include "wwdisplay.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <gio/gio.h>
#include <glib/gstdio.h>

#include <linux/input-event-codes.h>
#include <linux/vm_sockets.h>


#include <freerdp/freerdp.h>
#include <freerdp/channels/channels.h>
#include <freerdp/channels/disp.h>
#include <freerdp/channels/drdynvc.h>
#include <freerdp/channels/wtsvc.h>
#include <freerdp/crypto/certificate.h>
#include <freerdp/crypto/privatekey.h>
#include <freerdp/input.h>
#include <freerdp/listener.h>
#include <freerdp/locale/keyboard.h>
#include <freerdp/peer.h>
#include <freerdp/server/disp.h>
#include <freerdp/server/gfxredir.h>
#include <freerdp/server/rdpei.h>
#include <freerdp/channels/rdpei.h>
#include <freerdp/update.h>
#include <freerdp/version.h>
#include <winpr/input.h>
#include <winpr/synch.h>
#include <winpr/wtsapi.h>

/* Output i is gfxredir window i, in pool i + 1. Pool and buffer ids are
 * 1-based. */
#define POOL_ID(output) ((UINT32)(output) + 1)
#define BUFFER_ID(output, i) (((uint64_t)(output) << 8) | (uint64_t)((i) + 1))

/* Three buffers: one the client is reading, one a readback is landing in, and
 * one free to start the next frame on. */
#define N_BUFFERS 3

/* A client with gfxredir confirms caps right after the channel opens. One
 * without it, or without the share to map, never answers. */
#define GFXREDIR_CAPS_TIMEOUT_MS 5000
#define DRDYNVC_TIMEOUT_MS 30000
#define DRDYNVC_POLL_MS 10

/* How long the screen gets to take the size the client asked for, before the
 * client is resized to the screen instead. */
#define SIZE_REQUEST_TIMEOUT_MS 3000

/*
 * One buffer in the pool. @stale is what it is missing relative to the most
 * recently written one: only the damaged part of a frame is read back, so a
 * buffer that sat out a frame has a hole where that frame's damage went. It is
 * filled from the up to date buffer before the next write, so every buffer is
 * whole -- the client's full refresh shows all of it.
 *
 * A bounding box rather than a region: it over-copies when the damage is in
 * two far corners, and is one struct.
 */
struct buffer {
    size_t offset;       /* inside the pool */
    bool in_flight;      /* presented, not acked yet: the client's to read */
    uint64_t present_id;
    bool is_stale;
    struct rdp_rect stale;
};

/* An output's buffers, in a gfxredir pool of their own. */
struct pool {
    bool created;
    int width, height, stride;
    uint32_t format; /* GFXREDIR_BUFFER_PIXEL_FORMAT_* or WW_GFXREDIR_FORMAT_* */
    struct buffer buffers[N_BUFFERS];
    int next_buffer;   /* round-robin cursor */
    int last_written;  /* the buffer that is up to date, -1 if none */
    int writing;       /* the buffer of the frame in progress, -1 if none */
    int n_presents_inflight;

    /* Under notes_lock. */
    uint64_t acked[N_BUFFERS];
    int n_acked;
    /* presentIds are never reused. When the pool is rebuilt this is the
     * highest one issued against the old pool, so a late ack cannot retire
     * the same-numbered buffer of the new one. */
    uint64_t present_id_floor;

    int shm_fd;
    void *shm_addr;
    size_t shm_size;
    /* A GUID in braces, the name of the section the client opens, and the
     * file on the share that is. */
    char *shm_name;
    char *shm_path;
};

/* FreeRDP allocates this inside the peer (ContextSize), so it has to begin
 * with the rdpContext. */
struct peer_context {
    rdpContext rdp_context;

    struct rdp_server *server;
    freerdp_peer *peer;
    HANDLE vcm;
    /* Held around WTSVirtualChannelManagerCheckFileDescriptorEx(), which is
     * what writes queued channel data to the socket. The playback thread
     * calls it too, so that sound does not wait for the main loop. Around the
     * whole drain: the queue is shared by all channels, and two threads
     * taking from it at once could send two chunks of one PDU out of order. */
    GMutex vcm_drain_lock;

    bool activated;
    /* Between our DesktopResize and the client's re-activation its surface
     * is the old size, and nothing may be presented. */
    bool resize_pending;
    /* The client has said that it shows nothing just now: its window is
     * minimised. Frames would be read back for nobody. */
    bool suppressed;
    /* gfxredir turned out to be unusable; the peer is dropped at the end of
     * the next dispatch. */
    bool failed;

    bool drdynvc_waiting;
    gint64 drdynvc_wait_start;

    GfxRedirServerContext *gfxredir;
    int gfxredir_activated;        /* atomic */
    gint64 gfxredir_caps_deadline; /* 0 for none */

    /* MS-RDPEDISP: the client says what size its windows have. */
    DispServerContext *disp;
    /* Weaselway::Display: and what refresh rate their monitors have. */
    HANDLE wwdisplay;
    /* The WWDISPLAY_INHIBIT_* flags the client holds. */
    uint32_t inhibit_sent;
    /* The client draws the cursor where CURSOR_POSITION puts it. */
    bool client_draws_cursor;
    /* VAIL: the client's session number while it takes VAIL frames, 0
     * otherwise; it failed once, and gets gfxredir from then on; per output
     * the present it has not acked, 0 for none, the generation of textures
     * last asked for, and the tokens of those that have come (bit i of
     * @vail_have for @vail_tokens[i]). @vail_host: it takes HOST_PRESENT. */
    uint64_t vail_session;
    bool vail_host;
    /* The frames sent to it were HOST_PRESENTs. */
    bool host_frames;
    bool vail_failed;
    uint64_t vail_inflight[RDP_MAX_OUTPUTS];
    uint32_t vail_generation[RDP_MAX_OUTPUTS];
    uint64_t vail_tokens[RDP_MAX_OUTPUTS][2];
    unsigned vail_have[RDP_MAX_OUTPUTS];

    /* rdpsnd and audin; see audio.h. */
    struct audio_out *audio_out;
    struct audio_in *audio_in;

    /* cliprdr; see clipboard.h. */
    struct clipboard *clipboard;

    /* MS-RDPEI: the fingers on the client's touchpad. */
    RdpeiServerContext *rdpei;
    /* When the last touch frame came, while fingers are down; 0 otherwise.
     * Under notes_lock. */
    gint64 touch_last;
    /* Touch frames counted since touch_rate_since, for the debug log of their
     * rate. Only the rdpei thread uses them. */
    gint64 touch_rate_since;
    unsigned touch_rate_frames;
    /* Relative motion or touch input moved the pointer last, not an absolute
     * position: the client is told where it went. Under notes_lock. */
    bool server_moves_pointer;

    /* The gfxredir, disp and rdpei callbacks run on the channels' own reader
     * threads. They only record what happened here, under this lock, and wake
     * the main loop. */
    GMutex notes_lock;
    bool disp_requested;
    struct monitor disp_monitors[RDP_MAX_OUTPUTS];
    int disp_count;
    bool gfxredir_present_requested;
    const char *gfxredir_caps_error;

    struct pool pools[RDP_MAX_OUTPUTS];
    /* One sequence for all pools. */
    uint64_t last_present_id;
};

/* A descriptor of FreeRDP's that the main loop watches for us. */
struct watch {
    int fd;
    gpointer tag;
    bool peer;
};

struct rdp_source {
    GSource source;
    struct rdp_server *server;
};

struct server_output {
    int screen_width, screen_height;
    bool full_requested;
    /* The refresh rate of the client's monitor; 0 until it says. */
    uint32_t refresh_mhz;
    /* The last PRESENT_TIMING, until it is taken. */
    bool present_timing_pending;
    uint32_t present_timing_frames;
    int32_t present_timing_slack_us;
    /* The last VBLANK_PERIOD, until it is taken. */
    bool vblank_period_pending;
    uint32_t vblank_period_ns;
    /* The last HDR_INFO; all 0, HDR off, until the client sends one. */
    struct hdr_info hdr;
    /* Bumped whenever the pool goes away, which ends any frame begun on it. */
    uint64_t generation;
};

struct rdp_server {
    struct rdp_config config;

    freerdp_listener *listener;
    /* The vsock until the listener has taken it, -1 after that. */
    int owned_listen_fd;

    /* One client at a time. */
    struct peer_context *peer;

    /* Our place in the main loop: FreeRDP's descriptors, the deadlines
     * below, and @woken, which the channels' threads set to get it out of
     * poll(). */
    GMainContext *context;
    GSource *source;
    GArray *watches;
    gint64 deadline; /* -1 for none */
    int woken;       /* atomic */

    struct server_output outputs[RDP_MAX_OUTPUTS];

    /* The pointer's image, bottom-up as the wire wants it; NULL for a hidden
     * pointer. Nothing is sent before the first rdp_server_set_pointer(). */
    bool pointer_set;
    uint8_t *pointer;
    int pointer_width, pointer_height;
    int pointer_hot_x, pointer_hot_y;
    /* Where it is on the client's desktop, as last reported, and on which
     * output (-1 before the first report) at which pixel of it. */
    int pointer_x, pointer_y;
    int pointer_output, pointer_local_x, pointer_local_y;

    /* The monitors the client asked for, normalized, and until when the
     * screens may take to get there. */
    struct monitor wanted[RDP_MAX_OUTPUTS];
    int n_wanted;
    gint64 wanted_deadline;
    bool layout_request_pending;

    /* WWDISPLAY_INHIBIT_* flags, for the client to hold. */
    uint32_t inhibit;
    /* The last VAIL session number handed out. */
    uint64_t vail_sessions;
};

#define MS(ms) ((gint64)(ms) * G_TIME_SPAN_MILLISECOND)

/* rdp.c */
void wake(struct rdp_server *server);
void request_full(struct rdp_server *server);
void peer_fail(struct peer_context *peer_ctx, const char *reason);
void flush_channels(struct peer_context *peer_ctx);
void current_screens(struct rdp_server *server, struct monitor *screens);
bool compositor_screens(struct rdp_server *server, struct monitor *screens);

/* rdp-gfxredir.c: the frames through gfxredir's shared memory. */
void setup_gfxredir(struct peer_context *peer_ctx);
void gfxredir_dispatch(struct peer_context *peer_ctx);
void destroy_pools(struct peer_context *peer_ctx, int from);

/* rdp-input.c: the client's mouse, keyboard and touch, and the pointer it
 * shows. */
void setup_input(rdpInput *input);
void setup_rdpei(struct peer_context *peer_ctx);
gint64 touch_deadline(struct peer_context *peer_ctx);
void peer_send_pointer(struct peer_context *peer_ctx);

/* rdp.c: CURSOR_POSITION with the last reported position, to a client that
 * draws the cursor. */
void peer_send_cursor_position(struct peer_context *peer_ctx, bool frame_follows);

#endif
