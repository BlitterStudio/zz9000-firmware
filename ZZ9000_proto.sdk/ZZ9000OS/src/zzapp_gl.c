/*
 * App GL table and the present copy into the bound P96 bitmap.
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * The front end is compiled in from MINIGL_LIB_DIR with -DMGL_PLATFORM_ZZARM.
 * This file does not include amiberry_backend.c, amiberry_glu_quad.c, or vendor/.
 */
#include <malloc.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "zzapp_gl_contract.h"

#include "aar/app.h"
#include "aar/ext_zz9000.h"
#include "aar/gl.h"

#include "memorymap.h"
#include "minigl_present.h"
#include "minigl_profile.h"
#include "minigl_platform.h"
#include "minigl_pool.h"
#include "minigl_raster.h"
#include "minigl_renderer.h"
#include "mw_ctx.h"
#include "mw_types.h"
#include "rix_cmd.h"
#include "amiberry_private.h"
#include "zzm_minigl_host.h"



#include "minigl_platform.h"




extern int amiberry_inproc_open(uint32_t width, uint32_t height);
extern void amiberry_inproc_close(void);
extern mw_ctx *amiberry_transport_inproc_ctx(void);
extern GLboolean amiberry_has_pending_command(struct AmiberryContext *context, ULONG opcode);

extern void GLBegin(GLcontext, GLenum);
extern void GLEnd(GLcontext);
extern void GLVertex4f(GLcontext, GLfloat, GLfloat, GLfloat, GLfloat);
extern void GLVertex3fv(GLcontext, GLfloat *);
extern void GLTexCoord2f(GLcontext, GLfloat, GLfloat);
extern void GLTexCoord2fv(GLcontext, GLfloat *);
extern void GLColor4f(GLcontext, GLfloat, GLfloat, GLfloat, GLfloat);
extern void GLColor3fv(GLcontext, GLfloat *);
extern void GLColor4ub(GLcontext, GLubyte, GLubyte, GLubyte, GLubyte);
extern void GLColor4ubv(GLcontext, GLubyte *);
extern void GLColor3ubv(GLcontext, GLubyte *);
extern void GLEnable(GLcontext, GLenum);
extern void GLDisable(GLcontext, GLenum);
extern GLboolean GLIsEnabled(GLcontext, GLenum);
extern void GLAlphaFunc(GLcontext, GLenum, GLclampf);
extern void GLBlendFunc(GLcontext, GLenum, GLenum);
extern void GLDepthFunc(GLcontext, GLenum);
extern void GLDepthMask(GLcontext, GLboolean);
extern void GLDepthRange(GLcontext, GLclampd, GLclampd);
extern void GLCullFace(GLcontext, GLenum);
extern void GLFrontFace(GLcontext, GLenum);
extern void MGLSetState(GLcontext, GLenum, GLboolean);
extern void GLShadeModel(GLcontext, GLenum);
extern void GLPolygonMode(GLcontext, GLenum, GLenum);
extern void GLClear(GLcontext, GLbitfield);
extern void GLClearColor(GLcontext, GLclampf, GLclampf, GLclampf, GLclampf);
extern void GLViewport(GLcontext, GLint, GLint, GLsizei, GLsizei);
extern void GLScissor(GLcontext, GLint, GLint, GLsizei, GLsizei);
extern void GLMatrixMode(GLcontext, GLenum);
extern void GLLoadIdentity(GLcontext);
extern void GLLoadMatrixf(GLcontext, const GLfloat *);
extern void GLPushMatrix(GLcontext);
extern void GLPopMatrix(GLcontext);
extern void GLRotatef(GLcontext, GLfloat, GLfloat, GLfloat, GLfloat);
extern void GLTranslatef(GLcontext, GLfloat, GLfloat, GLfloat);
extern void GLScalef(GLcontext, GLfloat, GLfloat, GLfloat);
extern void GLOrtho(GLcontext, GLdouble, GLdouble, GLdouble, GLdouble, GLdouble, GLdouble);
extern void GLFrustum(GLcontext, GLdouble, GLdouble, GLdouble, GLdouble, GLdouble, GLdouble);
extern void GLTexImage2D(GLcontext, GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const GLvoid *);
extern void GLTexSubImage2D(GLcontext, GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, const GLvoid *);
extern void GLTexParameteri(GLcontext, GLenum, GLenum, GLint);
extern void GLTexEnvi(GLcontext, GLenum, GLenum, GLint);
extern void GLGenTextures(GLcontext, GLsizei, GLuint *);
extern void GLDeleteTextures(GLcontext, GLsizei, const GLuint *);
extern void GLBindTexture(GLcontext, GLenum, GLuint);
extern void GLFinish(GLcontext);
extern void GLFlush(GLcontext);
extern void GLDrawBuffer(GLcontext, GLenum);
extern void GLReadBuffer(GLcontext, GLenum);
extern void GLReadPixels(GLcontext, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, GLvoid *);
extern void GLGetIntegerv(GLcontext, GLenum, GLint *);
extern void GLGetFloatv(GLcontext, GLenum, GLfloat *);
extern GLenum GLGetError(GLcontext);
extern void GLHint(GLcontext, GLenum, GLenum);
extern void GLPixelStorei(GLcontext, GLenum, GLint);
extern void GLUPerspective(GLfloat, GLfloat, GLfloat, GLfloat);
extern GLint GLUBuild2DMipmaps(GLcontext, GLenum, GLint, GLsizei, GLsizei, GLenum, GLenum, const GLvoid *);
extern void GLVertexPointer(GLcontext, GLint, GLenum, GLsizei, const GLvoid *);
extern void GLTexCoordPointer(GLcontext, GLint, GLenum, GLsizei, const GLvoid *);
extern void GLColorPointer(GLcontext, GLint, GLenum, GLsizei, const GLvoid *);
extern void GLEnableClientState(GLcontext, GLenum);
extern void GLDisableClientState(GLcontext, GLenum);
extern void GLClientActiveTextureARB(GLcontext, GLenum);
extern void GLDrawArrays(GLcontext, GLenum, GLint, GLsizei);
extern void GLDrawElements(GLcontext, GLenum, GLsizei, GLenum, const GLvoid *);
extern void GLLockArrays(GLcontext, GLuint, GLsizei);
extern void GLUnlockArrays(GLcontext);
extern void GLClearDepth(GLcontext, GLclampd);
extern void GLColorMask(GLcontext, GLboolean, GLboolean, GLboolean, GLboolean);
extern void GLPolygonOffset(GLcontext, GLfloat, GLfloat);
extern void GLMultMatrixf(GLcontext, const GLfloat *);
extern void GLLoadMatrixd(GLcontext, const GLdouble *);
extern void GLMultMatrixd(GLcontext, const GLdouble *);
extern void GLGetDoublev(GLcontext, GLenum, GLdouble *);
extern void GLGetBooleanv(GLcontext, GLenum, GLboolean *);
extern void GLActiveTextureARB(GLcontext, GLenum);
extern void GLMultiTexCoord2fARB(GLcontext, GLenum, GLfloat, GLfloat);
extern void GLMultiTexCoord2fvARB(GLcontext, GLenum, GLfloat *);
extern void GLNormal3f(GLcontext, GLfloat, GLfloat, GLfloat);
extern void GLNormalPointer(GLcontext, GLenum, GLsizei, const GLvoid *);
extern void GLLightf(GLcontext, GLenum, GLenum, GLfloat);
extern void GLLightfv(GLcontext, GLenum, GLenum, const GLfloat *);
extern void GLLightModelf(GLcontext, GLenum, GLfloat);
extern void GLLightModelfv(GLcontext, GLenum, const GLfloat *);
extern void GLMaterialf(GLcontext, GLenum, GLenum, GLfloat);
extern void GLMaterialfv(GLcontext, GLenum, GLenum, const GLfloat *);
extern void GLColorMaterial(GLcontext, GLenum, GLenum);
extern void GLFogf(GLcontext, GLenum, GLfloat);
extern void GLFogfv(GLcontext, GLenum, GLfloat *);
extern void GLLineWidth(GLcontext, GLfloat);
extern void GLPointSize(GLcontext, GLfloat);
extern GLboolean GLIsTexture(GLcontext, GLuint);
extern void GLCopyTexImage2D(GLcontext, GLenum, GLint, GLenum, GLint, GLint,
                             GLsizei, GLsizei, GLint);
extern void GLCopyTexSubImage2D(GLcontext, GLenum, GLint, GLint, GLint, GLint,
                                GLint, GLsizei, GLsizei);
extern void GLTexEnvfv(GLcontext, GLenum, GLenum, const GLfloat *);
#if defined(MINIGL_MODULE)
#include "zzm_runtime.h"

static const zzm_app_gl_host_service_t *g_module_app_host;

int zzapp_gl_set_module_host(const zzm_app_gl_host_service_t *host)
{
    if (!host || !host->api_enter || !host->api_leave ||
        !host->bound_display || !host->flip_bound || !host->flip_idle ||
        !host->generation || !host->display_layout || !host->display_latest ||
        !host->stop_requested || !host->yield_wait || !host->wait_flip)
        return AAR_E_INVAL;
    g_module_app_host = host;
    return AAR_OK;
}

static int g_module_in_api;
static int g_module_in_worker;

void zzm_module_set_worker_context(int active)
{
    g_module_in_worker = active != 0;
}

int zzm_module_can_park(void)
{
    return g_module_in_api > 0 && !g_module_in_worker;
}

/* An app thread is inside a GL call, possibly parked on the ring. */
int zzm_module_api_active(void)
{
    return g_module_in_api > 0;
}

void zzm_module_api_enter(void)
{
    /* FRONT is the time inside an app's GL call that no deeper stage claims:
     * the front end's state handling and command packing. */
    if (g_module_in_api++ == 0)
        minigl_profile_push(MGLP_FRONT);
    g_module_app_host->api_enter();
}

#if MW_LAZY_TARGET
static void zzapp_gl_lazy_poll_present(void);
#endif

void zzm_module_api_leave(void)
{
    if (g_module_in_api > 0)
        g_module_in_api--;
    /* The module no longer owns backend state after its outermost API call.
     * Park through the host while its API lock is still held, so the
     * scheduler executes the deferred wire pass before this call returns. */
    if (minigl_raster_feed_pending())
        (void)minigl_raster_try_feed(RIX_DRV_FEED_SOURCE_SVC);
    if (g_module_in_api == 0 && zzm_minigl_take_deferred_dispatch())
        g_module_app_host->yield_wait();
#if MW_LAZY_TARGET
    if (g_module_in_api == 0)
        zzapp_gl_lazy_poll_present();
#endif
    if (g_module_in_api == 0) {
        minigl_profile_pop();
        minigl_profile_report();
    }
    g_module_app_host->api_leave();
}

int zzm_module_display_bound(uint32_t *w, uint32_t *h, uint32_t *pitch,
                             uint32_t *format, uint32_t *card_front,
                             uint32_t *card_back)
{
    return g_module_app_host->bound_display(w, h, pitch, format, card_front,
                                             card_back);
}
int zzm_module_display_layout(uint32_t *layout)
{
    return g_module_app_host->display_layout(layout);
}


int zzm_module_display_flip_bound(void)
{
    return g_module_app_host->flip_bound(g_module_app_host->generation());
}

int zzm_module_display_flip_idle(void)
{
    return g_module_app_host->flip_idle(g_module_app_host->generation());
}

int zzm_module_display_wait_flip_idle(void)
{
    return g_module_app_host->wait_flip(g_module_app_host->generation());
}

int zzm_module_svc_display_flip(uint32_t surface_id)
{
    (void)surface_id;
    return zzm_module_display_flip_bound();
}

int zzm_module_display_latest(void)
{
    return g_module_app_host->display_latest();
}

int zzm_module_stop_requested(void)
{
    return g_module_app_host->stop_requested();
}

void zzm_module_yield_wait(void)
{
    g_module_app_host->yield_wait();
}

uint32_t zzm_module_current_generation(void)
{
    return g_module_app_host->generation();
}
#else
__attribute__((weak)) int zzm_module_can_park(void) { return 0; }
__attribute__((weak)) void zzm_module_set_worker_context(int active) { (void)active; }
__attribute__((weak)) void zzapp_api_enter(void) {}
__attribute__((weak)) void zzapp_api_leave(void) {}

__attribute__((weak))
int zzapp_display_bound(uint32_t *w, uint32_t *h, uint32_t *pitch,
                         uint32_t *format, uint32_t *card_front, uint32_t *card_back)
{
    (void)w; (void)h; (void)pitch; (void)format; (void)card_front; (void)card_back;
    return AAR_E_NOSYS;
}
__attribute__((weak)) int zzapp_display_layout(uint32_t *layout)
{
    (void)layout;
    return AAR_E_NOSYS;
}


__attribute__((weak)) int zzapp_svc_display_flip(uint32_t surface_id)
{
    (void)surface_id;
    return AAR_E_NOSYS;
}

__attribute__((weak)) int zzapp_display_flip_idle(void)
{
    return 0;
}

__attribute__((weak)) int zzapp_display_wait_flip_idle(void)
{
    return AAR_E_NOSYS;
}

__attribute__((weak)) int zzapp_svc_display_flip_async(uint32_t surface_id)
{
    (void)surface_id;
    return AAR_E_NOSYS;
}

__attribute__((weak)) int zzapp_display_latest(void)
{
    return 0;
}

__attribute__((weak)) int zzapp_services_stop_requested(void)
{
    return 0;
}

__attribute__((weak)) void zzapp_host_yield_wait(void) {}

__attribute__((weak)) uint32_t zzapp_current_generation(void)
{
    return 0U;
}
#endif

#if defined(MINIGL_MODULE)
/*
 * The module has its own wrappers around the resident app host table.  Keep
 * them module-local by name: the resident runtime exports the same generic
 * names, and a host link of both images must not turn the service callbacks
 * into recursive calls back into this module.
 */
#define zzapp_api_enter zzm_module_api_enter
#define zzapp_api_leave zzm_module_api_leave
#define zzapp_display_bound zzm_module_display_bound
#define zzapp_display_layout zzm_module_display_layout
#define zzapp_display_flip_idle zzm_module_display_flip_idle
#define zzapp_display_wait_flip_idle zzm_module_display_wait_flip_idle
#define zzapp_svc_display_flip zzm_module_svc_display_flip
#define zzapp_display_latest zzm_module_display_latest
#define zzapp_services_stop_requested zzm_module_stop_requested
#define zzapp_host_yield_wait zzm_module_yield_wait
#define zzapp_current_generation zzm_module_current_generation
#endif

#if defined(MINIGL_HOST_TEST)
static uint8_t *g_test_p96;
static uint32_t g_test_p96_bytes;
void zzapp_gl_test_set_p96(uint8_t *pixels, uint32_t bytes)
{
    g_test_p96 = pixels;
    g_test_p96_bytes = bytes;
}
#endif

static int g_bound;
static uint32_t g_surface_id;
static aar_gl g_table;
/* Copy and mailbox direct can retain two frames. Queued direct uses two
 * display buffers and waits for each flip acknowledgement before drawing. */
static struct {
    uint8_t source;
    uint8_t lazy;
} g_present_queue[2];
static uint8_t g_present_count;
/* IDs stay with their sealed colour targets until the host takes ownership. */
static uint64_t g_present_ids[3];
static uint64_t g_present_enqueued_us[3];
static uint8_t g_tracked_present_count;
#if defined(MINIGL_MODULE)
static uint32_t g_bound_generation;
#endif
static uint8_t g_zero_copy;
static uint8_t g_mailbox_direct;
static uint32_t g_mailbox_generation;
static uint32_t g_bound_layout;
static uint8_t g_sync_present;
static uint32_t g_present_frame;

#define ZZAPP_GL_HANDOFF_TIMEOUT_US 30000000ULL
static uint64_t g_mailbox_submit_id;

#ifndef ZZAPP_GL_PROFILE_DEFAULT
#define ZZAPP_GL_PROFILE_DEFAULT 0
#endif

static uint32_t zzapp_gl_select_mailbox_target(mw_ctx *mw, uint32_t outgoing);
#if MW_LAZY_TARGET
/* When the eager selector would first have missed: the origin of its 3 s
 * watchdog, kept across the deferral. */
static uint64_t g_lazy_miss_us;
static int zzapp_gl_owned_free_target(const mw_ctx *mw, uint32_t *index);
static void zzapp_gl_lazy_flush_present(mw_ctx *mw);
static uint32_t zzapp_gl_select_mailbox_target_nowait(mw_ctx *mw, uint32_t outgoing);
static uint32_t zzapp_gl_select_mailbox_target_resume(mw_ctx *mw, uint32_t outgoing);
#endif

static int zzapp_gl_mailbox_supported(void)
{
#if defined(MINIGL_MODULE)
    return ZZM_SERVICE_VERSION_COMPATIBLE(g_module_app_host->version,
                                          ZZM_SERVICE_APP_GL_HOST_V4_2) &&
           g_module_app_host->size >= offsetof(zzm_app_gl_host_service_t, svc_gl_flags) &&
           g_module_app_host->mailbox_buffers && g_module_app_host->mailbox_owned &&
           g_module_app_host->mailbox_present && g_module_app_host->mailbox_lease;
#else
    return 0;
#endif
}

static int zzapp_gl_mailbox_lease(int acquire)
{
#if defined(MINIGL_MODULE)
    return g_module_app_host->mailbox_lease(g_mailbox_generation, acquire);
#else
    (void)acquire;
    return AAR_E_NOSYS;
#endif
}

static int zzapp_gl_mailbox_owned(uint32_t *back, uint32_t *spare)
{
#if defined(MINIGL_MODULE)
    return g_module_app_host->mailbox_owned(g_mailbox_generation, back, spare);
#else
    (void)back;
    (void)spare;
    return AAR_E_NOSYS;
#endif
}

static int zzapp_gl_mailbox_present(uint32_t address, int gpu_written, uint64_t frame_id)
{
#if defined(MINIGL_MODULE)
    return g_module_app_host->mailbox_present(
        g_mailbox_generation, address, gpu_written ? ZZM_DISPLAY_PRESENT_NO_DIRTY : 0U,
        frame_id);
#else
    (void)address;
    (void)gpu_written;
    (void)frame_id;
    return AAR_E_NOSYS;
#endif
}

/* Keep the owned back in colour slot 1 (mw_state's initial back index).
 * Only the vblank may run between these reads; it changes front and spare,
 * never back. The addresses themselves do not change until display close. */
static int zzapp_gl_mailbox_targets(uint32_t buffers[3], uint32_t bytes)
{
#if defined(MINIGL_MODULE)
    uint32_t actual_bytes, back, spare;
    uint32_t i;

    /* Maintenance of a direct target must never touch the adjacent page. */
    if ((bytes & (MINIGL_RIX_COLOR_CACHE_LINE_BYTES - 1U)) != 0U)
        return 0;
    if (g_module_app_host->mailbox_buffers(g_mailbox_generation, buffers,
                                           &actual_bytes) != AAR_OK ||
        actual_bytes != bytes ||
        zzapp_gl_mailbox_owned(&back, &spare) != AAR_OK || !back)
        return 0;
    for (i = 0U; i < 3U; ++i) {
        uint32_t j;

        if (!buffers[i] || (buffers[i] & (MINIGL_RIX_MAILBOX_COLOR_ALIGNMENT - 1U)) != 0U) {
            minigl_platform_logf("[app] direct target %lu is not 256-byte aligned: %08lx",
                                 (unsigned long)i, (unsigned long)buffers[i]);
            return 0;
        }
        for (j = 0U; j < i; ++j) {
            uint32_t diff = buffers[i] > buffers[j] ?
                buffers[i] - buffers[j] : buffers[j] - buffers[i];
            if (diff < bytes)
                return 0;
        }
    }
    for (i = 0U; i < 3U; ++i) {
        if (buffers[i] == back) {
            buffers[i] = buffers[1];
            buffers[1] = back;
            return 1;
        }
    }
#else
    (void)buffers;
    (void)bytes;
#endif
    return 0;
}

static int zzapp_gl_direct_layout(unsigned mailbox)
{
    return g_bound_layout == AAR_LAYOUT_RGB565_LE ||
           (mailbox && g_bound_layout == AAR_LAYOUT_RGB565_BE);
}

#define CTX 1u
#define ENTER() zzapp_api_enter()
#define LEAVE() zzapp_api_leave()
#define ZZAPP_GL_MAX_CLIP_PLANES 0x0d32U
#define ZZAPP_GL_STENCIL_BUFFER_BIT  0x00000400U
#define ZZAPP_GL_STENCIL_CLEAR_VALUE 0x0b91U
#define ZZAPP_GL_STENCIL_FUNC        0x0b92U
#define ZZAPP_GL_STENCIL_VALUE_MASK  0x0b93U
#define ZZAPP_GL_STENCIL_FAIL        0x0b94U
#define ZZAPP_GL_STENCIL_DEPTH_FAIL  0x0b95U
#define ZZAPP_GL_STENCIL_DEPTH_PASS  0x0b96U
#define ZZAPP_GL_STENCIL_REF         0x0b97U
#define ZZAPP_GL_STENCIL_WRITEMASK   0x0b98U
#define ZZAPP_GL_STENCIL_BITS        0x0d57U

#include "zzapp_gl_lists.h"

static inline int list_immediate_allowed(void)
{
    return !app_lists.in_begin || list_outside(amiberry_context(CTX));
}

#define APP_IMMEDIATE(expr) do { \
    ENTER();                     \
    if (list_immediate_allowed()) expr; \
    LEAVE();                     \
} while (0)

#ifdef AAR_ZZ9000_GL_BIND_STENCIL4
_Static_assert(ZZAPP_GL_BIND_STENCIL4 == AAR_ZZ9000_GL_BIND_STENCIL4,
               "AAR stencil bind flag");
#endif

/* Solve modelview^T * eye_plane = equation in the front end's precision. */
static int clip_plane_to_eye(float out[4], const double *matrix,
                            const double equation[4])
{
    double a[4][5], eye[4], scale = 0.0;
    unsigned row, col, k;

    for (row = 0; row < 4U; ++row) {
        for (col = 0; col < 4U; ++col)
            a[row][col] = matrix[row * 4U + col];
        a[row][4] = equation[row];
    }
    for (col = 0; col < 4U; ++col) {
        unsigned pivot = col;

        for (row = col + 1U; row < 4U; ++row)
            if (fabs(a[row][col]) > fabs(a[pivot][col]))
                pivot = row;
        /* OpenGL leaves the plane undefined for a singular modelview. */
        if (a[pivot][col] == 0.0)
            return 0;
        if (pivot != col) {
            for (k = col; k < 5U; ++k) {
                double tmp = a[pivot][k];
                a[pivot][k] = a[col][k];
                a[col][k] = tmp;
            }
        }
        for (row = col + 1U; row < 4U; ++row) {
            double factor = a[row][col] / a[col][col];

            for (k = col + 1U; k < 5U; ++k)
                a[row][k] -= factor * a[col][k];
        }
    }
    for (row = 4U; row-- != 0U;) {
        double rhs = a[row][4];

        for (col = row + 1U; col < 4U; ++col)
            rhs -= a[row][col] * eye[col];
        eye[row] = rhs / a[row][row];
        if (!isfinite(eye[row]))
            return 0;
        if (fabs(eye[row]) > scale)
            scale = fabs(eye[row]);
    }
    /* Positive scaling preserves the half-space; zero never clips. */
    for (row = 0; row < 4U; ++row)
        out[row] = scale > 0.0 ? (float)(eye[row] / scale) : 0.0f;
    return 1;
}

static struct AmiberryContext *app_state_context(void)
{
    struct AmiberryContext *c = amiberry_context(CTX);

    if (c && c->in_begin) {
        amiberry_error(c, GL_INVALID_OPERATION);
        return NULL;
    }
    return c;
}

static void d_ClipPlane(uint32_t plane, const double *equation)
{
    struct AmiberryContext *c;
    uint32_t index = plane - GL_CLIP_PLANE0;
    float eye[4];

    c = app_state_context();
    if (c) {
        if (index >= MW_USER_CLIP_PLANES)
            amiberry_error(c, GL_INVALID_ENUM);
        else if (clip_plane_to_eye(eye, c->modelview[c->model_top], equation)) {
            mw_state *s = &amiberry_transport_inproc_ctx()->state;

            /* Queued draws see the old equation until they submit. */
            if (!(s->user_clip_mask & (1U << index)) || amiberry_flush(c))
                memcpy(s->user_clip_plane[index], eye, sizeof(eye));
        }
    }
}
LIST_VECTOR(LIST_OUTSIDE, ClipPlane, (uint32_t plane, const double *v),
            (uint32_t plane; double v[4];), (.plane = plane),
            (plane, v), (p->plane, p->v), 4U)

static void set_clip_enabled(uint32_t index, int enable)
{
    struct AmiberryContext *c = app_state_context();
    mw_state *s;
    uint8_t bit;

    if (!c)
        return;
    s = &amiberry_transport_inproc_ctx()->state;
    bit = (uint8_t)(1U << index);
    if (((s->user_clip_mask & bit) != 0U) != enable && amiberry_flush(c))
        s->user_clip_mask ^= bit;
}

/* Compare and operation values in RasterIX register order. The wrap
 * operations are not part of GL 1.1 and are not advertised by the AAR table. */
static const uint16_t stencil_compare_names[] = {
    GL_ALWAYS, GL_NEVER, GL_LESS, GL_EQUAL, GL_LEQUAL, GL_GREATER, GL_NOTEQUAL, GL_GEQUAL
};
static const uint16_t stencil_op_names[] = {
    [RIX_STENCIL_KEEP] = 0x1e00U, [RIX_STENCIL_ZERO] = GL_ZERO,
    [RIX_STENCIL_REPLACE] = GL_REPLACE, [RIX_STENCIL_INCR] = 0x1e02U,
    [RIX_STENCIL_DECR] = 0x1e03U, [RIX_STENCIL_INVERT] = 0x150aU,
    [RIX_STENCIL_INCR_WRAP] = UINT16_MAX, [RIX_STENCIL_DECR_WRAP] = UINT16_MAX
};

static int stencil_code(uint32_t token, const uint16_t *names, unsigned count)
{
    unsigned i;

    for (i = 0U; i < count; ++i)
        if (names[i] != UINT16_MAX && token == names[i])
            return (int)i;
    return -1;
}

static mw_stencil_state *app_stencil_state(void)
{
    mw_ctx *mw = amiberry_transport_inproc_ctx();

    return mw != NULL ? mw->stencil : NULL;
}

static void set_stencil_enabled(mw_stencil_state *s, uint8_t enabled)
{
    struct AmiberryContext *c = app_state_context();

    if (c != NULL && s->enabled != enabled && amiberry_flush(c))
        s->enabled = enabled;
}

static void d_StencilFunc_body(uint32_t func, int32_t ref, uint32_t mask)
{
    struct AmiberryContext *c;
    mw_stencil_state *s;
    int code;

    c = app_state_context();
    s = app_stencil_state();
    if (c != NULL && s != NULL) {
        code = stencil_code(func, stencil_compare_names,
                            sizeof(stencil_compare_names) / sizeof(stencil_compare_names[0]));
        if (code < 0)
            amiberry_error(c, GL_INVALID_ENUM);
        else if (amiberry_flush(c)) {
            s->value.func = (uint8_t)code;
            s->value.ref = (uint8_t)(ref < 0 ? 0 : ref > (int32_t)RIX_STENCIL_VALUE_MASK ?
                                                        (int32_t)RIX_STENCIL_VALUE_MASK : ref);
            s->value.read_mask = (uint8_t)(mask & RIX_STENCIL_VALUE_MASK);
            s->read_mask = mask;
        }
    }
}
LIST_3(LIST_OUTSIDE, StencilFunc, uint32_t, int32_t, uint32_t, d_StencilFunc_body(a, b, c))

static void d_StencilOp_body(uint32_t fail, uint32_t zfail, uint32_t zpass)
{
    struct AmiberryContext *c;
    mw_stencil_state *s;
    unsigned count = sizeof(stencil_op_names) / sizeof(stencil_op_names[0]);
    int f, zf, zp;

    c = app_state_context();
    s = app_stencil_state();
    if (c != NULL && s != NULL) {
        f = stencil_code(fail, stencil_op_names, count);
        zf = stencil_code(zfail, stencil_op_names, count);
        zp = stencil_code(zpass, stencil_op_names, count);
        if (f < 0 || zf < 0 || zp < 0)
            amiberry_error(c, GL_INVALID_ENUM);
        else if (amiberry_flush(c)) {
            s->value.fail = (uint8_t)f;
            s->value.zfail = (uint8_t)zf;
            s->value.zpass = (uint8_t)zp;
        }
    }
}
LIST_3(LIST_OUTSIDE, StencilOp, uint32_t, uint32_t, uint32_t, d_StencilOp_body(a, b, c))

static void d_StencilMask_body(uint32_t mask)
{
    struct AmiberryContext *c;
    mw_stencil_state *s;

    c = app_state_context();
    s = app_stencil_state();
    if (c != NULL && s != NULL && amiberry_flush(c)) {
        s->value.write_mask = (uint8_t)(mask & RIX_STENCIL_VALUE_MASK);
        s->write_mask = mask;
    }
}
LIST_1(LIST_OUTSIDE, StencilMask, uint32_t, d_StencilMask_body(a))

static void d_ClearStencil_body(int32_t value)
{
    mw_stencil_state *s;

    s = app_stencil_state();
    if (s != NULL && app_state_context() != NULL)
        s->value.clear = (uint8_t)((uint32_t)value & RIX_STENCIL_VALUE_MASK);
}
LIST_1(LIST_OUTSIDE, ClearStencil, int32_t, d_ClearStencil_body(a))

/* 1: value written, 0: handled by MiniGL, -1: invalid inside Begin/End. */
static int app_state_query(uint32_t pname, int64_t *value)
{
    uint32_t index = pname - GL_CLIP_PLANE0;
    const mw_stencil_state *s;

    if (!list_immediate_allowed())
        return -1;
    if (app_lists.enabled && pname - APP_GL_LIST_MODE <= 3U) {
        if (!app_state_context())
            return -1;
        switch (pname) {
        case APP_GL_LIST_MODE:        *value = app_lists.mode; break;
        case APP_GL_MAX_LIST_NESTING: *value = APP_LIST_MAX_NESTING; break;
        case APP_GL_LIST_BASE:        *value = app_lists.base; break;
        default:                     *value = app_lists.compiling; break;
        }
        return 1;
    }

    if (pname == ZZAPP_GL_MAX_CLIP_PLANES || index < MW_USER_CLIP_PLANES) {
        if (!app_state_context())
            return -1;
        *value = pname == ZZAPP_GL_MAX_CLIP_PLANES ? (int32_t)MW_USER_CLIP_PLANES :
            (amiberry_transport_inproc_ctx()->state.user_clip_mask & (1U << index)) != 0U;
        return 1;
    }
    if (pname != ZZAPP_GL_STENCIL_BITS &&
        (pname < GL_STENCIL_TEST || pname > ZZAPP_GL_STENCIL_WRITEMASK))
        return 0;
    s = app_stencil_state();
    if (s == NULL)
        return 0;
    if (!app_state_context())
        return -1;
    switch (pname) {
    case ZZAPP_GL_STENCIL_BITS:        *value = RIX_STENCIL_BITS; break;
    case GL_STENCIL_TEST:             *value = s->enabled; break;
    case ZZAPP_GL_STENCIL_CLEAR_VALUE: *value = s->value.clear; break;
    case ZZAPP_GL_STENCIL_FUNC:       *value = stencil_compare_names[s->value.func]; break;
    case ZZAPP_GL_STENCIL_VALUE_MASK: *value = (int32_t)s->read_mask; break;
    case ZZAPP_GL_STENCIL_FAIL:       *value = stencil_op_names[s->value.fail]; break;
    case ZZAPP_GL_STENCIL_DEPTH_FAIL: *value = stencil_op_names[s->value.zfail]; break;
    case ZZAPP_GL_STENCIL_DEPTH_PASS: *value = stencil_op_names[s->value.zpass]; break;
    case ZZAPP_GL_STENCIL_REF:        *value = s->value.ref; break;
    case ZZAPP_GL_STENCIL_WRITEMASK:  *value = (int32_t)s->write_mask; break;
    default: return 0;
    }
    return 1;
}

LIST_1(LIST_BEGIN, Begin, uint32_t, GLBegin(CTX, a))
LIST_VOID(LIST_END, End, GLEnd(CTX))
LIST_2(LIST_ANYWHERE, Vertex2f, float, float, GLVertex4f(CTX, a, b, 0.0f, 1.0f))
LIST_3(LIST_ANYWHERE, Vertex3f, float, float, float, GLVertex4f(CTX, a, b, c, 1.0f))
LIST_VECTOR_1(LIST_ANYWHERE, Vertex3fv, float, 3, GLVertex3fv(CTX, (GLfloat *)v))
LIST_2(LIST_ANYWHERE, TexCoord2f, float, float, GLTexCoord2f(CTX, a, b))
LIST_VECTOR_1(LIST_ANYWHERE, TexCoord2fv, float, 2, GLTexCoord2fv(CTX, (GLfloat *)v))
LIST_3(LIST_ANYWHERE, Color3f, float, float, float, GLColor4f(CTX, a, b, c, 1.0f))
LIST_VECTOR_1(LIST_ANYWHERE, Color3fv, float, 3, GLColor3fv(CTX, (GLfloat *)v))
LIST_4(LIST_ANYWHERE, Color4f, float, float, float, float, GLColor4f(CTX, a, b, c, d))
LIST_VECTOR_1(LIST_ANYWHERE, Color4fv, float, 4, GLColor4f(CTX, v[0], v[1], v[2], v[3]))
LIST_4(LIST_ANYWHERE, Color4ub, uint8_t, uint8_t, uint8_t, uint8_t,
       GLColor4ub(CTX, a, b, c, d))
LIST_VECTOR_1(LIST_ANYWHERE, Color3ubv, uint8_t, 3, GLColor3ubv(CTX, (GLubyte *)v))
LIST_VECTOR_1(LIST_ANYWHERE, Color4ubv, uint8_t, 4, GLColor4ubv(CTX, (GLubyte *)v))
static void d_Enable_body(uint32_t cap)
{
    uint32_t index = cap - GL_CLIP_PLANE0;
    mw_stencil_state *s;

    if (index < MW_USER_CLIP_PLANES)
        set_clip_enabled(index, 1);
    else if (cap == GL_STENCIL_TEST && (s = app_stencil_state()) != NULL)
        set_stencil_enabled(s, 1);
    else
        MGLSetState(CTX, cap, 1);
}
LIST_1(LIST_OUTSIDE, Enable, uint32_t, d_Enable_body(a))
static void d_Disable_body(uint32_t cap)
{
    uint32_t index = cap - GL_CLIP_PLANE0;
    mw_stencil_state *s;

    if (index < MW_USER_CLIP_PLANES)
        set_clip_enabled(index, 0);
    else if (cap == GL_STENCIL_TEST && (s = app_stencil_state()) != NULL)
        set_stencil_enabled(s, 0);
    else
        MGLSetState(CTX, cap, 0);
}
LIST_1(LIST_OUTSIDE, Disable, uint32_t, d_Disable_body(a))
static uint8_t w_IsEnabled(uint32_t cap)
{
    uint8_t result;
    int64_t value;

    ENTER();
    if (!list_immediate_allowed()) {
        LEAVE();
        return 0U;
    }
    if (cap != GL_STENCIL_TEST && cap - GL_CLIP_PLANE0 >= MW_USER_CLIP_PLANES) {
        result = GLIsEnabled(CTX, cap);
        LEAVE();
        return result;
    }
    switch (app_state_query(cap, &value)) {
    case 1: result = value != 0; break;
    case -1: result = 0U; break;
    default: result = GLIsEnabled(CTX, cap); break;
    }
    LEAVE();
    return result;
}
LIST_2(LIST_OUTSIDE, AlphaFunc, uint32_t, float, GLAlphaFunc(CTX, a, b))
LIST_2(LIST_OUTSIDE, BlendFunc, uint32_t, uint32_t, GLBlendFunc(CTX, a, b))
LIST_1(LIST_OUTSIDE, DepthFunc, uint32_t, GLDepthFunc(CTX, a))
LIST_1(LIST_OUTSIDE, DepthMask, uint8_t, GLDepthMask(CTX, a))
LIST_2(LIST_OUTSIDE, DepthRange, double, double, GLDepthRange(CTX, a, b))
LIST_1(LIST_OUTSIDE, CullFace, uint32_t, GLCullFace(CTX, a))
LIST_1(LIST_OUTSIDE, FrontFace, uint32_t, GLFrontFace(CTX, a))
LIST_1(LIST_OUTSIDE, ShadeModel, uint32_t, GLShadeModel(CTX, a))
LIST_2(LIST_OUTSIDE, PolygonMode, uint32_t, uint32_t, GLPolygonMode(CTX, a, b))
static void d_Clear_body(uint32_t mask)
{
    mw_ctx *mw;
    struct AmiberryContext *c;

    mw = amiberry_transport_inproc_ctx();
    if (!mw || !mw->stencil) {
        GLClear(CTX, mask);
    } else if ((c = app_state_context()) != NULL) {
        if ((mask & ~(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT |
                      ZZAPP_GL_STENCIL_BUFFER_BIT)) != 0U)
            amiberry_error(c, GL_INVALID_VALUE);
        else if (mask != 0U && amiberry_flush(c))
            mw_ctx_clear_native(mw, mask, c->clear, (float)c->clear_depth);
    }
}
LIST_1(LIST_OUTSIDE, Clear, uint32_t, d_Clear_body(a))
LIST_4(LIST_OUTSIDE, ClearColor, float, float, float, float, GLClearColor(CTX, a, b, c, d))
LIST_4(LIST_OUTSIDE, Viewport, int32_t, int32_t, int32_t, int32_t, GLViewport(CTX, a, b, c, d))
LIST_4(LIST_OUTSIDE, Scissor, int32_t, int32_t, int32_t, int32_t, GLScissor(CTX, a, b, c, d))
LIST_1(LIST_OUTSIDE, MatrixMode, uint32_t, GLMatrixMode(CTX, a))
LIST_VOID(LIST_OUTSIDE, LoadIdentity, GLLoadIdentity(CTX))
static void d_LoadMatrixf(const float *v) { GLLoadMatrixf(CTX, v); }
LIST_VECTOR(LIST_OUTSIDE, LoadMatrixf, (const float *v), (float v[16];), (0),
            (v), (p->v), 16U)
LIST_VOID(LIST_OUTSIDE, PushMatrix, GLPushMatrix(CTX))
LIST_VOID(LIST_OUTSIDE, PopMatrix, GLPopMatrix(CTX))
LIST_4(LIST_OUTSIDE, Rotatef, float, float, float, float, GLRotatef(CTX, a, b, c, d))
LIST_3(LIST_OUTSIDE, Translatef, float, float, float, GLTranslatef(CTX, a, b, c))
LIST_3(LIST_OUTSIDE, Scalef, float, float, float, GLScalef(CTX, a, b, c))
LIST_6D(Ortho, GLOrtho(CTX, a, b, c, d, e, f))
LIST_6D(Frustum, GLFrustum(CTX, a, b, c, d, e, f))
static void w_TexImage2D(uint32_t target, int32_t level, int32_t internal, int32_t width,
                         int32_t height, int32_t border, uint32_t format, uint32_t type,
                         const void *pixels)
{
    ENTER();
    if (list_compiling() && target != 0x8064U /* GL_PROXY_TEXTURE_2D */)
        (void)list_capture_image((struct list_image){ .kind = LIST_DEFINE_IMAGE,
            .target = target, .level = level, .internal = internal, .width = width,
            .height = height, .border = border, .format = format, .type = type }, pixels);
    else if (list_immediate_allowed())
        GLTexImage2D(CTX, target, level, internal, width, height, border, format, type, pixels);
    LEAVE();
}
static void w_TexSubImage2D(uint32_t target, int32_t level, int32_t x, int32_t y,
                            int32_t width, int32_t height, uint32_t format, uint32_t type,
                            const void *pixels)
{
    ENTER();
    if (list_compiling())
        (void)list_capture_image((struct list_image){ .kind = LIST_UPDATE_IMAGE,
            .target = target, .level = level, .x = x, .y = y, .width = width,
            .height = height, .format = format, .type = type }, pixels);
    else
        GLTexSubImage2D(CTX, target, level, x, y, width, height, format, type, pixels);
    LEAVE();
}
LIST_3(LIST_OUTSIDE, TexParameteri, uint32_t, uint32_t, int32_t, GLTexParameteri(CTX, a, b, c))
/* The front end has no GLTexParameterf / GLTexEnvf. Quake passes enum constants. */
static void w_TexParameterf(uint32_t target, uint32_t pname, float param)
{ w_TexParameteri(target, pname, (GLint)param); }
LIST_3(LIST_OUTSIDE, TexEnvi, uint32_t, uint32_t, int32_t, GLTexEnvi(CTX, a, b, c))
static void w_TexEnvf(uint32_t target, uint32_t pname, float param)
{ w_TexEnvi(target, pname, (GLint)param); }
static void w_GenTextures(int32_t n, uint32_t *textures)
{ APP_IMMEDIATE(GLGenTextures(CTX, n, textures)); }
static void w_DeleteTextures(int32_t n, const uint32_t *textures)
{ APP_IMMEDIATE(GLDeleteTextures(CTX, n, textures)); }
LIST_2(LIST_OUTSIDE, BindTexture, uint32_t, uint32_t, GLBindTexture(CTX, a, b))
static void w_Finish(void) { APP_IMMEDIATE(GLFinish(CTX)); }
static void w_Flush(void) { APP_IMMEDIATE(GLFlush(CTX)); }
/* The binding rotates three colour targets and presents the back one, while
 * the front target is the frame the last swap queued.  The front names
 * therefore select the swap target too: the front end's own in-process rule
 * is that its one target answers to both. */
#define ZZAPP_GL_FRONT_LEFT 0x0400U
#define ZZAPP_GL_FRONT 0x0404U
#define ZZAPP_GL_BACK 0x0405U
#define ZZAPP_GL_FOG_COLOR 0x0b66U
static uint32_t swap_target_name(uint32_t mode)
{
    return mode == ZZAPP_GL_FRONT || mode == ZZAPP_GL_FRONT_LEFT ?
           ZZAPP_GL_BACK : mode;
}
LIST_1(LIST_OUTSIDE, DrawBuffer, uint32_t, GLDrawBuffer(CTX, swap_target_name(a)))
LIST_1(LIST_OUTSIDE, ReadBuffer, uint32_t, GLReadBuffer(CTX, swap_target_name(a)))
static void w_ReadPixels(int32_t x, int32_t y, int32_t width, int32_t height,
                         uint32_t format, uint32_t type, void *pixels)
{
    APP_IMMEDIATE(GLReadPixels(CTX, x, y, width, height, format, type, pixels));
}
static const uint8_t *w_GetString(uint32_t name)
{
    static const uint8_t vendor[] = "ZZ9000";
    static const uint8_t version[] = "1.1";
    /* The AAR table does not expose the MiniGL guest extensions. */
    static const uint8_t extensions[] = "";
    static const uint8_t rix[] = "ZZ9000 RasterIX";
    static const uint8_t cpu[] = "ZZ9000 CPU";
    mw_ctx *mw;
    const uint8_t *r = 0;
    ENTER();
    if (!list_outside(amiberry_context(CTX))) {
        LEAVE();
        return NULL;
    }
    switch (name) {
    case 0x1F00u: r = vendor; break;
    case 0x1F02u: r = version; break;
    case 0x1F03u: r = extensions; break;
    case 0x1F01u:
        mw = amiberry_transport_inproc_ctx();
        r = (mw && mw->rix_enabled) ? rix : cpu;
        break;
    default: break;
    }
    LEAVE();
    return r;
}
/* A stock context keeps the existing GL_STENCIL_BITS query. */
static void w_GetIntegerv(uint32_t pname, int32_t *params)
{
    int64_t value;
    int query;

    ENTER();
    query = app_state_query(pname, &value);
    if (query > 0 && params)
        *params = (int32_t)value;
    else if (query == 0) {
        if (pname == ZZAPP_GL_STENCIL_BITS) {
            if (params)
                *params = 0;
        } else
            GLGetIntegerv(CTX, pname, params);
    }
    LEAVE();
}
static void w_GetFloatv(uint32_t pname, float *params)
{
    int64_t value;
    int query;

    ENTER();
    query = app_state_query(pname, &value);
    if (query == 0)
        GLGetFloatv(CTX, pname, params);
    else if (query > 0 && params)
        *params = (float)value;
    LEAVE();
}
static uint32_t w_GetError(void)
{
    uint32_t result;
    mw_ctx *mw;

    ENTER();
    if (app_lists.enabled && !list_outside(amiberry_context(CTX))) {
        LEAVE();
        return GL_NO_ERROR;
    }
    mw = amiberry_transport_inproc_ctx();
    if (mw && mw->stencil) {
        struct AmiberryContext *c = app_state_context();

        if (c != NULL)
            (void)amiberry_flush(c);
    }
    result = GLGetError(CTX);
    if (mw && mw->stencil) {
        if (result == GL_NO_ERROR)
            result = mw->error;
        mw->error = 0U;
    }
    LEAVE();
    return result;
}
LIST_2(LIST_OUTSIDE, Hint, uint32_t, uint32_t, GLHint(CTX, a, b))
static void w_PixelStorei(uint32_t pname, int32_t param)
{ APP_IMMEDIATE(GLPixelStorei(CTX, pname, param)); }
LIST_4(LIST_OUTSIDE, Perspective, double, double, double, double,
       GLUPerspective((GLfloat)a, (GLfloat)b, (GLfloat)c, (GLfloat)d))
static int32_t w_Build2DMipmaps(uint32_t target, int32_t internal, int32_t width,
                               int32_t height, uint32_t format, uint32_t type,
                               const void *pixels)
{
    int32_t result;

    ENTER();
    if (list_compiling())
        result = list_capture_image((struct list_image){ .kind = LIST_BUILD_MIPS,
            .target = target, .internal = internal, .width = width, .height = height,
            .format = format, .type = type }, pixels);
    else
        result = GLUBuild2DMipmaps(CTX, target, internal, width, height, format, type, pixels);
    LEAVE();
    return result;
}
static void w_VertexPointer(int32_t size, uint32_t type, int32_t stride, const void *pointer)
{ APP_IMMEDIATE(GLVertexPointer(CTX, size, type, stride, pointer)); }
static void w_TexCoordPointer(int32_t size, uint32_t type, int32_t stride, const void *pointer)
{ APP_IMMEDIATE(GLTexCoordPointer(CTX, size, type, stride, pointer)); }
static void w_ColorPointer(int32_t size, uint32_t type, int32_t stride, const void *pointer)
{ APP_IMMEDIATE(GLColorPointer(CTX, size, type, stride, pointer)); }
static void w_EnableClientState(uint32_t cap) { APP_IMMEDIATE(GLEnableClientState(CTX, cap)); }
static void w_DisableClientState(uint32_t cap) { APP_IMMEDIATE(GLDisableClientState(CTX, cap)); }
static void w_ClientActiveTextureARB(uint32_t unit)
{ APP_IMMEDIATE(GLClientActiveTextureARB(CTX, unit)); }
static void w_DrawArrays(uint32_t mode, int32_t first, int32_t count)
{
    ENTER();
    if (list_compiling())
        list_capture_arrays(mode, first, count, 0, 0U, NULL);
    else
        GLDrawArrays(CTX, mode, first, count);
    LEAVE();
}
static void w_DrawElements(uint32_t mode, int32_t count, uint32_t type, const void *indices)
{
    ENTER();
    if (list_compiling())
        list_capture_arrays(mode, 0, count, 1, type, indices);
    else
        GLDrawElements(CTX, mode, count, type, indices);
    LEAVE();
}
static void w_LockArrays(uint32_t first, int32_t count)
{ APP_IMMEDIATE(GLLockArrays(CTX, first, count)); }
static void w_UnlockArrays(void) { APP_IMMEDIATE(GLUnlockArrays(CTX)); }
LIST_1(LIST_OUTSIDE, ClearDepth, double, GLClearDepth(CTX, a))
LIST_4(LIST_OUTSIDE, ColorMask, uint8_t, uint8_t, uint8_t, uint8_t,
       GLColorMask(CTX, a, b, c, d))
LIST_2(LIST_OUTSIDE, PolygonOffset, float, float, GLPolygonOffset(CTX, a, b))
static void d_MultMatrixf(const float *v) { GLMultMatrixf(CTX, v); }
LIST_VECTOR(LIST_OUTSIDE, MultMatrixf, (const float *v), (float v[16];), (0),
            (v), (p->v), 16U)
static void d_LoadMatrixd(const double *v) { GLLoadMatrixd(CTX, v); }
LIST_VECTOR(LIST_OUTSIDE, LoadMatrixd, (const double *v), (double v[16];), (0),
            (v), (p->v), 16U)
static void d_MultMatrixd(const double *v) { GLMultMatrixd(CTX, v); }
LIST_VECTOR(LIST_OUTSIDE, MultMatrixd, (const double *v), (double v[16];), (0),
            (v), (p->v), 16U)
static void w_GetDoublev(uint32_t pname, double *out)
{
    int64_t value;
    int query;

    ENTER();
    query = app_state_query(pname, &value);
    if (query == 0)
        GLGetDoublev(CTX, pname, out);
    else if (query > 0 && out)
        *out = (double)value;
    LEAVE();
}
static void w_GetBooleanv(uint32_t pname, uint8_t *out)
{
    int64_t value;
    int query;

    ENTER();
    query = app_state_query(pname, &value);
    if (query == 0)
        GLGetBooleanv(CTX, pname, out);
    else if (query > 0 && out)
        *out = value != 0;
    LEAVE();
}
LIST_1(LIST_OUTSIDE, ActiveTextureARB, uint32_t, GLActiveTextureARB(CTX, a))
LIST_3(LIST_ANYWHERE, MultiTexCoord2fARB, uint32_t, float, float,
       GLMultiTexCoord2fARB(CTX, a, b, c))
static void d_MultiTexCoord2fvARB(uint32_t target, const float *v)
{ GLMultiTexCoord2fvARB(CTX, target, (GLfloat *)v); }
LIST_VECTOR(LIST_ANYWHERE, MultiTexCoord2fvARB, (uint32_t target, const float *v),
            (uint32_t target; float v[2];), (.target = target),
            (target, v), (p->target, p->v), 2U)
LIST_3(LIST_ANYWHERE, Normal3f, float, float, float, GLNormal3f(CTX, a, b, c))
static void w_Normal3fv(const float *v) { if (v) w_Normal3f(v[0], v[1], v[2]); }
static void w_NormalPointer(uint32_t type, int32_t stride, const void *p)
{ APP_IMMEDIATE(GLNormalPointer(CTX, type, stride, p)); }
LIST_3(LIST_OUTSIDE, Lightf, uint32_t, uint32_t, float, GLLightf(CTX, a, b, c))
static void d_Lightfv(uint32_t light, uint32_t pname, const float *v)
{ GLLightfv(CTX, light, pname, v); }
LIST_VECTOR(LIST_OUTSIDE, Lightfv, (uint32_t light, uint32_t pname, const float *v),
            (uint32_t light, pname; float v[4];), (.light = light, .pname = pname),
            (light, pname, v), (p->light, p->pname, p->v), zzapp_gl_vector_values(pname))
LIST_2(LIST_OUTSIDE, LightModelf, uint32_t, float, GLLightModelf(CTX, a, b))
static void d_LightModelfv(uint32_t pname, const float *v) { GLLightModelfv(CTX, pname, v); }
LIST_VECTOR(LIST_OUTSIDE, LightModelfv, (uint32_t pname, const float *v),
            (uint32_t pname; float v[4];), (.pname = pname),
            (pname, v), (p->pname, p->v), zzapp_gl_vector_values(pname))
static void w_LightModeli(uint32_t pname, int32_t v) { w_LightModelf(pname, (float)v); }
LIST_3(LIST_ANYWHERE, Materialf, uint32_t, uint32_t, float, GLMaterialf(CTX, a, b, c))
static void d_Materialfv(uint32_t face, uint32_t pname, const float *v)
{ GLMaterialfv(CTX, face, pname, v); }
LIST_VECTOR(LIST_ANYWHERE, Materialfv, (uint32_t face, uint32_t pname, const float *v),
            (uint32_t face, pname; float v[4];), (.face = face, .pname = pname),
            (face, pname, v), (p->face, p->pname, p->v), zzapp_gl_vector_values(pname))
LIST_2(LIST_OUTSIDE, ColorMaterial, uint32_t, uint32_t, GLColorMaterial(CTX, a, b))
LIST_2(LIST_OUTSIDE, Fogf, uint32_t, float, GLFogf(CTX, a, b))
static void d_Fogfv(uint32_t pname, const float *v)
{
    if (pname == ZZAPP_GL_FOG_COLOR)
        GLFogfv(CTX, pname, (GLfloat *)v);
    else
        GLFogf(CTX, pname, v[0]);
}
LIST_VECTOR(LIST_OUTSIDE, Fogfv, (uint32_t pname, const float *v),
            (uint32_t pname; float v[4];), (.pname = pname),
            (pname, v), (p->pname, p->v), zzapp_gl_vector_values(pname))
static void w_Fogi(uint32_t pname, int32_t v) { w_Fogf(pname, (float)v); }
LIST_1(LIST_OUTSIDE, LineWidth, float, GLLineWidth(CTX, a))
LIST_1(LIST_OUTSIDE, PointSize, float, GLPointSize(CTX, a))
static void w_Color3ub(uint8_t r, uint8_t g, uint8_t b) { w_Color4ub(r, g, b, 255U); }
static void w_Vertex2i(int32_t x, int32_t y) { w_Vertex2f((float)x, (float)y); }
static void w_Vertex2fv(const float *v) { w_Vertex2f(v[0], v[1]); }
static void w_TexCoord2i(int32_t s, int32_t t) { w_TexCoord2f((float)s, (float)t); }
static uint8_t w_IsTexture(uint32_t texture)
{
    uint8_t result;
    ENTER();
    result = list_immediate_allowed() ? GLIsTexture(CTX, texture) : 0U;
    LEAVE();
    return result;
}
static void d_CopyTexImage2D(uint32_t target, int32_t level, uint32_t internal,
                             int32_t x, int32_t y, int32_t w, int32_t h, int32_t border)
{
    GLCopyTexImage2D(CTX, target, level, internal, x, y, w, h, border);
}
LIST_TYPED(LIST_OUTSIDE, CopyTexImage2D,
           (uint32_t target, int32_t level, uint32_t internal, int32_t x,
            int32_t y, int32_t w, int32_t h, int32_t border),
           (uint32_t target, internal; int32_t level, x, y, w, h, border;),
           (target, internal, level, x, y, w, h, border),
           (target, level, internal, x, y, w, h, border),
           (p->target, p->level, p->internal, p->x, p->y, p->w, p->h, p->border))
static void d_CopyTexSubImage2D(uint32_t target, int32_t level, int32_t dx,
                                int32_t dy, int32_t x, int32_t y, int32_t w, int32_t h)
{
    GLCopyTexSubImage2D(CTX, target, level, dx, dy, x, y, w, h);
}
LIST_TYPED(LIST_OUTSIDE, CopyTexSubImage2D,
           (uint32_t target, int32_t level, int32_t dx, int32_t dy, int32_t x,
            int32_t y, int32_t w, int32_t h),
           (uint32_t target; int32_t level, dx, dy, x, y, w, h;),
           (target, level, dx, dy, x, y, w, h),
           (target, level, dx, dy, x, y, w, h),
           (p->target, p->level, p->dx, p->dy, p->x, p->y, p->w, p->h))
static void d_TexEnvfv(uint32_t target, uint32_t pname, const float *v)
{ GLTexEnvfv(CTX, target, pname, v); }
LIST_VECTOR(LIST_OUTSIDE, TexEnvfv, (uint32_t target, uint32_t pname, const float *v),
            (uint32_t target, pname; float v[4];), (.target = target, .pname = pname),
            (target, pname, v), (p->target, p->pname, p->v), zzapp_gl_vector_values(pname))

#if AAR_GL_SLOT_COUNT >= 127
struct app_raster_position {
    double x, y, depth;
    uint32_t color;
    uint8_t valid;
};

static struct app_raster_position g_raster_pos;

static uint8_t raster_color_byte(float value)
{
    if (!(value > 0.0f))
        return 0U;
    return value >= 1.0f ? 255U : (uint8_t)(value * 255.0f + 0.5f);
}

static void d_RasterPos2i_body(int32_t x, int32_t y)
{
    struct AmiberryContext *c = app_state_context();
    const mw_state *s;
    const double *model, *projection;
    double eye[4], clip[4], scale;

    if (!c)
        return;
    s = &amiberry_transport_inproc_ctx()->state;
    model = c->modelview[c->model_top];
    projection = c->projection[c->projection_top];
    g_raster_pos.valid = 0U;
    for (unsigned i = 0; i < 4U; ++i)
        eye[i] = model[i] * x + model[i + 4U] * y + model[i + 12U];
    for (unsigned i = 0; i < MW_USER_CLIP_PLANES; ++i) {
        const float *plane = s->user_clip_plane[i];

        if ((s->user_clip_mask & (1U << i)) &&
            !(plane[0] * eye[0] + plane[1] * eye[1] +
              plane[2] * eye[2] + plane[3] * eye[3] >= 0.0))
            return;
    }
    for (unsigned i = 0; i < 4U; ++i)
        clip[i] = projection[i] * eye[0] + projection[i + 4U] * eye[1] +
            projection[i + 8U] * eye[2] + projection[i + 12U] * eye[3];
    if (!(clip[3] > 0.0) || !isfinite(clip[3]))
        return;
    for (unsigned i = 0; i < 3U; ++i)
        if (!(clip[i] >= -clip[3] && clip[i] <= clip[3]))
            return;
    scale = 0.5 / clip[3];
    /* Match the geometry stage's window precision. An integer position
     * restored by Ortho must not land one pixel short from double roundoff. */
    g_raster_pos.x = (float)(c->viewport[0] + (0.5 + clip[0] * scale) * c->viewport[2]);
    g_raster_pos.y = (float)(c->viewport[1] + (0.5 + clip[1] * scale) * c->viewport[3]);
    g_raster_pos.depth = c->depth_range[0] + (0.5 + clip[2] * scale) *
        (c->depth_range[1] - c->depth_range[0]);
    g_raster_pos.color = ((uint32_t)raster_color_byte(c->color[0]) << 24U) |
                        ((uint32_t)raster_color_byte(c->color[1]) << 16U) |
                        ((uint32_t)raster_color_byte(c->color[2]) << 8U) |
                        raster_color_byte(c->color[3]);
    g_raster_pos.valid = isfinite(g_raster_pos.x) && isfinite(g_raster_pos.y) &&
        g_raster_pos.depth >= 0.0 && g_raster_pos.depth <= 1.0;
}
LIST_2(LIST_OUTSIDE, RasterPos2i, int32_t, int32_t, d_RasterPos2i_body(a, b))

struct app_pixel_call {
    uint32_t width, height, stride;
    float xorig, yorig, xmove, ymove;
    MiniGLPixelKind kind;
    uint8_t bit_offset, reverse;
};

static void app_execute_pixels(struct AmiberryContext *c, const struct app_pixel_call *p,
                               const uint8_t *source)
{
    if (!g_raster_pos.valid)
        return;
    if (p->width && p->height) {
        MiniGLRasterPixels pixels = {
            .source = source,
            .x = g_raster_pos.x - p->xorig,
            .y = g_raster_pos.y - p->yorig,
            .z = g_raster_pos.depth,
            .width = p->width, .height = p->height, .stride = p->stride,
            .color = g_raster_pos.color, .kind = p->kind,
            .bit_offset = p->bit_offset, .reverse = p->reverse
        };

        /* Host submissions are ordered, but RasterIX may still hold draws.
         * The native transfer drains those before it accesses attachments. */
        if (!amiberry_flush(c))
            return;
        if (!mw_ctx_draw_pixels_native(amiberry_transport_inproc_ctx(), &pixels)) {
            amiberry_error(c, GL_INVALID_OPERATION);
            return;
        }
    }
    if (p->kind == MINIGL_PIXELS_BITMAP) {
        g_raster_pos.x += p->xmove;
        g_raster_pos.y += p->ymove;
    }
}

static void app_replay_pixels(const void *data)
{
    const struct app_pixel_call *p = data;

    app_execute_pixels(amiberry_context(CTX), p, (const uint8_t *)(p + 1));
}

static void app_capture_or_draw_pixels(struct AmiberryContext *c, struct app_pixel_call *p,
                                        uint32_t element_bytes, const uint8_t *source)
{
    zzapp_gl_pixel_layout_t layout = { 0 };

    if (p->width && p->height) {
        uint32_t alignment = (uint32_t)c->unpack[0], length = (uint32_t)c->unpack[1];
        uint32_t rows = (uint32_t)c->unpack[2], skip = (uint32_t)c->unpack[3];
        int ok;

        if (p->kind == MINIGL_PIXELS_BITMAP) {
            ok = zzapp_gl_bitmap_layout(p->width, p->height, alignment, length,
                                        rows, skip, &layout);
            p->bit_offset = (uint8_t)(skip & 7U);
            p->reverse = c->unpack[5] != 0;
        } else {
            ok = zzapp_gl_pixel_layout(p->width, p->height, element_bytes, alignment,
                                       length, rows, skip, &layout);
            p->reverse = c->unpack[4] != 0;
        }
        if (!ok || !source) {
            amiberry_error(c, GL_INVALID_VALUE);
            return;
        }
        source += layout.offset;
        p->stride = layout.stride;
    }
    if (list_compiling()) {
        uint64_t bytes = (uint64_t)layout.row_bytes * p->height;
        struct app_pixel_call *saved = list_append(LIST_OUTSIDE, app_replay_pixels,
                                                    sizeof(*saved) + bytes);

        if (saved) {
            uint8_t *dest = (uint8_t *)(saved + 1);

            *saved = *p;
            saved->stride = layout.row_bytes;
            if (bytes && layout.row_bytes == layout.stride)
                memcpy(dest, source, (size_t)bytes);
            else if (bytes)
                for (uint32_t row = 0; row < p->height; ++row)
                    memcpy(dest + (size_t)row * layout.row_bytes,
                           source + (size_t)row * layout.stride, layout.row_bytes);
        }
        if (app_lists.mode == ZZAPP_GL_COMPILE)
            return;
        if (saved) {
            app_replay_pixels(saved);
            return;
        }
    }
    app_execute_pixels(c, p, source);
}

static void w_Bitmap(int32_t width, int32_t height, float xorig, float yorig,
                     float xmove, float ymove, const uint8_t *source)
{
    struct AmiberryContext *c;

    ENTER();
    c = amiberry_context(CTX);
    if (list_outside(c)) {
        if (width < 0 || height < 0 || !isfinite(xorig) || !isfinite(yorig) ||
            !isfinite(xmove) || !isfinite(ymove)) {
            amiberry_error(c, GL_INVALID_VALUE);
        } else {
            struct app_pixel_call p = {
                .width = (uint32_t)width, .height = (uint32_t)height,
                .xorig = xorig, .yorig = yorig, .xmove = xmove, .ymove = ymove,
                .kind = MINIGL_PIXELS_BITMAP
            };

            app_capture_or_draw_pixels(c, &p, 0U, source);
        }
    }
    LEAVE();
}

static void w_DrawPixels(int32_t width, int32_t height, uint32_t format, uint32_t type,
                         const void *source)
{
    struct AmiberryContext *c;
    uint32_t pixel = zzapp_gl_draw_pixel_size(format, type);

    ENTER();
    c = amiberry_context(CTX);
    if (list_outside(c)) {
        if (width < 0 || height < 0) {
            amiberry_error(c, GL_INVALID_VALUE);
        } else if (!pixel) {
            amiberry_error(c, GL_INVALID_ENUM);
        } else {
            struct app_pixel_call p = {
                .width = (uint32_t)width, .height = (uint32_t)height,
                .kind = format == GL_DEPTH_COMPONENT ? MINIGL_PIXELS_DEPTH16 :
                        format == GL_LUMINANCE ? MINIGL_PIXELS_LUMINANCE8 : MINIGL_PIXELS_RGBA8
            };

            app_capture_or_draw_pixels(c, &p, pixel, source);
        }
    }
    LEAVE();
}

static uint8_t w_IsList(uint32_t name)
{
    uint8_t result = 0U;

    ENTER();
    if (list_outside(amiberry_context(CTX))) {
        uint32_t at = list_lower_bound(name);

        result = at < app_lists.count && app_lists.entries[at].name == name &&
            app_lists.entries[at].defined;
    }
    LEAVE();
    return result;
}
#endif


static int zzapp_gl_svc_supports(uint32_t flags)
{
#if defined(MINIGL_MODULE)
    const zzm_app_gl_host_service_t *host = g_module_app_host;

    return ZZM_SERVICE_VERSION_COMPATIBLE(host->version, ZZM_SERVICE_APP_GL_HOST_V4_3) &&
        host->size >= offsetof(zzm_app_gl_host_service_t, svc_gl_flags) +
                      sizeof(host->svc_gl_flags) &&
        (host->svc_gl_flags & flags) == flags;
#else
    (void)flags;
    return 1;
#endif
}

static void fill_table(int stencil)
{
    memset(&g_table, 0, sizeof(g_table));
    g_table.size = (uint32_t)sizeof(g_table);
    g_table.version = AAR_GL_VERSION_11;
    g_table.Begin = w_Begin;
    g_table.End = w_End;
    g_table.Vertex2f = w_Vertex2f;
    g_table.Vertex3f = w_Vertex3f;
    g_table.Vertex3fv = w_Vertex3fv;
    g_table.TexCoord2f = w_TexCoord2f;
    g_table.TexCoord2fv = w_TexCoord2fv;
    g_table.Color3f = w_Color3f;
    g_table.Color3fv = w_Color3fv;
    g_table.Color3ubv = w_Color3ubv;
    g_table.Color4f = w_Color4f;
    g_table.Color4fv = w_Color4fv;
    g_table.Color4ub = w_Color4ub;
    g_table.Color4ubv = w_Color4ubv;
    g_table.Enable = w_Enable;
    g_table.Disable = w_Disable;
    g_table.IsEnabled = w_IsEnabled;
    g_table.AlphaFunc = w_AlphaFunc;
    g_table.BlendFunc = w_BlendFunc;
    g_table.DepthFunc = w_DepthFunc;
    g_table.DepthMask = w_DepthMask;
    g_table.DepthRange = w_DepthRange;
    g_table.CullFace = w_CullFace;
    g_table.FrontFace = w_FrontFace;
    g_table.ShadeModel = w_ShadeModel;
    g_table.PolygonMode = w_PolygonMode;
    g_table.Clear = w_Clear;
    g_table.ClearColor = w_ClearColor;
    g_table.Viewport = w_Viewport;
    g_table.Scissor = w_Scissor;
    g_table.MatrixMode = w_MatrixMode;
    g_table.LoadIdentity = w_LoadIdentity;
    g_table.LoadMatrixf = w_LoadMatrixf;
    g_table.PushMatrix = w_PushMatrix;
    g_table.PopMatrix = w_PopMatrix;
    g_table.Rotatef = w_Rotatef;
    g_table.Translatef = w_Translatef;
    g_table.Scalef = w_Scalef;
    g_table.Ortho = w_Ortho;
    g_table.Frustum = w_Frustum;
    g_table.TexImage2D = w_TexImage2D;
    g_table.TexSubImage2D = w_TexSubImage2D;
    g_table.TexParameteri = w_TexParameteri;
    g_table.TexParameterf = w_TexParameterf;
    g_table.TexEnvi = w_TexEnvi;
    g_table.TexEnvf = w_TexEnvf;
    g_table.GenTextures = w_GenTextures;
    g_table.DeleteTextures = w_DeleteTextures;
    g_table.BindTexture = w_BindTexture;
    g_table.Finish = w_Finish;
    g_table.Flush = w_Flush;
    g_table.DrawBuffer = w_DrawBuffer;
    g_table.ReadBuffer = w_ReadBuffer;
    g_table.ReadPixels = w_ReadPixels;
    g_table.GetString = w_GetString;
    g_table.GetIntegerv = w_GetIntegerv;
    g_table.GetFloatv = w_GetFloatv;
    g_table.GetError = w_GetError;
    g_table.Hint = w_Hint;
    g_table.PixelStorei = w_PixelStorei;
    g_table.Perspective = w_Perspective;
    g_table.Build2DMipmaps = w_Build2DMipmaps;
    g_table.VertexPointer = w_VertexPointer;
    g_table.TexCoordPointer = w_TexCoordPointer;
    g_table.ColorPointer = w_ColorPointer;
    g_table.EnableClientState = w_EnableClientState;
    g_table.DisableClientState = w_DisableClientState;
    g_table.ClientActiveTextureARB = w_ClientActiveTextureARB;
    g_table.DrawArrays = w_DrawArrays;
    g_table.DrawElements = w_DrawElements;
    g_table.LockArrays = w_LockArrays;
    g_table.UnlockArrays = w_UnlockArrays;

    if (stencil) {
        g_table.StencilFunc = w_StencilFunc;
        g_table.StencilOp = w_StencilOp;
        g_table.StencilMask = w_StencilMask;
        g_table.ClearStencil = w_ClearStencil;
    }
    g_table.ClearDepth = w_ClearDepth;
    g_table.ColorMask = w_ColorMask;
    g_table.PolygonOffset = w_PolygonOffset;
    g_table.MultMatrixf = w_MultMatrixf;
    g_table.LoadMatrixd = w_LoadMatrixd;
    g_table.MultMatrixd = w_MultMatrixd;
    g_table.GetDoublev = w_GetDoublev;
    g_table.GetBooleanv = w_GetBooleanv;
    g_table.ActiveTextureARB = w_ActiveTextureARB;
    g_table.MultiTexCoord2fARB = w_MultiTexCoord2fARB;
    g_table.MultiTexCoord2fvARB = w_MultiTexCoord2fvARB;
    g_table.Normal3f = w_Normal3f;
    g_table.Normal3fv = w_Normal3fv;
    g_table.NormalPointer = w_NormalPointer;
    g_table.Lightf = w_Lightf;
    g_table.Lightfv = w_Lightfv;
    g_table.LightModelf = w_LightModelf;
    g_table.LightModelfv = w_LightModelfv;
    g_table.LightModeli = w_LightModeli;
    g_table.Materialf = w_Materialf;
    g_table.Materialfv = w_Materialfv;
    g_table.ColorMaterial = w_ColorMaterial;
    g_table.Fogf = w_Fogf;
    g_table.Fogfv = w_Fogfv;
    g_table.Fogi = w_Fogi;
    g_table.LineWidth = w_LineWidth;
    g_table.PointSize = w_PointSize;
    g_table.Color3ub = w_Color3ub;
    g_table.Vertex2i = w_Vertex2i;
    g_table.Vertex2fv = w_Vertex2fv;
    g_table.TexCoord2i = w_TexCoord2i;
    g_table.IsTexture = w_IsTexture;
    g_table.CopyTexImage2D = w_CopyTexImage2D;
    g_table.CopyTexSubImage2D = w_CopyTexSubImage2D;
    g_table.ClipPlane = w_ClipPlane;
    app_lists.enabled = zzapp_gl_svc_supports(ZZM_APP_GL_SVC_DISPLAY_LISTS);
    if (app_lists.enabled) {
        g_table.GenLists = w_GenLists;
        g_table.NewList = w_NewList;
        g_table.EndList = w_EndList;
        g_table.CallList = w_CallList;
        g_table.CallLists = w_CallLists;
        g_table.DeleteLists = w_DeleteLists;
        g_table.ListBase = w_ListBase;
    }
    g_table.TexEnvfv = w_TexEnvfv;
#if AAR_GL_SLOT_COUNT >= 127
    if (zzapp_gl_svc_supports(ZZM_APP_GL_SVC_PIXELS)) {
        g_raster_pos = (struct app_raster_position){ .color = UINT32_MAX, .valid = 1U };
        g_table.RasterPos2i = w_RasterPos2i;
        g_table.Bitmap = w_Bitmap;
        g_table.DrawPixels = w_DrawPixels;
        if (app_lists.enabled)
            g_table.IsList = w_IsList;
    } else {
        /* An old resident also rejects a table larger than its own. */
        g_table.size = offsetof(aar_gl, RasterPos2i);
    }
#endif
}

static int zzapp_gl_configure_targets(uint32_t width, uint32_t height,
                                      uint32_t buffer_count)
{
    struct AmiberryContext *guest = amiberry_context(mini_CurrentContext);
    UBYTE *payload;

    if (guest == NULL || (payload = amiberry_command(guest, MW_TARGET, 24U)) == NULL)
        return 0;
    mw_put_be32(payload, width);
    mw_put_be32(payload + 4U, height);
    mw_put_be32(payload + 8U, buffer_count);
    mw_put_be32(payload + 12U, 24U);
    mw_put_be32(payload + 16U, width);
    mw_put_be32(payload + 20U, height);
    if (!amiberry_flush(guest))
        return 0;
    /* The front end opens a one-buffer context drawing and reading the front
     * target.  With these rotating targets that is the frame the last swap
     * queued: the draws of each frame landed in the previous frame's buffer,
     * and the buffer a swap sealed kept its initial 0x000000ff fill (or an
     * older frame) until a later swap drew into it. */
    GLDrawBuffer(CTX, ZZAPP_GL_BACK);
    GLReadBuffer(CTX, ZZAPP_GL_BACK);
    return amiberry_flush(guest);
}


int zzapp_gl_bind(uint32_t surface_id, uint32_t flags,
                  const struct aar_gl **out)
{
    uint32_t w, h, pitch, format, front, back;
    uint32_t buffers[3];
    uint32_t bytes;
    int mailbox;
    int stencil = (flags & ZZAPP_GL_BIND_STENCIL4) != 0U;
    int result = AAR_E_NOMEM;
    mw_ctx *mw;
    const char *present_mode;

    if (out)
        *out = 0;
    if (!surface_id ||
        (flags & ~(AAR_ZZ9000_GL_BIND_DIRECT_PRESENT | AAR_ZZ9000_GL_BIND_SYNC_PRESENT |
                   AAR_ZZ9000_GL_BIND_SYNC_RIX_FEED |
                   AAR_ZZ9000_GL_BIND_INLINE_RIX_FEED |
                   ZZAPP_GL_BIND_STENCIL4)) != 0U)
        return AAR_E_INVAL;
    if (g_bound)
        return AAR_E_BUSY;
    if (zzapp_display_bound(&w, &h, &pitch, &format, &front, &back) != AAR_OK)
        return AAR_E_INVAL;
    if (!minigl_target_size_valid(w, h) || !pitch)
        return AAR_E_INVAL;
    if (format != AAR_FMT_RGB565 && format != AAR_FMT_BGRA8888)
        return AAR_E_INVAL;
    g_bound_layout = 0U;
    (void)zzapp_display_layout(&g_bound_layout);
    bytes = w * h * 2U;
    mailbox = zzapp_display_latest();
    g_zero_copy = 0U;
    g_mailbox_direct = 0U;
    if ((flags & AAR_ZZ9000_GL_BIND_DIRECT_PRESENT) == 0U)
        present_mode = "copy (direct not requested)";
    else if (format != AAR_FMT_RGB565)
        present_mode = "copy (not RGB565)";
    else if (!zzapp_gl_direct_layout(mailbox))
        present_mode = "copy (RGB565 layout)";
    else if (pitch != w * 2U)
        present_mode = "copy (padded pitch)";
    else if (mailbox) {
        g_mailbox_generation = zzapp_current_generation();
        if (!zzapp_gl_mailbox_supported())
            present_mode = "copy (mailbox host ABI)";
        else if (!zzapp_gl_mailbox_targets(buffers, bytes))
            present_mode = "copy (mailbox buffers)";
        else {
            g_mailbox_direct = 1U;
            present_mode = "direct";
        }
    } else if (!front || !back)
        present_mode = "copy (missing buffers)";
    else if (((front | back) & 2047U) != 0U)
        present_mode = "copy (unaligned buffers)";
    else {
        g_zero_copy = 1U;
        present_mode = "direct";
    }
    minigl_raster_set_async_feed((flags & AAR_ZZ9000_GL_BIND_SYNC_RIX_FEED) == 0U);
    minigl_platform_set_memfetch_enabled(
        (flags & AAR_ZZ9000_GL_BIND_INLINE_RIX_FEED) == 0U);
    if (!amiberry_inproc_open(w, h)) {
        minigl_raster_set_async_feed(0);
        minigl_platform_set_memfetch_enabled(1);
        return AAR_E_NOMEM;
    }
    mw = amiberry_transport_inproc_ctx();
    if (stencil && (!mw || !mw->rix_enabled || !minigl_raster_stencil_supported())) {
        result = AAR_E_NOSYS;
        goto close_failed;
    }
    if (g_zero_copy && (!mw || !mw_host_bind_direct_rgb565(mw, front, back, 0U,
                                                            bytes))) {
        g_zero_copy = 0U;
        present_mode = "copy (direct buffer bind)";
    }
    if (!zzapp_gl_configure_targets(w, h, g_zero_copy ? 2U : 3U) ||
        (stencil && !mw_ctx_attach_stencil(mw)))
        goto close_failed;
    if (g_mailbox_direct) {
        int leased = mw && mw->rix_enabled && zzapp_gl_mailbox_lease(1) == AAR_OK;

        if (leased && g_bound_layout == AAR_LAYOUT_RGB565_BE)
            mw->direct_color_be = minigl_raster_set_color_byte_swap(1);
        if (leased &&
            (g_bound_layout != AAR_LAYOUT_RGB565_BE || mw->direct_color_be) &&
            mw_host_bind_direct_rgb565(mw, buffers[0], buffers[1], buffers[2],
                                       bytes)) {
            mw->present_select = zzapp_gl_select_mailbox_target;
#if MW_LAZY_TARGET
            mw->present_select_nowait = zzapp_gl_select_mailbox_target_nowait;
            mw->present_select_resume = zzapp_gl_select_mailbox_target_resume;
            mw->present_flush = zzapp_gl_lazy_flush_present;
#endif
        } else {
            g_mailbox_direct = 0U;
            if (mw && mw->direct_color_be) {
                (void)minigl_raster_set_color_byte_swap(0);
                mw->direct_color_be = 0;
            }
            if (leased)
                (void)zzapp_gl_mailbox_lease(0);
            present_mode = "copy (direct buffer bind)";
        }
    }
    /* The module's stdout is not wired to the UART; the module log is. */
    minigl_platform_logf("[app] present: %s", present_mode);
    if ((flags & AAR_ZZ9000_GL_BIND_SYNC_RIX_FEED) != 0U)
        minigl_platform_logf("[app] gl feed: sync");
    else
        minigl_platform_logf("[app] gl feed: async %s",
                             (flags & AAR_ZZ9000_GL_BIND_INLINE_RIX_FEED) != 0U ?
                             "inline" : "memfetch");
    fill_table(stencil);
    g_bound = 1;
    g_surface_id = surface_id;
#if defined(MINIGL_MODULE)
    g_bound_generation = zzapp_current_generation();
#endif
    g_present_count = 0U;
    g_sync_present = (flags & AAR_ZZ9000_GL_BIND_SYNC_PRESENT) != 0U;
    g_present_frame = 0U;
    /* Profiling ARM app GL is opt-in. The 68k transport controls its own
     * profiling with trace_enabled. */
    minigl_profile_set_enabled(ZZAPP_GL_PROFILE_DEFAULT);
    if (out)
        *out = &g_table;
    return AAR_OK;

close_failed:
    amiberry_inproc_close();
    g_zero_copy = 0U;
    g_mailbox_direct = 0U;
    minigl_raster_set_async_feed(0);
    minigl_platform_set_memfetch_enabled(1);
    return result;
}

static void zzapp_gl_clear_present_id(uint32_t source)
{
    g_present_ids[source] = 0U;
    --g_tracked_present_count;
}

static void zzapp_gl_finish_target(uint32_t source, uint32_t reason)
{
#if defined(MINIGL_MODULE)
    uint64_t frame_id = g_present_ids[source];

    if (frame_id != 0U) {
        zzapp_gl_clear_present_id(source);
        if (reason != AAR_PRESENT_REASON_CANCELLED && zzapp_services_stop_requested())
            reason = AAR_PRESENT_REASON_CANCELLED;
        g_module_app_host->finish_tracked(g_bound_generation, frame_id, reason);
    }
#else
    (void)source;
    (void)reason;
#endif
}

/* Feedback can expire while a target still belongs to the renderer. Leave
 * the target in the queue so a later swap can advance it under the same
 * fence and display-ownership rules as an ordinary frame. */
static int zzapp_gl_expire_tracked(void)
{
    uint64_t now;
    unsigned i;
    int expired = 0;

    if (g_tracked_present_count == 0U)
        return 0;
    now = minigl_platform_time_us();
    for (i = 0U; i < g_present_count; ++i) {
        uint32_t source = g_present_queue[i].source;

        if (g_present_ids[source] != 0U &&
            now - g_present_enqueued_us[source] >= ZZAPP_GL_HANDOFF_TIMEOUT_US) {
            zzapp_gl_finish_target(source, AAR_PRESENT_REASON_TIMEOUT);
            expired = 1;
        }
    }
    return expired;
}

void zzapp_gl_unbind(void)
{
    unsigned i;

    if (!g_bound)
        return;
    for (i = 0U; i < g_present_count; ++i)
        zzapp_gl_finish_target(g_present_queue[i].source, AAR_PRESENT_REASON_CANCELLED);
    list_reset();
    amiberry_inproc_close();
    if (g_mailbox_direct)
        (void)zzapp_gl_mailbox_lease(0);
    g_surface_id = 0;
    g_present_count = 0U;
    g_zero_copy = 0U;
    g_mailbox_direct = 0U;
    g_sync_present = 0U;
    g_bound_layout = 0U;
    g_bound = 0;
    minigl_raster_set_async_feed(0);
    minigl_platform_set_memfetch_enabled(1);
    minigl_profile_set_enabled(0);
}

void zzapp_gl_reclaim(void)
{
    /* Forced app reclamation discards a parked GL stack without its normal
     * API epilogue, so no stale call may keep worker dispatch deferred. */
    g_module_in_api = 0;
    zzapp_gl_unbind();
}

static uint32_t dest_format(uint32_t format, uint32_t layout)
{
    if (format == AAR_FMT_RGB565) {
        /* P96 defaults to high-byte-first; the bound layout decides. */
        if (layout == AAR_LAYOUT_RGB565_LE)
            return ZZ9K_MGL_PIXFMT_RGB565_LE;
        return ZZ9K_MGL_PIXFMT_RGB565_BE;
    }
    if (layout == AAR_LAYOUT_RGBA8888)
        return ZZ9K_MGL_PIXFMT_RGBA32;
    return ZZ9K_MGL_PIXFMT_BGRA32;
}

/* The MiniGL present helpers have no BGR565 pixel format; the R/B-swapped
 * variants of the bound layout are written here directly. */
static int copy_bgr565(const uint32_t *src_rgba, int rgb565_source,
                       uint32_t w, uint32_t h, uint32_t pitch, uint8_t *vram,
                       uint32_t vram_len, int little_end)
{
    uint32_t x;
    uint32_t y;

    if (!src_rgba || !vram || vram_len < pitch || pitch < w * 2U)
        return 0;
    for (y = 0; y < h; y++) {
        uint8_t *row = vram + y * pitch;
        const uint32_t *in = src_rgba + y * w;

        for (x = 0; x < w; x++) {
            uint16_t value;

            if (rgb565_source) {
                uint16_t rgb = ((const uint16_t *)in)[x];

                value = (uint16_t)(((rgb & 0x001fu) << 11) |
                                   (rgb & 0x07e0u) |
                                   ((rgb & 0xf800u) >> 11));
            } else {
                uint32_t c = in[x];

                value = (uint16_t)((((c >> 11) & 0x1fu) << 11) |
                                   ((c >> 13) & 0x7e0u) |
                                   (((c >> 24) & 0xf8u) >> 3));
            }
            row[x * 2U] = little_end ? (uint8_t)value : (uint8_t)(value >> 8);
            row[x * 2U + 1U] = little_end ? (uint8_t)(value >> 8)
                                          : (uint8_t)value;
        }
    }
    return 1;
}

static int copy_bound(const uint32_t *src, int rgb565,
                      uint32_t w, uint32_t h, uint32_t pitch, uint32_t format,
                      uint32_t card)
{
    ZZ9KMiniGLPacketPresent pres;
    uint8_t *vram;
    uint32_t vram_len;

    if (!src || !card || !w || !h || !pitch)
        return 0;
    memset(&pres, 0, sizeof(pres));
    pres.target_width = w;
    pres.target_height = h;
    pres.window_w = w;
    pres.window_h = h;
    pres.dest_offset = MNT_FB_BASE;
    pres.dest_pitch = pitch;
    pres.dest_format = dest_format(format, g_bound_layout);
#if defined(MINIGL_HOST_TEST)
    if (g_test_p96) {
        vram = g_test_p96;
        vram_len = g_test_p96_bytes;
    } else
#endif
    {
        vram = (uint8_t *)(uintptr_t)card;
        vram_len = pitch * h;
    }
    if (!vram || vram_len < pitch)
        return 0;

    if (format == AAR_FMT_RGB565 &&
        (g_bound_layout == AAR_LAYOUT_BGR565_BE ||
         g_bound_layout == AAR_LAYOUT_BGR565_LE)) {
        return copy_bgr565(src, rgb565, w, h, pitch, vram, vram_len,
                           g_bound_layout == AAR_LAYOUT_BGR565_LE);
    }
    /* present_copy addresses vram + dest_offset - MNT_FB_BASE. With
     * dest_offset == MNT_FB_BASE the write starts at vram, which is the
     * bound ARM address (or the host mock). */
    /* No row flip for the RGB565 layout: it is the same memory the RGBA
     * view converts in place, and that view has always presented unflipped
     * and correct on hardware (app-runtime-25: all-RasterIX frames,
     * converted per packet). The earlier flip came from the 68k span
     * convention and double-flipped. */
    if (rgb565)
        return minigl_present_copy_rgb565(&pres, (const uint16_t *)src, vram, vram_len);
    return minigl_present_copy(&pres, src, vram, vram_len);
}

static int zzapp_gl_queue_flip(uint32_t surface_id)
{
#if defined(MINIGL_MODULE)
    return zzapp_svc_display_flip(surface_id);
#else
    return zzapp_svc_display_flip_async(surface_id);
#endif
}

static void zzapp_gl_release_target(mw_ctx *mw, uint32_t source)
{
    mw->present_queued[source] = 0U;
    if (--g_present_count != 0U)
        g_present_queue[0] = g_present_queue[1];
}

static void zzapp_gl_present_layout_mismatch(const mw_ctx *mw, uint32_t source,
                                             uint8_t current)
{
#ifndef MINIGL_HOST_TEST
    static uint64_t window_us;
    static uint32_t count;
    uint64_t now;

    ++count;
    now = minigl_platform_time_us();
    if (now - window_us < 1000000ULL)
        return;
    window_us = now;
    minigl_platform_logf("[present] b=%lu sub=%lu flag=%u->%u reason=copy n=%lu",
                         (unsigned long)source,
                         (unsigned long)mw->present_submit_frame[source],
                         (unsigned)mw->present_submit_rgb565[source],
                         (unsigned)current, (unsigned long)count);
    count = 0U;
#else
    (void)mw;
    (void)source;
    (void)current;
#endif
}

#if defined(MINIGL_HOST_TEST)
static uint32_t g_test_present_invalidates;
void zzapp_gl_test_reset_invalidates(void) { g_test_present_invalidates = 0U; }
uint32_t zzapp_gl_test_invalidates(void) { return g_test_present_invalidates; }
#endif

static void present_cache_invalidate(uintptr_t address, size_t bytes)
{
#if defined(MINIGL_HOST_TEST)
    g_test_present_invalidates++;
#endif
    minigl_platform_cache_invalidate(NULL, address, bytes);
}

#if defined(MINIGL_HOST_TEST)
/* Direct seam for byte-exact layout checks: sets the bound layout like
 * zzapp_gl_bind would and runs one copy. */
int zzapp_gl_test_copy_bound(const uint32_t *src, int rgb565,
                             uint32_t w, uint32_t h, uint32_t pitch,
                             uint32_t format, uint32_t card, uint32_t layout)
{
    int ok;

    g_bound_layout = layout;
    ok = copy_bound(src, rgb565, w, h, pitch, format, card);
    g_bound_layout = 0U;
    return ok;
}
#endif

/* The address RasterIX renders colour target `index` at. */
static uintptr_t zzapp_gl_target_address(const mw_ctx *mw, uint32_t index)
{
    return mw->color_direct[index] ?
        (uintptr_t)mw->direct_color_buffers[index] :
        (uintptr_t)mw->color_buffers[index];
}

/* 1: handed off; -1: failed handoff; 0: no handoff yet. */
static int zzapp_gl_present_pending(mw_ctx *mw, int deferred)
{
    uint32_t w, h, pitch, format, front, back, card;
    uint32_t source;
    uint32_t copy_us, flip_us;
    uint64_t started;
    uint64_t frame_id;
    int flip_status;
    int rgb565;

    if (!deferred)
        (void)zzapp_gl_expire_tracked();
    if (g_present_count == 0U)
        return 0;
    source = g_present_queue[0].source;
    if (source >= 3U)
        return 0;
    frame_id = g_present_ids[source];
    /* Switching contexts retires the outgoing ring or loses its surface.
     * Never poll another context's ring (or the empty standalone raster)
     * for a frame the app submitted before that switch. */
    if (g_present_queue[0].lazy && mw->present_lost)
        return -1;
    if (!g_present_queue[0].lazy || mw_host_rix_platform_context() == mw) {
        int ready = minigl_raster_target_ready(zzapp_gl_target_address(mw, source));

        if (g_present_queue[0].lazy && minigl_raster_engine_failed())
            return -1;
        if (!ready)
            return 0;
    }
    if (g_mailbox_direct) {
        w = mw->width;
        h = mw->height;
        pitch = w * 2U;
        format = AAR_FMT_RGB565;
    } else {
        if (!zzapp_display_flip_idle())
            return 0;
        if (zzapp_display_bound(&w, &h, &pitch, &format, &front, &back) != AAR_OK ||
            !w || !h || !pitch || h > UINT32_MAX / pitch)
            goto failed;
    }
    if (!mw->color_direct[source] && !mw->color_buffers[source])
        goto failed;
    card = g_mailbox_direct ? (uint32_t)(uintptr_t)mw->direct_color_buffers[source] :
                              (back ? back : front);
    rgb565 = mw->color_rgb565[source] != 0U;
    if (mw->present_submit_rgb565[source] != (uint8_t)rgb565)
        zzapp_gl_present_layout_mismatch(mw, source, (uint8_t)rgb565);
    started = minigl_platform_time_us();
    minigl_profile_push(MGLP_SWAP_COPY);
    if (g_mailbox_direct && mw->color_direct[source]) {
        /* RasterIX has finished its HP writes. No CPU has written the
         * frame; scanout reads DDR directly and needs no cache operation. */
    } else if (mw->color_direct[source]) {
        if ((uint32_t)(uintptr_t)mw->direct_color_buffers[source] != card) {
            minigl_profile_pop();
            goto failed;
        }
        /* RasterIX writes DDR directly.  Discard any old CPU view before
         * aar-run's flip service performs its scanout cache hand-off. */
        present_cache_invalidate((uintptr_t)mw->direct_color_buffers[source],
                                 (size_t)w * h * 2U);
        minigl_platform_barrier(NULL);
    } else if (rgb565) {
        /*
         * RasterIX owns the RGB565 half of this colour target and wrote it
         * over DDR. Its fence was observed above, but the ARM still needs
         * to discard cached target lines before the NEON row copy reads
         * them.
         */
        present_cache_invalidate((uintptr_t)mw->color_buffers[source],
                                 (size_t)w * h * 2U);
        if (!copy_bound(mw->color_buffers[source], rgb565, w, h, pitch, format, card)) {
            minigl_profile_pop();
            goto failed;
        }
    } else {
        /*
         * CPU-written RGBA target (software frame, or a RasterIX frame
         * that finished back to RGBA through minigl_raster_finish). This
         * core's cache holds the only up-to-date lines; invalidating
         * before copy_bound reads them back would discard them.
         */
        if (!copy_bound(mw->color_buffers[source], rgb565, w, h, pitch, format, card)) {
            minigl_profile_pop();
            goto failed;
        }
    }
    minigl_profile_pop();
    copy_us = (uint32_t)(minigl_platform_time_us() - started);
    started = minigl_platform_time_us();
    minigl_profile_push(MGLP_SWAP_FLIP);
    if (g_mailbox_direct)
        flip_status = zzapp_gl_mailbox_present(card, mw->color_direct[source], frame_id);
    else {
#if defined(MINIGL_MODULE)
        if (frame_id != 0U || deferred)
            flip_status = g_module_app_host->flip_bound_tracked(g_bound_generation, frame_id);
        else
#endif
            flip_status = zzapp_gl_queue_flip(g_surface_id);
    }
    minigl_profile_pop();
    if (flip_status == AAR_E_BUSY)
        return 0;
    if (flip_status != AAR_OK)
        goto failed;
    if (frame_id != 0U)
        zzapp_gl_clear_present_id(source);
    flip_us = (uint32_t)(minigl_platform_time_us() - started);
    mw_ctx_diag_add_present_wait(mw, source, copy_us, flip_us, 0U);
    mw_ctx_diag_presented(mw, source, (const uint8_t *)(uintptr_t)card,
                          pitch, format, w, h);
    zzapp_gl_release_target(mw, source);
    return 1;

failed:
    if (g_mailbox_direct) {
        zzapp_gl_finish_target(source, AAR_PRESENT_REASON_BACKEND);
        return -1;
    }
    if (frame_id == 0U && !deferred)
        return 0;
    zzapp_gl_finish_target(source, AAR_PRESENT_REASON_BACKEND);
    /* Without a handoff the direct buffers did not change display ownership. */
    if (g_zero_copy)
        return 0;
    zzapp_gl_release_target(mw, source);
    return -1;
}

#if MW_LAZY_TARGET
/* A spare back buffer lets the app draw again. It does not mean the
 * outgoing buffer's fence has signalled. Service that frame independently
 * of target acquisition, in queue order, even if the app stops swapping. */
static int zzapp_gl_lazy_present_queued(const mw_ctx *mw)
{
    return g_bound && g_mailbox_direct && g_present_count && mw && !mw->present_lost &&
           (mw->target_deferred || g_present_queue[0].lazy);
}
#endif

#if defined(MINIGL_MODULE)
int zzapp_gl_has_present_work(void)
{
#if MW_LAZY_TARGET
    if (g_present_count && zzapp_gl_lazy_present_queued(amiberry_transport_inproc_ctx()))
        return 1;
#endif
    /* Queued P96 direct needs the submitting app thread for its ownership wait. */
    return g_tracked_present_count != 0U && (!g_zero_copy || g_mailbox_direct);
}

static int zzapp_gl_poll_present_owner(void)
{
    mw_ctx *mw;

    if (zzapp_gl_expire_tracked())
        return 1;
    mw = amiberry_transport_inproc_ctx();
#if MW_LAZY_TARGET
    if (zzapp_gl_lazy_present_queued(mw)) {
        int worked = 0;
        int presented;
        uint32_t index;

        if (!mw_ctx_rebind_deferred(mw)) {
            mw_ctx_target_lost(mw);
            return 1;
        }
        while ((presented = zzapp_gl_present_pending(mw, 1)) > 0)
            worked = 1;
        if (presented < 0) {
            mw_ctx_target_lost(mw);
            return 1;
        }
        /* Only a swap that missed its next target started the watchdog. */
        if (mw->target_deferred && g_present_count != 0U &&
            minigl_platform_time_us() - g_lazy_miss_us >= 3000000U &&
            zzapp_gl_owned_free_target(mw, &index) <= 0) {
            minigl_platform_log("[app] direct present target wait timed out");
            mw_ctx_target_lost(mw);
            return 1;
        }
        return worked;
    }
#endif

    /* Always process the head, even if it is an untracked predecessor. */
    return mw && zzapp_gl_present_pending(mw, 1) != 0;
}

int zzapp_gl_poll_present(void)
{
    return zzapp_gl_has_present_work() &&
           g_module_app_host->poll_present(g_bound_generation, zzapp_gl_poll_present_owner);
}
#endif

static void zzapp_gl_enqueue(mw_ctx *mw, uint32_t outgoing, uint64_t frame_id, int lazy)
{
    if (frame_id != 0U) {
        g_present_ids[outgoing] = frame_id;
        g_present_enqueued_us[outgoing] = minigl_platform_time_us();
        ++g_tracked_present_count;
    }
    g_present_queue[g_present_count].source = (uint8_t)outgoing;
    g_present_queue[g_present_count].lazy = (uint8_t)lazy;
    ++g_present_count;
    mw->present_queued[outgoing] = 1U;
    mw->present_submit_rgb565[outgoing] = mw->color_rgb565[outgoing];
    mw->present_submit_frame[outgoing] = ++g_present_frame;
    if (minigl_raster_feed_pending())
        (void)minigl_raster_try_feed(RIX_DRV_FEED_SOURCE_SWAP);
}

/* After sealing the draw target, submit every ready frame in order. Only
 * the card can retire pending into shown, and only our submits take away an
 * owned buffer. A vblank between the query and the rebind can only add a
 * spare, so an owned, unqueued slot stays writable. */
static uint32_t zzapp_gl_select_mailbox_target(mw_ctx *mw, uint32_t outgoing)
{
    uint64_t waiting_since = 0U;
    int waited = 0;

    if (g_present_count == 2U)
        return UINT32_MAX;
    zzapp_gl_enqueue(mw, outgoing, g_mailbox_submit_id, 0);
    if (g_sync_present && !minigl_raster_drain())
        return UINT32_MAX;
    for (;;) {
        uint32_t owned[2];
        uint32_t i, j;
        int presented;

        do {
            presented = zzapp_gl_present_pending(mw, 0);
        } while (presented > 0);
        if (presented < 0 || zzapp_gl_mailbox_owned(&owned[0], &owned[1]) != AAR_OK)
            return UINT32_MAX;
        for (i = 0U; i < 2U; ++i) {
            if (!owned[i])
                continue;
            for (j = 0U; j < 3U; ++j) {
                if ((uintptr_t)mw->direct_color_buffers[j] == owned[i] &&
                    !mw->present_queued[j]) {
                    if (waited)
                        mw_ctx_diag_add_wait(mw, 0U, 0U, 0U,
                            (uint32_t)(minigl_platform_time_us() - waiting_since));
                    return j;
                }
            }
        }
        /* Pending might latch before the GPU finishes, so a wait on just
         * the GPU would stall unnecessarily. Poll both after each yield. */
        if (zzapp_services_stop_requested())
            return UINT32_MAX;
        if (!waited) {
            waiting_since = minigl_platform_time_us();
            waited = 1;
        } else if (minigl_platform_time_us() - waiting_since >= 3000000U) {
            minigl_platform_log("[app] direct present target wait timed out");
            return UINT32_MAX;
        }
        zzapp_host_yield_wait();
    }
}

#if MW_LAZY_TARGET
/* 1: *index is an owned colour target no queued frame still uses; 0: none;
 * -1: the mailbox is gone.  The scan of zzapp_gl_select_mailbox_target. */
static int zzapp_gl_owned_free_target(const mw_ctx *mw, uint32_t *index)
{
    uint32_t owned[2];
    uint32_t i, j;

    if (zzapp_gl_mailbox_owned(&owned[0], &owned[1]) != AAR_OK)
        return -1;
    for (i = 0U; i < 2U; ++i) {
        if (!owned[i])
            continue;
        for (j = 0U; j < 3U; ++j) {
            if ((uintptr_t)mw->direct_color_buffers[j] == owned[i] &&
                !mw->present_queued[j]) {
                *index = j;
                return 1;
            }
        }
    }
    return 0;
}

/* The eager selector up to the point where it would wait.  When an owned,
 * unqueued target exists it returns the same index after the same calls in the
 * same order; when the eager selector would yield, it returns
 * MW_PRESENT_SELECT_DEFER with the frame already enqueued and presented as far
 * as the GPU allows.  Tracked frames and synchronous present stay eager. */
static uint32_t zzapp_gl_select_mailbox_target_nowait(mw_ctx *mw, uint32_t outgoing)
{
    uint32_t index = 0U;
    int presented;
    int found;

    if (g_mailbox_submit_id != 0U || g_sync_present)
        return zzapp_gl_select_mailbox_target(mw, outgoing);
    if (g_present_count == 2U)
        return UINT32_MAX;
    zzapp_gl_enqueue(mw, outgoing, 0U, 1);
    do {
        presented = zzapp_gl_present_pending(mw, 0);
    } while (presented > 0);
    if (presented < 0)
        return UINT32_MAX;
    found = zzapp_gl_owned_free_target(mw, &index);
    if (found < 0)
        return UINT32_MAX;
    if (found)
        return index;
    if (zzapp_services_stop_requested())
        return UINT32_MAX;
    g_lazy_miss_us = minigl_platform_time_us();
    return MW_PRESENT_SELECT_DEFER;
}

/* The wait the eager selector does, taken when the target is first needed:
 * same drain/present loop, same ownership scan, same stop check, same
 * yield_wait and the same 3 s watchdog, measured from the first miss here. */
static uint32_t zzapp_gl_select_mailbox_target_resume(mw_ctx *mw, uint32_t outgoing)
{
    /* The watchdog keeps its origin at the first miss, at the swap. */
    const uint64_t waiting_since = g_lazy_miss_us;

    (void)outgoing;
    for (;;) {
        uint32_t index = 0U;
        int presented;
        int found;

        do {
            presented = zzapp_gl_present_pending(mw, 0);
        } while (presented > 0);
        if (presented < 0)
            return UINT32_MAX;
        found = zzapp_gl_owned_free_target(mw, &index);
        if (found < 0)
            return UINT32_MAX;
        if (found) {
            mw_ctx_diag_add_wait(mw, 0U, 0U, 0U,
                (uint32_t)(minigl_platform_time_us() - waiting_since));
            return index;
        }
        if (zzapp_services_stop_requested())
            return UINT32_MAX;
        if (minigl_platform_time_us() - waiting_since >= 3000000U) {
            minigl_platform_log("[app] direct present target wait timed out");
            return UINT32_MAX;
        }
        zzapp_host_yield_wait();
    }
}

/* Another context is about to take the rasterizer (system thread: a 68k
 * client opening or submitting).  The eager swap had presented its frame by
 * now, so wait for the fence the same way and present it, selecting the GL
 * owner through the host's worker interface; the eager 3 s limit counts from
 * the swap's first miss.  On expiry or a mailbox failure the surface is lost,
 * as it would have been at the swap. */
static int zzapp_gl_lazy_present_head_owner(void)
{
    mw_ctx *mw = amiberry_transport_inproc_ctx();
    uint32_t index;
    int presented;

    if (!mw)
        return 0;
    presented = zzapp_gl_present_pending(mw, 1);
    /* The eager wait ends on a stop request when no target is free; the
     * request is read here, with the GL owner selected. */
    if (presented == 0 && g_present_count != 0U &&
        zzapp_services_stop_requested() &&
        zzapp_gl_owned_free_target(mw, &index) <= 0)
        presented = -1;
    if (presented < 0)
        mw_ctx_target_lost(mw);
    return presented;
}

static void zzapp_gl_lazy_flush_present(mw_ctx *mw)
{
    if (!g_bound || !g_mailbox_direct || mw != amiberry_transport_inproc_ctx())
        return;
    while (g_present_count != 0U && mw->target_deferred && !mw->present_lost) {
        int polled = g_module_app_host->poll_present(
            g_bound_generation, zzapp_gl_lazy_present_head_owner);

        if (polled > 0)
            continue;
        if (polled < 0)
            return; /* lost, marked under the selected owner */
        if (minigl_platform_time_us() - g_lazy_miss_us >= 3000000U) {
            minigl_platform_log("[app] direct present target wait timed out");
            mw_ctx_target_lost(mw);
            return;
        }
    }
}

/* Give a ready frame a chance between GL calls as well as on worker ticks.
 * Limit these extra fence checks to one pass per 100 us. */
static void zzapp_gl_lazy_poll_present(void)
{
    static uint64_t last_us;
    mw_ctx *mw = amiberry_transport_inproc_ctx();
    uint64_t now;

    if (!zzapp_gl_lazy_present_queued(mw))
        return;
    now = minigl_platform_time_us();
    if (now - last_us < 100U)
        return;
    last_us = now;
    if (!mw_ctx_rebind_deferred(mw))
        return;
    for (;;) {
        int presented = zzapp_gl_present_pending(mw, 0);

        if (presented > 0)
            continue;
        if (presented < 0)
            mw_ctx_target_lost(mw);
        return;
    }
}
#endif

/* The host flip wait registers with the core-1 service pass, which wakes
 * this thread as soon as the scanout acknowledgement lands, and reports a
 * flip that takes unusually long. */
static int zzapp_gl_wait_flip_idle(void)
{
    return zzapp_display_wait_flip_idle() == AAR_OK;
}


static int zzapp_gl_make_target_available(mw_ctx *mw)
{
    while (g_present_count == 2U) {
        uintptr_t oldest = zzapp_gl_target_address(mw, g_present_queue[0].source);

        if (zzapp_gl_present_pending(mw, 0))
            continue;
        if (!minigl_raster_target_ready(oldest)) {
            int ok;
            uint64_t started = minigl_platform_time_us();

            minigl_profile_push(MGLP_SWAP_DRAIN);
            ok = minigl_raster_wait_target(oldest);
            minigl_profile_pop();
            mw_ctx_diag_add_wait(mw, 0U, 0U,
                                 (uint32_t)(minigl_platform_time_us() - started), 0U);
            if (!ok) {
                /* Keep the target fenced after a failed drain. */
                zzapp_gl_finish_target(g_present_queue[0].source, AAR_PRESENT_REASON_BACKEND);
                return 0;
            }
            continue;
        }
        {
            uint64_t started = minigl_platform_time_us();

            int idle;

            minigl_profile_push(MGLP_SWAP_FLIP);
            idle = zzapp_gl_wait_flip_idle();

            minigl_profile_pop();
            if (!idle)
                return 0;
            mw_ctx_diag_add_wait(mw, 0U,
                                 (uint32_t)(minigl_platform_time_us() - started), 0U, 0U);
        }
    }
    return 1;
}

static int zzapp_gl_swap_frame(uint64_t frame_id)
{
    mw_ctx *mw;
    struct AmiberryContext *guest;
    uint32_t outgoing;
    uint64_t target_started;
    int status = AAR_E_IO;

    zzapp_api_enter();
    if (!g_bound) {
        status = AAR_E_NOSYS;
        goto done;
    }
    mw = amiberry_transport_inproc_ctx();
    if (!mw || mw->present_lost)
        goto done;
#if MW_LAZY_TARGET
    /* A previous swap's target must be bound before this frame's outgoing
     * buffer is read from state.target.back, as a no-draw swap would. */
    if (mw->target_deferred && !mw_ctx_ensure_target(mw))
        goto done;
#endif
    if (!g_mailbox_direct) {
        /* Copy has fixed rotation; make room before rebinding its target. */
        (void)zzapp_gl_present_pending(mw, 0);
        target_started = minigl_platform_time_us();
        if (!zzapp_gl_make_target_available(mw))
            goto done;
        mw_ctx_diag_add_wait(mw, 0U, 0U, 0U,
                             (uint32_t)(minigl_platform_time_us() - target_started));
    }
    outgoing = mw->state.target.back;
    guest = amiberry_context(mini_CurrentContext);
    if (!guest ||
        (frame_id != 0U && (outgoing >= 3U || zzapp_services_stop_requested())))
        goto done;
    g_mailbox_submit_id = frame_id;
    if (amiberry_has_pending_command(guest, MW_PRESENT)) {
        if (!amiberry_flush(guest))
            goto done;
    } else if (guest && (!amiberry_flush(guest) ||
                         !amiberry_command(guest, MW_PRESENT, 0) ||
                         !amiberry_flush(guest))) {
        goto done;
    }
    if (g_mailbox_direct) {
        /* MW_PRESENT queued and selected a target through the hook. */
        if (!mw->present_lost &&
#if MW_LAZY_TARGET
            (mw->target_deferred || mw->state.target.back != outgoing))
#else
            mw->state.target.back != outgoing)
#endif
            status = AAR_OK;
        minigl_profile_report();
        goto done;
    }
    if (outgoing >= 3U || g_present_count == 2U)
        goto done;
    if ((frame_id != 0U || mw->stencil != NULL) && mw->state.target.back == outgoing)
        goto done;
    zzapp_gl_enqueue(mw, outgoing, frame_id, 0);
    status = AAR_OK;
    if (g_zero_copy) {
        int ok;
        uint64_t started;

        /* With two P96 buffers, MW_PRESENT has rebound RasterIX to the
         * currently displayed one.  Do not return to the app until the flip
         * makes it hidden; this deliberately trades the old two-frame queue
         * for ownership safety. */
        started = minigl_platform_time_us();
        minigl_profile_push(MGLP_SWAP_DRAIN);
        ok = minigl_raster_wait_target(zzapp_gl_target_address(mw, outgoing));
        minigl_profile_pop();
        mw_ctx_diag_add_present_wait(mw, outgoing, 0U, 0U,
                                     (uint32_t)(minigl_platform_time_us() - started));
        if (!ok) {
            zzapp_gl_finish_target(outgoing, AAR_PRESENT_REASON_BACKEND);
            goto done;
        }
        if (zzapp_gl_present_pending(mw, 0) <= 0) {
            zzapp_gl_finish_target(outgoing, AAR_PRESENT_REASON_BACKEND);
            goto done;
        }
        started = minigl_platform_time_us();
        minigl_profile_push(MGLP_SWAP_FLIP);
        ok = zzapp_gl_wait_flip_idle();
        minigl_profile_pop();
        if (!ok)
            goto done;
        mw_ctx_diag_add_wait(mw, 0U,
                             (uint32_t)(minigl_platform_time_us() - started), 0U, 0U);
    }
    else if (g_sync_present) {
        int ok;
        uint64_t started = minigl_platform_time_us();

        minigl_profile_push(MGLP_SWAP_DRAIN);
        ok = minigl_raster_drain();
        minigl_profile_pop();
        mw_ctx_diag_add_present_wait(mw, outgoing, 0U, 0U,
                                     (uint32_t)(minigl_platform_time_us() - started));
        if (!ok) {
            zzapp_gl_finish_target(outgoing, AAR_PRESENT_REASON_BACKEND);
            goto done;
        }
        while (g_present_count != 0U) {
            if (zzapp_gl_present_pending(mw, 0) <= 0)
                goto done;
            minigl_profile_push(MGLP_SWAP_FLIP);
            ok = zzapp_gl_wait_flip_idle();
            minigl_profile_pop();
            if (!ok)
                goto done;
        }
    }
    minigl_profile_report();
done:
    g_mailbox_submit_id = 0U;
    zzapp_api_leave();
    return status;
}

void zzapp_gl_swap(void)
{
    (void)zzapp_gl_swap_frame(0U);
}

#if defined(MINIGL_MODULE)
int zzapp_gl_swap_tracked(uint64_t frame_id)
{
    const zzm_app_gl_host_service_t *host = g_module_app_host;

    if (frame_id == 0U)
        return AAR_E_INVAL;
    if (host->size < offsetof(zzm_app_gl_host_service_t, poll_present) +
                         sizeof(host->poll_present) ||
        !host->flip_bound_tracked || !host->finish_tracked || !host->poll_present)
        return AAR_E_NOSYS;
    return zzapp_gl_swap_frame(frame_id);
}
#endif
