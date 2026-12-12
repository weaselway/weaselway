/*
 * See rdp-private.h. The client's mouse, keyboard and touch input, which goes
 * to the uinput devices, and the pointer image and position it is sent.
 */

#define G_LOG_DOMAIN "rdp"

#include "rdp-private.h"
#include "color.h"

/* A point of the client's desktop onto the uinput pointer, whose axes span all
 * screens. */
static void
pointer_position(struct peer_context *peer_ctx, UINT16 x, UINT16 y)
{
    struct rdp_server *server = peer_ctx->server;
    struct monitor screens[RDP_MAX_OUTPUTS];
    int sx, sy, width, height;

    g_mutex_lock(&peer_ctx->notes_lock);
    peer_ctx->server_moves_pointer = false;
    g_mutex_unlock(&peer_ctx->notes_lock);
    if (!compositor_screens(server, screens))
        current_screens(server, screens);
    if (layout_map_point(server->wanted, screens, server->n_wanted, x, y, &sx, &sy) < 0)
        return;
    layout_extent(screens, server->n_wanted, &width, &height);
    input_pointer_motion(server->config.input, sx, sy, width, height);
}

/* The button in a mouse event's flags, if there is one. */
static void
pointer_button(struct input *input, UINT16 flags)
{
    uint16_t button = 0;

    if (flags & PTR_FLAGS_BUTTON1)
        button = BTN_LEFT;
    else if (flags & PTR_FLAGS_BUTTON2)
        button = BTN_RIGHT;
    else if (flags & PTR_FLAGS_BUTTON3)
        button = BTN_MIDDLE;
    if (button)
        input_pointer_button(input, button, !!(flags & PTR_FLAGS_DOWN));
}

/* The same for an extended mouse event's. */
static void
pointer_xbutton(struct input *input, UINT16 flags)
{
    uint16_t button = 0;

    if (flags & PTR_XFLAGS_BUTTON1)
        button = BTN_SIDE;
    else if (flags & PTR_XFLAGS_BUTTON2)
        button = BTN_EXTRA;
    if (button)
        input_pointer_button(input, button, !!(flags & PTR_XFLAGS_DOWN));
}

static BOOL
on_mouse_event(rdpInput *rdp_input, UINT16 flags, UINT16 x, UINT16 y)
{
    struct peer_context *peer_ctx = (struct peer_context *)rdp_input->context;
    struct input *input = peer_ctx->server->config.input;

    if (!peer_ctx->activated || !input)
        return TRUE;

    if (flags & (PTR_FLAGS_WHEEL | PTR_FLAGS_HWHEEL)) {
        /* Nine bits, two's complement, in 1/120ths of a notch. If both are
         * set the vertical wheel wins. */
        int value = flags & 0xff;

        if (flags & PTR_FLAGS_WHEEL_NEGATIVE)
            value -= 0x100;
        input_pointer_wheel(input, value, !(flags & PTR_FLAGS_WHEEL));
        return TRUE;
    }

    /* A left click with fingers on the touchpad is its button being pressed:
     * libinput makes a right click of it with two fingers. The pointer is
     * where the fingers put it, so the position is left alone. */
    if ((flags & PTR_FLAGS_BUTTON1) && input_touchpad_button(input, flags & PTR_FLAGS_DOWN))
        return TRUE;

    pointer_position(peer_ctx, x, y);
    pointer_button(input, flags);
    return TRUE;
}

static BOOL
on_extended_mouse_event(rdpInput *rdp_input, UINT16 flags, UINT16 x, UINT16 y)
{
    struct peer_context *peer_ctx = (struct peer_context *)rdp_input->context;
    struct input *input = peer_ctx->server->config.input;

    if (!peer_ctx->activated || !input)
        return TRUE;

    pointer_position(peer_ctx, x, y);
    pointer_xbutton(input, flags);
    return TRUE;
}

/* The viewer sends relative motion, with the buttons, while it holds the mouse
 * grab with /mouse:relative. Otherwise it sends how far the mouse pushes past
 * the edge of the screen, where the Windows cursor stops, so that the pointer
 * presses against the compositor's barriers there. */
static BOOL
on_rel_mouse_event(rdpInput *rdp_input, UINT16 flags, INT16 dx, INT16 dy)
{
    struct peer_context *peer_ctx = (struct peer_context *)rdp_input->context;
    struct input *input = peer_ctx->server->config.input;

    if (!peer_ctx->activated || !input)
        return TRUE;

    if (flags & PTR_FLAGS_MOVE) {
        g_mutex_lock(&peer_ctx->notes_lock);
        peer_ctx->server_moves_pointer = true;
        g_mutex_unlock(&peer_ctx->notes_lock);
        input_pointer_relative(input, dx, dy);
    }
    /* The extended buttons have flags of their own, in the same field. As in
     * on_mouse_event, a left click with fingers down is the touchpad's. */
    if (flags & (PTR_XFLAGS_BUTTON1 | PTR_XFLAGS_BUTTON2))
        pointer_xbutton(input, flags);
    else if (!(flags & PTR_FLAGS_BUTTON1) ||
             !input_touchpad_button(input, flags & PTR_FLAGS_DOWN))
        pointer_button(input, flags);
    return TRUE;
}

static BOOL
on_keyboard_event(rdpInput *rdp_input, UINT16 flags, UINT8 code)
{
    struct peer_context *peer_ctx = (struct peer_context *)rdp_input->context;
    struct input *input = peer_ctx->server->config.input;
    rdpSettings *settings = rdp_input->context->settings;
    uint32_t keyboard_type = freerdp_settings_get_uint32(settings, FreeRDP_KeyboardType);
    uint32_t full_code = code, vk_code, xkb_code;

    if (!peer_ctx->activated || !input)
        return TRUE;

    if (flags & KBD_FLAGS_EXTENDED)
        full_code |= KBD_FLAGS_EXTENDED;

    vk_code = GetVirtualKeyCodeFromVirtualScanCode(full_code, keyboard_type);
    if (flags & KBD_FLAGS_EXTENDED)
        vk_code |= KBDEXT;

    /* An xkb keycode is the evdev one plus 8; 0 is a key WinPR cannot map. */
    xkb_code = GetKeycodeFromVirtualKeyCode(vk_code, WINPR_KEYCODE_TYPE_XKB);
    if (xkb_code < 8)
        return TRUE;

    /* In FreeRDP 3 KBD_FLAGS_DOWN marks a repeat; a press is the absence of
     * KBD_FLAGS_RELEASE. */
    input_key(input, (uint16_t)(xkb_code - 8), !(flags & KBD_FLAGS_RELEASE));
    return TRUE;
}

static BOOL
on_unicode_keyboard_event(rdpInput *rdp_input, UINT16 flags, UINT16 code)
{
    return TRUE;
}

/* The state of the client's lock keys, which it sends when its window gets the
 * keyboard: they may have been pressed while it was somewhere else. */
static BOOL
on_synchronize_event(rdpInput *rdp_input, UINT32 flags)
{
    struct peer_context *peer_ctx = (struct peer_context *)rdp_input->context;
    struct input *input = peer_ctx->server->config.input;

    if (!peer_ctx->activated || !input)
        return TRUE;

    input_sync_locks(input, flags & KBD_SYNC_NUM_LOCK, flags & KBD_SYNC_CAPS_LOCK,
                     flags & KBD_SYNC_SCROLL_LOCK);
    return TRUE;
}

/* ------------------------------------------------------------------ */
/* Touch (MS-RDPEI)                                                   */
/* ------------------------------------------------------------------ */

/*
 * The client sends the contacts on its touchpad once three or more fingers
 * are down; with fewer, Windows makes pointer motion and scrolling of them,
 * which arrive as mouse events. With /sdl-touchpad-raw it sends every contact
 * instead, and the pad's button as a left click. They go to the uinput
 * touchpad as they are, and it is libinput in the compositor that makes
 * pointer motion, taps, scrolling, swipes and pinches of them.
 *
 * A contact's position is the finger's place on the pad, mapped onto the
 * desktop: a fraction of the desktop's size is that fraction of the pad's.
 */

/* Fingers the client has said nothing about for this long are lifted. Its own
 * watchdog lifts them sooner; this is for the lift that got lost. */
#define TOUCH_TIMEOUT_MS 500

/* On the rdpei channel's reader thread. */
static UINT
rdpei_touch_event(RdpeiServerContext *context, const RDPINPUT_TOUCH_EVENT *event)
{
    struct peer_context *peer_ctx = context->user_data;
    struct input *input = peer_ctx->server->config.input;
    rdpSettings *settings = peer_ctx->peer->context->settings;
    double width = freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth);
    double height = freerdp_settings_get_uint32(settings, FreeRDP_DesktopHeight);
    gint64 now;

    if (!input || width < 2 || height < 2)
        return CHANNEL_RC_OK;

    for (UINT16 f = 0; f < event->frameCount; f++) {
        const RDPINPUT_TOUCH_FRAME *frame = &event->frames[f];

        for (UINT32 c = 0; c < frame->contactCount; c++) {
            const RDPINPUT_CONTACT_DATA *contact = &frame->contacts[c];
            bool up = contact->contactFlags &
                      (RDPINPUT_CONTACT_FLAG_UP | RDPINPUT_CONTACT_FLAG_CANCELED);

            if (!up &&
                !(contact->contactFlags & (RDPINPUT_CONTACT_FLAG_DOWN | RDPINPUT_CONTACT_FLAG_UPDATE)))
                continue;
            if (peer_ctx->server->config.verbose)
                g_debug("touch: contact %u %s at %d,%d", (unsigned)contact->contactId,
                        up ? "up" : "down", (int)contact->x, (int)contact->y);
            input_touchpad_contact(input, contact->contactId, !up, contact->x / (width - 1),
                                   contact->y / (height - 1));
        }
        /* One frame is one instant; an event can carry several. */
        input_touchpad_frame(input);
    }

    now = g_get_monotonic_time();
    peer_ctx->touch_rate_frames += event->frameCount;
    if (now - peer_ctx->touch_rate_since >= G_TIME_SPAN_SECOND) {
        /* A count that spans a pause tells no rate. */
        if (now - peer_ctx->touch_rate_since < 2 * G_TIME_SPAN_SECOND)
            g_debug("touch: %.0f frames/s",
                    peer_ctx->touch_rate_frames * (double)G_TIME_SPAN_SECOND /
                        (now - peer_ctx->touch_rate_since));
        peer_ctx->touch_rate_since = now;
        peer_ctx->touch_rate_frames = 0;
    }

    g_mutex_lock(&peer_ctx->notes_lock);
    peer_ctx->touch_last = now;
    /* With the viewer's /sdl-touchpad-raw, the fingers move the pointer. */
    peer_ctx->server_moves_pointer = true;
    g_mutex_unlock(&peer_ctx->notes_lock);
    wake(peer_ctx->server);
    return CHANNEL_RC_OK;
}

static UINT
rdpei_client_ready(RdpeiServerContext *context)
{
    g_message("touch: the client is ready (version 0x%08x, %u touch points)",
            (unsigned)context->clientVersion, (unsigned)context->maxTouchPoints);
    return CHANNEL_RC_OK;
}

/* Once the channel is open, which is the first moment the server's half of
 * the handshake can be sent. On the rdpei thread. */
static BOOL
rdpei_channel_id_assigned(RdpeiServerContext *context, UINT32 channel_id)
{
    (void)channel_id;
    return rdpei_server_send_sc_ready(context, RDPINPUT_PROTOCOL_V300, 0) == CHANNEL_RC_OK;
}

void
setup_rdpei(struct peer_context *peer_ctx)
{
    RdpeiServerContext *rdpei;

    if (!peer_ctx->server->config.input)
        return;

    rdpei = rdpei_server_context_new(peer_ctx->vcm);
    if (!rdpei)
        return;

    rdpei->user_data = peer_ctx;
    rdpei->onChannelIdAssigned = rdpei_channel_id_assigned;
    rdpei->onClientReady = rdpei_client_ready;
    rdpei->onTouchEvent = rdpei_touch_event;

    if (rdpei->Open(rdpei) != CHANNEL_RC_OK) {
        g_warning("cannot open the touch channel; no touchpad gestures");
        rdpei_server_context_free(rdpei);
        return;
    }
    peer_ctx->rdpei = rdpei;
}

/* When fingers that nothing is heard of are to be lifted; -1 if none are
 * down. Lifts them when it is time. */
gint64
touch_deadline(struct peer_context *peer_ctx)
{
    gint64 last;
    bool expired;

    g_mutex_lock(&peer_ctx->notes_lock);
    last = peer_ctx->touch_last;
    expired = last && g_get_monotonic_time() - last >= MS(TOUCH_TIMEOUT_MS);
    if (expired)
        peer_ctx->touch_last = 0;
    g_mutex_unlock(&peer_ctx->notes_lock);

    if (!last)
        return -1;
    if (!expired)
        return last + MS(TOUCH_TIMEOUT_MS);
    /* Nothing is held when all fingers were lifted properly. */
    input_touchpad_release(peer_ctx->server->config.input);
    return -1;
}

/* ------------------------------------------------------------------ */
/* The pointer                                                        */
/* ------------------------------------------------------------------ */

/* MS-RDPBCGR 2.2.9.1.2.1.11: a Large Pointer Update tops out at 384x384. */
#define MAX_POINTER_SIZE 384

void
peer_send_pointer(struct peer_context *peer_ctx)
{
    struct rdp_server *server = peer_ctx->server;
    rdpUpdate *update = peer_ctx->peer->context->update;

    if (!peer_ctx->activated || peer_ctx->failed || !server->pointer_set)
        return;

    update->BeginPaint(update->context);
    if (server->pointer) {
        POINTER_LARGE_UPDATE pointer = { 0 };

        pointer.xorBpp = 32;
        pointer.cacheIndex = 0;
        pointer.hotSpotX = (UINT16)server->pointer_hot_x;
        pointer.hotSpotY = (UINT16)server->pointer_hot_y;
        pointer.width = (UINT16)server->pointer_width;
        pointer.height = (UINT16)server->pointer_height;
        /* A 32bpp xorMask carries its own alpha, so no separate AND mask. */
        pointer.lengthAndMask = 0;
        pointer.andMaskData = NULL;
        pointer.lengthXorMask = (UINT32)server->pointer_width * 4 * (UINT32)server->pointer_height;
        pointer.xorMaskData = server->pointer;
        update->pointer->PointerLarge(update->context, &pointer);
    } else {
        POINTER_SYSTEM_UPDATE pointer = { .type = SYSPTR_NULL };

        update->pointer->PointerSystem(update->context, &pointer);
    }
    update->EndPaint(update->context);
}

void
rdp_server_set_pointer_position(struct rdp_server *server, int output, int x, int y,
                                bool frame_follows)
{
    struct peer_context *peer_ctx = server->peer;
    POINTER_POSITION_UPDATE position;
    rdpUpdate *update;
    bool send;

    if (output < 0 || output >= server->n_wanted)
        return;
    if (output == server->pointer_output && x == server->pointer_local_x &&
        y == server->pointer_local_y)
        return;
    server->pointer_output = output;
    server->pointer_local_x = x;
    server->pointer_local_y = y;
    x += server->wanted[output].x;
    y += server->wanted[output].y;
    server->pointer_x = x;
    server->pointer_y = y;

    if (!peer_ctx || !peer_ctx->activated || peer_ctx->failed)
        return;
    peer_send_cursor_position(peer_ctx, frame_follows);
    g_mutex_lock(&peer_ctx->notes_lock);
    send = peer_ctx->server_moves_pointer;
    g_mutex_unlock(&peer_ctx->notes_lock);
    if (!send)
        return;

    position.xPos = (UINT32)MAX(x, 0);
    position.yPos = (UINT32)MAX(y, 0);
    update = peer_ctx->peer->context->update;
    update->BeginPaint(update->context);
    update->pointer->PointerPosition(update->context, &position);
    update->EndPaint(update->context);
}

void
rdp_server_set_pointer(struct rdp_server *server, const uint8_t *pixels, int stride, bool pq,
                       int width, int height, int hot_x, int hot_y)
{
    g_clear_pointer(&server->pointer, g_free);
    server->pointer_set = true;

    if (pixels && (width <= 0 || height <= 0 || width > MAX_POINTER_SIZE ||
                   height > MAX_POINTER_SIZE)) {
        g_warning("a %dx%d pointer cannot be sent; hiding it", width, height);
        pixels = NULL;
    }
    if (pixels) {
        server->pointer = g_malloc((size_t)width * 4 * (size_t)height);

        /* Pointer bitmaps are bottom-up, like a Windows DIB. B G R A in
         * memory is what the wire calls ARGB. Its alpha is straight, as in a
         * Windows icon: premultiplied colors make soft edges darker, a gray
         * fringe around a white outline. */
        for (int y = 0; y < height; y++) {
            const uint8_t *src = pixels + (size_t)y * (size_t)stride;
            uint8_t *dst = server->pointer + (size_t)(height - 1 - y) * (size_t)width * 4;

            for (int x = 0; x < width * 4; x += 4) {
                unsigned a = src[x + 3];

                for (int c = 0; c < 3; c++)
                    dst[x + c] = a ? (uint8_t)MIN(255u, (src[x + c] * 255u + a / 2) / a) : 0;
                dst[x + 3] = (uint8_t)a;
            }
        }
        /* shortcut: the white level, and whether the image is PQ at all, are
         * guessed from the image until the compositor's SDR white level is
         * known. */
        if (pq) {
            size_t count = (size_t)width * (size_t)height;
            float white = color_cursor_white(server->pointer, count);

            if (white > 0)
                color_pq_to_srgb(server->pointer, count, white);
        }
        server->pointer_width = width;
        server->pointer_height = height;
        server->pointer_hot_x = CLAMP(hot_x, 0, width - 1);
        server->pointer_hot_y = CLAMP(hot_y, 0, height - 1);
    }

    if (server->peer)
        peer_send_pointer(server->peer);
}

void
setup_input(rdpInput *input)
{
    input->SynchronizeEvent = on_synchronize_event;
    input->MouseEvent = on_mouse_event;
    input->ExtendedMouseEvent = on_extended_mouse_event;
    input->RelMouseEvent = on_rel_mouse_event;
    input->KeyboardEvent = on_keyboard_event;
    input->UnicodeKeyboardEvent = on_unicode_keyboard_event;
}
