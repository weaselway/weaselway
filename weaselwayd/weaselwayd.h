/*
 * What weaselwayd.c, vail.c and readback.c share: the state of the display
 * and of each of its outputs, and the functions they call in each other.
 */

#ifndef WEASELWAY_WEASELWAYD_H
#define WEASELWAY_WEASELWAYD_H

#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <glib.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <drm_fourcc.h>

#include "dxgdrm_drm.h"
#include "pacing.h"
#include "rdp.h"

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

/* The format of the client's textures (DXGI R10G10B10A2), 10 bits so that
 * 10-bit and HDR frames keep their precision. The blit into them converts. */
#define RING_FORMAT DRM_FORMAT_ABGR2101010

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
    /* The colour tag of the frame copied, as on struct output. */
    uint32_t colorspace, eotf;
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
    /* The id of the texture of wulkan-host.exe it is, 0 for any other. */
    uint32_t host_res;
    int width, height;
    uint32_t pitch;
    /* How to read its pixels, the connector's "Colorspace" and the EOTF of
     * its HDR metadata (dxgdrm 1.5): 0 and 0 sRGB, 9 and 2 HDR10. */
    uint32_t colorspace, eotf;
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
    /* The client's textures, and whether the client's screen came from them or
     * wulkan-host.exe's last, which gfxredir's buffers know nothing of. */
    struct ring ring;
    bool vail_shown;
    /* Wakes the loop when frames stop waiting for the ring's textures. */
    guint vail_wait_timer;

    /* The rate of the mode dxgdrm was last given, 0 for its default, and the
     * client's measurements of its monitor's vblank. */
    uint32_t refresh_mhz;
    struct pacing pacing;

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
    /* The node is wulkan's: frames are textures of wulkan-host.exe, which the
     * client opens itself (present_host()), and there is no EGL. */
    bool wulkan;
    /* What wulkan's driver adds to the numbers of dxgdrm's ioctls. */
    unsigned long ioctl_offset;
    /* dxgdrm 1.4 or later: DXGDRM_SHIFT_VBLANK takes a period. */
    bool vblank_period;
    /* dxgdrm 1.5 or later: DXGDRM_SET_MODE takes an EDID, and the frames
     * have a colour tag. */
    bool hdr_driver;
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
    GLint compute_origin, compute_size, compute_pitch, compute_bgra, compute_pack10;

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
extern void (*image_target_texture_2d)(GLenum target, void *image);
extern EGLint (*dup_native_fence_fd)(EGLDisplay display, EGLSync sync);

static inline double
ms_since(gint64 since, gint64 now)
{
    return (double)(now - since) / G_TIME_SPAN_MILLISECOND;
}

/* weaselwayd.c */
struct import *find_import(struct output *out, uint64_t buffer_id);
void add_damage(struct output *out, int x1, int y1, int x2, int y2);
/* See what can be done about the screens now; every source ends with it. */
void pump(struct weaselwayd *p);

/* vail.c: frames into the client's textures. */
void destroy_ring(struct output *out);
void free_ring(struct output *out);
bool present_vail(struct output *out);
void vail_landed(struct output *out, bool signalled);

/* readback.c: frames read back into gfxredir's shared memory. */
GLuint build_compute_readback(struct weaselwayd *p);
const char *readback_path(const struct weaselwayd *p);
void readback_arm(struct output *out);
void readback_disarm(struct output *out);
bool readback_begin(struct output *out);
void readback_poll(struct output *out);
bool read_dumb(struct output *out, uint8_t *pixels, size_t stride, const struct rdp_rect *rect);
void frame_done(struct output *out);
void frame_failed(struct output *out);
/* R G B A as B G R A, for a GL that cannot read the latter. In place too. */
void swap_red_blue(uint8_t *dst, const uint8_t *src, size_t pixels);

#endif
