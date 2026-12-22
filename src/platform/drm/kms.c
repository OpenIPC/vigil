/* SPDX-License-Identifier: GPL-3.0-or-later */
/* kms.c — DRM/KMS output for the mosaic platforms (see kms.h).
 *
 * The cameras cannot each have a plane: RK3588's VOP2 gives a port only two
 * planes that scan out NV12, and i915 has two scalers a pipe. The video is
 * composed into one NV12 mosaic instead, shown on one plane; the UI goes on
 * a plane above it, ARGB8888 with per-pixel alpha so tiles are see-through.
 *
 * Which plane is "above" differs: VOP2's zpos is ours to set (the UI on the
 * Cluster primary, the video on an Esmart overlay under it), i915's is fixed
 * with the primary at the bottom (the video on the primary, the UI on an
 * overlay). pick_planes follows the zpos property.
 *
 * Everything is set with atomic commits. A capture of the composed output
 * goes through the writeback connector (DRM_MODE_CONNECTOR_WRITEBACK) where
 * there is one: that is how a board with no monitor attached can be checked.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>

#include <drm_fourcc.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include "kms.h"
#include "vg_thread.h"

#define MAX_CARDS 16

static struct {
    int       fd;
    const char *tag;
    uint32_t  crtc_id, crtc_idx, conn_id, wb_id;
    uint32_t  conn_crtcs, wb_crtcs;     /* CRTCs each connector can use */
    uint32_t  video_plane, ui_plane;
    int       zpos_set;                 /* zpos is ours to set (both planes) */
    uint32_t  mode_blob;
    drmModeModeInfo mode;
    unsigned  w, h;
    int       connected;
    uint32_t  conn_type, conn_type_id;  /* the monitor's connector: HDMI-A-1 is HDMI-A, 1 */
    uint32_t  out_w, out_h;             /* the CRTC's mode: what writeback captures */
    kms_buf_t mosaic[2];
    uint32_t  mosaic_fb[2], mosaic_handle[2];
    int       mosaic_dumb;
    uint64_t  mosaic_mod;
    int       front;
    kms_buf_t ui[2];
    uint32_t  ui_fb[2], ui_handle[2];
    pthread_mutex_t shot_lock;
    char      shot_path[256];
    int       cursor_on;                /* the platform wants the cursor plane */
    int       has_cursor;               /* the CRTC has one */
} g = { .fd = -1, .tag = "kms", .shot_lock = PTHREAD_MUTEX_INITIALIZER,
        .mosaic = { { .fd = -1 }, { .fd = -1 } }, .ui = { { .fd = -1 }, { .fd = -1 } } };

/* ---- property helpers ---------------------------------------------------- */

static uint32_t prop_id(uint32_t obj, uint32_t type, const char *name, uint64_t *value, int *immutable)
{
    drmModeObjectProperties *props = drmModeObjectGetProperties(g.fd, obj, type);
    uint32_t id = 0;
    for (uint32_t i = 0; props && i < props->count_props && !id; ++i) {
        drmModePropertyRes *p = drmModeGetProperty(g.fd, props->props[i]);
        if (p && strcmp(p->name, name) == 0) {
            id = p->prop_id;
            if (value) *value = props->prop_values[i];
            if (immutable) *immutable = !!(p->flags & DRM_MODE_PROP_IMMUTABLE);
        }
        drmModeFreeProperty(p);
    }
    drmModeFreeObjectProperties(props);
    return id;
}

/* Enum property: the value of the entry called `entry`, or -1. */
static int64_t prop_enum(uint32_t obj, uint32_t type, const char *name, const char *entry)
{
    drmModeObjectProperties *props = drmModeObjectGetProperties(g.fd, obj, type);
    int64_t v = -1;
    for (uint32_t i = 0; props && i < props->count_props && v < 0; ++i) {
        drmModePropertyRes *p = drmModeGetProperty(g.fd, props->props[i]);
        if (p && strcmp(p->name, name) == 0)
            for (int e = 0; e < p->count_enums; ++e)
                if (strcmp(p->enums[e].name, entry) == 0) v = (int64_t)p->enums[e].value;
        drmModeFreeProperty(p);
    }
    drmModeFreeObjectProperties(props);
    return v;
}

static int add(drmModeAtomicReq *req, uint32_t obj, uint32_t type, const char *name, uint64_t value)
{
    uint32_t id = prop_id(obj, type, name, NULL, NULL);
    if (!id) return -1;
    return drmModeAtomicAddProperty(req, obj, id, value) < 0 ? -1 : 0;
}

/* ---- buffers --------------------------------------------------------------- */

static int dumb_create(uint32_t w, uint32_t h, uint32_t bpp, uint32_t *handle, kms_buf_t *b)
{
    struct drm_mode_create_dumb c = { .width = w, .height = h, .bpp = bpp };
    if (drmIoctl(g.fd, DRM_IOCTL_MODE_CREATE_DUMB, &c) < 0) return -1;
    struct drm_mode_map_dumb m = { .handle = c.handle };
    if (drmIoctl(g.fd, DRM_IOCTL_MODE_MAP_DUMB, &m) < 0) return -1;
    void *p = mmap(NULL, c.size, PROT_READ | PROT_WRITE, MAP_SHARED, g.fd, (off_t)m.offset);
    if (p == MAP_FAILED) return -1;
    int fd = -1;
    if (drmPrimeHandleToFD(g.fd, c.handle, DRM_CLOEXEC | DRM_RDWR, &fd) < 0) fd = -1;
    *handle = c.handle;
    b->map = p;
    b->fd = fd;
    b->pitch = c.pitch;
    b->width = w;
    return 0;
}

static void dumb_destroy(uint32_t handle, kms_buf_t *b, size_t size)
{
    if (b->map) munmap(b->map, size);
    if (b->fd >= 0) close(b->fd);
    struct drm_mode_destroy_dumb d = { .handle = handle };
    drmIoctl(g.fd, DRM_IOCTL_MODE_DESTROY_DUMB, &d);
    b->map = NULL;
    b->fd = -1;
}

/* NV12 mosaic: one dumb buffer holding Y (h lines) then UV (h/2 lines). */
static int mosaic_create(int i)
{
    kms_buf_t *b = &g.mosaic[i];
    if (dumb_create(g.w, g.h * 3 / 2, 8, &g.mosaic_handle[i], b) < 0) return -1;
    b->height = g.h;
    memset(b->map, 16, (size_t)b->pitch * g.h);                       /* black Y */
    memset(b->map + (size_t)b->pitch * g.h, 128, (size_t)b->pitch * g.h / 2); /* neutral UV */
    uint32_t handles[4] = { g.mosaic_handle[i], g.mosaic_handle[i] };
    uint32_t pitches[4] = { b->pitch, b->pitch };
    uint32_t offsets[4] = { 0, b->pitch * g.h };
    return drmModeAddFB2(g.fd, g.w, g.h, DRM_FORMAT_NV12, handles, pitches, offsets, &g.mosaic_fb[i], 0);
}

int kms_mosaic_dumb(void)
{
    if (mosaic_create(0) < 0 || mosaic_create(1) < 0) {
        fprintf(stderr, "%s: cannot allocate the mosaic buffers\n", g.tag);
        return -1;
    }
    g.mosaic_dumb = 1;
    g.mosaic_mod = DRM_FORMAT_MOD_LINEAR;
    return 0;
}

int kms_mosaic_import(int i, int fd, const uint32_t offsets[2], const uint32_t pitches[2], uint64_t modifier)
{
    if (i != 0 && i != 1) return -1;
    uint32_t handle = 0;
    if (drmPrimeFDToHandle(g.fd, fd, &handle) < 0) {
        fprintf(stderr, "%s: mosaic %d: cannot import the buffer: %s\n", g.tag, i, strerror(errno));
        return -1;
    }
    uint32_t handles[4] = { handle, handle }, p[4] = { pitches[0], pitches[1] };
    uint32_t o[4] = { offsets[0], offsets[1] };
    uint64_t mods[4] = { modifier, modifier };
    int rc = modifier == DRM_FORMAT_MOD_LINEAR || modifier == DRM_FORMAT_MOD_INVALID
           ? drmModeAddFB2(g.fd, g.w, g.h, DRM_FORMAT_NV12, handles, p, o, &g.mosaic_fb[i], 0)
           : drmModeAddFB2WithModifiers(g.fd, g.w, g.h, DRM_FORMAT_NV12, handles, p, o, mods,
                                        &g.mosaic_fb[i], DRM_MODE_FB_MODIFIERS);
    if (rc < 0) {
        fprintf(stderr, "%s: mosaic %d: framebuffer (modifier 0x%llx): %s\n", g.tag, i,
                (unsigned long long)modifier, strerror(errno));
        return -1;
    }
    g.mosaic_handle[i] = handle;
    g.mosaic[i] = (kms_buf_t){ .fd = -1, .pitch = pitches[0], .width = g.w, .height = g.h };
    g.mosaic_dumb = 0;
    g.mosaic_mod = modifier == DRM_FORMAT_MOD_INVALID ? DRM_FORMAT_MOD_LINEAR : modifier;
    return 0;
}

kms_buf_t *kms_mosaic_buf(int i) { return g.mosaic_dumb && (i == 0 || i == 1) ? &g.mosaic[i] : NULL; }

static int ui_create(int i)
{
    if (dumb_create(g.w, g.h, 32, &g.ui_handle[i], &g.ui[i]) < 0) return -1;
    g.ui[i].height = g.h;
    memset(g.ui[i].map, 0, (size_t)g.ui[i].pitch * g.h);              /* fully transparent */
    uint32_t handles[4] = { g.ui_handle[i] }, pitches[4] = { g.ui[i].pitch }, offsets[4] = { 0 };
    return drmModeAddFB2(g.fd, g.w, g.h, DRM_FORMAT_ARGB8888, handles, pitches, offsets, &g.ui_fb[i], 0);
}

/* ---- setup ------------------------------------------------------------------ */

/* CEA-861 1280x720p60, for a CRTC with no monitor (writeback only). */
static void mode_720p60(drmModeModeInfo *m)
{
    memset(m, 0, sizeof *m);
    m->clock = 74250;
    m->hdisplay = 1280; m->hsync_start = 1390; m->hsync_end = 1430; m->htotal = 1650;
    m->vdisplay = 720;  m->vsync_start = 725;  m->vsync_end = 730;  m->vtotal = 750;
    m->vrefresh = 60;
    m->flags = DRM_MODE_FLAG_PHSYNC | DRM_MODE_FLAG_PVSYNC;
    m->type = DRM_MODE_TYPE_DRIVER;
    snprintf(m->name, sizeof m->name, "1280x720");
}

/* Does plane `p` scan out `fmt` in `mod`'s layout? A linear buffer needs the
 * format alone; a tiled one is looked up in IN_FORMATS. */
static int plane_takes(const drmModePlane *p, uint32_t fmt, uint64_t mod)
{
    int listed = 0;
    for (uint32_t f = 0; f < p->count_formats; ++f) listed |= p->formats[f] == fmt;
    if (!listed) return 0;
    if (mod == DRM_FORMAT_MOD_LINEAR) return 1;
    uint64_t blob_id = 0;
    if (!prop_id(p->plane_id, DRM_MODE_OBJECT_PLANE, "IN_FORMATS", &blob_id, NULL) || !blob_id) return 0;
    drmModePropertyBlobRes *b = drmModeGetPropertyBlob(g.fd, (uint32_t)blob_id);
    int ok = 0;
    drmModeFormatModifierIterator it = { 0 };
    while (b && !ok && drmModeFormatModifierBlobIterNext(b, &it)) ok = it.fmt == fmt && it.mod == mod;
    drmModeFreePropertyBlob(b);
    return ok;
}

typedef struct {
    uint32_t id;
    uint64_t type, zpos;
    int      zpos_fixed;        /* no zpos property, or an immutable one */
    int      has_zpos;          /* the plane has a zpos property at all */
    int      nv12, argb;
} plane_t;

/* The video plane takes the mosaics (NV12, their modifier), the UI plane
 * ARGB8888 above it. Where zpos is ours to set on both, the UI takes the
 * primary (as VOP2's Cluster) and the video an overlay; where it is fixed
 * (i915: the primary at the bottom), the video takes the lowest plane that
 * scans the mosaic out and the UI the lowest ARGB plane above it; with no
 * zpos at all, DRM's own order (overlays above the primary).
 * `any_mod`: NV12 in any layout (a card probed before its mosaics exist). */
static int pick_planes(int any_mod)
{
    drmModePlaneRes *pr = drmModeGetPlaneResources(g.fd);
    if (!pr) return -1;
    plane_t pl[64];
    int n = 0;
    g.has_cursor = 0;
    for (uint32_t i = 0; i < pr->count_planes && n < 64; ++i) {
        drmModePlane *p = drmModeGetPlane(g.fd, pr->planes[i]);
        if (!p || !(p->possible_crtcs & (1u << g.crtc_idx))) { drmModeFreePlane(p); continue; }
        plane_t *q = &pl[n++];
        memset(q, 0, sizeof *q);
        q->id = p->plane_id;
        prop_id(p->plane_id, DRM_MODE_OBJECT_PLANE, "type", &q->type, NULL);
        int imm = 1;
        q->has_zpos = prop_id(p->plane_id, DRM_MODE_OBJECT_PLANE, "zpos", &q->zpos, &imm) != 0;
        if (!q->has_zpos) q->zpos = 0;
        q->zpos_fixed = imm;
        q->nv12 = plane_takes(p, DRM_FORMAT_NV12, any_mod ? DRM_FORMAT_MOD_LINEAR : g.mosaic_mod);
        q->argb = plane_takes(p, DRM_FORMAT_ARGB8888, DRM_FORMAT_MOD_LINEAR);
        if (q->type == DRM_PLANE_TYPE_CURSOR && q->argb) g.has_cursor = 1;
        drmModeFreePlane(p);
    }
    drmModeFreePlaneResources(pr);
    g.video_plane = g.ui_plane = 0;
    /* zpos ours to set: the UI on the primary, the video on an overlay. */
    const plane_t *ui = NULL, *vid = NULL;
    for (int i = 0; i < n; ++i) {
        if (pl[i].type == DRM_PLANE_TYPE_PRIMARY && pl[i].argb && !pl[i].zpos_fixed && !ui) ui = &pl[i];
        else if (pl[i].type == DRM_PLANE_TYPE_OVERLAY && pl[i].nv12 && !pl[i].zpos_fixed && !vid) vid = &pl[i];
    }
    if (ui && vid) {
        g.ui_plane = ui->id;
        g.video_plane = vid->id;
        g.zpos_set = 1;
        return 0;
    }
    int any_zpos = 0;
    for (int i = 0; i < n; ++i) any_zpos |= pl[i].has_zpos;
    if (!any_zpos) {
        /* No zpos reported: DRM's own order, overlays above the primary.
         * The video on an NV12 primary under an ARGB overlay; the UI on the
         * primary would sit under a full-screen video overlay, unseen. */
        const plane_t *pri = NULL, *ovl = NULL;
        for (int i = 0; i < n; ++i) {
            if (pl[i].type == DRM_PLANE_TYPE_PRIMARY && !pri) pri = &pl[i];
            if (pl[i].type == DRM_PLANE_TYPE_OVERLAY && pl[i].argb && !ovl) ovl = &pl[i];
        }
        if (!pri || !pri->nv12 || !ovl) return -1;
        vid = pri;
        ui = ovl;
        g.video_plane = vid->id;
        g.ui_plane = ui->id;
        g.zpos_set = 0;
        return 0;
    }
    /* zpos fixed: stack as the hardware does. */
    vid = NULL;
    for (int i = 0; i < n; ++i)
        if (pl[i].type != DRM_PLANE_TYPE_CURSOR && pl[i].nv12 && (!vid || pl[i].zpos < vid->zpos)) vid = &pl[i];
    if (!vid) return -1;
    ui = NULL;
    for (int i = 0; i < n; ++i)
        if (pl[i].type != DRM_PLANE_TYPE_CURSOR && &pl[i] != vid && pl[i].argb && pl[i].zpos > vid->zpos &&
            (!ui || pl[i].zpos < ui->zpos))
            ui = &pl[i];
    if (!ui) return -1;
    g.video_plane = vid->id;
    g.ui_plane = ui->id;
    g.zpos_set = 0;
    return 0;
}

/* A CRTC among `crtcs` that has the planes (NV12 in any layout: the
 * mosaics are not made yet). */
static int card_usable(uint32_t crtcs)
{
    drmModeRes *res = drmModeGetResources(g.fd);
    int ok = 0;
    for (int i = 0; res && i < res->count_crtcs && !ok; ++i) {
        if (!(crtcs & (1u << i))) continue;
        g.crtc_idx = (uint32_t)i;
        ok = pick_planes(1) == 0;
    }
    drmModeFreeResources(res);
    g.crtc_idx = 0;
    g.video_plane = g.ui_plane = 0;
    return ok;
}

int kms_connected(void) { return g.connected; }

int kms_connector_name(char *buf, size_t cap)
{
    const char *t;
    switch (g.connected ? g.conn_type : DRM_MODE_CONNECTOR_Unknown) {
    case DRM_MODE_CONNECTOR_HDMIA:       t = "HDMI-A"; break;
    case DRM_MODE_CONNECTOR_HDMIB:       t = "HDMI-B"; break;
    case DRM_MODE_CONNECTOR_DisplayPort: t = "DP"; break;
    case DRM_MODE_CONNECTOR_eDP:         t = "eDP"; break;
    case DRM_MODE_CONNECTOR_DVID:        t = "DVI-D"; break;
    case DRM_MODE_CONNECTOR_VGA:         t = "VGA"; break;
    default:
        if (cap) buf[0] = 0;
        return -1;
    }
    snprintf(buf, cap, "%s-%u", t, g.conn_type_id);
    return 0;
}
int kms_fd(void) { return g.fd; }

/* Card `path`: its monitor (connector, mode, CRTCs) or writeback connector.
 * 2: a monitor, 1: writeback only, 0: neither (or no atomic modesetting). */
static int probe_card(const char *path, unsigned w, unsigned h, int named)
{
    g.fd = open(path, O_RDWR | O_CLOEXEC);
    if (g.fd < 0) {
        if (named) perror(path);           /* $VIGIL_DRM_CARD: say why */
        return 0;
    }
    if (drmSetClientCap(g.fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1) < 0 ||
        drmSetClientCap(g.fd, DRM_CLIENT_CAP_ATOMIC, 1) < 0) {
        close(g.fd);
        g.fd = -1;
        return 0;
    }
    drmSetClientCap(g.fd, DRM_CLIENT_CAP_WRITEBACK_CONNECTORS, 1);
    drmModeRes *res = drmModeGetResources(g.fd);
    if (!res) {
        close(g.fd);
        g.fd = -1;
        return 0;
    }
    g.conn_id = g.wb_id = 0;
    int have_mode = 0;
    for (int i = 0; i < res->count_connectors; ++i) {
        drmModeConnector *c = drmModeGetConnector(g.fd, res->connectors[i]);
        if (!c) continue;
        uint32_t crtcs = 0;
        for (int e = 0; e < c->count_encoders; ++e) {
            drmModeEncoder *enc = drmModeGetEncoder(g.fd, c->encoders[e]);
            if (enc) crtcs |= enc->possible_crtcs;
            drmModeFreeEncoder(enc);
        }
        if (c->connector_type == DRM_MODE_CONNECTOR_WRITEBACK) {
            g.wb_id = c->connector_id;
            g.wb_crtcs = crtcs;
        } else if (!g.conn_id && c->connection == DRM_MODE_CONNECTED && c->count_modes > 0) {
            g.conn_id = c->connector_id;
            g.conn_crtcs = crtcs;
            g.conn_type = c->connector_type;
            g.conn_type_id = c->connector_type_id;
            g.mode = c->modes[0];                                   /* preferred */
            for (int m = 0; m < c->count_modes; ++m)
                if (c->modes[m].type & DRM_MODE_TYPE_PREFERRED) { g.mode = c->modes[m]; break; }
            for (int m = 0; m < c->count_modes; ++m)
                if (c->modes[m].hdisplay == w && c->modes[m].vdisplay == h && c->modes[m].vrefresh == 60) {
                    g.mode = c->modes[m];
                    break;
                }
            have_mode = 1;
        }
        drmModeFreeConnector(c);
    }
    drmModeFreeResources(res);
    /* A card whose output has no CRTC that can show the mosaic and the UI
     * is no use, however connected: the next one may be. */
    if (have_mode && card_usable(g.conn_crtcs)) return 2;
    if (g.wb_id && card_usable(g.wb_crtcs)) {
        g.conn_id = 0;
        return 1;
    }
    if (have_mode || g.wb_id)
        fprintf(stderr, "%s: %s: no CRTC with an NV12 plane under an ARGB one; trying the next card\n", g.tag, path);
    close(g.fd);
    g.fd = -1;
    return 0;
}

int kms_open(unsigned w, unsigned h, const char *tag)
{
    if (tag) g.tag = tag;
    g.w = w;
    g.h = h;
    /* A monitor on any card wins over a writeback-only one. */
    const char *want = getenv("VIGIL_DRM_CARD");
    char path[256], wb_path[256] = "";
    int found = 0;
    for (int i = 0; i < MAX_CARDS && !found; ++i) {
        if (want && *want) {
            snprintf(path, sizeof path, "%s", want);
            i = MAX_CARDS;
        } else {
            snprintf(path, sizeof path, "/dev/dri/card%d", i);
        }
        int r = probe_card(path, w, h, want && *want);
        if (r == 2) found = 1;
        else if (r == 1) {
            if (!wb_path[0]) snprintf(wb_path, sizeof wb_path, "%s", path);
            close(g.fd);
            g.fd = -1;
        }
    }
    if (!found && wb_path[0] && probe_card(wb_path, w, h, 0) >= 1) found = 1;
    if (!found) {
        fprintf(stderr, "%s: no connected output and no writeback connector\n", g.tag);
        return -1;
    }
    g.connected = g.conn_id != 0;
    if (!g.connected) mode_720p60(&g.mode);
    if (ui_create(0) < 0 || ui_create(1) < 0) {
        fprintf(stderr, "%s: cannot allocate the UI buffers\n", g.tag);
        return -1;
    }
    return 0;
}

int kms_start(void)
{
    drmModeRes *res = drmModeGetResources(g.fd);
    if (!res) return -1;
    /* A CRTC the output can be driven from that also has the planes. */
    uint32_t usable = g.conn_id ? g.conn_crtcs : g.wb_crtcs;
    int found = 0;
    for (int i = 0; i < res->count_crtcs && !found; ++i) {
        if (!(usable & (1u << i))) continue;
        g.crtc_idx = (uint32_t)i;
        g.crtc_id = res->crtcs[i];
        found = pick_planes(0) == 0;
    }
    drmModeFreeResources(res);
    if (!found) {
        fprintf(stderr, "%s: no CRTC for this output with an NV12 plane (modifier 0x%llx) under an ARGB one\n",
                g.tag, (unsigned long long)g.mosaic_mod);
        return -1;
    }
    drmModeModeInfo mode = g.mode;
    if (mode.hdisplay != g.w || mode.vdisplay != g.h)
        fprintf(stderr, "%s: monitor mode is %ux%u; the UI is %ux%u and is scaled\n",
                g.tag, mode.hdisplay, mode.vdisplay, g.w, g.h);
    if (drmModeCreatePropertyBlob(g.fd, &mode, sizeof mode, &g.mode_blob) < 0) return -1;
    g.out_w = mode.hdisplay;
    g.out_h = mode.vdisplay;

    drmModeAtomicReq *req = drmModeAtomicAlloc();
    add(req, g.crtc_id, DRM_MODE_OBJECT_CRTC, "MODE_ID", g.mode_blob);
    add(req, g.crtc_id, DRM_MODE_OBJECT_CRTC, "ACTIVE", 1);
    add(req, g.conn_id ? g.conn_id : g.wb_id, DRM_MODE_OBJECT_CONNECTOR, "CRTC_ID", g.crtc_id);
    uint32_t planes[2] = { g.video_plane, g.ui_plane }, fbs[2] = { g.mosaic_fb[0], g.ui_fb[0] };
    for (int i = 0; i < 2; ++i) {
        uint32_t p = planes[i];
        add(req, p, DRM_MODE_OBJECT_PLANE, "FB_ID", fbs[i]);
        add(req, p, DRM_MODE_OBJECT_PLANE, "CRTC_ID", g.crtc_id);
        add(req, p, DRM_MODE_OBJECT_PLANE, "SRC_X", 0);
        add(req, p, DRM_MODE_OBJECT_PLANE, "SRC_Y", 0);
        add(req, p, DRM_MODE_OBJECT_PLANE, "SRC_W", (uint64_t)g.w << 16);
        add(req, p, DRM_MODE_OBJECT_PLANE, "SRC_H", (uint64_t)g.h << 16);
        add(req, p, DRM_MODE_OBJECT_PLANE, "CRTC_X", 0);
        add(req, p, DRM_MODE_OBJECT_PLANE, "CRTC_Y", 0);
        add(req, p, DRM_MODE_OBJECT_PLANE, "CRTC_W", mode.hdisplay);
        add(req, p, DRM_MODE_OBJECT_PLANE, "CRTC_H", mode.vdisplay);
        if (g.zpos_set) add(req, p, DRM_MODE_OBJECT_PLANE, "zpos", (uint64_t)i);    /* video below UI */
    }
    /* ui_plane.c premultiplies LVGL's straight alpha: VOP2 blended a
     * "Coverage" plane as premultiplied anyway. */
    int64_t pre = prop_enum(g.ui_plane, DRM_MODE_OBJECT_PLANE, "pixel blend mode", "Pre-multiplied");
    if (pre >= 0) add(req, g.ui_plane, DRM_MODE_OBJECT_PLANE, "pixel blend mode", (uint64_t)pre);
    /* RGB to the monitor: Rockchip's vendor kernel picks YCbCr 4:4:4 for a
     * monitor that takes it, and VOP2's writeback refuses a CRTC whose
     * output is YUV ("YUV2RGB is not supported by writeback"), so no
     * snapshot could be taken with a monitor attached. Every HDMI sink
     * takes RGB. (Kernels without the property send RGB already.) */
    int64_t rgb = g.connected ? prop_enum(g.conn_id, DRM_MODE_OBJECT_CONNECTOR, "color_format", "rgb") : -1;
    if (rgb >= 0) add(req, g.conn_id, DRM_MODE_OBJECT_CONNECTOR, "color_format", (uint64_t)rgb);
    int rc = drmModeAtomicCommit(g.fd, req, DRM_MODE_ATOMIC_ALLOW_MODESET, NULL);
    drmModeAtomicFree(req);
    if (rc < 0) {
        fprintf(stderr, "%s: modeset failed: %s\n", g.tag, strerror(errno));
        return -1;
    }
    g.front = 0;
    fprintf(stderr, "%s: %s %ux%u@%u, video plane %u, UI plane %u%s%s\n", g.tag,
            g.connected ? "output" : "headless (writeback only)", mode.hdisplay, mode.vdisplay,
            mode.vrefresh, g.video_plane, g.ui_plane, g.wb_id ? ", writeback available" : "",
            g.cursor_on && g.has_cursor ? ", cursor plane" : "");
    return 0;
}

int kms_back(void) { return !g.front; }
kms_buf_t *kms_ui_buf(int i) { return i == 0 || i == 1 ? &g.ui[i] : NULL; }

int kms_ui_show(int i)
{
    if (i != 0 && i != 1) return -1;
    drmModeAtomicReq *req = drmModeAtomicAlloc();
    add(req, g.ui_plane, DRM_MODE_OBJECT_PLANE, "FB_ID", g.ui_fb[i]);
    int rc = drmModeAtomicCommit(g.fd, req, 0, NULL);      /* blocks to vblank */
    drmModeAtomicFree(req);
    if (rc < 0) fprintf(stderr, "%s: UI flip failed: %s\n", g.tag, strerror(errno));
    return rc;
}

int kms_can_shot(void) { return g.wb_id != 0; }

void kms_request_shot(const char *path)
{
    pthread_mutex_lock(&g.shot_lock);
    snprintf(g.shot_path, sizeof g.shot_path, "%s", path);
    pthread_mutex_unlock(&g.shot_lock);
}

/* One writeback job: ARGB8888 buffer, attached for this commit only. It is
 * the output's size: VOP2 scales a writeback down only horizontally, or by
 * exactly half vertically, so a 1080p output refused a 1280x720 buffer. */
static int shot_commit(drmModeAtomicReq *req, const char *path, int back)
{
    kms_buf_t wb = { .fd = -1 };
    uint32_t handle = 0, fb = 0;
    int rc = -1;
    if (dumb_create(g.out_w, g.out_h, 32, &handle, &wb) < 0) {
        fprintf(stderr, "%s: writeback buffer: %s\n", g.tag, strerror(errno));
        goto out;
    }
    uint32_t handles[4] = { handle }, pitches[4] = { wb.pitch }, offsets[4] = { 0 };
    /* VOP2 writeback takes BGR888, ARGB8888, RGB565, NV12 — not XRGB8888. */
    if (drmModeAddFB2(g.fd, g.out_w, g.out_h, DRM_FORMAT_ARGB8888, handles, pitches, offsets, &fb, 0) < 0) {
        fprintf(stderr, "%s: writeback framebuffer: %s\n", g.tag, strerror(errno));
        goto out;
    }
    int32_t fence = -1;
    if (g.connected)                                /* headless: already the CRTC's connector */
        add(req, g.wb_id, DRM_MODE_OBJECT_CONNECTOR, "CRTC_ID", g.crtc_id);
    add(req, g.wb_id, DRM_MODE_OBJECT_CONNECTOR, "WRITEBACK_FB_ID", fb);
    add(req, g.wb_id, DRM_MODE_OBJECT_CONNECTOR, "WRITEBACK_OUT_FENCE_PTR", (uint64_t)(uintptr_t)&fence);
    add(req, g.video_plane, DRM_MODE_OBJECT_PLANE, "FB_ID", g.mosaic_fb[back]);
    rc = drmModeAtomicCommit(g.fd, req, g.connected ? DRM_MODE_ATOMIC_ALLOW_MODESET : 0, NULL);
    if (rc == 0 && fence >= 0) {
        struct pollfd pf = { .fd = fence, .events = POLLIN };
        poll(&pf, 1, 1000);
        close(fence);
        FILE *f = fopen(path, "wb");
        if (f) {
            for (uint32_t y = 0; y < g.out_h; ++y) fwrite(wb.map + (size_t)y * wb.pitch, 4, g.out_w, f);
            fclose(f);
            fprintf(stderr, "%s: writeback capture %ux%u -> %s\n", g.tag, g.out_w, g.out_h, path);
        } else {
            fprintf(stderr, "%s: writeback capture: cannot write %s\n", g.tag, path);
        }
    } else {
        fprintf(stderr, "%s: writeback commit failed: %s\n", g.tag, rc < 0 ? strerror(errno) : "no fence");
    }
    if (g.connected) {                              /* detach again */
        drmModeAtomicReq *off = drmModeAtomicAlloc();
        add(off, g.wb_id, DRM_MODE_OBJECT_CONNECTOR, "CRTC_ID", 0);
        drmModeAtomicCommit(g.fd, off, DRM_MODE_ATOMIC_ALLOW_MODESET, NULL);
        drmModeAtomicFree(off);
    }
out:
    if (fb) drmModeRmFB(g.fd, fb);
    if (handle) dumb_destroy(handle, &wb, (size_t)wb.pitch * g.out_h);
    return rc;
}

int kms_flip(void)
{
    int back = !g.front;
    char path[256];
    pthread_mutex_lock(&g.shot_lock);
    snprintf(path, sizeof path, "%s", g.shot_path);
    g.shot_path[0] = 0;
    pthread_mutex_unlock(&g.shot_lock);

    if (path[0] && !g.wb_id)
        fprintf(stderr, "%s: capture of %s skipped: this display has no writeback connector\n", g.tag, path);

    drmModeAtomicReq *req = drmModeAtomicAlloc();
    int rc;
    if (path[0] && g.wb_id) {
        rc = shot_commit(req, path, back);
    } else {
        add(req, g.video_plane, DRM_MODE_OBJECT_PLANE, "FB_ID", g.mosaic_fb[back]);
        rc = drmModeAtomicCommit(g.fd, req, 0, NULL);       /* blocks to vblank */
    }
    drmModeAtomicFree(req);
    if (rc == 0) g.front = back;
    return rc;
}

void kms_close(void)
{
    if (g.fd < 0) return;
    kms_cursor_delete();
    if (g.crtc_id) {
        drmModeAtomicReq *req = drmModeAtomicAlloc();
        add(req, g.video_plane, DRM_MODE_OBJECT_PLANE, "FB_ID", 0);
        add(req, g.video_plane, DRM_MODE_OBJECT_PLANE, "CRTC_ID", 0);
        add(req, g.ui_plane, DRM_MODE_OBJECT_PLANE, "FB_ID", 0);
        add(req, g.ui_plane, DRM_MODE_OBJECT_PLANE, "CRTC_ID", 0);
        add(req, g.conn_id ? g.conn_id : g.wb_id, DRM_MODE_OBJECT_CONNECTOR, "CRTC_ID", 0);
        add(req, g.crtc_id, DRM_MODE_OBJECT_CRTC, "ACTIVE", 0);
        add(req, g.crtc_id, DRM_MODE_OBJECT_CRTC, "MODE_ID", 0);
        drmModeAtomicCommit(g.fd, req, DRM_MODE_ATOMIC_ALLOW_MODESET, NULL);
        drmModeAtomicFree(req);
    }
    for (int i = 0; i < 2; ++i) if (g.mosaic_fb[i]) drmModeRmFB(g.fd, g.mosaic_fb[i]);
    for (int i = 0; i < 2; ++i) if (g.ui_fb[i]) drmModeRmFB(g.fd, g.ui_fb[i]);
    if (g.mode_blob) drmModeDestroyPropertyBlob(g.fd, g.mode_blob);
    close(g.fd);
    g.fd = -1;
}

/* ---- the pointer on the cursor plane --------------------------------------- */

/* The legacy cursor calls: the kernel puts them on the CRTC's cursor plane,
 * and i915 moves it without waiting for a vblank. They are still made from
 * a thread of their own, so a busy commit never holds up the UI. */
static struct {
    pthread_mutex_t lock;
    pthread_cond_t  cond;
    pthread_t       thread;
    int             running, stop;
    int             x, y, show;
    int             new_pos, new_show;
    uint32_t        handle, cw, ch;
    kms_buf_t       buf;
} C = { .lock = PTHREAD_MUTEX_INITIALIZER, .cond = PTHREAD_COND_INITIALIZER, .buf = { .fd = -1 } };

void kms_cursor_enable(int on) { g.cursor_on = on; }

static void *cursor_thread(void *arg)
{
    vg_thread_name("cursor");
    (void)arg;
    int told = 0;                       /* a failed call said once */
    pthread_mutex_lock(&C.lock);
    while (!C.stop) {
        if (!C.new_pos && !C.new_show) {
            pthread_cond_wait(&C.cond, &C.lock);
            continue;
        }
        int x = C.x, y = C.y, show = C.show, nshow = C.new_show;
        C.new_pos = C.new_show = 0;
        pthread_mutex_unlock(&C.lock);
        /* UI pixels to the output's (the planes scale the UI to the mode). */
        int ox = (int)((long long)x * g.out_w / g.w), oy = (int)((long long)y * g.out_h / g.h);
        int rc = 0;
        if (nshow)
            rc = drmModeSetCursor(g.fd, g.crtc_id, show ? C.handle : 0, show ? C.cw : 0, show ? C.ch : 0);
        if (show && rc == 0) rc = drmModeMoveCursor(g.fd, g.crtc_id, ox, oy);
        if (rc && !told) {
            told = 1;
            fprintf(stderr, "kms: the cursor plane: %s\n", strerror(errno));
        }
        pthread_mutex_lock(&C.lock);
    }
    pthread_mutex_unlock(&C.lock);
    drmModeSetCursor(g.fd, g.crtc_id, 0, 0, 0);
    return NULL;
}

int kms_cursor_create(const uint32_t *argb, int w, int h)
{
    if (!g.cursor_on || !g.has_cursor || !g.crtc_id || C.running || w <= 0 || h <= 0) return -1;
    uint64_t cw = 64, ch = 64;
    drmGetCap(g.fd, DRM_CAP_CURSOR_WIDTH, &cw);
    drmGetCap(g.fd, DRM_CAP_CURSOR_HEIGHT, &ch);
    /* The planes scale the UI to the mode; the cursor plane does not, so
     * the arrow is scaled here to keep its size on the UI (nearest pixel). */
    int sw = (int)(((long long)w * g.out_w + g.w / 2) / g.w), sh = (int)(((long long)h * g.out_h + g.h / 2) / g.h);
    if (sw < 1) sw = 1;
    if (sh < 1) sh = 1;
    if ((uint64_t)sw > cw || (uint64_t)sh > ch) return -1;
    if (dumb_create((uint32_t)cw, (uint32_t)ch, 32, &C.handle, &C.buf) < 0) return -1;
    C.cw = (uint32_t)cw;
    C.ch = (uint32_t)ch;
    memset(C.buf.map, 0, (size_t)C.buf.pitch * ch);
    /* Alpha is 0 or 255: premultiplied and straight are the same pixels,
     * once the transparent ones are zeroed. */
    for (int y = 0; y < sh; ++y) {
        uint32_t *row = (uint32_t *)(C.buf.map + (size_t)y * C.buf.pitch);
        int sy = y * h / sh;
        for (int x = 0; x < sw; ++x) {
            uint32_t p = argb[(size_t)sy * (size_t)w + (size_t)(x * w / sw)];
            row[x] = (p >> 24) ? p : 0;
        }
    }
    /* The kernel takes or refuses the buffer only when set: try it now, so
     * a refusal leaves LVGL drawing the arrow instead of no pointer at all. */
    if (drmModeSetCursor(g.fd, g.crtc_id, C.handle, C.cw, C.ch) < 0) {
        fprintf(stderr, "kms: the cursor plane refused a %ux%u cursor: %s; the UI draws the pointer\n",
                C.cw, C.ch, strerror(errno));
        dumb_destroy(C.handle, &C.buf, (size_t)C.buf.pitch * C.ch);
        C.handle = 0;
        return -1;
    }
    drmModeSetCursor(g.fd, g.crtc_id, 0, 0, 0);
    pthread_mutex_lock(&C.lock);
    C.x = (int)g.w / 2;
    C.y = (int)g.h / 2;
    C.show = 0;
    C.stop = 0;
    C.new_pos = C.new_show = 1;
    C.running = pthread_create(&C.thread, NULL, cursor_thread, NULL) == 0;
    pthread_mutex_unlock(&C.lock);
    if (!C.running) {
        dumb_destroy(C.handle, &C.buf, (size_t)C.buf.pitch * C.ch);
        C.handle = 0;
        return -1;
    }
    return 0;
}

void kms_cursor_move(int x, int y)
{
    pthread_mutex_lock(&C.lock);
    if (x != C.x || y != C.y) {
        C.x = x;
        C.y = y;
        C.new_pos = 1;
        pthread_cond_signal(&C.cond);
    }
    pthread_mutex_unlock(&C.lock);
}

void kms_cursor_show(int on)
{
    pthread_mutex_lock(&C.lock);
    if (!on != !C.show) {
        C.show = on != 0;
        C.new_show = 1;
        pthread_cond_signal(&C.cond);
    }
    pthread_mutex_unlock(&C.lock);
}

void kms_cursor_delete(void)
{
    if (!C.running) return;
    pthread_mutex_lock(&C.lock);
    C.stop = 1;
    pthread_cond_signal(&C.cond);
    pthread_mutex_unlock(&C.lock);
    pthread_join(C.thread, NULL);
    C.running = 0;
    dumb_destroy(C.handle, &C.buf, (size_t)C.buf.pitch * C.ch);
    C.handle = 0;
}
