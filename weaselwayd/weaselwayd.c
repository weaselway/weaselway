/*
 * weaselwayd: the userspace half of dxgdrm's virtual display.
 *
 * The compositor scans out to dxgdrm's KMS node. This waits for its commits
 * and hands the damaged part of each frame to the Windows client (rdp.c):
 * copied on the GPU into textures the client shares with the VM (vail.c), or
 * read back into gfxredir shared memory (readback.c). The client's mouse and
 * keyboard come back as uinput devices (input.c). Each of dxgdrm's outputs is
 * one monitor of the client's, and is fetched and presented on its own.
 *
 * One thread running a GLib main loop: the DRM node (readable when there is a
 * commit to fetch), the RDP server's source, the fences of the readbacks that
 * are outstanding, and the session's clipboard on D-Bus (selection.c).
 */

#define G_LOG_DOMAIN "weaselwayd"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <unistd.h>

#include <gio/gio.h>
#include <glib-unix.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES3/gl31.h>
#include <GLES2/gl2ext.h>
#include <gbm.h>
#include <xf86drm.h>
#include <drm_fourcc.h>

#include "copy.h"
#include "dxgdrm_drm.h"
#include "inhibit.h"
#include "input.h"
#include "log.h"
#include "placeholder.h"
#include "rdp.h"
#include "screens-wayland.h"
#include "selection.h"
#include "weaselwayd.h"

/* Set to 1 to look at the readback's fence every millisecond instead of
 * waiting on its descriptor, for when a stall has to be pinned on that. */
#define NO_FENCE_FD_ENV "WEASELWAY_NO_FENCE_FD"

/* See weaselwayd.h. */
void (*image_target_texture_2d)(GLenum target, void *image);
EGLint (*dup_native_fence_fd)(EGLDisplay display, EGLSync sync);

/* wulkan's driver has dxgdrm's presenter ioctls at its numbers plus an offset, with
 * one more flag and field; see proto/wulkan_display.h in wulkand. */
#define WULKAN_IOCTL_OFFSET 0x20
/* The primary plane shows the texture @host_res of wulkan-host.exe. */
#define WULKAN_FRAME_HOST (1 << 7)
struct wulkan_get_frame {
    struct drm_dxgdrm_get_frame base;
    uint32_t host_res;
    uint32_t pad;
};
#define WULKAN_IOCTL_GET_FRAME \
    DRM_IOWR(DRM_COMMAND_BASE + DRM_DXGDRM_GET_FRAME + WULKAN_IOCTL_OFFSET, struct wulkan_get_frame)

/* The render node of dxgdrm, or of wulkan. dxgdrm is matched on the driver
 * name, as Mesa does; wulkan has virtio_gpu's name, but its own description. */
static bool
open_display(struct weaselwayd *p, GError **error)
{
    for (int i = 128; i < 128 + 16; i++) {
        g_autofree char *path = g_strdup_printf("/dev/dri/renderD%d", i);
        g_autofd int fd = open(path, O_RDWR | O_CLOEXEC);
        drmVersionPtr version;
        bool dxgdrm;

        if (fd < 0)
            continue;

        version = drmGetVersion(fd);
        dxgdrm = version && !strcmp(version->name, "dxgdrm");
        p->wulkan = version && !strcmp(version->desc, "Venus for WSL2");
#ifdef DXGDRM_SHIFT_VBLANK_PERIOD
        p->vblank_period = p->wulkan || (dxgdrm && (version->version_major > 1 ||
                                                    version->version_minor >= 4));
#endif
        p->hdr_driver = p->wulkan || (dxgdrm && (version->version_major > 1 ||
                                                 version->version_minor >= 5));
        drmFreeVersion(version);
        if (dxgdrm || p->wulkan) {
            g_message("using %s%s", path, p->wulkan ? " (wulkan)" : "");
            /* The number is the lowest byte of an ioctl. */
            p->ioctl_offset = p->wulkan ? WULKAN_IOCTL_OFFSET : 0;
            p->drm_fd = g_steal_fd(&fd);
            return true;
        }
    }

    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
                        "no dxgdrm or wulkan render node -- is the module loaded?");
    return false;
}

static bool
init_egl(struct weaselwayd *p, GError **error)
{
    /* Our Mesa lowers the GPU priority of every other process on WSL, and
     * keeps contexts that ask for high priority at the default. */
    EGLint attribs[] = {
        EGL_CONTEXT_PRIORITY_LEVEL_IMG, EGL_CONTEXT_PRIORITY_HIGH_IMG,
        EGL_CONTEXT_MAJOR_VERSION, 3,
        EGL_CONTEXT_MINOR_VERSION, 1,
        EGL_NONE,
    };
    const EGLint *context_attribs;
    const char *extensions;
    EGLint major, minor, priority = 0;

    p->gbm = gbm_create_device(p->drm_fd);
    if (!p->gbm) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED, "gbm_create_device failed");
        return false;
    }

    p->display = eglGetPlatformDisplay(EGL_PLATFORM_GBM_KHR, p->gbm, NULL);
    if (p->display == EGL_NO_DISPLAY || !eglInitialize(p->display, &major, &minor)) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED,
                    "no EGL display on the gbm device (0x%x)", eglGetError());
        return false;
    }

    extensions = eglQueryString(p->display, EGL_EXTENSIONS);
    if (!strstr(extensions, "EGL_EXT_image_dma_buf_import") ||
        !strstr(extensions, "EGL_KHR_surfaceless_context") ||
        !strstr(extensions, "EGL_KHR_no_config_context")) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                            "EGL lacks dma-buf import, surfaceless or no-config contexts");
        return false;
    }

    eglBindAPI(EGL_OPENGL_ES_API);
    context_attribs = strstr(extensions, "EGL_IMG_context_priority") ? attribs : attribs + 2;
    p->context = eglCreateContext(p->display, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, context_attribs);
    if (p->context == EGL_NO_CONTEXT) {
        /* The compute readback needs ES 3.1; a driver without it still gets a
         * context, and glReadPixels. */
        attribs[4] = EGL_NONE;
        p->context = eglCreateContext(p->display, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT,
                                      context_attribs);
    }
    if (p->context == EGL_NO_CONTEXT ||
        !eglMakeCurrent(p->display, EGL_NO_SURFACE, EGL_NO_SURFACE, p->context)) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "cannot create a GLES3 context (0x%x)",
                    eglGetError());
        return false;
    }

    eglQueryContext(p->display, p->context, EGL_CONTEXT_PRIORITY_LEVEL_IMG, &priority);
    g_message("GPU priority is %s", priority == EGL_CONTEXT_PRIORITY_HIGH_IMG ? "high" : "default");

    image_target_texture_2d =
        (void (*)(GLenum, void *))eglGetProcAddress("glEGLImageTargetTexture2DOES");
    if (!image_target_texture_2d || !strstr((const char *)glGetString(GL_EXTENSIONS), "GL_OES_EGL_image")) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                            "GL lacks GL_OES_EGL_image");
        return false;
    }

    p->read_bgra = strstr((const char *)glGetString(GL_EXTENSIONS), "GL_EXT_read_format_bgra") != NULL;

    dup_native_fence_fd =
        (EGLint (*)(EGLDisplay, EGLSync))eglGetProcAddress("eglDupNativeFenceFDANDROID");
    p->fence_fds = dup_native_fence_fd && strstr(extensions, "EGL_ANDROID_native_fence_sync") &&
                   g_strcmp0(g_getenv(NO_FENCE_FD_ENV), "1") != 0;
    g_message("a readback is %s", p->fence_fds ? "waited for on its fence"
                                               : "looked at every millisecond");

    /* Every readback is tightly packed. These are GL's defaults, and nothing
     * here changes them. */
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    glPixelStorei(GL_PACK_ROW_LENGTH, 0);

    /* Only worth anything on the GPU: llvmpipe cannot open a D3D12 shared
     * handle. */
    g_message("EGL %d.%d, renderer: %s, %s", major, minor, (const char *)glGetString(GL_RENDERER),
              (const char *)glGetString(GL_VERSION));

    p->compute_prog = build_compute_readback(p);
    g_message("the readback is %s", p->compute_prog ? "a compute shader store"
                                                     : "glReadPixels (no ES 3.1 compute)");
    /* A shader that did not build leaves an error behind, which read_cursor
     * would otherwise trip over. */
    while (glGetError() != GL_NO_ERROR)
        ;
    return true;
}

static void
destroy_import(struct weaselwayd *p, struct import *import)
{
    if (!import->buffer_id)
        return;

    glDeleteFramebuffers(1, &import->fbo);
    glDeleteTextures(1, &import->texture);
    eglDestroyImage(p->display, import->image);
    memset(import, 0, sizeof(*import));
}

static void
destroy_imports(struct output *out)
{
    for (int i = 0; i < MAX_IMPORTS; i++)
        destroy_import(out->p, &out->imports[i]);
}

struct import *
find_import(struct output *out, uint64_t buffer_id)
{
    for (int i = 0; i < MAX_IMPORTS; i++) {
        if (out->imports[i].buffer_id == buffer_id)
            return &out->imports[i];
    }
    return NULL;
}

/* Import a shared handle, or find the import made for it earlier. Leaves its
 * framebuffer bound for reading. Per output: one that is resized drops only
 * its own, and a still one keeps its own however much another flips. */
static struct import *
get_import(struct output *out, uint64_t buffer_id, int fd, uint32_t width, uint32_t height,
           uint32_t format, uint32_t pitch)
{
    struct weaselwayd *p = out->p;
    struct import *import = find_import(out, buffer_id);
    /* GLES cannot attach a 10-bit format without alpha to a framebuffer
     * (GL_RGB10 is not color-renderable), so read XB30 as AB30; the client
     * ignores alpha. */
    uint32_t egl_format = format == DRM_FORMAT_XBGR2101010 ? DRM_FORMAT_ABGR2101010 : format;
    EGLAttrib attribs[] = {
        EGL_WIDTH, (EGLAttrib)width,
        EGL_HEIGHT, (EGLAttrib)height,
        EGL_LINUX_DRM_FOURCC_EXT, (EGLAttrib)egl_format,
        EGL_DMA_BUF_PLANE0_FD_EXT, fd,
        EGL_DMA_BUF_PLANE0_OFFSET_EXT, 0,
        EGL_DMA_BUF_PLANE0_PITCH_EXT, (EGLAttrib)pitch,
        EGL_NONE,
    };

    if (!import) {
        /* In place of the one that has not been used for the longest. */
        import = &out->imports[0];
        for (int i = 1; i < MAX_IMPORTS; i++) {
            if (out->imports[i].last_used < import->last_used)
                import = &out->imports[i];
        }
        destroy_import(p, import);

        import->image = eglCreateImage(p->display, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT,
                                       NULL, attribs);
        if (import->image == EGL_NO_IMAGE) {
            g_warning("importing buffer %" G_GUINT64_FORMAT " failed (0x%x)", buffer_id,
                      eglGetError());
            return NULL;
        }

        glGenTextures(1, &import->texture);
        glBindTexture(GL_TEXTURE_2D, import->texture);
        image_target_texture_2d(GL_TEXTURE_2D, import->image);
        /* Sampling it in the readback's compute shader needs a complete
         * texture: one level with GL's default mipmapping min filter is not
         * one, and texelFetch would read black. */
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

        glGenFramebuffers(1, &import->fbo);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, import->fbo);
        glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                               import->texture, 0);
        if (glCheckFramebufferStatus(GL_READ_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
            g_warning("buffer %" G_GUINT64_FORMAT " is not readable as a framebuffer", buffer_id);
            import->buffer_id = buffer_id;
            destroy_import(p, import);
            return NULL;
        }

        import->buffer_id = buffer_id;
        g_message("output %d: imported buffer %" G_GUINT64_FORMAT " (%ux%u, %.4s)", out->index,
                  buffer_id, width, height, (const char *)&format);
    }

    import->last_used = ++p->use_counter;
    glBindFramebuffer(GL_READ_FRAMEBUFFER, import->fbo);
    return import;
}

void
add_damage(struct output *out, int x1, int y1, int x2, int y2)
{
    struct rdp_rect rect;

    x1 = MAX(x1, 0);
    y1 = MAX(y1, 0);
    x2 = MIN(x2, out->width);
    y2 = MIN(y2, out->height);
    if (x2 <= x1 || y2 <= y1)
        return;

    rect = (struct rdp_rect){ x1, y1, x2 - x1, y2 - y1 };
    if (out->pending)
        rdp_rect_union(&out->pending_rect, &rect);
    else
        out->pending_rect = rect;
    out->pending = true;
}

static void
add_full_damage(struct output *out)
{
    add_damage(out, 0, 0, out->width, out->height);
}

/*
 * The image on the cursor plane, tightly packed B G R A. mutter draws its
 * cursor into a dumb buffer, KWin renders it on the GPU like any other layer.
 * Small and only read when the image changes, so this one waits for the
 * pixels.
 */
static uint8_t *
read_cursor(struct output *out, const struct drm_dxgdrm_get_frame *frame)
{
    struct weaselwayd *p = out->p;
    int width = (int)frame->cursor_width, height = (int)frame->cursor_height;
    g_autofree uint8_t *pixels = g_malloc((size_t)width * (size_t)height * 4);

    if (frame->flags & DXGDRM_FRAME_CURSOR_SHARED) {
        if (!get_import(out, frame->cursor_buffer_id, frame->cursor_fd, frame->cursor_width,
                        frame->cursor_height, frame->cursor_format, frame->cursor_pitch))
            return NULL;

        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
        glReadPixels(0, 0, width, height, p->read_bgra ? GL_BGRA_EXT : GL_RGBA, GL_UNSIGNED_BYTE,
                     pixels);
        if (glGetError() != GL_NO_ERROR)
            return NULL;
        if (!p->read_bgra)
            swap_red_blue(pixels, pixels, (size_t)width * (size_t)height);
    } else {
        struct drm_dxgdrm_read_pixels read = {
            .output = (uint32_t)out->index,
            .plane = DXGDRM_PLANE_CURSOR,
        };
        size_t size = (size_t)frame->cursor_pitch * (size_t)height;
        g_autofree uint8_t *data = g_malloc(size);

        read.size = (uint32_t)size;
        read.data = (uintptr_t)data;

        /* The plane may have moved on to another buffer since the frame was
         * fetched; the next fetch then says so. */
        if (drmIoctl(p->drm_fd, DRM_IOCTL_DXGDRM_READ_PIXELS + p->ioctl_offset, &read) ||
            (int)read.width != width || (int)read.height != height ||
            read.pitch < read.width * 4)
            return NULL;
        copy_rows(pixels, (size_t)width * 4, data, read.pitch, (size_t)width * 4, height);
    }
    return g_steal_pointer(&pixels);
}

/*
 * Keep the output's cursor image. A compositor makes the plane's buffer as
 * large as the plane can be (256 square) and draws a much smaller cursor into
 * its corner, so the image is cut down to what is not transparent, with the
 * hotspot kept inside. True if it changed, or was shown or hidden.
 */
static bool
update_cursor(struct output *out, const struct drm_dxgdrm_get_frame *frame)
{
    int width = (int)frame->cursor_width, height = (int)frame->cursor_height;
    int hot_x = frame->cursor_hot_x, hot_y = frame->cursor_hot_y;
    int x1, y1, x2, y2;
    g_autofree uint8_t *pixels = NULL;

    if (!(frame->flags & DXGDRM_FRAME_CURSOR)) {
        bool changed = out->cursor_visible;

        out->cursor_visible = false;
        g_clear_pointer(&out->cursor_pixels, g_free);
        return changed;
    }
    if (out->cursor_visible && frame->cursor_seq == out->cursor_seq)
        return false;
    out->cursor_visible = true;
    out->cursor_seq = frame->cursor_seq;
    g_clear_pointer(&out->cursor_pixels, g_free);

    pixels = frame->cursor_format == DRM_FORMAT_ARGB8888 ? read_cursor(out, frame) : NULL;
    if (!pixels) {
        g_warning("output %d: cannot read the %dx%d cursor; hiding it", out->index, width,
                  height);
        return true;
    }

    hot_x = CLAMP(hot_x, 0, width - 1);
    hot_y = CLAMP(hot_y, 0, height - 1);
    x1 = hot_x;
    y1 = hot_y;
    x2 = hot_x + 1;
    y2 = hot_y + 1;
    for (int y = 0; y < height; y++) {
        const uint8_t *row = pixels + (size_t)y * (size_t)width * 4;

        for (int x = 0; x < width; x++) {
            if (!row[x * 4 + 3])
                continue;
            x1 = MIN(x1, x);
            x2 = MAX(x2, x + 1);
            y1 = MIN(y1, y);
            y2 = MAX(y2, y + 1);
        }
    }

    out->cursor_width = x2 - x1;
    out->cursor_height = y2 - y1;
    out->cursor_hot_x = hot_x - x1;
    out->cursor_hot_y = hot_y - y1;
    out->cursor_pixels = g_malloc((size_t)out->cursor_width * (size_t)out->cursor_height * 4);
    copy_rows(out->cursor_pixels, (size_t)out->cursor_width * 4,
              pixels + ((size_t)y1 * (size_t)width + (size_t)x1) * 4, (size_t)width * 4,
              (size_t)out->cursor_width * 4, out->cursor_height);

    g_debug("output %d: cursor updated: %dx%d %s buffer %" G_GUINT64_FORMAT ", hotspot %d,%d; "
            "kept as %dx%d+%d+%d",
            out->index, width, height,
            (frame->flags & DXGDRM_FRAME_CURSOR_SHARED) ? "d3d12" : "dumb",
            (guint64)frame->cursor_buffer_id, hot_x, hot_y, x2 - x1, y2 - y1, x1, y1);
    return true;
}

/*
 * The cursor planes are the client's to draw: the image of one becomes the
 * client's mouse pointer, and no plane means no pointer. The client moves the
 * pointer itself, except while relative motion or touch input moves it here:
 * the plane's position is then where it has to go
 * (rdp_server_set_pointer_position). A client that draws the cursor itself
 * hears of every move, and draws the image where the plane is.
 *
 * The client has one pointer and the outputs a plane each, which a compositor
 * shows on the output the pointer is on, or on two while it is across their
 * edge. The pointer shows @changed's cursor if it has one, else the one it
 * showed if that is still there, else any.
 */
static void
sync_pointer(struct weaselwayd *p, int changed, bool image_changed)
{
    const struct output *out;
    int target = -1;

    if (p->outputs[changed].cursor_visible)
        target = changed;
    else if (p->pointer_output >= 0 && p->outputs[p->pointer_output].cursor_visible)
        target = p->pointer_output;
    for (int i = 0; i < DXGDRM_MAX_OUTPUTS && target < 0; i++) {
        if (p->outputs[i].cursor_visible)
            target = i;
    }

    if (target == p->pointer_output && !(image_changed && target == changed))
        return;
    p->pointer_output = target;

    if (target < 0) {
        g_debug("cursor hidden");
        rdp_server_set_pointer(p->rdp, NULL, 0, false, 0, 0, 0, 0);
        return;
    }
    /* NULL pixels, a cursor that could not be read, hide it. */
    out = &p->outputs[target];
    rdp_server_set_pointer(p->rdp, out->cursor_pixels, out->cursor_width * 4, out->eotf == 2,
                           out->cursor_width, out->cursor_height, out->cursor_hot_x,
                           out->cursor_hot_y);
}

/*
 * Fetch what DXGDRM_GET_FRAME has to say about @out, if anything; it does not
 * wait. False, with @error, if the node is gone.
 */
static bool
fetch_frame(struct output *out, GError **error)
{
    struct weaselwayd *p = out->p;
    struct wulkan_get_frame reply = {
        .base.seq = out->seq,
        .base.output = (uint32_t)out->index,
        .base.flags = DXGDRM_GET_FRAME_NOWAIT,
    };
    struct drm_dxgdrm_get_frame frame;
    uint32_t host_res;
    bool resized, flipped, cursor_changed, tag_changed;

    if (ioctl(p->drm_fd, p->wulkan ? WULKAN_IOCTL_GET_FRAME : DRM_IOCTL_DXGDRM_GET_FRAME,
              &reply)) {
        if (errno == EAGAIN || errno == ETIME || errno == EINTR)
            return true;
        g_set_error(error, G_IO_ERROR, g_io_error_from_errno(errno),
                    "DXGDRM_GET_FRAME failed: %s", g_strerror(errno));
        return false;
    }
    frame = reply.base;
    host_res = p->wulkan && (frame.flags & WULKAN_FRAME_HOST) ? reply.host_res : 0;
    out->seq = frame.seq;

    /* PQ counts only together with BT.2020. Hyprland
     * leaves the HDR metadata of its last HDR mode behind when the output
     * stops offering HDR, and resets only the colorspace; a new session
     * finds the old metadata too. */
    if (frame.eotf == 2 && frame.colorspace != 9)
        frame.eotf = 0;

    /* The compositor switched between SDR and HDR. dxgdrm applies the tag
     * together with a frame, so the frame of this fetch has it. */
    tag_changed = frame.colorspace != out->colorspace || frame.eotf != out->eotf;
    if (tag_changed) {
        g_message("output %d: colorspace %u, EOTF %u", out->index, frame.colorspace, frame.eotf);
        out->colorspace = frame.colorspace;
        out->eotf = frame.eotf;
    }

    /* The cursor image is converted for the tag, see rdp_server_set_pointer. */
    cursor_changed = update_cursor(out, &frame) || (tag_changed && out->cursor_visible);
    if (frame.cursor_fd >= 0)
        close(frame.cursor_fd);
    sync_pointer(p, out->index, cursor_changed);
    if ((frame.flags & DXGDRM_FRAME_CURSOR) && out->index == p->pointer_output) {
        /* Damage on the screen means a frame goes out for this commit. */
        bool frame_follows = (frame.flags & DXGDRM_FRAME_PRIMARY) &&
                             (frame.flags & DXGDRM_FRAME_OWNED) &&
                             (!out->have_frame || (frame.primary_seq != out->primary_seq &&
                                                   (frame.num_damage > 0 ||
                                                    (frame.flags & DXGDRM_FRAME_DAMAGE_FULL))));

        rdp_server_set_pointer_position(p->rdp, out->index, frame.cursor_x + frame.cursor_hot_x,
                                        frame.cursor_y + frame.cursor_hot_y, frame_follows);
    }

    /* A compositor leaves its last frames up when it goes away. Every output
     * hears of it; the first one that does acts for all. */
    if (!!(frame.flags & DXGDRM_FRAME_OWNED) != p->owned) {
        p->owned = !p->owned;
        g_message(p->owned ? "a compositor took over the display"
                           : "no compositor owns the display any more");
        if (!p->owned) {
            /* What it left on the screens is nobody's; the client is told
             * so. */
            for (int i = 0; i < DXGDRM_MAX_OUTPUTS; i++) {
                p->outputs[i].pending = false;
                p->outputs[i].placeholder_owed = true;
            }
        }
    }

    if (!(frame.flags & DXGDRM_FRAME_PRIMARY)) {
        if (frame.fd >= 0)
            close(frame.fd);
        if (out->have_frame) {
            g_message("output %d: the compositor turned it off", out->index);
            /* The client would keep the last frame up, as if the screen were
             * still on; it gets "Screen is off" instead. */
            out->placeholder_owed = true;
        }
        out->have_frame = false;
        out->pending = false;
        return true;
    }

    resized = (int)frame.width != out->width || (int)frame.height != out->height;
    out->width = (int)frame.width;
    out->height = (int)frame.height;
    out->buffer_id = frame.buffer_id;
    flipped = host_res && out->host_res != host_res;
    out->host_res = host_res;
    out->dumb = !(frame.flags & DXGDRM_FRAME_SHARED) && !out->host_res;
    out->pitch = frame.pitch;
    out->luid_low = frame.luid_low;
    out->luid_high = frame.luid_high;
    if (!out->dumb) {
        g_clear_pointer(&out->dumb_data, g_free);
        out->dumb_size = 0;
    }

    /* The compositor has new buffers for the new size. Imports of the old
     * ones would keep those alive until they had all been pushed out. */
    if (resized)
        destroy_imports(out);

    /* Imported while the fd is at hand; the readback finds it by its id. */
    if ((frame.flags & DXGDRM_FRAME_SHARED) && !get_import(out, frame.buffer_id, frame.fd, frame.width, frame.height,
                                  frame.format, frame.pitch)) {
        if (frame.fd >= 0)
            close(frame.fd);
        out->have_frame = false;
        return true;
    }
    if (frame.fd >= 0)
        close(frame.fd);

    if (!out->have_frame || resized) {
        /* Nothing that was read back before applies to this screen. */
        out->pending = false;
        add_full_damage(out);
    } else if (frame.primary_seq != out->primary_seq) {
        if (frame.flags & DXGDRM_FRAME_DAMAGE_FULL)
            add_full_damage(out);
        for (unsigned i = 0; i < frame.num_damage && i < DXGDRM_MAX_DAMAGE_RECTS; i++)
            add_damage(out, frame.damage[i].x1, frame.damage[i].y1, frame.damage[i].x2,
                       frame.damage[i].y2);
    }
    /* Every pixel reads differently now. */
    if (tag_changed)
        add_full_damage(out);
    /* A compositor that flips to another buffer without damage still wants the
     * one before back, so the client has to move on too. */
    if (flipped && !out->pending)
        add_damage(out, 0, 0, 1, 1);
    out->primary_seq = frame.primary_seq;
    out->have_frame = true;

    /* The client may still be showing the placeholder, which the damage of the
     * next commit does not cover. */
    if (p->owned && out->placeholder_up) {
        out->placeholder_up = out->placeholder_owed = false;
        add_full_damage(out);
    }
    return true;
}

static bool
fetch_frames(struct weaselwayd *p, GError **error)
{
    for (int i = 0; i < DXGDRM_MAX_OUTPUTS; i++) {
        if (!fetch_frame(&p->outputs[i], error))
            return false;
    }
    return true;
}

/*
 * Tell the compositor that the frame on screen has been taken, which is what
 * lets its page flip complete and the next frame start (see
 * DXGDRM_ACK_FRAME). Withheld while damage is owed that cannot be read back
 * yet -- the previous readback has not landed, or the client holds every
 * buffer -- so a compositor faster than that waits. Not withheld for a client
 * that is still connecting: there is nothing to keep pace with.
 *
 * With nothing owed, the next frame is acked ahead: its flip returns the
 * buffer on screen now, which is copied already. The compositor commits only
 * about a millisecond before the vblank, and waking this loop up can take
 * longer than that.
 *
 * A texture of wulkan's is not copied, and the client reads the one before
 * until it shows this one, so only a frame it has answered is acked.
 */
static void
ack_frame(struct output *out)
{
    struct weaselwayd *p = out->p;
    enum rdp_state state = rdp_server_state(p->rdp, out->index);
    struct drm_dxgdrm_ack_frame ack = {
        .primary_seq = out->primary_seq,
        .output = (uint32_t)out->index,
    };

    if (!out->have_frame)
        return;
    if (out->host_res && (state == RDP_BUSY || (state == RDP_READY && out->pending)))
        return;
    if (out->pending && (out->readback.active || state == RDP_BUSY))
        return;
    if (!out->host_res && !out->pending && !out->readback.active && state != RDP_BUSY)
        ack.primary_seq++;
    if (out->acked_seq >= ack.primary_seq)
        return;

    if (drmIoctl(p->drm_fd, DRM_IOCTL_DXGDRM_ACK_FRAME + p->ioctl_offset, &ack))
        g_warning("output %d: DXGDRM_ACK_FRAME failed: %s", out->index, g_strerror(errno));
    out->acked_seq = ack.primary_seq;
}

/* The client's windows have sizes and places, and their monitors refresh
 * rates; ask for one screen of each. The compositor switches to the new
 * modes, and the frames that follow have those sizes. The outputs past the
 * client's last monitor are unplugged.
 *
 * Each output's EDID offers HDR while Windows has it on for the client's
 * monitor. Not without the compute readback: it is the only one that can
 * read 10 bits, and a VAIL session can fall back to readbacks at any time.
 * The same mode and EDID again is no change to dxgdrm. */
static void
apply_layout_request(struct weaselwayd *p)
{
    struct monitor monitors[RDP_MAX_OUTPUTS];
    int count;

    if (!rdp_server_take_layout_request(p->rdp, monitors, &count))
        return;

    for (int i = 0; i < DXGDRM_MAX_OUTPUTS; i++) {
        struct drm_dxgdrm_set_mode mode = { .output = (uint32_t)i };
        uint8_t edid[EDID_MAX_SIZE];

        if (i < count) {
            const struct monitor *m = &monitors[i];
            struct hdr_info hdr;
            bool hdr_on = rdp_server_hdr_info(p->rdp, i, &hdr) &&
                          (p->compute_prog || p->wulkan);

            mode.flags = DXGDRM_MODE_CONNECTED;
            mode.width = (uint32_t)m->width;
            mode.height = (uint32_t)m->height;
            /* 0 until the client says, which is dxgdrm's default. */
            mode.refresh_mhz = m->refresh_mhz;
            mode.x = (uint32_t)m->x;
            mode.y = (uint32_t)m->y;
            mode.width_mm = m->width_mm;
            mode.height_mm = m->height_mm;
            if (p->hdr_driver) {
                mode.edid_size = (uint32_t)edid_build(edid, i, hdr_on ? &hdr : NULL);
                mode.edid = (uintptr_t)edid;
            }
        }
        if (drmIoctl(p->drm_fd, DRM_IOCTL_DXGDRM_SET_MODE + p->ioctl_offset, &mode)) {
            g_warning("output %d: cannot set a %ux%u+%u+%u mode at %u mHz: %s", i, mode.width,
                      mode.height, mode.x, mode.y, mode.refresh_mhz, g_strerror(errno));
            continue;
        }
        p->outputs[i].refresh_mhz = mode.refresh_mhz;
    }
}

/* Line the compositor's frames up with the client's monitor; see pacing.h. */
static void
apply_present_timing(struct output *out)
{
    struct drm_dxgdrm_shift_vblank shift = { .output = (uint32_t)out->index };
    uint32_t frames, period_ns;
    int32_t slack_us;
    int64_t shift_ns;

    if (rdp_server_take_vblank_period(out->p->rdp, out->index, &period_ns)) {
        g_debug("output %d: the client's vblank period is %u ns", out->index, period_ns);
        pacing_report_period(&out->pacing, period_ns);
    }
    if (!rdp_server_take_present_timing(out->p->rdp, out->index, &frames, &slack_us))
        return;
    if (!pacing_step(&out->pacing, out->refresh_mhz, slack_us, out->p->vblank_period, &shift_ns,
                     &period_ns))
        return;

    g_debug("output %d: frames ready %d us before the client's vblank (%u frames), shifting "
            "ours by %" G_GINT64_FORMAT " us, period %u ns",
            out->index, slack_us, frames, (gint64)shift_ns / 1000, period_ns);
    shift.shift_ns = shift_ns;
#ifdef DXGDRM_SHIFT_VBLANK_PERIOD
    shift.period_ns = period_ns;
#endif
    if (!drmIoctl(out->p->drm_fd, DRM_IOCTL_DXGDRM_SHIFT_VBLANK + out->p->ioctl_offset, &shift))
        return;
    g_debug("cannot shift the vblank: %s", g_strerror(errno));
#ifdef DXGDRM_SHIFT_VBLANK_PERIOD
    /* dxgdrm's mode has another rate than we know of. */
    if (period_ns) {
        shift.period_ns = 0;
        out->pacing.period_ns = 0;
        if (drmIoctl(out->p->drm_fd, DRM_IOCTL_DXGDRM_SHIFT_VBLANK + out->p->ioctl_offset, &shift))
            g_debug("cannot shift the vblank: %s", g_strerror(errno));
    }
#endif
}

/* The size of the client's screen: the compositor's, or without a frame the
 * window the client asked for. */
static void
sync_screen_size(struct output *out)
{
    struct weaselwayd *p = out->p;
    int width = 0, height = 0;

    if (p->owned && out->have_frame) {
        width = out->width;
        height = out->height;
    } else if (!rdp_server_client_size(p->rdp, out->index, &width, &height)) {
        width = height = 0;
    }
    if (width == out->screen_width && height == out->screen_height)
        return;

    out->screen_width = width;
    out->screen_height = height;
    out->placeholder_owed = true;
    rdp_server_set_screen_size(p->rdp, out->index, width, height);
}

/* "No compositor running", or "Screen is off" while the compositor has the
 * output off, in one frame and only when the client has not got it yet:
 * nothing changes on the screen until a compositor is back or turns the
 * output on. */
static void
present_placeholder(struct output *out)
{
    struct weaselwayd *p = out->p;
    struct rdp_rect rect = { 0, 0, out->screen_width, out->screen_height };
    struct rdp_frame frame;
    uint8_t *pixels;
    size_t stride;

    if (rdp_server_take_full_request(p->rdp, out->index))
        out->placeholder_owed = true;
    if (!out->placeholder_owed || rdp_server_state(p->rdp, out->index) != RDP_READY)
        return;

    if (!rdp_server_begin_frame(p->rdp, out->index, &rect, 0, 0, &frame))
        return;
    pixels = rdp_server_frame_pixels(p->rdp, &frame, &stride);
    if (!pixels) {
        rdp_server_cancel_frame(p->rdp, &frame);
        return;
    }

    placeholder_draw(pixels, stride, rect.width, rect.height, p->owned);
    rdp_server_end_frame(p->rdp, &frame, &rect);
    out->placeholder_owed = false;
    out->placeholder_up = true;
    g_debug("output %d: %s: placeholder sent at %dx%d", out->index,
            p->owned ? "display off" : "no compositor", rect.width, rect.height);
}

/* Show the frame from the compositor's own buffer, a texture of
 * wulkan-host.exe. The damage stays owed for a client that has not said yet
 * that it can open one. */
static void
present_host(struct output *out)
{
    struct weaselwayd *p = out->p;

    if (!rdp_server_host_present(p->rdp, out->index, out->host_res, out->width, out->height,
                                 &out->pending_rect, out->colorspace, out->eotf)) {
        if (rdp_server_vail_session(p->rdp) && !rdp_server_takes_host(p->rdp))
            g_warning_once("the viewer is too old to show wulkan's frames");
        return;
    }
    out->vail_shown = true;
    out->pending = false;
    p->frames++;
    out->frames++;
    out->stat_frames++;
    out->stat_pixels += (double)out->pending_rect.width * out->pending_rect.height;
}

/*
 * Start on the damage that is owed, if there is somewhere to put it.
 *
 * One readback covers the bounding box of the damage, as mutter's RDP backend
 * does it; the wire carries a single rect anyway. The driver only takes the
 * direct path when a row is a multiple of 256 bytes (D3D12's placed-footprint
 * pitch), so the box is widened to a multiple of 64 pixels.
 */
static void
try_present(struct output *out)
{
    struct weaselwayd *p = out->p;
    struct readback *rb = &out->readback;
    enum rdp_state state = rdp_server_state(p->rdp, out->index);
    struct rdp_rect rect;
    uint8_t *pixels;
    size_t stride;
    bool raw;

    if (rb->active)
        return;

    if (!p->owned || !out->have_frame) {
        present_placeholder(out);
        return;
    }

    if (rdp_server_take_full_request(p->rdp, out->index))
        add_full_damage(out);

    if (state == RDP_BUSY || state == RDP_CONNECTING || !out->pending)
        return;

    /* Nobody to show it to. A client that connects gets the whole screen. */
    if (state == RDP_NO_CLIENT) {
        out->pending = false;
        return;
    }

    if (out->host_res) {
        present_host(out);
        return;
    }
    if (!out->dumb && present_vail(out))
        return;
    /* gfxredir's buffers missed what went over VAIL or from wulkan-host.exe. */
    if (out->vail_shown) {
        out->vail_shown = false;
        add_full_damage(out);
    }

    rect = out->pending_rect;
    if (!out->dumb) {
        /* Widen to a multiple of 64 pixels, moving left where the right edge
         * is in the way. A screen narrower than that takes the slow path. */
        int w = MIN((rect.width + 63) & ~63, out->width);

        if (rect.x + w > out->width)
            rect.x = out->width - w;
        rect.width = w;
    }

    /* Only the compute readback writes 10 bits. shortcut: dumb frames and
     * glReadPixels go out as 8-bit sRGB even with an HDR tag; the EDID offers
     * HDR only with the compute readback, and only software rendering makes
     * dumb frames. */
    raw = out->dumb || !p->compute_prog;
    rb->colorspace = raw ? 0 : out->colorspace;
    rb->eotf = raw ? 0 : out->eotf;
    if (!rdp_server_begin_frame(p->rdp, out->index, &rect, rb->colorspace, rb->eotf, &rb->frame))
        return;

    out->pending = false;
    rb->vail = false;
    rb->rect = rect;
    rb->buffer_id = out->buffer_id;
    rb->width = out->width;
    rb->height = out->height;
    rb->started = g_get_monotonic_time();

    if (!out->dumb) {
        if (!readback_begin(out))
            frame_failed(out);
        return;
    }

    rb->issued = rb->landed = rb->started;
    pixels = rdp_server_frame_pixels(p->rdp, &rb->frame, &stride);
    if (pixels && read_dumb(out, pixels, stride, &rect))
        frame_done(out);
    else
        frame_failed(out);
}

/* What every source of the main loop ends with: something changed, so see
 * what can be done about the screens now. */
void
pump(struct weaselwayd *p)
{
    apply_layout_request(p);
    /* All sizes first: the client's state depends on every screen's. */
    for (int i = 0; i < DXGDRM_MAX_OUTPUTS; i++)
        sync_screen_size(&p->outputs[i]);

    for (int i = 0; i < DXGDRM_MAX_OUTPUTS; i++) {
        struct output *out = &p->outputs[i];

        /* Its client is gone; try_present() stops before present_vail(). */
        if (out->ring.session && out->ring.session != rdp_server_vail_session(p->rdp))
            free_ring(out);
        apply_present_timing(out);
        readback_poll(out);
        /* Before the readback is issued, which takes a millisecond: the flip
         * completes on the first vblank after the ack, and the compositor
         * commits only about that long before it. */
        ack_frame(out);
        try_present(out);
    }
}

static void
fail(struct weaselwayd *p, const GError *error)
{
    g_warning("%s", error->message);
    p->exit_status = EXIT_FAILURE;
    g_main_loop_quit(p->loop);
}

static gboolean
on_drm_ready(gint fd, GIOCondition condition, gpointer data)
{
    struct weaselwayd *p = data;
    g_autoptr(GError) error = NULL;

    if (condition & (G_IO_ERR | G_IO_HUP | G_IO_NVAL)) {
        g_set_error_literal(&error, G_IO_ERROR, G_IO_ERROR_CLOSED, "the dxgdrm node went away");
        fail(p, error);
        return G_SOURCE_REMOVE;
    }
    if (!fetch_frames(p, &error)) {
        fail(p, error);
        return G_SOURCE_REMOVE;
    }

    pump(p);
    return G_SOURCE_CONTINUE;
}

static void
on_rdp_changed(void *data)
{
    pump(data);
}

static void
on_inhibit_changed(void *data, uint32_t flags)
{
    struct weaselwayd *p = data;

    rdp_server_set_inhibit(p->rdp, flags);
}

static gboolean
on_stats(gpointer data)
{
    struct weaselwayd *p = data;
    gint64 now = g_get_monotonic_time();

    for (int i = 0; i < DXGDRM_MAX_OUTPUTS; i++) {
        struct output *out = &p->outputs[i];
        double screen = (double)out->width * out->height;

        /* With the compositor held to our pace the two counts match; more
         * commits than frames means frames were merged. */
        if (out->stat_frames && !p->verbose)
            g_message("output %d: %u frame(s) for %" G_GUINT64_FORMAT " commit(s) in %.0f s, "
                      "%.2f ms and %.0f%% of the screen each on average, %s",
                      i, out->stat_frames, out->primary_seq - out->stat_primary_seq,
                      ms_since(p->stat_since, now) / 1000.0, out->stat_ms / out->stat_frames,
                      100.0 * out->stat_pixels / out->stat_frames / (screen > 0 ? screen : 1.0),
                      out->host_res     ? "wulkan"
                      : out->dumb       ? "dumb"
                      : out->vail_shown ? "VAIL"
                                        : readback_path(p));
        out->stat_frames = 0;
        out->stat_primary_seq = out->primary_seq;
        out->stat_ms = out->stat_pixels = 0.0;
    }
    p->stat_since = now;
    copy_log_stats();
    return G_SOURCE_CONTINUE;
}

static gboolean
on_signal(gpointer data)
{
    struct weaselwayd *p = data;

    g_main_loop_quit(p->loop);
    return G_SOURCE_CONTINUE;
}

int
main(int argc, char **argv)
{
    struct weaselwayd p = { .drm_fd = -1, .pointer_output = -2 };
    struct rdp_config rdp_config = {
        .vsock_port = 3389,
        .changed = on_rdp_changed,
        .changed_data = &p,
    };
    g_autofree char *shm_dir = NULL;
    gboolean no_input = FALSE, no_clipboard = FALSE, verbose = FALSE;
    const GOptionEntry entries[] = {
        { "port", 0, 0, G_OPTION_ARG_INT, &rdp_config.vsock_port,
          "The vsock port the RDP server listens on (default $WEASELWAY_VSOCK_PORT, or 3389)",
          "N" },
        { "tcp", 0, 0, G_OPTION_ARG_INT, &rdp_config.tcp_port,
          "Listen on 127.0.0.1:N instead of the vsock (debugging)", "N" },
        { "shm", 0, 0, G_OPTION_ARG_FILENAME, &shm_dir,
          "The shared-memory share the client maps the frames from (default "
          "$WSL2_SHARED_MEMORY_MOUNT_POINT, or /mnt/wslg-shared-memory)",
          "DIR" },
        { "no-input", 0, 0, G_OPTION_ARG_NONE, &no_input,
          "Create no uinput devices: no input from the client", NULL },
        { "no-clipboard", 0, 0, G_OPTION_ARG_NONE, &no_clipboard,
          "Leave the session's clipboard and the client's apart", NULL },
        { "verbose", 0, 0, G_OPTION_ARG_NONE, &verbose, "A line for every frame", NULL },
        G_OPTION_ENTRY_NULL,
    };
    g_autoptr(GOptionContext) options = g_option_context_new(NULL);

    /* GVfs would open GLib's shared session bus connection, which raises
     * SIGTERM when the bus stops at logout. weaselwayd only watches local
     * files. */
    g_setenv("GIO_USE_VFS", "local", TRUE);
    g_autoptr(GError) error = NULL;
    const char *env;
    gint64 port;

    for (int i = 0; i < DXGDRM_MAX_OUTPUTS; i++)
        p.outputs[i] = (struct output){ .p = &p, .index = i, .placeholder_owed = true };

    if ((env = g_getenv("WEASELWAY_VSOCK_PORT")) &&
        g_ascii_string_to_signed(env, 10, 1, G_MAXINT, &port, NULL))
        rdp_config.vsock_port = (int)port;

    g_option_context_set_summary(options, "The userspace half of dxgdrm's virtual display.");
    g_option_context_add_main_entries(options, entries, NULL);
    if (!g_option_context_parse(options, &argc, &argv, &error)) {
        g_printerr("%s\n", error->message);
        return 2;
    }
    if (argc > 1 || rdp_config.vsock_port <= 0 || rdp_config.tcp_port < 0 ||
        rdp_config.tcp_port > 65535) {
        g_autofree char *help = g_option_context_get_help(options, TRUE, NULL);

        g_printerr("%s", help);
        return 2;
    }

    if (!shm_dir) {
        env = g_getenv("WSL2_SHARED_MEMORY_MOUNT_POINT");
        shm_dir = g_strdup(env && *env ? env : "/mnt/wslg-shared-memory");
    }
    rdp_config.shm_dir = shm_dir;
    rdp_config.verbose = p.verbose = verbose;
    log_init(verbose);
    copy_init();

    /* A client that goes away mid-write must not take weaselwayd with it. */
    signal(SIGPIPE, SIG_IGN);

    /* Before any thread starts, so all inherit it. LimitNICE on user@.service
     * allows it; without it weaselwayd runs at the normal priority. */
    if (setpriority(PRIO_PROCESS, 0, -11) < 0)
        g_message("running at the normal priority: %s", g_strerror(errno));

    if (!open_display(&p, &error) || (!p.wulkan && !init_egl(&p, &error))) {
        g_warning("%s", error->message);
        return EXIT_FAILURE;
    }

    if (!no_input) {
        p.input = input_new();
        p.screens = wayland_screens_new();
    }
    if (!no_clipboard)
        p.selection = selection_new();

    rdp_config.input = p.input;
    rdp_config.selection = p.selection;
    rdp_config.screens = p.screens;
    p.rdp = rdp_server_new(&rdp_config, &error);
    if (!p.rdp) {
        g_warning("%s", error->message);
        return EXIT_FAILURE;
    }
    p.inhibit = inhibit_new(on_inhibit_changed, &p);

    /* The first call for an output is what makes the node poll readable for
     * it from then on. It returns a frame if a compositor is already up. */
    if (!fetch_frames(&p, &error)) {
        g_warning("%s", error->message);
        return EXIT_FAILURE;
    }
    if (!p.outputs[0].have_frame)
        g_message("waiting for the compositor's first commit");
    p.stat_since = g_get_monotonic_time();
    for (int i = 0; i < DXGDRM_MAX_OUTPUTS; i++)
        p.outputs[i].stat_primary_seq = p.outputs[i].primary_seq;

    p.loop = g_main_loop_new(NULL, FALSE);
    g_unix_fd_add(p.drm_fd, G_IO_IN, on_drm_ready, &p);
    g_unix_signal_add(SIGINT, on_signal, &p);
    g_unix_signal_add(SIGTERM, on_signal, &p);
    g_timeout_add_seconds(5, on_stats, &p);
    pump(&p);

    g_main_loop_run(p.loop);

    for (int i = 0; i < DXGDRM_MAX_OUTPUTS; i++) {
        if (p.outputs[i].readback.active)
            readback_disarm(&p.outputs[i]);
    }
    inhibit_free(p.inhibit);
    rdp_server_free(p.rdp);
    selection_free(p.selection);
    wayland_screens_free(p.screens);
    input_free(p.input);
    for (int i = 0; i < DXGDRM_MAX_OUTPUTS; i++) {
        destroy_imports(&p.outputs[i]);
        destroy_ring(&p.outputs[i]);
        g_free(p.outputs[i].dumb_data);
        g_free(p.outputs[i].cursor_pixels);
    }
    g_main_loop_unref(p.loop);
    g_message("%u frame(s)", p.frames);
    return p.exit_status;
}
