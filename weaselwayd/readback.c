/*
 * See weaselwayd.h. Frames for a viewer without VAIL: read back from the GPU
 * into a pixel buffer object, and copied from there into gfxredir's shared
 * memory.
 *
 * The readback goes through GL rather than D3D12 directly: the frame is a
 * D3D12 shared handle, Mesa's d3d12 driver imports one as a dma-buf
 * (OpenSharedHandle underneath), and glReadPixels on it into a pixel buffer
 * object is the CopyTextureRegion + map a D3D12 presenter would do. Where the
 * context has ES 3.1, a compute shader stores the pixels into that buffer
 * instead, which is several times faster than d3d12's CopyTextureRegion.
 */

#define G_LOG_DOMAIN "weaselwayd"

#include <errno.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <glib-unix.h>

#include <GLES3/gl31.h>
#include <GLES2/gl2ext.h>
#include <xf86drm.h>

#include "copy.h"
#include "weaselwayd.h"

/* The compute shader the readback runs: it samples the imported frame and
 * stores the damaged rectangle straight into the pixel buffer, packed the way
 * the client's buffers hold it: 8 bits per channel, or with pack10 10 bits as
 * R10G10B10A2 (red in the low bits). Building it is what decides whether the
 * fast readback is available at all. */
GLuint
build_compute_readback(struct weaselwayd *p)
{
    static const char *src =
        "#version 310 es\n"
        "precision highp float;\n"
        "precision highp int;\n"
        "layout(local_size_x = 16, local_size_y = 16) in;\n"
        "layout(std430, binding = 0) buffer Dst { uint v[]; };\n"
        "uniform sampler2D src;\n"
        "uniform ivec2 origin;\n"
        "uniform ivec2 size;\n"
        "uniform int pitch;\n"
        "uniform int to_bgra;\n"
        "uniform int pack10;\n"
        "void main() {\n"
        "    ivec2 p = ivec2(gl_GlobalInvocationID.xy);\n"
        "    if (p.x >= size.x || p.y >= size.y) return;\n"
        "    vec4 c = texelFetch(src, origin + p, 0);\n"
        "    if (pack10 != 0) {\n"
        "        uvec3 q = uvec3(clamp(c.rgb, 0.0, 1.0) * 1023.0 + 0.5);\n"
        "        v[p.y * pitch + p.x] = q.r | q.g << 10 | q.b << 20 | 3u << 30;\n"
        "    } else {\n"
        "        v[p.y * pitch + p.x] = packUnorm4x8(to_bgra != 0 ? c.bgra : c);\n"
        "    }\n"
        "}\n";
    GLuint shader, program;
    GLint ok = 0, loc;

    /* An ES 3.0 context has no compute shaders; asking would only set an
     * error. */
    if (strstr((const char *)glGetString(GL_VERSION), "OpenGL ES 3.0"))
        return 0;

    shader = glCreateShader(GL_COMPUTE_SHADER);
    if (!shader)
        return 0;
    glShaderSource(shader, 1, &src, NULL);
    glCompileShader(shader);
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024] = {0};

        glGetShaderInfoLog(shader, (GLsizei)sizeof(log) - 1, NULL, log);
        g_warning("the compute readback shader did not build: %s", log);
        glDeleteShader(shader);
        return 0;
    }

    program = glCreateProgram();
    glAttachShader(program, shader);
    glLinkProgram(program);
    glDeleteShader(shader);
    glGetProgramiv(program, GL_LINK_STATUS, &ok);
    if (!ok) {
        g_warning("the compute readback program did not link");
        glDeleteProgram(program);
        return 0;
    }

    p->compute_origin = glGetUniformLocation(program, "origin");
    p->compute_size = glGetUniformLocation(program, "size");
    p->compute_pitch = glGetUniformLocation(program, "pitch");
    p->compute_bgra = glGetUniformLocation(program, "to_bgra");
    p->compute_pack10 = glGetUniformLocation(program, "pack10");
    loc = glGetUniformLocation(program, "src");
    glUseProgram(program);
    glUniform1i(loc, 0);
    glUseProgram(0);
    return program;
}

const char *
readback_path(const struct weaselwayd *p)
{
    return p->compute_prog ? "compute" : "glReadPixels";
}

/* R G B A as B G R A, for a GL that cannot read the latter. In place too. */
void
swap_red_blue(uint8_t *dst, const uint8_t *src, size_t pixels)
{
    for (size_t i = 0; i < pixels; i++, dst += 4, src += 4) {
        uint8_t r = src[0], b = src[2];

        dst[0] = b;
        dst[1] = src[1];
        dst[2] = r;
        dst[3] = src[3];
    }
}

/* The frame's pixels are where they belong: show them, and say so. */
void
frame_done(struct output *out)
{
    struct weaselwayd *p = out->p;
    struct readback *rb = &out->readback;
    gint64 done = g_get_monotonic_time();

    rdp_server_end_frame(p->rdp, &rb->frame, &rb->rect);
    p->frames++;
    out->frames++;

    out->stat_frames++;
    out->stat_ms += ms_since(rb->started, done);
    out->stat_pixels += (double)rb->rect.width * rb->rect.height;

    if (p->verbose)
        g_debug("output %d frame %u: %s buffer %" G_GUINT64_FORMAT ", %dx%d+%d+%d (%.1f%%) read "
                "back in %.2f ms (issue %.2f, fence %.2f, copy %.2f, %s)",
                out->index, out->frames, out->dumb ? "dumb" : "d3d12", rb->buffer_id,
                rb->rect.width, rb->rect.height, rb->rect.x, rb->rect.y,
                100.0 * rb->rect.width * rb->rect.height / ((double)out->width * out->height),
                ms_since(rb->started, done), ms_since(rb->started, rb->issued),
                ms_since(rb->issued, rb->landed), ms_since(rb->landed, done),
                out->dumb ? "dumb" : readback_path(p));
}

/* The frame did not make it; its part of the screen is still owed. */
void
frame_failed(struct output *out)
{
    struct readback *rb = &out->readback;

    rdp_server_cancel_frame(out->p->rdp, &rb->frame);
    add_damage(out, rb->rect.x, rb->rect.y, rb->rect.x + rb->rect.width,
               rb->rect.y + rb->rect.height);
}

/*
 * Issue the readback of @rect and return. Reading into a client pointer would
 * make the driver copy to a staging buffer, wait for the GPU, map and memcpy
 * before it returns. Reading into a pixel buffer object does not have to:
 * Mesa's d3d12 driver (weaselway's) issues a texture -> buffer copy and
 * returns. A fence says when the copy has landed, and the map after that does
 * not block.
 */
static gboolean on_readback_tick(gpointer data);
static gboolean on_readback_fence(gint fd, GIOCondition condition, gpointer data);

/*
 * A fence behind the commands issued so far, and something to wake the main
 * loop when it signals.
 *
 * With a descriptor that is the fence itself. The EGL fence has to be the one
 * that flushes the copy: d3d12 gives a fence asked for with nothing to flush
 * one of its own, that stands for no work. Without, a GL fence and a look at
 * it every millisecond, which is as fine as GLib's timeouts get; the fence of
 * a damage-sized readback takes about two.
 */
void
readback_arm(struct output *out)
{
    struct weaselwayd *p = out->p;
    struct readback *rb = &out->readback;

    rb->egl_sync = EGL_NO_SYNC;
    rb->sync = NULL;
    rb->fence_fd = -1;
    rb->fence_fired = false;

    if (p->fence_fds)
        rb->egl_sync = eglCreateSync(p->display, EGL_SYNC_NATIVE_FENCE_ANDROID, NULL);
    if (rb->egl_sync != EGL_NO_SYNC)
        rb->fence_fd = dup_native_fence_fd(p->display, rb->egl_sync);
    else
        rb->sync = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    glFlush();

    if (rb->fence_fd >= 0)
        rb->fence_watch = g_unix_fd_add(rb->fence_fd, G_IO_IN, on_readback_fence, out);
    out->readback_tick =
        g_timeout_add(rb->fence_fd >= 0 ? 1000 : 1, on_readback_tick, out);
}

static bool
readback_signalled(struct output *out)
{
    struct weaselwayd *p = out->p;
    struct readback *rb = &out->readback;
    GLenum status;

    /* The descriptor said so. Asked no further: it would be polled readable
     * again and again if the fence disagreed. */
    if (rb->fence_fired)
        return true;
    if (rb->egl_sync != EGL_NO_SYNC)
        return eglClientWaitSync(p->display, rb->egl_sync, 0, 0) == EGL_CONDITION_SATISFIED;

    status = glClientWaitSync(rb->sync, GL_SYNC_FLUSH_COMMANDS_BIT, 0);
    return status == GL_ALREADY_SIGNALED || status == GL_CONDITION_SATISFIED;
}

/* The readback is over, one way or another. */
void
readback_disarm(struct output *out)
{
    struct weaselwayd *p = out->p;
    struct readback *rb = &out->readback;

    g_clear_handle_id(&out->readback_tick, g_source_remove);
    g_clear_handle_id(&rb->fence_watch, g_source_remove);
    g_clear_fd(&rb->fence_fd, NULL);
    if (rb->egl_sync != EGL_NO_SYNC)
        eglDestroySync(p->display, rb->egl_sync);
    if (rb->sync)
        glDeleteSync(rb->sync);
    rb->egl_sync = EGL_NO_SYNC;
    rb->sync = NULL;
    rb->active = false;
}

bool
readback_begin(struct output *out)
{
    struct weaselwayd *p = out->p;
    struct readback *rb = &out->readback;
    struct import *import = find_import(out, out->buffer_id);
    size_t full_size = (size_t)out->width * (size_t)out->height * 4;

    if (!import)
        return false;
    glBindFramebuffer(GL_READ_FRAMEBUFFER, import->fbo);

    if (!out->pbo)
        glGenBuffers(1, &out->pbo);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, out->pbo);
    /* Sized for a whole frame once, so that no damage shape reallocates it. */
    if (out->pbo_size != full_size) {
        glBufferData(GL_PIXEL_PACK_BUFFER, (GLsizeiptr)full_size, NULL, GL_STREAM_READ);
        out->pbo_size = full_size;
    }

    /* Tightly packed at offset 0: the transfer is exactly the rect. */
    if (p->compute_prog) {
        glUseProgram(p->compute_prog);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, import->texture);
        glUniform2i(p->compute_origin, rb->rect.x, rb->rect.y);
        glUniform2i(p->compute_size, rb->rect.width, rb->rect.height);
        glUniform1i(p->compute_pitch, rb->rect.width);
        glUniform1i(p->compute_bgra, p->read_bgra ? 1 : 0);
        glUniform1i(p->compute_pack10, rdp_frame_10bit(rb->colorspace, rb->eotf) ? 1 : 0);
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, out->pbo);
        glDispatchCompute((GLuint)(rb->rect.width + 15) / 16,
                          (GLuint)(rb->rect.height + 15) / 16, 1);
        /* The pixels are read with a map of the buffer, after the fence. */
        glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT);
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, 0);
        glUseProgram(0);
    } else {
        glReadPixels(rb->rect.x, rb->rect.y, rb->rect.width, rb->rect.height,
                     p->read_bgra ? GL_BGRA_EXT : GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    }
    readback_arm(out);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);

    rb->issued = g_get_monotonic_time();
    rb->active = true;
    return true;
}

/* Once the fence has signalled: copy the rect out of the pixel buffer. */
static bool
readback_copy(struct output *out, uint8_t *pixels, size_t stride)
{
    const struct rdp_rect *rect = &out->readback.rect;
    size_t row_bytes = (size_t)rect->width * 4;
    const uint8_t *src;

    glBindBuffer(GL_PIXEL_PACK_BUFFER, out->pbo);
    src = glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, (GLsizeiptr)(row_bytes * (size_t)rect->height),
                           GL_MAP_READ_BIT);
    if (!src) {
        g_warning("mapping the readback buffer failed");
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
        return false;
    }

    pixels += (size_t)rect->y * stride + (size_t)rect->x * 4;
    if (out->p->read_bgra) {
        copy_frame_rows(pixels, stride, src, row_bytes, row_bytes, rect->height);
    } else {
        for (int y = 0; y < rect->height; y++)
            swap_red_blue(pixels + (size_t)y * stride, src + (size_t)y * row_bytes,
                          (size_t)rect->width);
    }

    glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    return true;
}

/* Called with every turn of the main loop: collect the readback if its fence
 * has signalled. */
void
readback_poll(struct output *out)
{
    struct weaselwayd *p = out->p;
    struct readback *rb = &out->readback;
    bool signalled;
    uint8_t *pixels;
    size_t stride;

    if (!rb->active)
        return;

    /* From @started, which is before readback_arm() set its timer: from
     * @issued the timer's tick could come a hair early and miss it. */
    signalled = readback_signalled(out);
    if (!signalled && g_get_monotonic_time() - rb->started < G_TIME_SPAN_SECOND)
        return;

    readback_disarm(out);

    if (rb->vail) {
        vail_landed(out, signalled);
        return;
    }
    if (!signalled) {
        g_warning("output %d: the readback did not finish within a second", out->index);
        frame_failed(out);
        return;
    }

    /* The screen changed size under the readback; all of the new one is
     * owed already. */
    if (rb->width != out->width || rb->height != out->height) {
        rdp_server_cancel_frame(p->rdp, &rb->frame);
        return;
    }

    /* The client may have left, or been resized, while the pixels were on
     * their way. Whoever comes next asks for the whole screen anyway. */
    pixels = rdp_server_frame_pixels(p->rdp, &rb->frame, &stride);
    if (!pixels)
        return;

    rb->landed = g_get_monotonic_time();
    if (readback_copy(out, pixels, stride))
        frame_done(out);
    else
        frame_failed(out);
}

/* A dumb-buffer frame (a compositor rendering without the GPU). The kernel
 * only hands out all of it, into a buffer that is kept between frames; what
 * goes on to the client is @rect. XRGB8888 is B, G, R, X in memory, as
 * wanted. */
bool
read_dumb(struct output *out, uint8_t *pixels, size_t stride, const struct rdp_rect *rect)
{
    struct drm_dxgdrm_read_pixels read = {
        .output = (uint32_t)out->index,
        .plane = DXGDRM_PLANE_PRIMARY,
    };
    size_t size = (size_t)out->pitch * (size_t)out->height;
    size_t offset = (size_t)rect->x * 4;

    if (out->dumb_size < size) {
        g_free(out->dumb_data);
        out->dumb_data = g_malloc(size);
        out->dumb_size = size;
    }
    read.size = (uint32_t)out->dumb_size;
    read.data = (uintptr_t)out->dumb_data;

    /* The plane may have moved on to another buffer since the frame was
     * fetched; the next fetch then says so. */
    if (drmIoctl(out->p->drm_fd, DRM_IOCTL_DXGDRM_READ_PIXELS + out->p->ioctl_offset, &read) ||
        (int)read.width != out->width || (int)read.height != out->height ||
        read.pitch < read.width * 4)
        return false;

    copy_frame_rows(pixels + (size_t)rect->y * stride + offset, stride,
                    out->dumb_data + (size_t)rect->y * read.pitch + offset, read.pitch,
                    (size_t)rect->width * 4, rect->height);
    return true;
}

/* The readback that is over takes this source with it (readback_disarm()),
 * and what is returned for a source that is gone does not matter. */
static gboolean
on_readback_tick(gpointer data)
{
    struct output *out = data;

    pump(out->p);
    return G_SOURCE_CONTINUE;
}

/* The fence has signalled. Once: the pump may already have started the next
 * readback, with a watch of its own. */
static gboolean
on_readback_fence(gint fd, GIOCondition condition, gpointer data)
{
    struct output *out = data;

    out->readback.fence_fired = true;
    out->readback.fence_watch = 0;
    pump(out->p);
    return G_SOURCE_REMOVE;
}
