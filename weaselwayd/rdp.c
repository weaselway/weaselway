/*
 * See rdp.h. Ported from mutter's src/backends/rdp/meta-rdp-server.c; the
 * comments there say more about why the FreeRDP calls are in the order they
 * are in.
 *
 * Not ported yet: the client's scale factor, and the error frame -- a client
 * that cannot do gfxredir is disconnected, with the reason in the log.
 */

#define G_LOG_DOMAIN "rdp"

#include "rdp-private.h"

/* An upper bound on the number of FreeRDP event handles, listener or peer. */
#define MAX_FREERDP_FDS 32

/* For the channels' threads: have the main loop dispatch us. */
void
wake(struct rdp_server *server)
{
    g_atomic_int_set(&server->woken, 1);
    g_main_context_wakeup(server->context);
}

/* Every output owes the client its whole screen. */
void
request_full(struct rdp_server *server)
{
    for (int i = 0; i < RDP_MAX_OUTPUTS; i++)
        server->outputs[i].full_requested = true;
}

void
peer_fail(struct peer_context *peer_ctx, const char *reason)
{
    if (peer_ctx->failed)
        return;

    g_warning("no shared-memory graphics for this client, dropping it: %s", reason);
    peer_ctx->failed = true;
    /* Not every caller is in the dispatch that drops it. */
    wake(peer_ctx->server);
}

/*
 * Write queued channel data to the socket now, rather than when poll() next
 * notices the channel manager's event.
 *
 * Also called on the playback thread (audio.c). What is below
 * CheckFileDescriptorEx() can be reached from another thread: the message
 * queue has its own lock, every PDU gets a stream of its own, and the
 * transport serialises writes. Legacy RDP encryption, with its RC4 state and
 * sequence counter, would not be safe, but the connection is not encrypted
 * at all (see peer_init).
 * Opening drdynvc is the main loop's business, hence autoOpen FALSE.
 */
void
flush_channels(struct peer_context *peer_ctx)
{
    if (!peer_ctx->vcm)
        return;

    g_mutex_lock(&peer_ctx->vcm_drain_lock);
    (void)WTSVirtualChannelManagerCheckFileDescriptorEx(peer_ctx->vcm, FALSE);
    g_mutex_unlock(&peer_ctx->vcm_drain_lock);
}

static void
audio_flush(void *data)
{
    flush_channels(data);
}

/* ------------------------------------------------------------------ */
/* The client's monitors                                              */
/* ------------------------------------------------------------------ */

/* MS-RDPBCGR and MS-RDPEDISP both say to ignore a physical size outside
 * 10..10000 mm. */
static uint32_t
physical_mm(uint32_t mm)
{
    return mm >= 10 && mm <= 10000 ? mm : 0;
}

static void
request_layout(struct peer_context *peer_ctx, const struct monitor *monitors, int count)
{
    struct rdp_server *server = peer_ctx->server;
    struct monitor wanted[RDP_MAX_OUTPUTS];

    if (count <= 0 || count > RDP_MAX_OUTPUTS)
        return;
    memcpy(wanted, monitors, sizeof(*monitors) * (size_t)count);
    if (!layout_normalize(wanted, count)) {
        g_warning("ignoring a layout of %d monitors with an empty one", count);
        return;
    }

    for (int i = 0; i < count; i++)
        g_message("the client wants monitor %d at %dx%d+%d+%d", i, wanted[i].width,
                  wanted[i].height, wanted[i].x, wanted[i].y);

    /* The outputs past the last monitor show nothing any more. */
    destroy_pools(peer_ctx, count);
    memcpy(server->wanted, wanted, sizeof(wanted));
    server->n_wanted = count;
    server->wanted_deadline = g_get_monotonic_time() + MS(SIZE_REQUEST_TIMEOUT_MS);
    server->layout_request_pending = true;
}

/* Channel thread. */
static UINT
disp_monitor_layout(DispServerContext *context, const DISPLAY_CONTROL_MONITOR_LAYOUT_PDU *pdu)
{
    struct peer_context *peer_ctx = context->custom;
    int count = (int)MIN(pdu->NumMonitors, (UINT32)RDP_MAX_OUTPUTS);

    if (count == 0)
        return CHANNEL_RC_OK;

    g_mutex_lock(&peer_ctx->notes_lock);
    peer_ctx->disp_requested = true;
    peer_ctx->disp_count = count;
    for (int i = 0; i < count; i++) {
        const DISPLAY_CONTROL_MONITOR_LAYOUT *m = &pdu->Monitors[i];

        peer_ctx->disp_monitors[i] = (struct monitor){
            .x = m->Left,
            .y = m->Top,
            .width = (int)m->Width,
            .height = (int)m->Height,
            .width_mm = physical_mm(m->PhysicalWidth),
            .height_mm = physical_mm(m->PhysicalHeight),
        };
    }
    g_mutex_unlock(&peer_ctx->notes_lock);
    wake(peer_ctx->server);
    return CHANNEL_RC_OK;
}

/* The main-loop half. */
static void
disp_dispatch(struct peer_context *peer_ctx)
{
    struct monitor monitors[RDP_MAX_OUTPUTS];
    bool requested;
    int count;

    g_mutex_lock(&peer_ctx->notes_lock);
    requested = peer_ctx->disp_requested;
    peer_ctx->disp_requested = false;
    count = peer_ctx->disp_count;
    memcpy(monitors, peer_ctx->disp_monitors, sizeof(monitors));
    g_mutex_unlock(&peer_ctx->notes_lock);

    /* No DesktopResize from here: that goes out once the screens have the new
     * sizes, see peer_sync_desktop_size(). */
    if (requested)
        request_layout(peer_ctx, monitors, count);
}

/* The monitors the client connected with. A client with one monitor sends
 * none, and its desktop is that monitor. */
static void
request_connect_layout(struct peer_context *peer_ctx)
{
    rdpSettings *settings = peer_ctx->peer->context->settings;
    UINT32 n = freerdp_settings_get_uint32(settings, FreeRDP_MonitorCount);
    bool attributes = freerdp_settings_get_bool(settings, FreeRDP_HasMonitorAttributes);
    struct monitor monitors[RDP_MAX_OUTPUTS] = { 0 };
    int count = (int)MIN(n, (UINT32)RDP_MAX_OUTPUTS);

    for (int i = 0; i < count; i++) {
        const rdpMonitor *m =
            freerdp_settings_get_pointer_array(settings, FreeRDP_MonitorDefArray, (size_t)i);

        if (!m) {
            count = 0;
            break;
        }
        monitors[i] = (struct monitor){ .x = m->x, .y = m->y, .width = m->width, .height = m->height };
        if (attributes) {
            monitors[i].width_mm = physical_mm(m->attributes.physicalWidth);
            monitors[i].height_mm = physical_mm(m->attributes.physicalHeight);
        }
    }
    if (count == 0) {
        monitors[0].width = (int)freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth);
        monitors[0].height = (int)freerdp_settings_get_uint32(settings, FreeRDP_DesktopHeight);
        count = 1;
    }
    request_layout(peer_ctx, monitors, count);
}

/* ------------------------------------------------------------------ */
/* The client's refresh rates                                         */
/* ------------------------------------------------------------------ */

/* Weaselway::Display, see wwdisplay.h. A client without the channel refuses
 * it, and the screens keep dxgdrm's default rate. */
static void
setup_wwdisplay(struct peer_context *peer_ctx)
{
    DWORD *session_id = NULL;
    DWORD bytes = 0;

    if (!WTSQuerySessionInformationA(peer_ctx->vcm, WTS_CURRENT_SESSION, WTSSessionId,
                                     (LPSTR *)&session_id, &bytes) ||
        !session_id)
        return;
    peer_ctx->wwdisplay =
        WTSVirtualChannelOpenEx(*session_id, WWDISPLAY_DVC_CHANNEL_NAME, WTS_CHANNEL_OPTION_DYNAMIC);
    WTSFreeMemory(session_id);
}

/* Once the client has opened the channel, and after every change. A client
 * that refused it gets nothing. */
static void
wwdisplay_send_inhibit(struct peer_context *peer_ctx)
{
    uint32_t flags = peer_ctx->server->inhibit;
    uint8_t pdu[WWDISPLAY_MAX_PDU];
    size_t length = wwdisplay_inhibit(pdu, flags);
    BOOL *ready = NULL;
    DWORD bytes = 0;
    bool open;

    if (flags == peer_ctx->inhibit_sent ||
        !WTSVirtualChannelQuery(peer_ctx->wwdisplay, WTSVirtualChannelReady, (void **)&ready,
                                &bytes))
        return;
    open = ready && *ready;
    WTSFreeMemory(ready);
    if (!open)
        return;

    if (!WTSVirtualChannelWrite(peer_ctx->wwdisplay, (PCHAR)pdu, (ULONG)length, NULL)) {
        g_warning("Weaselway::Display: cannot send the inhibit flags");
        return;
    }
    peer_ctx->inhibit_sent = flags;
    flush_channels(peer_ctx);
}

/* The PDUs arrive whole, on the main loop, when the channel manager is
 * pumped; this takes whatever came. */
static void
wwdisplay_dispatch(struct peer_context *peer_ctx)
{
    struct rdp_server *server = peer_ctx->server;
    uint8_t data[WWDISPLAY_MAX_PDU];
    ULONG length;

    if (!peer_ctx->wwdisplay)
        return;

    wwdisplay_send_inhibit(peer_ctx);

    while (WTSVirtualChannelRead(peer_ctx->wwdisplay, 0, NULL, 0, &length)) {
        struct wwdisplay_pdu pdu;
        struct server_output *out;
        ULONG got = 0;

        if (length > sizeof(data)) {
            g_warning("Weaselway::Display: dropping a %lu byte PDU", (unsigned long)length);
            while (length > 0 &&
                   WTSVirtualChannelRead(peer_ctx->wwdisplay, 0, (PCHAR)data, sizeof(data), &got) &&
                   got > 0)
                length -= MIN(length, got);
            continue;
        }
        if (!WTSVirtualChannelRead(peer_ctx->wwdisplay, 0, (PCHAR)data, sizeof(data), &got))
            break;

        if (!wwdisplay_parse(data, got, &pdu)) {
            g_warning("Weaselway::Display: dropping a malformed %lu byte PDU", (unsigned long)got);
            continue;
        }
        if (pdu.monitor >= RDP_MAX_OUTPUTS)
            continue;
        out = &server->outputs[pdu.monitor];

        if (pdu.type == WWDISPLAY_PDU_PRESENT_TIMING) {
            out->present_timing_frames = pdu.frames;
            out->present_timing_slack_us = pdu.slack_us;
            out->present_timing_pending = true;
            continue;
        }
        if (pdu.type == WWDISPLAY_PDU_VBLANK_PERIOD) {
            out->vblank_period_ns = pdu.period_ns;
            out->vblank_period_pending = true;
            continue;
        }
        if (pdu.type == WWDISPLAY_PDU_VAIL_CAPS) {
            if (!(pdu.vail_flags & WWDISPLAY_VAIL_ACTIVE) || peer_ctx->vail_failed) {
                if (peer_ctx->vail_session)
                    rdp_server_vail_fail(server, "the client turned VAIL off");
                continue;
            }
            if (!peer_ctx->vail_session) {
                peer_ctx->vail_session = ++server->vail_sessions;
                peer_ctx->vail_host = pdu.vail_flags & WWDISPLAY_VAIL_HOST;
                g_message("VAIL: the client takes the compositor's buffers");
                request_full(server);
            }
            continue;
        }
        if (pdu.type == WWDISPLAY_PDU_VAIL_ACK) {
            if (pdu.status && peer_ctx->host_frames) {
                /* The compositor may have freed it, and the next is fine. */
                g_warning("output %u: the client could not show a texture of wulkan-host.exe",
                          pdu.monitor);
                peer_ctx->vail_inflight[pdu.monitor] = 0;
            } else if (pdu.status) {
                g_autofree char *reason =
                    g_strdup_printf("the client could not show a buffer (status %u)", pdu.status);

                rdp_server_vail_fail(server, reason);
            } else if (pdu.present_id >= peer_ctx->vail_inflight[pdu.monitor]) {
                peer_ctx->vail_inflight[pdu.monitor] = 0;
            }
            continue;
        }
        if (pdu.type == WWDISPLAY_PDU_VAIL_BUFFER) {
            if (!peer_ctx->vail_session || pdu.index > 1 ||
                pdu.generation != peer_ctx->vail_generation[pdu.monitor])
                continue;
            if (!pdu.token) {
                rdp_server_vail_fail(server, "the client could not make a texture");
                continue;
            }
            peer_ctx->vail_tokens[pdu.monitor][pdu.index] = pdu.token;
            peer_ctx->vail_have[pdu.monitor] |= 1u << pdu.index;
            /* A frame now claims them: dxgdrm drops them after 10 s, and an
             * idle screen would wait longer. */
            if (peer_ctx->vail_have[pdu.monitor] == 3)
                out->full_requested = true;
            continue;
        }
        if (pdu.type == WWDISPLAY_PDU_CURSOR_CAPS) {
            uint8_t reply[WWDISPLAY_MAX_PDU];
            uint32_t taken = pdu.cursor_flags & WWDISPLAY_CURSOR_DRAWN;
            size_t reply_length = wwdisplay_cursor_caps(reply, taken);

            if (!WTSVirtualChannelWrite(peer_ctx->wwdisplay, (PCHAR)reply, (ULONG)reply_length,
                                        NULL)) {
                g_warning("Weaselway::Display: cannot answer the cursor caps");
                continue;
            }
            flush_channels(peer_ctx);
            if (taken && !peer_ctx->client_draws_cursor)
                g_message("the client draws the cursor");
            peer_ctx->client_draws_cursor = taken;
            /* It has nowhere to draw the cursor until the next move. */
            peer_send_cursor_position(peer_ctx, false);
            continue;
        }
        if (pdu.type == WWDISPLAY_PDU_HDR_INFO) {
            struct hdr_info hdr = { 0 };

            if (pdu.hdr_flags & WWDISPLAY_HDR_ON) {
                hdr = (struct hdr_info){
                    .flags = pdu.hdr_flags,
                    .sdr_white = pdu.sdr_white,
                    .max_luminance = pdu.max_luminance,
                    .max_full_frame = pdu.max_full_frame,
                    .min_luminance = pdu.min_luminance,
                };
                memcpy(hdr.primaries, pdu.primaries, sizeof(hdr.primaries));
            }
            /* A new EDID when its bytes change: HDR on or off, another
             * monitor's colours, or a laptop's peak after a brightness
             * change, which Windows reports relative to SDR white. */
            uint8_t old_edid[EDID_MAX_SIZE], new_edid[EDID_MAX_SIZE];
            size_t old_size = edid_build(old_edid, 0, out->hdr.flags ? &out->hdr : NULL);
            size_t new_size = edid_build(new_edid, 0, hdr.flags ? &hdr : NULL);

            if (old_size != new_size || memcmp(old_edid, new_edid, new_size)) {
                if (hdr.flags)
                    g_message("the client's monitor %u: HDR on, peak %u nits", pdu.monitor,
                              hdr.max_luminance);
                else
                    g_message("the client's monitor %u: HDR off", pdu.monitor);
                server->layout_request_pending = true;
            }
            out->hdr = hdr;
            continue;
        }
        /* Unknown types are for a newer client. */
        if (pdu.type != WWDISPLAY_PDU_REFRESH_RATE)
            continue;
        /* dxgdrm's range. */
        if (pdu.refresh_mhz < 1000 || pdu.refresh_mhz > 1000000) {
            g_warning("Weaselway::Display: ignoring a refresh rate of %u mHz", pdu.refresh_mhz);
            continue;
        }
        if (pdu.refresh_mhz == out->refresh_mhz)
            continue;

        g_message("the client's monitor %u runs at %u.%03u Hz", pdu.monitor,
                  pdu.refresh_mhz / 1000, pdu.refresh_mhz % 1000);
        out->refresh_mhz = pdu.refresh_mhz;
        server->layout_request_pending = true;
    }
}

/* Without the channel the size is whatever the client connected with. */
static void
setup_disp(struct peer_context *peer_ctx)
{
    DispServerContext *disp = disp_server_context_new(peer_ctx->vcm);

    if (!disp)
        return;

    disp->custom = peer_ctx;
    disp->MaxNumMonitors = RDP_MAX_OUTPUTS;
    disp->MaxMonitorAreaFactorA = DISPLAY_CONTROL_MAX_MONITOR_WIDTH;
    disp->MaxMonitorAreaFactorB = DISPLAY_CONTROL_MAX_MONITOR_HEIGHT;
    disp->DispMonitorLayout = disp_monitor_layout;

    if (disp->Open(disp) != CHANNEL_RC_OK) {
        disp_server_context_free(disp);
        return;
    }
    if (disp->DisplayControlCaps(disp) != CHANNEL_RC_OK) {
        disp->Close(disp);
        disp_server_context_free(disp);
        return;
    }
    peer_ctx->disp = disp;
}

/* ------------------------------------------------------------------ */
/* Where the screens are, for the pointer (rdp-input.c)               */
/* ------------------------------------------------------------------ */

/* Where the screens are: screen i at monitor i's position, with its own size,
 * or the monitor's while it has none. */
void
current_screens(struct rdp_server *server, struct monitor *screens)
{
    for (int i = 0; i < server->n_wanted; i++) {
        const struct server_output *out = &server->outputs[i];

        screens[i] = server->wanted[i];
        if (out->screen_width > 0 && out->screen_height > 0) {
            screens[i].width = out->screen_width;
            screens[i].height = out->screen_height;
        }
    }
}

/* Where the compositor put the screens, in its logical layout, which is what
 * it maps the uinput pointer onto. False until it has said for all of them. */
bool
compositor_screens(struct rdp_server *server, struct monitor *screens)
{
    if (!server->config.screens)
        return false;
    for (int i = 0; i < server->n_wanted; i++) {
        if (!wayland_screens_get(server->config.screens, i, &screens[i]))
            return false;
    }
    return layout_normalize(screens, server->n_wanted);
}

/* ------------------------------------------------------------------ */
/* The peer                                                           */
/* ------------------------------------------------------------------ */

/* Suppress Output: the client's window was minimised, or is back. What
 * changed on the screen in between was not sent, so all of it is owed. */
static BOOL
on_suppress_output(rdpContext *context, BYTE allow, const RECTANGLE_16 *area)
{
    struct peer_context *peer_ctx = (struct peer_context *)context;

    if (peer_ctx->suppressed == !allow)
        return TRUE;

    g_debug("the client %s", allow ? "shows the screen again" : "stopped showing the screen");
    peer_ctx->suppressed = !allow;
    if (allow)
        request_full(peer_ctx->server);
    return TRUE;
}

static void
peer_destroy(struct peer_context *peer_ctx)
{
    struct rdp_server *server = peer_ctx->server;
    freerdp_peer *client = peer_ctx->peer;

    g_message("client disconnected");

    if (server->peer == peer_ctx) {
        server->peer = NULL;
        /* The next client may not measure it, and may be on other
         * monitors. */
        for (int i = 0; i < RDP_MAX_OUTPUTS; i++) {
            server->outputs[i].vblank_period_ns = 0;
            server->outputs[i].vblank_period_pending = true;
            if (server->outputs[i].hdr.flags)
                server->layout_request_pending = true;
            server->outputs[i].hdr = (struct hdr_info){ 0 };
        }
    }
    if (server->config.input)
        input_release_all(server->config.input);

    client->Disconnect(client);
    freerdp_peer_context_free(client);
    freerdp_peer_free(client);
}

static BOOL
peer_finish_activation(freerdp_peer *client)
{
    struct peer_context *peer_ctx = (struct peer_context *)client->context;

    if (peer_ctx->activated) {
        /* The client came back after our DesktopResize. Its surface was
         * recreated at the new size and holds nothing. */
        if (peer_ctx->resize_pending) {
            peer_ctx->resize_pending = false;
            request_full(peer_ctx->server);
            g_message("client re-activated at %ux%u",
                    freerdp_settings_get_uint32(client->context->settings, FreeRDP_DesktopWidth),
                    freerdp_settings_get_uint32(client->context->settings, FreeRDP_DesktopHeight));
        }
        peer_send_pointer(peer_ctx);
        return TRUE;
    }

    peer_ctx->activated = true;
    g_message("client activated");

    /* The client has no pointer shape until we send one. */
    peer_send_pointer(peer_ctx);

    /* The client dictates the layout: the screens are asked to take the one
     * it connected with. */
    request_connect_layout(peer_ctx);

    /* Before gfxredir, as Weston does. The first frame goes out once the
     * client has confirmed gfxredir caps. */
    setup_disp(peer_ctx);
    setup_wwdisplay(peer_ctx);
    /* Without sound if either fails. */
    peer_ctx->audio_out = audio_out_new(peer_ctx->vcm, audio_flush, peer_ctx,
                                        peer_ctx->server->config.verbose);
    peer_ctx->audio_in = audio_in_new(peer_ctx->vcm);
    /* Without a clipboard if the client did not ask for the channel. */
    peer_ctx->clipboard = clipboard_new(peer_ctx->vcm, client->context,
                                        peer_ctx->server->config.selection);
    setup_rdpei(peer_ctx);
    setup_gfxredir(peer_ctx);
    return TRUE;
}

/* While a peer waits for drdynvc to reach READY, pump it every
 * DRDYNVC_POLL_MS. Returns false if the peer has to go. */
static bool
peer_drdynvc_wait(struct peer_context *peer_ctx)
{
    freerdp_peer *client = peer_ctx->peer;
    BOOL alive;

    if (WTSVirtualChannelManagerGetDrdynvcState(peer_ctx->vcm) == DRDYNVC_STATE_READY) {
        peer_ctx->drdynvc_waiting = false;
        return peer_finish_activation(client);
    }

    if (g_get_monotonic_time() - peer_ctx->drdynvc_wait_start > MS(DRDYNVC_TIMEOUT_MS)) {
        g_warning("drdynvc did not become ready");
        return false;
    }

    if (!client->CheckFileDescriptor(client))
        return false;

    /* FreeRDP 3 asserts if this runs before the client has joined drdynvc. */
    if (!WTSVirtualChannelManagerIsChannelJoined(peer_ctx->vcm, DRDYNVC_SVC_CHANNEL_NAME))
        return true;

    g_mutex_lock(&peer_ctx->vcm_drain_lock);
    alive = WTSVirtualChannelManagerCheckFileDescriptor(peer_ctx->vcm);
    g_mutex_unlock(&peer_ctx->vcm_drain_lock);
    return alive;
}

static BOOL
on_peer_activate(freerdp_peer *client)
{
    struct peer_context *peer_ctx = (struct peer_context *)client->context;
    rdpSettings *settings = client->context->settings;

    g_message("client activating at %ux%u",
            freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth),
            freerdp_settings_get_uint32(settings, FreeRDP_DesktopHeight));

    if (!peer_ctx->vcm)
        return FALSE;

    /* gfxredir is a dynamic virtual channel, so drdynvc has to be up first.
     * The channel manager opens and closes drdynvc itself; FreeRDP's
     * drdynvc server context would only leak its StopEvent on every session. */
    if (!WTSVirtualChannelManagerIsChannelJoined(peer_ctx->vcm, DRDYNVC_SVC_CHANNEL_NAME)) {
        g_warning("client has not joined drdynvc");
        return FALSE;
    }

    if (WTSVirtualChannelManagerGetDrdynvcState(peer_ctx->vcm) != DRDYNVC_STATE_READY) {
        /* The channel manager only opens drdynvc for an activated client. */
        client->activated = TRUE;
        if (!peer_ctx->drdynvc_waiting) {
            peer_ctx->drdynvc_waiting = true;
            peer_ctx->drdynvc_wait_start = g_get_monotonic_time();
        }
        return TRUE;
    }

    return peer_finish_activation(client);
}

static BOOL
on_peer_post_connect(freerdp_peer *client)
{
    return TRUE;
}

/* Pump the peer. Returns false if it has to go. */
static bool
peer_activity(struct peer_context *peer_ctx)
{
    freerdp_peer *client = peer_ctx->peer;
    BOOL auto_open;
    BOOL alive;

    if (!client->CheckFileDescriptor(client))
        return false;

    if (!peer_ctx->vcm)
        return true;

    /* The channel manager has to be pumped unconditionally: its event stays
     * signalled until it is drained. Opening drdynvc is what is conditional
     * -- FreeRDP 3 would otherwise push DVC caps while the client is still
     * waiting for its license PDU. */
    auto_open = client->activated &&
                WTSVirtualChannelManagerIsChannelJoined(peer_ctx->vcm, DRDYNVC_SVC_CHANNEL_NAME);
    g_mutex_lock(&peer_ctx->vcm_drain_lock);
    alive = WTSVirtualChannelManagerCheckFileDescriptorEx(peer_ctx->vcm, auto_open);
    g_mutex_unlock(&peer_ctx->vcm_drain_lock);
    return alive;
}

/*
 * Get the client's desktop onto the screens' extent. Returns true while it is
 * not there yet, in which case nothing may be presented: its surface and its
 * buffer mappings are the old size until it re-activates.
 */
static bool
peer_sync_desktop_size(struct peer_context *peer_ctx)
{
    struct rdp_server *server = peer_ctx->server;
    freerdp_peer *client = peer_ctx->peer;
    rdpSettings *settings = client->context->settings;
    struct monitor screens[RDP_MAX_OUTPUTS];
    bool following = false;
    int width, height;

    if (peer_ctx->resize_pending)
        return true;

    current_screens(server, screens);
    layout_extent(screens, server->n_wanted, &width, &height);
    if ((int)freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth) == width &&
        (int)freerdp_settings_get_uint32(settings, FreeRDP_DesktopHeight) == height)
        return false;

    /* The screens are still on their way to the sizes the client asked for.
     * If it is the client that is on them already, this is all there is to
     * wait for; if not, the client follows once the screens are there. */
    for (int i = 0; i < server->n_wanted; i++)
        following |= screens[i].width != server->wanted[i].width ||
                     screens[i].height != server->wanted[i].height;
    if (following && g_get_monotonic_time() < server->wanted_deadline)
        return true;

    if (!freerdp_settings_get_bool(settings, FreeRDP_DesktopResize)) {
        peer_fail(peer_ctx, "The client cannot be resized to the screen's size.");
        return true;
    }

    g_message("resizing the client's desktop to %dx%d", width, height);

    /* The pools survive this: the client keeps its gfxredir state over a
     * DesktopResize, and an output whose size changed gets a new pool with its
     * next frame. */
    (void)freerdp_settings_set_uint32(settings, FreeRDP_DesktopWidth, (UINT32)width);
    (void)freerdp_settings_set_uint32(settings, FreeRDP_DesktopHeight, (UINT32)height);

    /* Deactivate-All, then the client activates again; the dynamic channels
     * survive it. */
    peer_ctx->resize_pending = true;
    client->context->update->DesktopResize(client->context);
    return true;
}

static BOOL
peer_context_new(freerdp_peer *client, rdpContext *context)
{
    struct peer_context *peer_ctx = (struct peer_context *)context;

    peer_ctx->peer = client;
    for (int i = 0; i < RDP_MAX_OUTPUTS; i++) {
        peer_ctx->pools[i].shm_fd = -1;
        peer_ctx->pools[i].last_written = -1;
        peer_ctx->pools[i].writing = -1;
    }
    g_mutex_init(&peer_ctx->notes_lock);
    g_mutex_init(&peer_ctx->vcm_drain_lock);
    return TRUE;
}

static void
peer_context_free(freerdp_peer *client, rdpContext *context)
{
    struct peer_context *peer_ctx = (struct peer_context *)context;

    if (!peer_ctx)
        return;

    if (peer_ctx->server) {
        destroy_pools(peer_ctx, 0);
        /* Also when no pool was ever made: a frame begun on this peer must
         * not match the next one. */
        for (int i = 0; i < RDP_MAX_OUTPUTS; i++)
            peer_ctx->server->outputs[i].generation++;
    }

    /* These join the audio threads, of which the playback one flushes the
     * channels of this peer. */
    audio_out_free(peer_ctx->audio_out);
    peer_ctx->audio_out = NULL;
    audio_in_free(peer_ctx->audio_in);
    peer_ctx->audio_in = NULL;

    clipboard_free(peer_ctx->clipboard);
    peer_ctx->clipboard = NULL;

    if (peer_ctx->disp) {
        peer_ctx->disp->Close(peer_ctx->disp);
        disp_server_context_free(peer_ctx->disp);
        peer_ctx->disp = NULL;
    }

    if (peer_ctx->wwdisplay) {
        WTSVirtualChannelClose(peer_ctx->wwdisplay);
        peer_ctx->wwdisplay = NULL;
    }

    if (peer_ctx->rdpei) {
        peer_ctx->rdpei->Close(peer_ctx->rdpei);
        rdpei_server_context_free(peer_ctx->rdpei);
        peer_ctx->rdpei = NULL;
    }

    if (peer_ctx->gfxredir) {
        /* Close() joins the channel's thread, so no callback runs after it. */
        peer_ctx->gfxredir->Close(peer_ctx->gfxredir);
        gfxredir_server_context_free(peer_ctx->gfxredir);
        peer_ctx->gfxredir = NULL;
    }
    g_mutex_clear(&peer_ctx->notes_lock);

    if (peer_ctx->vcm) {
        WTSCloseServer(peer_ctx->vcm);
        peer_ctx->vcm = NULL;
    }
    g_mutex_clear(&peer_ctx->vcm_drain_lock);
}

/* Self-signed, RSA-2048, CN weaselwayd, valid until 2126. Its private key was
 * thrown away: nothing encrypts with it, see peer_init. */
static const char server_cert_pem[] =
    "-----BEGIN CERTIFICATE-----\n"
    "MIIDDTCCAfWgAwIBAgIUH3pkFcBHRWQed/RUaLcDCgTpjywwDQYJKoZIhvcNAQEL\n"
    "BQAwFTETMBEGA1UEAwwKd2Vhc2Vsd2F5ZDAgFw0yNjExMjEwODMyNDBaGA8yMTI2\n"
    "MTAyODA4MzI0MFowFTETMBEGA1UEAwwKd2Vhc2Vsd2F5ZDCCASIwDQYJKoZIhvcN\n"
    "AQEBBQADggEPADCCAQoCggEBALOBb2cIHuBToeVk+6kIbo2Ml3AthSB0xmyFkBay\n"
    "9Yi+ztDd97lx+YAlSZ5YU2k/TzvZiSnNaG6Vj8CGczg62iMg2L1+GN7u98Y50/yn\n"
    "Ss6hzDRi0lDYLcookZtJOjYYKWIgbZ7iRFmCoXDHJPWX6vMw3VIUgrwu2Nm0ripI\n"
    "BL+lyzijT0Afsy1q6Hrdx27sfUnHqC3Gn7DfEcu+Wl2J2cRid2KJYpqbsap7/sP2\n"
    "PlVUboDLInZ0TvkJGwAQD6ddsVu3ADL9NQIrrkj1cleCAdWmwQJ6an+2Q/14OyvG\n"
    "vO/aUWU38fr6H/g3brEnMkeUqUkwoTyg6RRidEUD08vmZbUCAwEAAaNTMFEwHQYD\n"
    "VR0OBBYEFM3XVbWGyO7WO2KdcDNqjIRY3SGRMB8GA1UdIwQYMBaAFM3XVbWGyO7W\n"
    "O2KdcDNqjIRY3SGRMA8GA1UdEwEB/wQFMAMBAf8wDQYJKoZIhvcNAQELBQADggEB\n"
    "AIqv5+iLWmrNzt1CxFGnPHGpEvA68Ub+mfi4R71EmRW9bGd/SMmoD1qP+kksGKUv\n"
    "X8nW8mwUHZheZgrfPz2eZprAsrQUfAe5rdL4ij5QZdtbvE7SKTuNKXM1cFwzEQPh\n"
    "Cp1L1NAbe2JOw0lnkyuXvB2+LgCrN7TVgEMkfAKj+7ZNYWzINkYTxdaBgmcFauKZ\n"
    "3lQTvBBxdj1xEtHT1WAgBUUbs3C6Xmofad5hsDKcCYSb+uQQljg5vyR2Wfc4xgRC\n"
    "Qg66YwUxS2Hyc75YMtgZLdZxi4WiwB0ZMY5Zoie5y1B1ueoV1tTgidN7jpeFshr7\n"
    "1Bmhij6E216pf+Y0oux4YhY=\n"
    "-----END CERTIFICATE-----\n";

static bool
peer_init(freerdp_peer *client, struct rdp_server *server)
{
    struct peer_context *peer_ctx;
    rdpSettings *settings;
    rdpCertificate *cert;

    client->ContextSize = sizeof(struct peer_context);
    client->ContextNew = peer_context_new;
    client->ContextFree = peer_context_free;
    if (!freerdp_peer_context_new(client))
        return false;

    peer_ctx = (struct peer_context *)client->context;
    peer_ctx->server = server;
    settings = client->context->settings;

    /* Standard RDP security without encryption, no TLS and no NLA: the
     * transport is a Hyper-V socket inside the machine. FreeRDP turns
     * encryption off for local peers only, and counts a vsock peer as local
     * only when it was built with vsock support, so say so here. It still
     * wants an RSA-2048 certificate, but no key. The settings own cert. */
    client->local = TRUE;
    cert = freerdp_certificate_new_from_pem(server_cert_pem);
    if (!cert)
        goto fail;
    if (!freerdp_settings_set_pointer_len(settings, FreeRDP_RdpServerCertificate, cert, 1)) {
        freerdp_certificate_free(cert);
        goto fail;
    }
    (void)freerdp_settings_set_bool(settings, FreeRDP_RdpSecurity, TRUE);
    (void)freerdp_settings_set_bool(settings, FreeRDP_TlsSecurity, FALSE);
    (void)freerdp_settings_set_bool(settings, FreeRDP_NlaSecurity, FALSE);
    /* NLA with the extended handshake, on by default since FreeRDP 3.32. */
    (void)freerdp_settings_set_bool(settings, FreeRDP_ExtSecurity, FALSE);

    if (!client->Initialize(client))
        goto fail;

    (void)freerdp_settings_set_uint32(settings, FreeRDP_OsMajorType, OSMAJORTYPE_UNIX);
    (void)freerdp_settings_set_uint32(settings, FreeRDP_OsMinorType, OSMINORTYPE_PSEUDO_XSERVER);
    (void)freerdp_settings_set_uint32(settings, FreeRDP_ColorDepth, 32);
    (void)freerdp_settings_set_bool(settings, FreeRDP_RefreshRect, TRUE);
    (void)freerdp_settings_set_bool(settings, FreeRDP_RemoteFxCodec, FALSE);
    (void)freerdp_settings_set_bool(settings, FreeRDP_NSCodec, FALSE);
    (void)freerdp_settings_set_bool(settings, FreeRDP_FrameMarkerCommandEnabled, TRUE);
    (void)freerdp_settings_set_bool(settings, FreeRDP_SurfaceFrameMarkerEnabled, TRUE);
    (void)freerdp_settings_set_bool(settings, FreeRDP_RemoteApplicationMode, FALSE);
    (void)freerdp_settings_set_bool(settings, FreeRDP_SupportGraphicsPipeline, TRUE);
    (void)freerdp_settings_set_bool(settings, FreeRDP_SupportMonitorLayoutPdu, TRUE);
    (void)freerdp_settings_set_bool(settings, FreeRDP_HasExtendedMouseEvent, TRUE);
    (void)freerdp_settings_set_bool(settings, FreeRDP_HasHorizontalWheel, TRUE);
    (void)freerdp_settings_set_bool(settings, FreeRDP_HasRelativeMouseEvent, TRUE);
    (void)freerdp_settings_set_bool(settings, FreeRDP_FastPathInput, TRUE);
    /* FreeRDP 3 added two connect-time steps that need callbacks or a UDP
     * path we do not have; without them the state machine is the 2.x one. */
    (void)freerdp_settings_set_bool(settings, FreeRDP_NetworkAutoDetect, FALSE);
    (void)freerdp_settings_set_bool(settings, FreeRDP_SupportMultitransport, FALSE);
    (void)freerdp_settings_set_uint32(settings, FreeRDP_MultitransportFlags, 0);

    /* Without this one FreeRDP takes the connection for failed. */
    client->PostConnect = on_peer_post_connect;
    client->Activate = on_peer_activate;
    /* FreeRDP's default is the client's half, which sends the PDU. */
    client->context->update->SuppressOutput = on_suppress_output;

    setup_input(client->context->input);

    WTSRegisterWtsApiFunctionTable(FreeRDP_InitWtsApi());
    peer_ctx->vcm = WTSOpenServerA((LPSTR)peer_ctx);
    if (!peer_ctx->vcm || peer_ctx->vcm == INVALID_HANDLE_VALUE) {
        peer_ctx->vcm = NULL;
        g_warning("cannot create the virtual channel manager");
        goto fail;
    }

    server->peer = peer_ctx;
    g_message("client connected");
    return true;

fail:
    g_warning("cannot set up the incoming client");
    client->Close(client);
    freerdp_peer_context_free(client);
    return false;
}

/* FreeRDP frees the peer when this returns FALSE. */
static BOOL
on_peer_accepted(freerdp_listener *listener, freerdp_peer *client)
{
    struct rdp_server *server = listener->param4;

    if (server->peer) {
        g_warning("refusing a second client while one is connected");
        return FALSE;
    }

    return peer_init(client, server);
}

/* ------------------------------------------------------------------ */
/* The listener                                                       */
/* ------------------------------------------------------------------ */

static int
create_vsock_fd(int port, GError **error)
{
    struct sockaddr_vm addr = {
        .svm_family = AF_VSOCK,
        .svm_cid = VMADDR_CID_ANY,
        .svm_port = (unsigned)port,
    };
    const int buffer_size = 65536;
    g_autofd int fd = socket(AF_VSOCK, SOCK_STREAM | SOCK_CLOEXEC, 0);

    if (fd < 0) {
        g_set_error(error, G_IO_ERROR, g_io_error_from_errno(errno), "cannot create a vsock: %s",
                    g_strerror(errno));
        return -1;
    }

    setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &buffer_size, sizeof(buffer_size));
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &buffer_size, sizeof(buffer_size));

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 || listen(fd, 1) < 0) {
        g_set_error(error, G_IO_ERROR, g_io_error_from_errno(errno),
                    "cannot listen on vsock port %d: %s", port, g_strerror(errno));
        return -1;
    }
    return g_steal_fd(&fd);
}

static bool
is_mount_point(const char *path)
{
    g_autofree char *parent = g_build_filename(path, "..", NULL);
    GStatBuf st, parent_st;

    if (g_stat(path, &st) || !S_ISDIR(st.st_mode) || g_stat(parent, &parent_st))
        return false;
    return st.st_dev != parent_st.st_dev;
}

/* ------------------------------------------------------------------ */
/* The main loop's side                                               */
/* ------------------------------------------------------------------ */

static int
collect_fds(int *fds, bool *is_peer, int n, bool peer, HANDLE *handles, DWORD count)
{
    for (DWORD i = 0; i < count; i++) {
        int fd = GetEventFileDescriptor(handles[i]);

        if (fd < 0)
            continue;
        fds[n] = fd;
        is_peer[n++] = peer;
    }
    return n;
}

/* Have the main loop watch what FreeRDP wants watched right now. The set
 * changes with the peer, and while it connects. */
static void
update_watches(struct rdp_server *server)
{
    HANDLE handles[MAX_FREERDP_FDS + 1];
    int fds[2 * (MAX_FREERDP_FDS + 1)];
    bool is_peer[2 * (MAX_FREERDP_FDS + 1)];
    struct peer_context *peer_ctx = server->peer;
    bool changed;
    DWORD count;
    int n = 0;

    count = server->listener->GetEventHandles(server->listener, handles, MAX_FREERDP_FDS);
    n = collect_fds(fds, is_peer, n, false, handles, count);

    if (peer_ctx) {
        count = peer_ctx->peer->GetEventHandles(peer_ctx->peer, handles, MAX_FREERDP_FDS);
        if (peer_ctx->vcm)
            handles[count++] = WTSVirtualChannelManagerGetEventHandle(peer_ctx->vcm);
        n = collect_fds(fds, is_peer, n, true, handles, count);
    }

    changed = (guint)n != server->watches->len;
    for (int i = 0; i < n && !changed; i++) {
        const struct watch *watch = &g_array_index(server->watches, struct watch, i);

        changed = watch->fd != fds[i] || watch->peer != is_peer[i];
    }
    if (!changed)
        return;

    for (guint i = 0; i < server->watches->len; i++)
        g_source_remove_unix_fd(server->source, g_array_index(server->watches, struct watch, i).tag);
    g_array_set_size(server->watches, 0);

    for (int i = 0; i < n; i++) {
        struct watch watch = {
            .fd = fds[i],
            .tag = g_source_add_unix_fd(server->source, fds[i], G_IO_IN),
            .peer = is_peer[i],
        };

        g_array_append_val(server->watches, watch);
    }
}

static bool
any_ready(struct rdp_server *server, bool peer)
{
    for (guint i = 0; i < server->watches->len; i++) {
        const struct watch *watch = &g_array_index(server->watches, struct watch, i);

        if (watch->peer == peer && g_source_query_unix_fd(server->source, watch->tag))
            return true;
    }
    return false;
}

/* When to dispatch even if nothing happens on a descriptor; -1 for never. */
static gint64
next_deadline(struct rdp_server *server)
{
    struct peer_context *peer_ctx = server->peer;
    gint64 now = g_get_monotonic_time();

    if (!peer_ctx)
        return -1;
    if (peer_ctx->drdynvc_waiting)
        return now + MS(DRDYNVC_POLL_MS);
    if (peer_ctx->gfxredir_caps_deadline)
        return peer_ctx->gfxredir_caps_deadline;
    /* A screen that does not follow is noticed by the clock alone. */
    if (server->wanted_deadline > now)
        return server->wanted_deadline;
    return touch_deadline(peer_ctx);
}

static gboolean
rdp_source_prepare(GSource *source, gint *timeout)
{
    struct rdp_server *server = ((struct rdp_source *)source)->server;
    gint64 now;

    update_watches(server);
    server->deadline = next_deadline(server);

    if (g_atomic_int_get(&server->woken)) {
        *timeout = 0;
        return TRUE;
    }
    if (server->deadline < 0) {
        *timeout = -1;
        return FALSE;
    }

    now = g_get_monotonic_time();
    *timeout = server->deadline > now ? (gint)((server->deadline - now + 999) / 1000) : 0;
    return *timeout == 0;
}

static gboolean
rdp_source_check(GSource *source)
{
    struct rdp_server *server = ((struct rdp_source *)source)->server;

    return g_atomic_int_get(&server->woken) ||
           (server->deadline >= 0 && g_get_monotonic_time() >= server->deadline) ||
           any_ready(server, true) || any_ready(server, false);
}

static gboolean
rdp_source_dispatch(GSource *source, GSourceFunc callback, gpointer user_data)
{
    struct rdp_server *server = ((struct rdp_source *)source)->server;
    struct peer_context *peer_ctx = server->peer;
    bool listener_ready = any_ready(server, false);

    /* Before the notes are read: one left after this is dispatched again. */
    g_atomic_int_set(&server->woken, 0);

    /* The peer before the listener: a client that reconnects is refused for
     * as long as the connection it left behind has not been noticed. */
    if (peer_ctx) {
        bool alive = true;

        if (any_ready(server, true))
            alive = peer_activity(peer_ctx);
        if (alive && peer_ctx->drdynvc_waiting)
            alive = peer_drdynvc_wait(peer_ctx);
        if (alive) {
            disp_dispatch(peer_ctx);
            wwdisplay_dispatch(peer_ctx);
            gfxredir_dispatch(peer_ctx);
            alive = !peer_ctx->failed;
        }
        if (!alive)
            peer_destroy(peer_ctx);
    }

    if (listener_ready && !server->listener->CheckFileDescriptor(server->listener))
        g_warning("accepting a client failed");

    /* The client's state may be another now: ready for a frame, asking for a
     * size, gone. */
    if (server->config.changed)
        server->config.changed(server->config.changed_data);
    return G_SOURCE_CONTINUE;
}

static GSourceFuncs rdp_source_funcs = {
    .prepare = rdp_source_prepare,
    .check = rdp_source_check,
    .dispatch = rdp_source_dispatch,
};

struct rdp_server *
rdp_server_new(const struct rdp_config *config, GError **error)
{
    struct rdp_server *server = g_new0(struct rdp_server, 1);

    server->config = *config;
    server->owned_listen_fd = -1;
    server->deadline = -1;
    server->pointer_output = -1;
    server->watches = g_array_new(FALSE, FALSE, sizeof(struct watch));
    server->context = g_main_context_ref_thread_default();

    /* In a plain directory the client would never see the pools. */
    if (!config->shm_dir || !is_mount_point(config->shm_dir)) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_MOUNTED,
                    "the shared-memory share is not mounted at %s",
                    config->shm_dir ? config->shm_dir : "(nowhere)");
        goto fail;
    }

    server->listener = freerdp_listener_new();
    if (!server->listener) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED, "cannot create a listener");
        goto fail;
    }
    server->listener->PeerAccepted = on_peer_accepted;
    server->listener->param4 = server;

    if (config->tcp_port > 0) {
        if (!server->listener->Open(server->listener, "127.0.0.1", (UINT16)config->tcp_port)) {
            g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "cannot listen on 127.0.0.1:%d",
                        config->tcp_port);
            goto fail;
        }
        g_message("listening on 127.0.0.1:%d, unauthenticated (FreeRDP %s)", config->tcp_port,
                  FREERDP_VERSION_FULL);
    } else {
        server->owned_listen_fd = create_vsock_fd(config->vsock_port, error);
        if (server->owned_listen_fd < 0)
            goto fail;
        if (!server->listener->OpenFromSocket(server->listener, server->owned_listen_fd)) {
            g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED,
                                "cannot listen on the vsock");
            goto fail;
        }
        /* The listener's now, which closes it with the others. */
        server->owned_listen_fd = -1;
        g_message("listening on vsock port %d (FreeRDP %s), frames go to %s", config->vsock_port,
                  FREERDP_VERSION_FULL, config->shm_dir);
    }

    server->source = g_source_new(&rdp_source_funcs, sizeof(struct rdp_source));
    ((struct rdp_source *)server->source)->server = server;
    g_source_set_static_name(server->source, "rdp");
    g_source_attach(server->source, server->context);

    return server;

fail:
    rdp_server_free(server);
    return NULL;
}

void
rdp_server_free(struct rdp_server *server)
{
    if (!server)
        return;

    if (server->source) {
        g_source_destroy(server->source);
        g_source_unref(server->source);
    }

    if (server->peer)
        peer_destroy(server->peer);

    if (server->listener) {
        server->listener->Close(server->listener);
        freerdp_listener_free(server->listener);
    }
    g_clear_fd(&server->owned_listen_fd, NULL);
    g_array_unref(server->watches);
    g_main_context_unref(server->context);
    g_free(server->pointer);
    g_free(server);
}

void
rdp_server_set_screen_size(struct rdp_server *server, int output, int width, int height)
{
    server->outputs[output].screen_width = width;
    server->outputs[output].screen_height = height;
}

bool
rdp_server_client_size(struct rdp_server *server, int output, int *width, int *height)
{
    struct peer_context *peer_ctx = server->peer;

    if (!peer_ctx || !peer_ctx->activated || peer_ctx->failed || output >= server->n_wanted)
        return false;

    *width = server->wanted[output].width;
    *height = server->wanted[output].height;
    return true;
}

enum rdp_state
rdp_server_state(struct rdp_server *server, int output)
{
    struct peer_context *peer_ctx = server->peer;
    const struct server_output *out = &server->outputs[output];
    const struct pool *pool;

    if (!peer_ctx || !peer_ctx->activated || peer_ctx->failed || peer_ctx->suppressed ||
        output >= server->n_wanted)
        return RDP_NO_CLIENT;
    if (out->screen_width <= 0 || out->screen_height <= 0)
        return RDP_CONNECTING;
    if (!g_atomic_int_get(&peer_ctx->gfxredir_activated))
        return RDP_CONNECTING;
    if (peer_sync_desktop_size(peer_ctx))
        return RDP_CONNECTING;
    pool = &peer_ctx->pools[output];
    if (pool->writing >= 0 || pool->n_presents_inflight >= N_BUFFERS ||
        peer_ctx->vail_inflight[output])
        return RDP_BUSY;
    return RDP_READY;
}

bool
rdp_server_take_layout_request(struct rdp_server *server,
                               struct monitor monitors[RDP_MAX_OUTPUTS], int *count)
{
    /* A refresh rate can come before the layout; it waits for it. */
    bool requested = server->layout_request_pending && server->n_wanted > 0;

    if (!requested)
        return false;
    server->layout_request_pending = false;
    *count = server->n_wanted;
    for (int i = 0; i < server->n_wanted; i++) {
        monitors[i] = server->wanted[i];
        monitors[i].refresh_mhz = server->outputs[i].refresh_mhz;
    }
    return true;
}

void
rdp_server_set_inhibit(struct rdp_server *server, uint32_t flags)
{
    server->inhibit = flags;
    wake(server);
}

bool
rdp_server_take_present_timing(struct rdp_server *server, int output, uint32_t *frames,
                               int32_t *slack_us)
{
    struct server_output *out = &server->outputs[output];
    bool pending = out->present_timing_pending;

    out->present_timing_pending = false;
    *frames = out->present_timing_frames;
    *slack_us = out->present_timing_slack_us;
    return pending;
}

bool
rdp_server_hdr_info(struct rdp_server *server, int output, struct hdr_info *info)
{
    *info = server->outputs[output].hdr;
    return info->flags & WWDISPLAY_HDR_ON;
}

bool
rdp_server_take_vblank_period(struct rdp_server *server, int output, uint32_t *period_ns)
{
    struct server_output *out = &server->outputs[output];
    bool pending = out->vblank_period_pending;

    out->vblank_period_pending = false;
    *period_ns = out->vblank_period_ns;
    return pending;
}

static bool
wwdisplay_write(struct peer_context *peer_ctx, const uint8_t *pdu, size_t length)
{
    if (!WTSVirtualChannelWrite(peer_ctx->wwdisplay, (PCHAR)pdu, (ULONG)length, NULL))
        return false;
    flush_channels(peer_ctx);
    return true;
}

void
peer_send_cursor_position(struct peer_context *peer_ctx, bool frame_follows)
{
    struct rdp_server *server = peer_ctx->server;
    uint8_t pdu[WWDISPLAY_MAX_PDU];
    size_t length;

    if (!peer_ctx->client_draws_cursor || server->pointer_output < 0)
        return;
    length = wwdisplay_cursor_position(pdu, (unsigned)server->pointer_output,
                                       server->pointer_local_x, server->pointer_local_y,
                                       frame_follows ? WWDISPLAY_CURSOR_FRAME_FOLLOWS : 0);
    if (!wwdisplay_write(peer_ctx, pdu, length))
        g_warning("Weaselway::Display: cannot send the cursor position");
}

uint64_t
rdp_server_vail_session(struct rdp_server *server)
{
    struct peer_context *peer_ctx = server->peer;

    return peer_ctx && !peer_ctx->failed ? peer_ctx->vail_session : 0;
}

void
rdp_server_vail_target(struct rdp_server *server, int output, uint32_t generation, int width,
                       int height, uint32_t format, uint32_t luid_low, int32_t luid_high)
{
    struct peer_context *peer_ctx = server->peer;
    uint8_t pdu[WWDISPLAY_MAX_PDU];
    size_t length;

    if (!rdp_server_vail_session(server))
        return;
    g_debug("VAIL target %u: output %d, %dx%d %.4s on adapter %08x:%08x", generation, output,
            width, height, (const char *)&format, (uint32_t)luid_high, luid_low);
    peer_ctx->vail_generation[output] = generation;
    peer_ctx->vail_have[output] = 0;
    length = wwdisplay_vail_target(pdu, (unsigned)output, generation, (uint32_t)width,
                                   (uint32_t)height, format, luid_low, luid_high);
    if (!wwdisplay_write(peer_ctx, pdu, length))
        rdp_server_vail_fail(server, "cannot send VAIL_TARGET");
}

bool
rdp_server_vail_take_buffers(struct rdp_server *server, int output, uint32_t generation,
                             uint64_t tokens[2])
{
    struct peer_context *peer_ctx = server->peer;

    if (!rdp_server_vail_session(server) || peer_ctx->vail_generation[output] != generation ||
        peer_ctx->vail_have[output] != 3)
        return false;
    tokens[0] = peer_ctx->vail_tokens[output][0];
    tokens[1] = peer_ctx->vail_tokens[output][1];
    peer_ctx->vail_have[output] = 0;
    return true;
}

bool
rdp_server_vail_present(struct rdp_server *server, int output, uint64_t buffer_id,
                        const struct rdp_rect *rect, uint32_t colorspace, uint32_t eotf)
{
    struct peer_context *peer_ctx = server->peer;
    uint64_t present_id;
    uint8_t pdu[WWDISPLAY_MAX_PDU];
    size_t length;

    if (!rdp_server_vail_session(server) || rdp_server_state(server, output) != RDP_READY)
        return false;

    present_id = ++peer_ctx->last_present_id;
    length = wwdisplay_vail_present(pdu, (unsigned)output, present_id, buffer_id, rect->x,
                                    rect->y, rect->width, rect->height, colorspace, eotf);
    if (!wwdisplay_write(peer_ctx, pdu, length)) {
        rdp_server_vail_fail(server, "cannot send VAIL_PRESENT");
        return false;
    }
    peer_ctx->vail_inflight[output] = present_id;
    if (server->config.verbose)
        g_debug("VAIL present %llu: output %d buffer %llu, %dx%d+%d+%d",
                (unsigned long long)present_id, output, (unsigned long long)buffer_id,
                rect->width, rect->height, rect->x, rect->y);
    return true;
}

bool
rdp_server_takes_host(struct rdp_server *server)
{
    return rdp_server_vail_session(server) && server->peer->vail_host;
}

bool
rdp_server_host_present(struct rdp_server *server, int output, uint32_t id, int width, int height,
                        const struct rdp_rect *rect, uint32_t colorspace, uint32_t eotf)
{
    struct peer_context *peer_ctx = server->peer;
    uint64_t present_id;
    uint8_t pdu[WWDISPLAY_MAX_PDU];
    size_t length;

    if (!rdp_server_takes_host(server) || rdp_server_state(server, output) != RDP_READY)
        return false;

    present_id = ++peer_ctx->last_present_id;
    length = wwdisplay_host_present(pdu, (unsigned)output, present_id, id, (uint32_t)width,
                                    (uint32_t)height, rect->x, rect->y, rect->width, rect->height,
                                    colorspace, eotf);
    if (!wwdisplay_write(peer_ctx, pdu, length)) {
        g_warning("Weaselway::Display: cannot send HOST_PRESENT");
        return false;
    }
    peer_ctx->host_frames = true;
    peer_ctx->vail_inflight[output] = present_id;
    if (server->config.verbose)
        g_debug("host present %llu: output %d texture %u, %dx%d+%d+%d",
                (unsigned long long)present_id, output, id, rect->width, rect->height, rect->x,
                rect->y);
    return true;
}

void
rdp_server_vail_fail(struct rdp_server *server, const char *reason)
{
    struct peer_context *peer_ctx = server->peer;

    if (!peer_ctx || !peer_ctx->vail_session)
        return;
    g_warning("VAIL: %s; gfxredir from now on", reason);
    peer_ctx->vail_session = 0;
    peer_ctx->vail_failed = true;
    memset(peer_ctx->vail_inflight, 0, sizeof(peer_ctx->vail_inflight));
    memset(peer_ctx->vail_have, 0, sizeof(peer_ctx->vail_have));
    request_full(server);
}

bool
rdp_server_take_full_request(struct rdp_server *server, int output)
{
    bool requested = server->outputs[output].full_requested;

    server->outputs[output].full_requested = false;
    return requested;
}
