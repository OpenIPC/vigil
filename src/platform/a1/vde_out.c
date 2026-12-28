/* SPDX-License-Identifier: GPL-3.0-or-later */
/* vde_out.c — the Ingenic A1's display through DRM's atomic interface (see
 * vde_out.h). lib/a1 has a display of its own, but it switches the UI and
 * cursor planes off and is the only DRM master, so vigil drives the driver
 * itself and shares only the library's frames.
 *
 * What the driver asks of a commit: no plane is scaled, the windows of the
 * video layer do not overlap, and all of them have one colour conversion
 * (the layer has a single one). */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include <drm_fourcc.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include "vde_out.h"
#include "vg_wait.h"

#define MAX_CARDS   4
#define MAX_CONNS   4
#define MAX_MODES   32
/* The UI has two ARGB8888 buffers in the memory the decoders use as well:
 * 16 MiB at 1080p, and 66 at 4K, more than most of these boards set aside
 * for everything. They are made once, at the largest size, and a smaller
 * mode shows part of them: once the cameras decode, 8 MiB in one piece is
 * not to be had again, and a mode change would leave no picture. */
#define UI_MAX_W    1920
#define UI_MAX_H    1080
#define COLORS      (A1_FRAME_BT601 | A1_FRAME_FULL_RANGE)

enum { P_FB, P_CRTC, P_SX, P_SY, P_SW, P_SH, P_CX, P_CY, P_CW, P_CH, P_N };
static const char *const k_props[P_N] = { "FB_ID",  "CRTC_ID", "SRC_X",  "SRC_Y",  "SRC_W",
                                          "SRC_H",  "CRTC_X",  "CRTC_Y", "CRTC_W", "CRTC_H" };

typedef struct {
    uint32_t id;
    uint32_t prop[P_N];
    uint32_t enc, range;            /* COLOR_ENCODING, COLOR_RANGE: each plane has its own */
    uint64_t enc601, enc709, limited, full;
} plane_t;

typedef struct {
    vde_buf_t b;
    uint32_t  handle, fb;
    size_t    size;
} dumb_t;

typedef struct {
    vde_win_t w;
    uint32_t  fb;
} shown_t;

static struct {
    int       fd;
    uint32_t  crtc, crtc_mode, crtc_active;
    uint32_t  conn[MAX_CONNS], conn_crtc[MAX_CONNS];
    int       n_conn;
    int       main_conn;            /* whose modes are offered: the monitor's, HDMI first */
    int       connected;
    plane_t   win[VDE_WINDOWS], ui, cur;
    int       n_win;

    pthread_mutex_t commit;         /* a commit, or the mode changing */
    drmModeModeInfo mode;
    uint32_t  mode_blob;
    unsigned  gen, w, h;            /* changed with `lock` held too */
    shown_t   shown[VDE_WINDOWS];
    unsigned  colors;

    pthread_mutex_t lock;           /* what follows */
    pthread_cond_t  cond;
    void    (*on_change)(void);
    dumb_t    uib[2];               /* .b.w, .b.h: the part the mode shows, .fb on it */
    int       ui_front, ui_next;    /* on screen; posted, or -1 */
    dumb_t    curb;
    int       cur_x, cur_y, cur_show, cur_new;
} V = { .fd = -1, .commit = PTHREAD_MUTEX_INITIALIZER, .lock = PTHREAD_MUTEX_INITIALIZER,
        .cond = PTHREAD_COND_INITIALIZER, .ui_next = -1 };

/* ---- properties ------------------------------------------------------------------- */

static uint32_t prop_find(uint32_t obj, uint32_t type, const char *name, uint64_t *value)
{
    drmModeObjectProperties *ps = drmModeObjectGetProperties(V.fd, obj, type);
    uint32_t id = 0;
    for (uint32_t i = 0; ps && i < ps->count_props && !id; ++i) {
        drmModePropertyRes *p = drmModeGetProperty(V.fd, ps->props[i]);
        if (p && !strcmp(p->name, name)) {
            id = p->prop_id;
            if (value) *value = ps->prop_values[i];
        }
        drmModeFreeProperty(p);
    }
    drmModeFreeObjectProperties(ps);
    return id;
}

/* The value of property `id`'s entry whose name has `entry` in it. */
static uint64_t prop_enum(uint32_t id, const char *entry)
{
    drmModePropertyRes *p = id ? drmModeGetProperty(V.fd, id) : NULL;
    uint64_t v = 0;
    for (int i = 0; p && i < p->count_enums; ++i)
        if (strstr(p->enums[i].name, entry)) v = p->enums[i].value;
    drmModeFreeProperty(p);
    return v;
}

static int plane_init(plane_t *p, uint32_t id)
{
    memset(p, 0, sizeof *p);
    p->id = id;
    for (int i = 0; i < P_N; ++i)
        if (!(p->prop[i] = prop_find(id, DRM_MODE_OBJECT_PLANE, k_props[i], NULL))) return -1;
    p->enc = prop_find(id, DRM_MODE_OBJECT_PLANE, "COLOR_ENCODING", NULL);
    p->range = prop_find(id, DRM_MODE_OBJECT_PLANE, "COLOR_RANGE", NULL);
    p->enc601 = prop_enum(p->enc, "BT.601");
    p->enc709 = prop_enum(p->enc, "BT.709");
    p->limited = prop_enum(p->range, "limited");
    p->full = prop_enum(p->range, "full");
    return 0;
}

static void plane_set(drmModeAtomicReq *r, const plane_t *p, uint32_t fb, const vg_rect_t *src, int x, int y)
{
    drmModeAtomicAddProperty(r, p->id, p->prop[P_FB], fb);
    drmModeAtomicAddProperty(r, p->id, p->prop[P_CRTC], fb ? V.crtc : 0);
    if (!fb) return;
    uint64_t v[P_N] = { [P_SX] = (uint64_t)src->x << 16, [P_SY] = (uint64_t)src->y << 16,
                        [P_SW] = (uint64_t)src->w << 16, [P_SH] = (uint64_t)src->h << 16,
                        [P_CX] = (uint64_t)(int64_t)x,   [P_CY] = (uint64_t)(int64_t)y,
                        [P_CW] = (uint64_t)src->w,       [P_CH] = (uint64_t)src->h };
    for (int i = P_SX; i < P_N; ++i) drmModeAtomicAddProperty(r, p->id, p->prop[i], v[i]);
}

static void plane_colors(drmModeAtomicReq *r, const plane_t *p, unsigned colors)
{
    if (p->enc) drmModeAtomicAddProperty(r, p->id, p->enc, colors & A1_FRAME_BT601 ? p->enc601 : p->enc709);
    if (p->range) drmModeAtomicAddProperty(r, p->id, p->range, colors & A1_FRAME_FULL_RANGE ? p->full : p->limited);
}

/* ---- buffers ---------------------------------------------------------------------- */

static void dumb_free(dumb_t *d)
{
    if (d->fb) drmModeRmFB(V.fd, d->fb);
    if (d->b.map) munmap(d->b.map, d->size);
    if (d->handle) drmModeDestroyDumbBuffer(V.fd, d->handle);
    memset(d, 0, sizeof *d);
}

/* A framebuffer on the first `w` x `h` pixels of `d`, 0 on failure. */
static uint32_t dumb_fb(const dumb_t *d, uint32_t w, uint32_t h)
{
    uint32_t hs[4] = { d->handle }, ps[4] = { d->b.pitch }, os[4] = { 0 }, fb = 0;
    return drmModeAddFB2(V.fd, w, h, DRM_FORMAT_ARGB8888, hs, ps, os, &fb, 0) ? 0 : fb;
}

/* An ARGB8888 buffer, transparent. */
static int dumb_make(dumb_t *d, uint32_t w, uint32_t h)
{
    memset(d, 0, sizeof *d);
    uint64_t size = 0, off = 0;
    if (drmModeCreateDumbBuffer(V.fd, w, h, 32, 0, &d->handle, &d->b.pitch, &size)) {
        d->handle = 0;
        goto fail;
    }
    if (drmModeMapDumbBuffer(V.fd, d->handle, &off)) goto fail;
    void *p = mmap(NULL, (size_t)size, PROT_READ | PROT_WRITE, MAP_SHARED, V.fd, (off_t)off);
    if (p == MAP_FAILED) goto fail;
    d->b.map = p;
    d->size = (size_t)size;
    d->b.w = w;
    d->b.h = h;
    memset(p, 0, d->size);
    if (!(d->fb = dumb_fb(d, w, h))) goto fail;
    return 0;
fail:
    fprintf(stderr, "a1: display: a %ux%u buffer: %s\n", w, h, strerror(errno));
    dumb_free(d);
    return -1;
}

/* A framebuffer on an NV12 frame of the library's; it keeps the memory. */
static uint32_t frame_fb(const struct a1_frame *f)
{
    uint32_t handle = 0, fb = 0;
    if (drmPrimeFDToHandle(V.fd, f->fd, &handle)) return 0;
    uint32_t hs[4] = { handle, handle }, ps[4] = { f->stride, f->stride }, os[4] = { 0, f->stride * f->lines };
    if (drmModeAddFB2(V.fd, (f->x + f->width + 1) & ~1u, f->lines, DRM_FORMAT_NV12, hs, ps, os, &fb, 0)) fb = 0;
    drmCloseBufferHandle(V.fd, handle);
    return fb;
}

static void shown_free(shown_t *s)
{
    if (s->fb) drmModeRmFB(V.fd, s->fb);
    a1_frame_put(s->w.f);
    memset(s, 0, sizeof *s);
}

/* ---- modes ------------------------------------------------------------------------ */

/* CEA-861's 720p60 and 1080p60, for a board started without a monitor. */
static const drmModeModeInfo k_blind[] = {
    { .clock = 74250, .hdisplay = 1280, .hsync_start = 1390, .hsync_end = 1430, .htotal = 1650,
      .vdisplay = 720, .vsync_start = 725, .vsync_end = 730, .vtotal = 750, .vrefresh = 60,
      .flags = DRM_MODE_FLAG_PHSYNC | DRM_MODE_FLAG_PVSYNC, .type = DRM_MODE_TYPE_DRIVER, .name = "1280x720" },
    { .clock = 148500, .hdisplay = 1920, .hsync_start = 2008, .hsync_end = 2052, .htotal = 2200,
      .vdisplay = 1080, .vsync_start = 1084, .vsync_end = 1089, .vtotal = 1125, .vrefresh = 60,
      .flags = DRM_MODE_FLAG_PHSYNC | DRM_MODE_FLAG_PVSYNC, .type = DRM_MODE_TYPE_DRIVER, .name = "1920x1080" },
};

static int mode_ok(const drmModeModeInfo *m)
{
    return !(m->flags & (DRM_MODE_FLAG_INTERLACE | DRM_MODE_FLAG_DBLCLK)) && !((m->hdisplay | m->vdisplay) & 1) &&
           m->hdisplay >= 1024 && m->hdisplay <= UI_MAX_W && m->vdisplay >= 720 && m->vdisplay <= UI_MAX_H;
}

/* The modes offered, the kernel's own order (best first); *pref the
 * monitor's own among them, or its best when that one is not driven (a 4K
 * monitor's 1080p), -1 without a monitor. */
static int modes_get(drmModeModeInfo *out, int max, int *pref)
{
    int n = 0;
    *pref = -1;
    drmModeConnector *c = drmModeGetConnector(V.fd, V.conn[V.main_conn]);
    if (c && c->connection != DRM_MODE_DISCONNECTED)
        for (int i = 0; i < c->count_modes && n < max; ++i) {
            const drmModeModeInfo *m = &c->modes[i];
            int dup = !mode_ok(m);
            for (int k = 0; k < n && !dup; ++k)
                dup = out[k].hdisplay == m->hdisplay && out[k].vdisplay == m->vdisplay && out[k].vrefresh == m->vrefresh;
            if (dup) continue;
            if (*pref < 0 && (m->type & DRM_MODE_TYPE_PREFERRED)) *pref = n;
            out[n++] = *m;
        }
    drmModeFreeConnector(c);
    if (n && *pref < 0) {
        *pref = 0;
        for (int i = 1; i < n; ++i) {
            unsigned long a = (unsigned long)out[i].hdisplay * out[i].vdisplay;
            unsigned long b = (unsigned long)out[*pref].hdisplay * out[*pref].vdisplay;
            if (a > b || (a == b && out[i].vrefresh == 60 && out[*pref].vrefresh != 60)) *pref = i;
        }
    }
    if (!n)
        for (int i = 0; i < 2 && n < max; ++i) out[n++] = k_blind[i];
    return n;
}

static vg_mode_t to_vg(const drmModeModeInfo *m) { return (vg_mode_t){ m->hdisplay, m->vdisplay, m->vrefresh }; }

int vde_modes(vg_mode_t *out, int max)
{
    drmModeModeInfo ms[MAX_MODES];
    int pref, n = V.fd < 0 ? 0 : modes_get(ms, MAX_MODES, &pref);
    if (n > max) n = max;
    for (int i = 0; i < n; ++i) out[i] = to_vg(&ms[i]);
    return n;
}

int vde_preferred(vg_mode_t *m)
{
    drmModeModeInfo ms[MAX_MODES];
    int pref = -1;
    if (V.fd < 0) return -1;
    modes_get(ms, MAX_MODES, &pref);
    if (pref < 0) return -1;
    *m = to_vg(&ms[pref]);
    return 0;
}

void vde_mode(vg_mode_t *cur)
{
    pthread_mutex_lock(&V.commit);
    *cur = to_vg(&V.mode);
    pthread_mutex_unlock(&V.commit);
}

unsigned vde_size(unsigned *w, unsigned *h)
{
    pthread_mutex_lock(&V.lock);
    unsigned g = V.gen;
    *w = V.w;
    *h = V.h;
    pthread_mutex_unlock(&V.lock);
    return g;
}

/* ---- the output ------------------------------------------------------------------- */

static int modeset(uint32_t blob, uint32_t ui_fb, unsigned w, unsigned h, int n_conn, uint32_t flags)
{
    drmModeAtomicReq *r = drmModeAtomicAlloc();
    if (!r) return -1;
    drmModeAtomicAddProperty(r, V.crtc, V.crtc_mode, blob);
    drmModeAtomicAddProperty(r, V.crtc, V.crtc_active, 1);
    for (int i = 0; i < V.n_conn; ++i)
        drmModeAtomicAddProperty(r, V.conn[i], V.conn_crtc[i], n_conn == V.n_conn || i == V.main_conn ? V.crtc : 0);
    for (int i = 0; i < V.n_win; ++i) plane_set(r, &V.win[i], 0, NULL, 0, 0);
    vg_rect_t all = { 0, 0, (int)w, (int)h };
    plane_set(r, &V.ui, ui_fb, &all, 0, 0);
    if (V.cur.id) plane_set(r, &V.cur, 0, NULL, 0, 0);
    int rc = drmModeAtomicCommit(V.fd, r, DRM_MODE_ATOMIC_ALLOW_MODESET | flags, NULL);
    drmModeAtomicFree(r);
    return rc < 0 ? -1 : 0;
}

/* With V.commit held: the output at `m`, every window off, the UI's buffers
 * transparent. -1: as it was. */
static int output_start(const drmModeModeInfo *m)
{
    uint32_t blob = 0, fb[2] = { dumb_fb(&V.uib[0], m->hdisplay, m->vdisplay), dumb_fb(&V.uib[1], m->hdisplay, m->vdisplay) };
    if (!fb[0] || !fb[1] || drmModeCreatePropertyBlob(V.fd, m, sizeof *m, &blob)) goto fail;
    /* HDMI and VGA together where the driver can, whether or not something
     * is plugged in: a recorder is often started first and gets its monitor
     * later. Else the one with the monitor. The buffer not on screen first:
     * the other is still read until the change. */
    int at = !V.ui_front;
    memset(V.uib[at].b.map, 0, V.uib[at].size);
    int all = modeset(blob, fb[at], m->hdisplay, m->vdisplay, V.n_conn, DRM_MODE_ATOMIC_TEST_ONLY) == 0 ? V.n_conn : 1;
    if (modeset(blob, fb[at], m->hdisplay, m->vdisplay, all, 0) < 0) goto fail;
    memset(V.uib[!at].b.map, 0, V.uib[!at].size);
    pthread_mutex_lock(&V.lock);
    for (int i = 0; i < 2; ++i) {
        uint32_t old = V.uib[i].fb;
        V.uib[i].fb = fb[i];
        fb[i] = old;
        V.uib[i].b.w = m->hdisplay;
        V.uib[i].b.h = m->vdisplay;
    }
    V.w = m->hdisplay;
    V.h = m->vdisplay;
    V.ui_front = at;
    V.ui_next = -1;
    V.cur_new = 1;
    ++V.gen;
    pthread_cond_broadcast(&V.cond);
    pthread_mutex_unlock(&V.lock);
    for (int i = 0; i < 2; ++i) drmModeRmFB(V.fd, fb[i]);
    for (int i = 0; i < VDE_WINDOWS; ++i) shown_free(&V.shown[i]);
    if (V.mode_blob) drmModeDestroyPropertyBlob(V.fd, V.mode_blob);
    V.mode_blob = blob;
    V.mode = *m;
    fprintf(stderr, "a1: display: %ux%u@%u on %d output(s), %d video windows%s\n", m->hdisplay, m->vdisplay, m->vrefresh,
            all, V.n_win, V.connected ? "" : ", no monitor");
    return 0;
fail:
    fprintf(stderr, "a1: display: %ux%u@%u refused: %s\n", m->hdisplay, m->vdisplay, m->vrefresh, strerror(errno));
    for (int i = 0; i < 2; ++i)
        if (fb[i]) drmModeRmFB(V.fd, fb[i]);
    if (blob) drmModeDestroyPropertyBlob(V.fd, blob);
    return -1;
}

int vde_set_mode(const vg_mode_t *m)
{
    if (V.fd < 0) return -1;
    drmModeModeInfo ms[MAX_MODES];
    int pref, n = modes_get(ms, MAX_MODES, &pref), rc = -1;
    pthread_mutex_lock(&V.commit);
    for (int i = 0; i < n; ++i) {
        if (ms[i].hdisplay != m->w || ms[i].vdisplay != m->h || ms[i].vrefresh != m->hz) continue;
        rc = V.mode.hdisplay == m->w && V.mode.vdisplay == m->h && V.mode.vrefresh == m->hz ? 0 : output_start(&ms[i]);
        break;
    }
    pthread_mutex_unlock(&V.commit);
    return rc;
}

static int planes_find(void)
{
    drmModePlaneRes *pr = drmModeGetPlaneResources(V.fd);
    for (uint32_t i = 0; pr && i < pr->count_planes; ++i) {
        drmModePlane *p = drmModeGetPlane(V.fd, pr->planes[i]);
        if (!p) continue;
        uint64_t type = ~0ull;
        prop_find(p->plane_id, DRM_MODE_OBJECT_PLANE, "type", &type);
        int nv12 = 0;
        for (uint32_t k = 0; k < p->count_formats; ++k) nv12 |= p->formats[k] == DRM_FORMAT_NV12;
        /* the first 28 overlays are the video layer's; the driver lists its
         * picture-in-picture layer's two after them */
        if (type == DRM_PLANE_TYPE_OVERLAY && nv12 && V.n_win < VDE_WINDOWS)
            V.n_win += plane_init(&V.win[V.n_win], p->plane_id) == 0;
        else if (type == DRM_PLANE_TYPE_PRIMARY && !V.ui.id && plane_init(&V.ui, p->plane_id) < 0)
            V.ui.id = 0;
        else if (type == DRM_PLANE_TYPE_CURSOR && !V.cur.id && plane_init(&V.cur, p->plane_id) < 0)
            V.cur.id = 0;
        drmModeFreePlane(p);
    }
    drmModeFreePlaneResources(pr);
    return V.n_win && V.ui.id ? 0 : -1;
}

/* The UI's and the pointer's pixels are not multiplied by their alpha, while
 * DRM's default says they are. The driver blends them as they are whatever
 * this property says (as of openipc/linux's 7.3); said for one that heeds it. */
static void plane_straight(const plane_t *p)
{
    uint32_t id = p->id ? prop_find(p->id, DRM_MODE_OBJECT_PLANE, "pixel blend mode", NULL) : 0;
    if (id) drmModeObjectSetProperty(V.fd, p->id, DRM_MODE_OBJECT_PLANE, id, prop_enum(id, "Coverage"));
}

static int card_find(void)
{
    const char *want = getenv("VIGIL_DRM_CARD");
    for (int i = 0; i < MAX_CARDS; ++i) {
        char path[64];
        snprintf(path, sizeof path, "/dev/dri/card%d", i);
        V.fd = open(want && *want ? want : path, O_RDWR | O_CLOEXEC);
        if (V.fd >= 0 && !drmSetClientCap(V.fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1) &&
            !drmSetClientCap(V.fd, DRM_CLIENT_CAP_ATOMIC, 1))
            return 0;
        if (V.fd >= 0) close(V.fd);
        V.fd = -1;
        if (want && *want) break;
    }
    fprintf(stderr, "a1: display: no DRM device with atomic modesetting\n");
    return -1;
}

int vde_open(const vg_mode_t *out)
{
    if (card_find() < 0) return -1;
    drmModeRes *res = drmModeGetResources(V.fd);
    V.main_conn = -1;
    if (res && res->count_crtcs) V.crtc = res->crtcs[0];
    for (int i = 0; res && i < res->count_connectors && V.n_conn < MAX_CONNS; ++i) {
        drmModeConnector *c = drmModeGetConnector(V.fd, res->connectors[i]);
        if (!c) continue;
        int k = V.n_conn, hdmi = c->connector_type == DRM_MODE_CONNECTOR_HDMIA;
        V.conn[k] = c->connector_id;
        V.conn_crtc[k] = prop_find(c->connector_id, DRM_MODE_OBJECT_CONNECTOR, "CRTC_ID", NULL);
        if (c->connection == DRM_MODE_CONNECTED && (!V.connected || hdmi)) {
            V.main_conn = k;
            V.connected = 1;
        } else if (!V.connected && (V.main_conn < 0 || hdmi)) {
            V.main_conn = k;
        }
        ++V.n_conn;
        drmModeFreeConnector(c);
    }
    drmModeFreeResources(res);
    if (!V.crtc || !V.n_conn || planes_find() < 0) {
        fprintf(stderr, "a1: display: not the A1's (no output, UI plane or video windows)\n");
        vde_close();
        return -1;
    }
    V.crtc_mode = prop_find(V.crtc, DRM_MODE_OBJECT_CRTC, "MODE_ID", NULL);
    V.crtc_active = prop_find(V.crtc, DRM_MODE_OBJECT_CRTC, "ACTIVE", NULL);
    plane_straight(&V.ui);
    plane_straight(&V.cur);

    drmModeModeInfo ms[MAX_MODES];
    int pref, n = modes_get(ms, MAX_MODES, &pref), at = -1;
    for (int i = 0; out && out->w && i < n && at < 0; ++i)
        if (ms[i].hdisplay == out->w && ms[i].vdisplay == out->h && (!out->hz || ms[i].vrefresh == out->hz)) at = i;
    if (at < 0) at = pref < 0 ? 0 : pref;
    pthread_mutex_lock(&V.commit);
    int rc = dumb_make(&V.uib[0], UI_MAX_W, UI_MAX_H) < 0 || dumb_make(&V.uib[1], UI_MAX_W, UI_MAX_H) < 0 ? -1 : 0;
    if (rc < 0) n = 0;
    else rc = output_start(&ms[at]);
    /* a mode the monitor lists and the board cannot make: the first that starts */
    for (int i = 0; i < n && rc < 0; ++i)
        if (i != at) rc = output_start(&ms[i]);
    pthread_mutex_unlock(&V.commit);
    if (rc < 0) vde_close();
    return rc;
}

void vde_close(void)
{
    if (V.fd < 0) return;
    vde_cursor_delete();
    pthread_mutex_lock(&V.commit);
    /* the output goes with the device's last user: the console gets it back */
    for (int i = 0; i < VDE_WINDOWS; ++i) shown_free(&V.shown[i]);
    pthread_mutex_lock(&V.lock);
    dumb_free(&V.uib[0]);
    dumb_free(&V.uib[1]);
    pthread_mutex_unlock(&V.lock);
    if (V.mode_blob) drmModeDestroyPropertyBlob(V.fd, V.mode_blob);
    V.mode_blob = 0;
    close(V.fd);
    V.fd = -1;
    V.n_win = V.n_conn = V.connected = 0;
    V.ui.id = V.cur.id = V.crtc = 0;
    pthread_mutex_unlock(&V.commit);
}

void vde_connector(char *buf, size_t cap)
{
    if (cap) buf[0] = 0;
    drmModeConnector *c = V.connected ? drmModeGetConnector(V.fd, V.conn[V.main_conn]) : NULL;
    if (c)
        snprintf(buf, cap, "%s-%u", c->connector_type == DRM_MODE_CONNECTOR_HDMIA ? "HDMI-A" : "VGA",
                 c->connector_type_id);
    drmModeFreeConnector(c);
}

/* ---- a commit --------------------------------------------------------------------- */

static int same_win(const vde_win_t *a, const vde_win_t *b)
{
    return a->f == b->f && (!a->f || (a->x == b->x && a->y == b->y && !memcmp(&a->src, &b->src, sizeof a->src)));
}

int vde_commit(vde_win_t win[VDE_WINDOWS], unsigned gen)
{
    shown_t next[VDE_WINDOWS] = { 0 };
    int set[VDE_WINDOWS] = { 0 }, any = 0, rc = 0;
    pthread_mutex_lock(&V.commit);
    if (V.fd < 0 || gen != V.gen) {
        pthread_mutex_unlock(&V.commit);
        for (int i = 0; i < VDE_WINDOWS; ++i) a1_frame_put(win[i].f);
        return 1;
    }
    drmModeAtomicReq *r = drmModeAtomicAlloc();
    /* one conversion for the layer: the first window's */
    unsigned colors = V.colors;
    for (int i = 0; i < V.n_win; ++i)
        if (win[i].f) {
            colors = win[i].f->flags & COLORS;
            break;
        }
    for (int i = 0; i < V.n_win; ++i) {
        if (same_win(&win[i], &V.shown[i].w)) {
            if (win[i].f && colors != V.colors) plane_colors(r, &V.win[i], colors), any = 1;
            continue;
        }
        if (win[i].f && !(next[i].fb = frame_fb(win[i].f))) {
            rc = -1;
            break;
        }
        plane_set(r, &V.win[i], next[i].fb, &win[i].src, win[i].x, win[i].y);
        if (win[i].f) plane_colors(r, &V.win[i], colors);
        next[i].w = win[i];
        win[i].f = NULL;
        set[i] = any = 1;
    }

    pthread_mutex_lock(&V.lock);
    int ui = V.ui_next, cur = V.cur_new && V.cur.id;
    if (ui >= 0) drmModeAtomicAddProperty(r, V.ui.id, V.ui.prop[P_FB], V.uib[ui].fb), any = 1;
    if (cur) {
        /* the plane clips at the right and bottom edges; past them it is off */
        int show = V.cur_show && V.curb.fb && V.cur_x < (int)V.w && V.cur_y < (int)V.h;
        vg_rect_t all = { 0, 0, (int)V.curb.b.w, (int)V.curb.b.h };
        plane_set(r, &V.cur, show ? V.curb.fb : 0, &all, V.cur_x, V.cur_y);
        V.cur_new = 0;
        any = 1;
    }
    pthread_mutex_unlock(&V.lock);

    if (rc == 0 && any) rc = drmModeAtomicCommit(V.fd, r, 0, NULL) < 0 ? -1 : 0;     /* waits for the blank */
    int err = errno;
    drmModeAtomicFree(r);

    pthread_mutex_lock(&V.lock);
    if (rc == 0 && ui >= 0) {
        V.ui_front = ui;
        if (V.ui_next == ui) V.ui_next = -1;
        pthread_cond_broadcast(&V.cond);
    }
    if (rc < 0 && cur) V.cur_new = 1;
    pthread_mutex_unlock(&V.lock);
    for (int i = 0; i < V.n_win; ++i) {
        if (!set[i]) continue;
        if (rc == 0) {
            shown_t old = V.shown[i];
            V.shown[i] = next[i];
            next[i] = old;
        }
        shown_free(&next[i]);
    }
    if (rc == 0) V.colors = colors;
    pthread_mutex_unlock(&V.commit);
    for (int i = 0; i < VDE_WINDOWS; ++i) a1_frame_put(win[i].f);
    errno = err;
    return rc;
}

void vde_on_change(void (*cb)(void)) { V.on_change = cb; }

static void changed(void)
{
    if (V.on_change) V.on_change();
}

/* ---- the UI and the pointer ------------------------------------------------------- */

vde_buf_t *vde_ui_back(int *index)
{
    unsigned long long until = vg_mono_ms() + 500;
    pthread_mutex_lock(&V.lock);
    while (V.ui_next >= 0 && vg_mono_ms() < until) vg_cond_wait_until(&V.cond, &V.lock, until);
    *index = !V.ui_front;
    vde_buf_t *b = V.ui_next < 0 && V.uib[*index].b.map ? &V.uib[*index].b : NULL;
    pthread_mutex_unlock(&V.lock);
    return b;
}

void vde_ui_post(int index)
{
    pthread_mutex_lock(&V.lock);
    V.ui_next = index;
    pthread_mutex_unlock(&V.lock);
    changed();
}

int vde_cursor_create(const uint32_t *argb, int w, int h)
{
    uint64_t cw = 64, ch = 64;
    if (V.fd < 0 || !V.cur.id) return -1;
    drmGetCap(V.fd, DRM_CAP_CURSOR_WIDTH, &cw);
    drmGetCap(V.fd, DRM_CAP_CURSOR_HEIGHT, &ch);
    if (w < 1 || h < 1 || (uint64_t)w > cw || (uint64_t)h > ch) return -1;
    dumb_t d;
    if (dumb_make(&d, (uint32_t)cw, (uint32_t)ch) < 0) return -1;
    for (int y = 0; y < h; ++y) memcpy(d.b.map + (size_t)y * d.b.pitch, argb + (size_t)y * (size_t)w, (size_t)w * 4);
    /* a commit under way may be putting the old one on */
    pthread_mutex_lock(&V.commit);
    pthread_mutex_lock(&V.lock);
    dumb_t old = V.curb;
    V.curb = d;
    V.cur_show = 0;
    V.cur_new = 1;
    pthread_mutex_unlock(&V.lock);
    dumb_free(&old);
    pthread_mutex_unlock(&V.commit);
    return 0;
}

void vde_cursor_set(int x, int y, int show)
{
    pthread_mutex_lock(&V.lock);
    int diff = V.curb.fb && (show != V.cur_show || (show && (x != V.cur_x || y != V.cur_y)));
    V.cur_x = x;
    V.cur_y = y;
    V.cur_show = show;
    if (diff) V.cur_new = 1;
    pthread_mutex_unlock(&V.lock);
    if (diff) changed();
}

void vde_cursor_delete(void)
{
    /* removing its framebuffer takes the plane off the screen */
    pthread_mutex_lock(&V.commit);
    pthread_mutex_lock(&V.lock);
    dumb_t old = V.curb;
    memset(&V.curb, 0, sizeof V.curb);
    V.cur_show = 0;
    pthread_mutex_unlock(&V.lock);
    dumb_free(&old);
    pthread_mutex_unlock(&V.commit);
}
