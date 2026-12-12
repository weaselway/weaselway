/*
 * See rdp-private.h. The frames through gfxredir: a pool of N_BUFFERS
 * screen-sized buffers per output in the shared memory the client maps, the
 * gfxredir channel's caps, and the client's acks of presented buffers.
 */

#define G_LOG_DOMAIN "rdp"

#include "rdp-private.h"

void
rdp_rect_union(struct rdp_rect *into, const struct rdp_rect *rect)
{
    int x1 = MIN(into->x, rect->x);
    int y1 = MIN(into->y, rect->y);
    int x2 = MAX(into->x + into->width, rect->x + rect->width);
    int y2 = MAX(into->y + into->height, rect->y + rect->height);

    *into = (struct rdp_rect){ x1, y1, x2 - x1, y2 - y1 };
}

static bool
rect_contains(const struct rdp_rect *outer, const struct rdp_rect *inner)
{
    return inner->x >= outer->x && inner->y >= outer->y &&
           inner->x + inner->width <= outer->x + outer->width &&
           inner->y + inner->height <= outer->y + outer->height;
}

static void
buffer_add_stale(struct buffer *buffer, const struct rdp_rect *rect)
{
    if (buffer->is_stale) {
        rdp_rect_union(&buffer->stale, rect);
    } else {
        buffer->stale = *rect;
        buffer->is_stale = true;
    }
}

/* ------------------------------------------------------------------ */
/* The shared-memory pool                                             */
/* ------------------------------------------------------------------ */

static void
free_shared_memory(struct pool *pool)
{
    if (pool->shm_addr)
        munmap(pool->shm_addr, pool->shm_size);
    pool->shm_addr = NULL;
    pool->shm_size = 0;

    g_clear_fd(&pool->shm_fd, NULL);
    if (pool->shm_path)
        g_unlink(pool->shm_path);
    g_clear_pointer(&pool->shm_path, g_free);
    g_clear_pointer(&pool->shm_name, g_free);
}

/* A GUID-named file on the share; the client opens the section of that name. */
static bool
allocate_shared_memory(struct peer_context *peer_ctx, struct pool *pool, size_t size)
{
    g_autofree char *uuid = g_uuid_string_random();
    g_autofree char *name = g_strdup_printf("{%s}", uuid);
    g_autofree char *path = g_build_filename(peer_ctx->server->config.shm_dir, name, NULL);
    g_autofd int fd = g_open(path, O_CREAT | O_RDWR | O_EXCL | O_CLOEXEC, S_IWUSR | S_IRUSR);
    void *addr;

    if (fd < 0) {
        g_warning("cannot create %s: %s", path, g_strerror(errno));
        return false;
    }

    if (fallocate(fd, 0, 0, (off_t)size) < 0) {
        g_warning("cannot allocate %zu bytes of shared memory: %s", size, g_strerror(errno));
        goto fail;
    }

    addr = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (addr == MAP_FAILED) {
        g_warning("cannot map %zu bytes of shared memory: %s", size, g_strerror(errno));
        goto fail;
    }

    pool->shm_fd = g_steal_fd(&fd);
    pool->shm_addr = addr;
    pool->shm_size = size;
    pool->shm_name = g_steal_pointer(&name);
    pool->shm_path = g_steal_pointer(&path);
    g_message("allocated shared memory %s (%zu bytes)", pool->shm_name, size);
    return true;

fail:
    /* Nothing else knows the name, so it would stay on the share for good. */
    g_unlink(path);
    return false;
}

static void
destroy_pool(struct peer_context *peer_ctx, int output)
{
    GfxRedirServerContext *redir = peer_ctx->gfxredir;
    struct pool *pool = &peer_ctx->pools[output];

    if (!pool->created)
        return;

    /* A frame being written is about to lose the memory under it. */
    peer_ctx->server->outputs[output].generation++;

    if (redir) {
        GFXREDIR_CLOSE_POOL_PDU close_pool = { .poolId = POOL_ID(output) };

        for (int i = 0; i < N_BUFFERS; i++) {
            GFXREDIR_DESTROY_BUFFER_PDU destroy_buffer = { .bufferId = BUFFER_ID(output, i) };

            redir->DestroyBuffer(redir, &destroy_buffer);
        }
        redir->ClosePool(redir, &close_pool);
    }

    free_shared_memory(pool);

    /* Every present so far named a buffer that no longer exists. Their acks
     * may still arrive, or never; refuse to retire anything up to here. */
    g_mutex_lock(&peer_ctx->notes_lock);
    pool->present_id_floor = peer_ctx->last_present_id;
    pool->n_acked = 0;
    g_mutex_unlock(&peer_ctx->notes_lock);

    memset(pool->buffers, 0, sizeof(pool->buffers));
    pool->created = false;
    pool->next_buffer = 0;
    pool->last_written = -1;
    pool->writing = -1;
    pool->n_presents_inflight = 0;
}

void
destroy_pools(struct peer_context *peer_ctx, int from)
{
    for (int i = from; i < RDP_MAX_OUTPUTS; i++)
        destroy_pool(peer_ctx, i);
}

/* weaselway's gfxredir formats, 10 bits per channel in the memory layout of
 * DXGI's R10G10B10A2 with BT.2020 primaries. The viewer knows them. */
#define WW_GFXREDIR_FORMAT_2101010_PQ_2020 0x57570001
#define WW_GFXREDIR_FORMAT_2101010_G22_2020 0x57570002

static uint32_t
frame_format(uint32_t colorspace, uint32_t eotf)
{
    if (eotf == 2)
        return WW_GFXREDIR_FORMAT_2101010_PQ_2020;
    if (rdp_frame_10bit(colorspace, eotf))
        return WW_GFXREDIR_FORMAT_2101010_G22_2020;
    return GFXREDIR_BUFFER_PIXEL_FORMAT_ARGB_8888;
}

/* Create the output's pool and its buffers at the screen's size and in the
 * frame's format, once and on a change. The format comes with CreateBuffer,
 * so no present can reach the client ahead of it. */
static bool
ensure_pool(struct peer_context *peer_ctx, int output, int width, int height, uint32_t format)
{
    GfxRedirServerContext *redir = peer_ctx->gfxredir;
    struct pool *pool = &peer_ctx->pools[output];
    /* Rows a multiple of 256 bytes: the client can then copy them on the GPU
     * straight out of the pool (D3D12's placed-footprint pitch). */
    int stride = (width * 4 + 255) & ~255;
    size_t size = (size_t)stride * (size_t)height;
    /* Buffers are a whole number of pages apart: the pool is a mapped file,
     * so its length has to be page aligned (fallocate on the share rejects
     * anything else), and it keeps the row copies between two buffers equally
     * aligned on both sides. The client is told the offsets. */
    size_t page_size = (size_t)sysconf(_SC_PAGESIZE);
    size_t buffer_pitch = (size + page_size - 1) & ~(page_size - 1);
    size_t pool_size = buffer_pitch * N_BUFFERS;
    g_autofree gunichar2 *section_name = NULL;
    glong section_name_length = 0;
    GFXREDIR_OPEN_POOL_PDU open_pool = { 0 };

    if (width <= 0 || height <= 0)
        return false;

    if (pool->created && pool->width == width && pool->height == height &&
        pool->format == format)
        return true;

    destroy_pool(peer_ctx, output);

    if (!allocate_shared_memory(peer_ctx, pool, pool_size))
        return false;

    /* The section name is UTF-16 on the wire, counted with its terminator. */
    section_name = g_utf8_to_utf16(pool->shm_name, -1, NULL, &section_name_length, NULL);

    open_pool.poolId = POOL_ID(output);
    open_pool.poolSize = pool_size;
    open_pool.sectionNameLength = (UINT32)section_name_length + 1;
    open_pool.sectionName = section_name;
    if (!section_name || redir->OpenPool(redir, &open_pool) != CHANNEL_RC_OK) {
        g_warning("gfxredir OpenPool failed");
        free_shared_memory(pool);
        return false;
    }

    for (int i = 0; i < N_BUFFERS; i++) {
        GFXREDIR_CREATE_BUFFER_PDU create_buffer = {
            .poolId = POOL_ID(output),
            .bufferId = BUFFER_ID(output, i),
            .offset = (size_t)i * buffer_pitch,
            .stride = (UINT32)stride,
            .width = (UINT32)width,
            .height = (UINT32)height,
            .format = format,
        };

        if (redir->CreateBuffer(redir, &create_buffer) != CHANNEL_RC_OK) {
            GFXREDIR_CLOSE_POOL_PDU close_pool = { .poolId = POOL_ID(output) };

            g_warning("gfxredir CreateBuffer failed");
            redir->ClosePool(redir, &close_pool);
            free_shared_memory(pool);
            return false;
        }

        pool->buffers[i] = (struct buffer){ .offset = (size_t)i * buffer_pitch };
    }

    pool->created = true;
    pool->width = width;
    pool->height = height;
    pool->format = format;
    pool->stride = stride;
    pool->next_buffer = 0;
    /* Nothing has been written, so there is nothing to copy from either; the
     * first frame is a full one. */
    pool->last_written = -1;
    pool->writing = -1;
    pool->n_presents_inflight = 0;
    g_message("gfxredir pool %d created: %d buffers of %dx%d, format 0x%x, %zu bytes", output,
              N_BUFFERS, width, height, format, pool_size);
    return true;
}

static void
copy_between_buffers(struct pool *pool, int src_index, int dst_index, const struct rdp_rect *rect)
{
    uint8_t *base = pool->shm_addr;
    const uint8_t *src = base + pool->buffers[src_index].offset;
    uint8_t *dst = base + pool->buffers[dst_index].offset;
    size_t stride = (size_t)pool->stride;
    size_t offset = (size_t)rect->y * stride + (size_t)rect->x * 4;

    copy_frame_rows(dst + offset, stride, src + offset, stride, (size_t)rect->width * 4,
                    rect->height);
}

/*
 * A buffer the client is not reading, or -1.
 *
 * Among the free ones the buffer that is missing the least wins, and the
 * round-robin cursor only breaks ties. The most recently written one is
 * missing nothing, and it is free again as soon as the client has acked it, so
 * a client that acks within a frame keeps getting the same buffer and nothing
 * is copied between buffers at all.
 */
static int
acquire_buffer(struct pool *pool)
{
    int best = -1;
    int64_t best_area = 0;

    for (int n = 0; n < N_BUFFERS; n++) {
        int i = (pool->next_buffer + n) % N_BUFFERS;
        const struct buffer *buffer = &pool->buffers[i];
        int64_t area;

        if (buffer->in_flight)
            continue;

        if (i == pool->last_written) {
            best = i;
            break;
        }

        area = buffer->is_stale ? (int64_t)buffer->stale.width * buffer->stale.height : 0;
        if (best < 0 || area < best_area) {
            best = i;
            best_area = area;
        }
    }

    if (best >= 0)
        pool->next_buffer = (best + 1) % N_BUFFERS;
    return best;
}

/* The pool of the frame, NULL if the frame is over. */
static struct pool *
frame_pool(struct rdp_server *server, const struct rdp_frame *frame)
{
    struct peer_context *peer_ctx = server->peer;
    struct pool *pool;

    if (!peer_ctx || frame->output < 0 || frame->output >= RDP_MAX_OUTPUTS ||
        frame->generation != server->outputs[frame->output].generation)
        return NULL;
    pool = &peer_ctx->pools[frame->output];
    if (!pool->created || frame->index < 0 || frame->index != pool->writing)
        return NULL;
    return pool;
}

bool
rdp_server_begin_frame(struct rdp_server *server, int output, const struct rdp_rect *rect,
                       uint32_t colorspace, uint32_t eotf, struct rdp_frame *frame)
{
    struct peer_context *peer_ctx = server->peer;
    struct pool *pool;
    struct buffer *buffer;
    int index;

    if (rdp_server_state(server, output) != RDP_READY)
        return false;

    if (!ensure_pool(peer_ctx, output, server->outputs[output].screen_width,
                     server->outputs[output].screen_height, frame_format(colorspace, eotf))) {
        peer_fail(peer_ctx, "The shared-memory pool could not be created.");
        return false;
    }

    pool = &peer_ctx->pools[output];
    index = acquire_buffer(pool);
    if (index < 0)
        return false;
    buffer = &pool->buffers[index];

    /* Bring the buffer up to date before writing into it: it missed every
     * frame that went to another one. Nothing to do where @rect covers the
     * hole, which in steady state it nearly always does -- the damage lands
     * in much the same place every frame. */
    if (buffer->is_stale && pool->last_written >= 0 && pool->last_written != index &&
        !rect_contains(rect, &buffer->stale))
        copy_between_buffers(pool, pool->last_written, index, &buffer->stale);
    buffer->is_stale = false;

    pool->writing = index;
    frame->generation = server->outputs[output].generation;
    frame->output = output;
    frame->index = index;
    return true;
}

uint8_t *
rdp_server_frame_pixels(struct rdp_server *server, const struct rdp_frame *frame, size_t *stride)
{
    struct pool *pool = frame_pool(server, frame);

    if (!pool)
        return NULL;
    *stride = (size_t)pool->stride;
    return (uint8_t *)pool->shm_addr + pool->buffers[frame->index].offset;
}

void
rdp_server_cancel_frame(struct rdp_server *server, const struct rdp_frame *frame)
{
    struct pool *pool = frame_pool(server, frame);

    if (!pool)
        return;

    /* The buffer was brought up to date except for the frame's rect, where
     * begin_frame skips the copy, and then not written. Every caller owes
     * that rect again, or the whole screen, and the frame that sends it marks
     * it stale here. */
    pool->writing = -1;
}

/* Publish a buffer whose pixels are in shared memory. Any earlier and the
 * client would upload pixels that are not there yet, and @last_written would
 * name a buffer with a hole in it, which the stale copies would then spread
 * to the others. */
void
rdp_server_end_frame(struct rdp_server *server, const struct rdp_frame *frame,
                     const struct rdp_rect *rect)
{
    struct pool *pool = frame_pool(server, frame);
    struct peer_context *peer_ctx = server->peer;
    GFXREDIR_PRESENT_BUFFER_PDU present = { 0 };
    RECTANGLE_32 opaque_rect;
    struct buffer *buffer;

    if (!pool)
        return;

    buffer = &pool->buffers[frame->index];
    pool->writing = -1;

    /* This buffer is now current; every other one is missing this frame. */
    pool->last_written = frame->index;
    for (int i = 0; i < N_BUFFERS; i++) {
        if (i != frame->index)
            buffer_add_stale(&pool->buffers[i], rect);
    }

    opaque_rect.left = (UINT32)rect->x;
    opaque_rect.top = (UINT32)rect->y;
    opaque_rect.width = (UINT32)rect->width;
    opaque_rect.height = (UINT32)rect->height;

    present.timestamp = 0; /* no A/V sync on the client */
    present.presentId = ++peer_ctx->last_present_id;
    present.windowId = (UINT64)frame->output;
    present.bufferId = BUFFER_ID(frame->output, frame->index);
    present.orientation = 0;
    present.targetWidth = (UINT32)pool->width;
    present.targetHeight = (UINT32)pool->height;
    present.dirtyRect = opaque_rect;
    present.numOpaqueRects = 1;
    present.opaqueRects = &opaque_rect;

    if (peer_ctx->gfxredir->PresentBuffer(peer_ctx->gfxredir, &present) != CHANNEL_RC_OK) {
        g_warning("gfxredir PresentBuffer failed");
        return;
    }

    buffer->in_flight = true;
    buffer->present_id = present.presentId;
    pool->n_presents_inflight++;
    flush_channels(peer_ctx);

    if (server->config.verbose)
        g_debug("present %llu: output %d buffer %d, %dx%d+%d+%d, %d in flight",
                (unsigned long long)present.presentId, frame->output, frame->index, rect->width,
                rect->height, rect->x, rect->y, pool->n_presents_inflight);
}

/* ------------------------------------------------------------------ */
/* gfxredir                                                           */
/* ------------------------------------------------------------------ */

/* Channel thread. */
static void
gfxredir_reject_caps(struct peer_context *peer_ctx, const char *reason)
{
    g_mutex_lock(&peer_ctx->notes_lock);
    peer_ctx->gfxredir_caps_error = reason;
    g_mutex_unlock(&peer_ctx->notes_lock);
    wake(peer_ctx->server);
}

/* Channel thread. */
static UINT
gfxredir_legacy_caps(GfxRedirServerContext *context, const GFXREDIR_LEGACY_CAPS_PDU *caps)
{
    gfxredir_reject_caps(context->custom, "The client only speaks gfxredir v1; v2 is required.");
    return CHANNEL_RC_OK;
}

/* Channel thread. */
static UINT
gfxredir_caps_advertise(GfxRedirServerContext *context,
                        const GFXREDIR_CAPS_ADVERTISE_PDU *advertise)
{
    struct peer_context *peer_ctx = context->custom;
    const GFXREDIR_CAPS_HEADER *current = (const GFXREDIR_CAPS_HEADER *)advertise->caps;
    const GFXREDIR_CAPS_HEADER *selected = NULL;
    uint32_t selected_version = 0;
    uint32_t length = advertise->length;
    GFXREDIR_CAPS_CONFIRM_PDU confirm = { 0 };

    while (length >= sizeof(GFXREDIR_CAPS_HEADER)) {
        if (current->signature != GFXREDIR_CAPS_SIGNATURE)
            return ERROR_INVALID_DATA;
        /* A zero length would loop here forever. */
        if (current->length < sizeof(GFXREDIR_CAPS_HEADER) || current->length > length)
            return ERROR_INVALID_DATA;
        if (current->version >= selected_version) {
            selected = current;
            selected_version = current->version;
        }
        length -= current->length;
        current = (const GFXREDIR_CAPS_HEADER *)((const BYTE *)current + current->length);
    }

    if (!selected || selected_version < GFXREDIR_CAPS_VERSION2_0) {
        gfxredir_reject_caps(peer_ctx, "The client offered no gfxredir v2 caps.");
        return CHANNEL_RC_OK;
    }

    confirm.version = selected->version;
    confirm.length = selected->length;
    confirm.capsData = (const BYTE *)(selected + 1);
    context->GraphicsRedirectionCapsConfirm(context, &confirm);

    g_atomic_int_set(&peer_ctx->gfxredir_activated, 1);
    g_message("gfxredir activated (caps v0x%x)", (unsigned)selected->version);

    /* The client's screen is empty; fill it without waiting for damage. */
    g_mutex_lock(&peer_ctx->notes_lock);
    peer_ctx->gfxredir_present_requested = true;
    g_mutex_unlock(&peer_ctx->notes_lock);
    wake(peer_ctx->server);
    return CHANNEL_RC_OK;
}

/* Channel thread. */
static UINT
gfxredir_present_buffer_ack(GfxRedirServerContext *context,
                            const GFXREDIR_PRESENT_BUFFER_ACK_PDU *ack)
{
    struct peer_context *peer_ctx = context->custom;
    struct pool *pool;

    if (ack->windowId >= RDP_MAX_OUTPUTS)
        return CHANNEL_RC_OK;
    pool = &peer_ctx->pools[ack->windowId];

    g_mutex_lock(&peer_ctx->notes_lock);
    /* An ack at or below the floor is for a pool that is gone. We never have
     * more presents outstanding than buffers, so there is always room. */
    if (ack->presentId > pool->present_id_floor && pool->n_acked < N_BUFFERS)
        pool->acked[pool->n_acked++] = ack->presentId;
    g_mutex_unlock(&peer_ctx->notes_lock);
    wake(peer_ctx->server);
    return CHANNEL_RC_OK;
}

/* The main-loop half of the three callbacks above. */
void
gfxredir_dispatch(struct peer_context *peer_ctx)
{
    uint64_t acked[RDP_MAX_OUTPUTS][N_BUFFERS];
    int n_acked[RDP_MAX_OUTPUTS];
    const char *caps_error;
    bool present_requested;

    g_mutex_lock(&peer_ctx->notes_lock);
    caps_error = peer_ctx->gfxredir_caps_error;
    peer_ctx->gfxredir_caps_error = NULL;
    present_requested = peer_ctx->gfxredir_present_requested;
    peer_ctx->gfxredir_present_requested = false;
    for (int o = 0; o < RDP_MAX_OUTPUTS; o++) {
        n_acked[o] = peer_ctx->pools[o].n_acked;
        memcpy(acked[o], peer_ctx->pools[o].acked, sizeof(acked[o]));
        peer_ctx->pools[o].n_acked = 0;
    }
    g_mutex_unlock(&peer_ctx->notes_lock);

    if (caps_error) {
        peer_fail(peer_ctx, caps_error);
        return;
    }

    /* The acked buffers are ours to write again. */
    for (int o = 0; o < RDP_MAX_OUTPUTS; o++) {
        struct pool *pool = &peer_ctx->pools[o];

        for (int a = 0; a < n_acked[o]; a++) {
            for (int i = 0; i < N_BUFFERS; i++) {
                struct buffer *buffer = &pool->buffers[i];

                if (buffer->in_flight && buffer->present_id == acked[o][a]) {
                    buffer->in_flight = false;
                    pool->n_presents_inflight--;
                    break;
                }
            }
        }
    }

    if (present_requested) {
        peer_ctx->gfxredir_caps_deadline = 0;
        request_full(peer_ctx->server);
    }

    if (peer_ctx->gfxredir_caps_deadline &&
        g_get_monotonic_time() > peer_ctx->gfxredir_caps_deadline &&
        !g_atomic_int_get(&peer_ctx->gfxredir_activated)) {
        peer_ctx->gfxredir_caps_deadline = 0;
        peer_fail(peer_ctx, "The client did not open the gfxredir channel. It has to be "
                            "weaselway's sdl-freerdp, started with /wslgsharedmemorypath.");
    }
}

void
setup_gfxredir(struct peer_context *peer_ctx)
{
    GfxRedirServerContext *redir = gfxredir_server_context_new(peer_ctx->vcm);

    if (!redir) {
        peer_fail(peer_ctx, "The gfxredir channel could not be created.");
        return;
    }

    redir->custom = peer_ctx;
    redir->GraphicsRedirectionLegacyCaps = gfxredir_legacy_caps;
    redir->GraphicsRedirectionCapsAdvertise = gfxredir_caps_advertise;
    redir->PresentBufferAck = gfxredir_present_buffer_ack;

    if (redir->Open(redir) != CHANNEL_RC_OK) {
        gfxredir_server_context_free(redir);
        peer_fail(peer_ctx, "The gfxredir channel could not be opened.");
        return;
    }

    peer_ctx->gfxredir = redir;
    peer_ctx->gfxredir_caps_deadline = g_get_monotonic_time() + MS(GFXREDIR_CAPS_TIMEOUT_MS);
    g_message("gfxredir channel opened, waiting for the client's caps");
}
