/*
 * See weaselwayd.h. A viewer that can share textures with the VM gets no
 * readback. Per output it makes two textures on its GPU and shares them with
 * the VM (D3DKMTDuplicateHandle; dxgdrm's DXGDRM_CLAIM_HOST_RESOURCE takes
 * them), and each frame's damage is copied into the one it does not show
 * (present_vail).
 */

#define G_LOG_DOMAIN "weaselwayd"

#include <errno.h>
#include <string.h>
#include <unistd.h>

#include <xf86drm.h>

#include "weaselwayd.h"

static gboolean on_vail_wait(gpointer data);

void
destroy_ring(struct output *out)
{
    struct ring *ring = &out->ring;

    for (int i = 0; i < 2; i++) {
        struct ring_texture *t = &ring->textures[i];

        glDeleteFramebuffers(1, &t->fbo);
        glDeleteTextures(1, &t->texture);
        if (t->image != EGL_NO_IMAGE)
            eglDestroyImage(out->p->display, t->image);
    }
    memset(ring, 0, sizeof(*ring));
}

/*
 * Frees the client's textures now, not on the next frame, which may never
 * come. Mesa keeps two references after the GL objects are gone: its
 * framebuffer state holds the last texture blitted to until a draw sets
 * another framebuffer, and d3d12 holds the command lists' resources until a
 * sync wait on the context (glFinish() waits without the context).
 */
void
free_ring(struct output *out)
{
    struct weaselwayd *p = out->p;
    GLsync sync;

    if (out->ring.ready)
        g_message("output %d: the client left, its textures are freed", out->index);
    destroy_ring(out);

    if (!p->spare_fb) {
        glGenRenderbuffers(1, &p->spare_rb);
        glBindRenderbuffer(GL_RENDERBUFFER, p->spare_rb);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, 1, 1);
        glGenFramebuffers(1, &p->spare_fb);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, p->spare_fb);
        glFramebufferRenderbuffer(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER,
                                  p->spare_rb);
    }
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, p->spare_fb);
    glClear(GL_COLOR_BUFFER_BIT);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);

    sync = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    glClientWaitSync(sync, GL_SYNC_FLUSH_COMMANDS_BIT, UINT64_MAX);
    glDeleteSync(sync);
}

/* Claim one of the client's textures and make it something to blit to. */
static bool
import_ring_texture(struct output *out, struct ring_texture *t, uint64_t token)
{
    struct weaselwayd *p = out->p;
    struct ring *ring = &out->ring;
    struct drm_dxgdrm_claim_host_resource claim = { .token = token };

    if (drmIoctl(p->drm_fd, DRM_IOCTL_DXGDRM_CLAIM_HOST_RESOURCE, &claim)) {
        g_warning("output %d: cannot claim the client's texture: %s", out->index,
                  g_strerror(errno));
        return false;
    }

    EGLAttrib attribs[] = {
        EGL_WIDTH, ring->width,
        EGL_HEIGHT, ring->height,
        EGL_LINUX_DRM_FOURCC_EXT, RING_FORMAT,
        EGL_DMA_BUF_PLANE0_FD_EXT, claim.fd,
        EGL_DMA_BUF_PLANE0_OFFSET_EXT, 0,
        EGL_DMA_BUF_PLANE0_PITCH_EXT, (EGLAttrib)ring->width * 4,
        EGL_NONE,
    };
    t->image = eglCreateImage(p->display, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, attribs);
    close(claim.fd);
    if (t->image == EGL_NO_IMAGE) {
        g_warning("output %d: importing the client's texture failed (0x%x)", out->index,
                  eglGetError());
        return false;
    }

    glGenTextures(1, &t->texture);
    glBindTexture(GL_TEXTURE_2D, t->texture);
    image_target_texture_2d(GL_TEXTURE_2D, t->image);
    glGenFramebuffers(1, &t->fbo);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, t->fbo);
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t->texture,
                           0);
    if (glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        g_warning("output %d: the client's texture is not a framebuffer", out->index);
        return false;
    }
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
    t->stale = (struct rdp_rect){ 0, 0, ring->width, ring->height };
    return true;
}

/* Textures for the screen as it is now, from the client of @session; until
 * they are there, false. */
static bool
get_ring(struct output *out, uint64_t session)
{
    struct weaselwayd *p = out->p;
    struct ring *ring = &out->ring;
    uint64_t tokens[2];

    if (ring->session != session || ring->width != out->width ||
        ring->height != out->height || ring->luid_low != out->luid_low ||
        ring->luid_high != out->luid_high) {
        destroy_ring(out);
        *ring = (struct ring){
            .session = session,
            .generation = ++p->ring_generations,
            .width = out->width,
            .height = out->height,
            .luid_low = out->luid_low,
            .luid_high = out->luid_high,
            .shown = -1,
            .presented = -1,
            .target_sent = g_get_monotonic_time(),
        };
        rdp_server_vail_target(p->rdp, out->index, ring->generation, ring->width, ring->height,
                               RING_FORMAT, ring->luid_low, ring->luid_high);
        return false;
    }
    if (ring->ready)
        return true;

    if (!rdp_server_vail_take_buffers(p->rdp, out->index, ring->generation, tokens))
        return false;
    if (!import_ring_texture(out, &ring->textures[0], tokens[0]) ||
        !import_ring_texture(out, &ring->textures[1], tokens[1])) {
        destroy_ring(out);
        rdp_server_vail_fail(p->rdp, "cannot take the client's textures");
        return false;
    }
    ring->ready = true;
    g_message("output %d: frames go to the client's textures (%dx%d)", out->index, ring->width,
              ring->height);
    return true;
}

/* How long frames wait for the client's textures before they go through
 * gfxredir: a client that takes VAIL frames then never needs a gfxredir
 * pool. It sends its textures within milliseconds, or a token of 0. */
#define VAIL_WAIT_US (2 * G_TIME_SPAN_SECOND)

/* The ring's textures are on their way: true while the damage should wait
 * for them. */
static bool
vail_wait(struct output *out)
{
    struct ring *ring = &out->ring;
    gint64 waited = g_get_monotonic_time() - ring->target_sent;

    if (ring->wait_expired)
        return false;
    if (waited >= VAIL_WAIT_US) {
        g_message("output %d: the client's textures have not come within %d s, frames go "
                  "through gfxredir until they do",
                  out->index, (int)(VAIL_WAIT_US / G_TIME_SPAN_SECOND));
        ring->wait_expired = true;
        return false;
    }
    if (!out->vail_wait_timer)
        out->vail_wait_timer =
            g_timeout_add((guint)((VAIL_WAIT_US - waited) / 1000) + 1, on_vail_wait, out);
    return true;
}

/* Show the damage on screen through the client's textures: copy it, and what
 * else that texture lacks, into the one the client does not show. It is
 * presented once the copy has landed (vail_landed()). True as well while the
 * textures are on their way and the damage waits for them (vail_wait()).
 * False to read it back instead: the client takes no VAIL frames, or its
 * textures did not come. */
bool
present_vail(struct output *out)
{
    struct weaselwayd *p = out->p;
    struct ring *ring = &out->ring;
    struct readback *rb = &out->readback;
    uint64_t session = rdp_server_vail_session(p->rdp);
    struct import *import = find_import(out, out->buffer_id);
    struct ring_texture *t;
    struct rdp_rect rect;
    int w;

    /* A ring of an earlier session is gone already: pump() frees it. One
     * for an adapter the frame no longer names is replaced by get_ring(). */
    if (!session || (!out->luid_low && !out->luid_high) || !import)
        return false;
    if (!get_ring(out, session))
        return rdp_server_vail_session(p->rdp) == session && vail_wait(out);

    /* Not in flight any more, or the state would not be RDP_READY. */
    if (ring->presented >= 0)
        ring->shown = ring->presented;
    w = ring->shown == 0 ? 1 : 0;
    t = &ring->textures[w];

    rect = out->pending_rect;
    if (t->stale.width > 0)
        rdp_rect_union(&rect, &t->stale);
    rb->started = g_get_monotonic_time();
    glBindFramebuffer(GL_READ_FRAMEBUFFER, import->fbo);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, t->fbo);
    glBlitFramebuffer(rect.x, rect.y, rect.x + rect.width, rect.y + rect.height, rect.x, rect.y,
                      rect.x + rect.width, rect.y + rect.height, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);

    rb->vail = true;
    rb->vail_index = w;
    rb->vail_generation = ring->generation;
    rb->rect = rect;
    rb->damage = out->pending_rect;
    rb->colorspace = out->colorspace;
    rb->eotf = out->eotf;
    readback_arm(out);
    rb->issued = g_get_monotonic_time();
    rb->active = true;
    out->pending = false;
    return true;
}

/* The copy present_vail() issued has landed, or @signalled false, has not
 * within a second: present the texture, or keep its damage owed. */
void
vail_landed(struct output *out, bool signalled)
{
    struct weaselwayd *p = out->p;
    struct ring *ring = &out->ring;
    struct readback *rb = &out->readback;
    struct ring_texture *t, *other;
    const struct rdp_rect *d = &rb->damage;

    if (!signalled)
        g_warning("output %d: the copy into the client's texture did not finish within a second",
                  out->index);
    /* Or the client left meanwhile, or its state is no longer RDP_READY. */
    if (!signalled || !ring->ready || ring->generation != rb->vail_generation ||
        !rdp_server_vail_present(p->rdp, out->index,
                                 (uint64_t)ring->generation << 8 | rb->vail_index, &rb->rect,
                                 rb->colorspace, rb->eotf)) {
        add_damage(out, d->x, d->y, d->x + d->width, d->y + d->height);
        return;
    }

    t = &ring->textures[rb->vail_index];
    other = &ring->textures[!rb->vail_index];
    t->stale = (struct rdp_rect){ 0 };
    if (other->stale.width > 0)
        rdp_rect_union(&other->stale, d);
    else
        other->stale = *d;

    ring->presented = rb->vail_index;
    out->vail_shown = true;
    p->frames++;
    out->frames++;
    out->stat_frames++;
    out->stat_ms += ms_since(rb->started, g_get_monotonic_time());
    out->stat_pixels += (double)rb->rect.width * rb->rect.height;
}

static gboolean
on_vail_wait(gpointer data)
{
    struct output *out = data;

    out->vail_wait_timer = 0;
    pump(out->p);
    return G_SOURCE_REMOVE;
}
