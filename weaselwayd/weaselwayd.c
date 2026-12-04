/*
 * weaselwayd: the userspace half of dxgdrm's virtual display.
 *
 * The compositor scans out to dxgdrm's KMS node. This waits for its commits,
 * reads the damaged part of each frame back and hands it to the Windows client
 * through gfxredir shared memory (rdp.c); the client's mouse and keyboard come
 * back as uinput devices (input.c). Each of dxgdrm's outputs is one monitor of
 * the client's, and is fetched, read back and presented on its own.
 *
 * The readback goes through GL rather than D3D12 directly: the frame is a
 * D3D12 shared handle, Mesa's d3d12 driver imports one as a dma-buf
 * (OpenSharedHandle underneath), and glReadPixels on it into a pixel buffer
 * object is the CopyTextureRegion + map a D3D12 presenter would do. Where the
 * context has ES 3.1, a compute shader stores the pixels into that buffer
 * instead, which is several times faster than d3d12's CopyTextureRegion.
 *
 * A viewer that can share textures with the VM gets no readback. Per output
 * it makes two textures on its GPU and shares them with the VM
 * (D3DKMTDuplicateHandle; dxgdrm's DXGDRM_CLAIM_HOST_RESOURCE takes them), and
 * each frame's damage is copied into the one it does not show (present_vail).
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

#define MAX_IMPORTS 8

static_assert(DXGDRM_MAX_OUTPUTS == RDP_MAX_OUTPUTS, "one dxgdrm output per client monitor");

/* One imported scanout buffer. A compositor flips between a handful. */
struct import {
    uint64_t buffer_id;
    uint64_t last_used;
    EGLImage image;
    GLuint texture;
    GLuint fbo;
};

/* The format of the client's textures. The blit into them converts. */
#define RING_FORMAT DRM_FORMAT_ARGB8888

/* One of the client's two textures for an output, imported. */
struct ring_texture {
    EGLImage image;
    GLuint texture;
    GLuint fbo;
    /* The part of the screen it does not have yet: all of it at first. */
    struct rdp_rect stale;
};

/* The client's textures for an output (rdp_server_vail_target), made for VAIL
 * session @session, @generation, at this size and on this adapter. 0
 * @session for none. */
struct ring {
    uint64_t session;
    uint32_t generation;
    int width, height;
    uint32_t luid_low;
    int32_t luid_high;
    /* Both textures have come and are imported. */
    bool ready;
    /* When VAIL_TARGET went out, and whether frames have stopped waiting for
     * the textures (VAIL_WAIT_US). */
    gint64 target_sent;
    bool wait_expired;
    struct ring_texture textures[2];
    /* The one the client shows, and the one presented and not acked yet; -1
     * for none. */
    int shown, presented;
};

/* A readback that has been issued and whose pixels have not landed yet, or a
 * copy into the client's texture whose present waits for it to land. At most
 * one at a time per output: damage that arrives meanwhile is kept and read
 * with the next one. */
struct readback {
    bool active;
    /* A copy of @rect into texture @vail_index of the ring of @vail_generation,
     * for @damage on the screen. */
    bool vail;
    int vail_index;
    uint32_t vail_generation;
    struct rdp_rect damage;
    /* The fence behind the copy: an EGL one that has a descriptor to wait on
     * (@fence_fd, watched by @fence_watch), or failing that a GL one that can
     * only be asked. */
    EGLSync egl_sync;
    GLsync sync;
    int fence_fd;
    guint fence_watch;
    bool fence_fired;
    struct rdp_rect rect;
    /* The buffer of the client's pool the pixels go to. */
    struct rdp_frame frame;
    uint64_t buffer_id;
    /* The screen's size when it was issued. */
    int width, height;
    /* @landed: the fence was seen signalled and the copy into @frame began. */
    gint64 started, issued, landed;
};

/* One of dxgdrm's outputs, and the client's monitor that shows it. */
struct output {
    struct weaselwayd *p;
    int index;

    /* What is on the screen, as DXGDRM_GET_FRAME last described it. */
    uint64_t seq, primary_seq;
    /* The frame the compositor has last been told we have taken. */
    uint64_t acked_seq;
    bool have_frame;
    uint64_t buffer_id;
    bool dumb;
    int width, height;
    uint32_t pitch;
    /* Where DXGDRM_READ_PIXELS puts a dumb frame; NULL until there is one. */
    uint8_t *dumb_data;
    size_t dumb_size;

    /* The output's scanout and cursor buffers. A compositor flips between a
     * handful. */
    struct import imports[MAX_IMPORTS];
    /* The Windows adapter the scanout buffer lives on; 0 for a dxgdrm before
     * 1.3, which does not say. */
    uint32_t luid_low;
    int32_t luid_high;
    /* The client's textures, and whether the client's screen came from them
     * last, which gfxredir's buffers know nothing of. */
    struct ring ring;
    bool vail_shown;
    /* Wakes the loop when frames stop waiting for the ring's textures. */
    guint vail_wait_timer;

    /* While no compositor owns the display the client gets placeholder.c's
     * screen, as large as the window it asked for, and while the compositor
     * has the output off its "Screen is off". @placeholder_owed: it has to be
     * drawn (again). @placeholder_up: the client may be showing it, so the
     * compositor's screen has to be sent whole when one is back. */
    bool placeholder_owed, placeholder_up;
    int screen_width, screen_height;

    /* The part of the screen that changed and has not been read back. */
    bool pending;
    struct rdp_rect pending_rect;

    /* The pixel buffer the readback targets, and the readback using it. */
    GLuint pbo;
    size_t pbo_size;
    struct readback readback;
    /* The source that looks at the readback's fence: every millisecond if
     * that is the only way to learn that it has signalled, and otherwise once,
     * when it should long have. 0 while there is nothing to look at. */
    guint readback_tick;

    /* The image on the cursor plane, cut down to what is not transparent;
     * NULL pixels while it cannot be read. */
    bool cursor_visible;
    uint64_t cursor_seq;
    uint8_t *cursor_pixels;
    int cursor_width, cursor_height, cursor_hot_x, cursor_hot_y;

    unsigned frames;
    /* Since the last statistics line. */
    unsigned stat_frames;
    double stat_ms, stat_pixels;
    uint64_t stat_primary_seq;
};

struct weaselwayd {
    GMainLoop *loop;
    int exit_status;

    int drm_fd;
    struct gbm_device *gbm;
    EGLDisplay display;
    EGLContext context;
    /* GL_BGRA readback, which is what the client's buffers hold. Without it
     * the rows are swapped from RGBA while they are copied out. */
    bool read_bgra;

    /* The readback's compute shader, or 0 when the context cannot have one (ES
     * 3.0, no compute, a driver that will not take the shader) and every
     * readback stays on glReadPixels. It samples the frame and stores it
     * straight into the pixel buffer, because the CopyTextureRegion glReadPixels
     * ends in is several times slower on the d3d12 driver than a shader store
     * into the same buffer. */
    GLuint compute_prog;
    GLint compute_origin, compute_size, compute_pitch, compute_bgra;

    uint64_t use_counter;

    struct rdp_server *rdp;
    struct input *input;
    struct selection *selection;
    struct wayland_screens *screens;
    struct inhibit *inhibit;
    /* The last generation of textures asked of the client. */
    uint32_t ring_generations;
    /* A 1x1 framebuffer that free_ring() draws to. */
    GLuint spare_fb, spare_rb;

    struct output outputs[DXGDRM_MAX_OUTPUTS];
    /* A compositor owns the display; one flag for all outputs. */
    bool owned;
    /* The output whose cursor the client's pointer shows; -1 when it was
     * hidden, -2 before anything was sent. */
    int pointer_output;

    /* EGL_ANDROID_native_fence_sync: a readback's fence can be waited for. */
    bool fence_fds;

    bool verbose;

    unsigned frames;
    gint64 stat_since;
};

/* Extension entry points, which libglvnd's libraries do not export. */
static void (*image_target_texture_2d)(GLenum target, void *image);
static EGLint (*dup_native_fence_fd)(EGLDisplay display, EGLSync sync);

/* Set to 1 to look at the readback's fence every millisecond instead of
 * waiting on its descriptor, for when a stall has to be pinned on that. */
#define NO_FENCE_FD_ENV "WEASELWAY_NO_FENCE_FD"

static double
ms_since(gint64 since, gint64 now)
{
    return (double)(now - since) / G_TIME_SPAN_MILLISECOND;
}

/* The dxgdrm render node. Matched on the driver name, as Mesa does. */
static int
open_dxgdrm(GError **error)
{
    for (int i = 128; i < 128 + 16; i++) {
        g_autofree char *path = g_strdup_printf("/dev/dri/renderD%d", i);
        g_autofd int fd = open(path, O_RDWR | O_CLOEXEC);
        drmVersionPtr version;
        bool match;

        if (fd < 0)
            continue;

        version = drmGetVersion(fd);
        match = version && !strcmp(version->name, "dxgdrm");
        drmFreeVersion(version);
        if (match) {
            g_message("using %s", path);
            return g_steal_fd(&fd);
        }
    }

    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
                        "no dxgdrm render node -- is the module loaded?");
    return -1;
}

/* The compute shader the readback runs: it samples the imported frame and
 * stores the damaged rectangle straight into the pixel buffer, packed the way
 * the client's buffers hold it. Building it is what decides whether the fast
 * readback is available at all. */
static GLuint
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
        "void main() {\n"
        "    ivec2 p = ivec2(gl_GlobalInvocationID.xy);\n"
        "    if (p.x >= size.x || p.y >= size.y) return;\n"
        "    vec4 c = texelFetch(src, origin + p, 0);\n"
        "    v[p.y * pitch + p.x] = packUnorm4x8(to_bgra != 0 ? c.bgra : c);\n"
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
    loc = glGetUniformLocation(program, "src");
    glUseProgram(program);
    glUniform1i(loc, 0);
    glUseProgram(0);
    return program;
}

static const char *
readback_path(const struct weaselwayd *p)
{
    return p->compute_prog ? "compute" : "glReadPixels";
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

static struct import *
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
    EGLAttrib attribs[] = {
        EGL_WIDTH, (EGLAttrib)width,
        EGL_HEIGHT, (EGLAttrib)height,
        EGL_LINUX_DRM_FOURCC_EXT, (EGLAttrib)format,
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

static void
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
static void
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

static void readback_arm(struct output *out);
static void add_damage(struct output *out, int x1, int y1, int x2, int y2);
static gboolean on_vail_wait(gpointer data);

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
static bool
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
    readback_arm(out);
    rb->issued = g_get_monotonic_time();
    rb->active = true;
    out->pending = false;
    return true;
}

/* The copy present_vail() issued has landed, or @signalled false, has not
 * within a second: present the texture, or keep its damage owed. */
static void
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
                                 (uint64_t)ring->generation << 8 | rb->vail_index, &rb->rect)) {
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

static void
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

/* R G B A as B G R A, for a GL that cannot read the latter. In place too. */
static void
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

static void
add_full_damage(struct output *out)
{
    add_damage(out, 0, 0, out->width, out->height);
}

/* The frame's pixels are where they belong: show them, and say so. */
static void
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
static void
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
static void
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
static void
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

static bool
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
static void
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
static bool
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
    if (drmIoctl(out->p->drm_fd, DRM_IOCTL_DXGDRM_READ_PIXELS, &read) ||
        (int)read.width != out->width || (int)read.height != out->height ||
        read.pitch < read.width * 4)
        return false;

    copy_frame_rows(pixels + (size_t)rect->y * stride + offset, stride,
                    out->dumb_data + (size_t)rect->y * read.pitch + offset, read.pitch,
                    (size_t)rect->width * 4, rect->height);
    return true;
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
        if (drmIoctl(p->drm_fd, DRM_IOCTL_DXGDRM_READ_PIXELS, &read) ||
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
 * (rdp_server_set_pointer_position).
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
        rdp_server_set_pointer(p->rdp, NULL, 0, 0, 0, 0, 0);
        return;
    }
    /* NULL pixels, a cursor that could not be read, hide it. */
    out = &p->outputs[target];
    rdp_server_set_pointer(p->rdp, out->cursor_pixels, out->cursor_width * 4, out->cursor_width,
                           out->cursor_height, out->cursor_hot_x, out->cursor_hot_y);
}

/*
 * Fetch what DXGDRM_GET_FRAME has to say about @out, if anything; it does not
 * wait. False, with @error, if the node is gone.
 */
static bool
fetch_frame(struct output *out, GError **error)
{
    struct weaselwayd *p = out->p;
    struct drm_dxgdrm_get_frame frame = {
        .seq = out->seq,
        .output = (uint32_t)out->index,
        .flags = DXGDRM_GET_FRAME_NOWAIT,
    };
    bool resized, cursor_changed;

    if (ioctl(p->drm_fd, DRM_IOCTL_DXGDRM_GET_FRAME, &frame)) {
        if (errno == EAGAIN || errno == ETIME || errno == EINTR)
            return true;
        g_set_error(error, G_IO_ERROR, g_io_error_from_errno(errno),
                    "DXGDRM_GET_FRAME failed: %s", g_strerror(errno));
        return false;
    }
    out->seq = frame.seq;

    cursor_changed = update_cursor(out, &frame);
    if (frame.cursor_fd >= 0)
        close(frame.cursor_fd);
    sync_pointer(p, out->index, cursor_changed);
    if ((frame.flags & DXGDRM_FRAME_CURSOR) && out->index == p->pointer_output)
        rdp_server_set_pointer_position(p->rdp, out->index, frame.cursor_x + frame.cursor_hot_x,
                                        frame.cursor_y + frame.cursor_hot_y);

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
    out->dumb = !(frame.flags & DXGDRM_FRAME_SHARED);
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
    if (!out->dumb && !get_import(out, frame.buffer_id, frame.fd, frame.width, frame.height,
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
    if (out->pending && (out->readback.active || state == RDP_BUSY))
        return;
    if (!out->pending && !out->readback.active && state != RDP_BUSY)
        ack.primary_seq++;
    if (out->acked_seq >= ack.primary_seq)
        return;

    if (drmIoctl(p->drm_fd, DRM_IOCTL_DXGDRM_ACK_FRAME, &ack))
        g_warning("output %d: DXGDRM_ACK_FRAME failed: %s", out->index, g_strerror(errno));
    out->acked_seq = ack.primary_seq;
}

/* The client's windows have sizes and places, and their monitors refresh
 * rates; ask for one screen of each. The compositor switches to the new
 * modes, and the frames that follow have those sizes. The outputs past the
 * client's last monitor are unplugged. */
static void
apply_layout_request(struct weaselwayd *p)
{
    struct monitor monitors[RDP_MAX_OUTPUTS];
    int count;

    if (!rdp_server_take_layout_request(p->rdp, monitors, &count))
        return;

    for (int i = 0; i < DXGDRM_MAX_OUTPUTS; i++) {
        struct drm_dxgdrm_set_mode mode = { .output = (uint32_t)i };

        if (i < count) {
            const struct monitor *m = &monitors[i];

            mode.flags = DXGDRM_MODE_CONNECTED;
            mode.width = (uint32_t)m->width;
            mode.height = (uint32_t)m->height;
            /* 0 until the client says, which is dxgdrm's default. */
            mode.refresh_mhz = m->refresh_mhz;
            mode.x = (uint32_t)m->x;
            mode.y = (uint32_t)m->y;
            mode.width_mm = m->width_mm;
            mode.height_mm = m->height_mm;
        }
        if (drmIoctl(p->drm_fd, DRM_IOCTL_DXGDRM_SET_MODE, &mode))
            g_warning("output %d: cannot set a %ux%u+%u+%u mode at %u mHz: %s", i, mode.width,
                      mode.height, mode.x, mode.y, mode.refresh_mhz, g_strerror(errno));
    }
}

/*
 * Line the compositor's frames up with the client's monitor. dxgdrm's vblank
 * runs at the monitor's rate in a random phase to it, and drifts. The client
 * says how long before its vblank the frames were ready, the late tail of
 * it; moving dxgdrm's vblank later by a millisecond makes that a millisecond
 * less. Half the error per step, so the frames that are already on their way
 * do not make it overshoot.
 */
#define PRESENT_TARGET_SLACK_US 3000
#define PRESENT_DEADBAND_US 500
#define PRESENT_MAX_SHIFT_US 2000

static void
apply_present_timing(struct output *out)
{
    struct drm_dxgdrm_shift_vblank shift = { .output = (uint32_t)out->index };
    uint32_t frames;
    int32_t slack_us, error_us;

    if (!rdp_server_take_present_timing(out->p->rdp, out->index, &frames, &slack_us))
        return;

    error_us = slack_us - PRESENT_TARGET_SLACK_US;
    if (ABS(error_us) < PRESENT_DEADBAND_US)
        return;
    shift.shift_ns =
        (int64_t)CLAMP(error_us / 2, -PRESENT_MAX_SHIFT_US, PRESENT_MAX_SHIFT_US) * 1000;
    g_debug("output %d: frames ready %d us before the client's vblank (%u frames), shifting "
            "ours by %" G_GINT64_FORMAT " us",
            out->index, slack_us, frames, (gint64)shift.shift_ns / 1000);
    if (drmIoctl(out->p->drm_fd, DRM_IOCTL_DXGDRM_SHIFT_VBLANK, &shift))
        g_debug("cannot shift the vblank: %s", g_strerror(errno));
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

    if (!rdp_server_begin_frame(p->rdp, out->index, &rect, &frame))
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

    if (!out->dumb && present_vail(out))
        return;
    /* gfxredir's buffers missed what went over VAIL. */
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

    if (!rdp_server_begin_frame(p->rdp, out->index, &rect, &rb->frame))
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
static void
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

/* The readback that is over takes this source with it (readback_disarm()),
 * and what is returned for a source that is gone does not matter. */
static gboolean
on_readback_tick(gpointer data)
{
    struct output *out = data;

    pump(out->p);
    return G_SOURCE_CONTINUE;
}

static gboolean
on_vail_wait(gpointer data)
{
    struct output *out = data;

    out->vail_wait_timer = 0;
    pump(out->p);
    return G_SOURCE_REMOVE;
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
                      out->dumb ? "dumb" : out->vail_shown ? "VAIL" : readback_path(p));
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

    p.drm_fd = open_dxgdrm(&error);
    if (p.drm_fd < 0 || !init_egl(&p, &error)) {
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
