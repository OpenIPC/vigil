/* SPDX-License-Identifier: GPL-3.0-or-later */
/* vdec_xm.c — hal_decoder.h on the XM8536D and XM8536E: each channel's access units
 * decoded on the VC8000D (vc8kd.c), one picture a run, by one worker
 * thread for every channel, the post-processor writing the picture at its
 * window's size straight into a buffer of the channel's VO channel
 * (vo_out.c). No picture passes through the CPU.
 *
 *   hal_dec_send -> channel queue -> worker: stream buffer (MMZ) ->
 *       VC8000D run -> PP -> VO channel buffer -> shown at the next frame
 *
 * VIGIL_XM_DECODER in the environment picks what runs, while it is being
 * brought up (docs/platforms/xiongmai.md, "Decoder"):
 *   unset      h265, on the XM8536E and the XM8536D both
 *   off        no decoder offered
 *   h265       H.265 and H.264 decoded for real (vdec_h265.c,
 *              vdec_h264.c): the stream parsed, the references kept,
 *              every register the picture needs (the name is from before
 *              H.264 was written)
 *   plumbing   both codecs with only the registers qemu-bench's model
 *              reads (the mode, the stream, the post-processor's output):
 *              a board cannot decode from that
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "hal.h"
#include "hal_decoder.h"
#include "catch_up.h"
#include "vc8kd.h"
#include "vdec_h264.h"
#include "vdec_h265.h"
#include "vdec_xm.h"
#include "vo_out.h"
#include "vg_thread.h"

#define QDEPTH     6                /* access units a channel may have waiting */
/* ... and while it catches up (hal_dec_catch_up): a GOP so far comes at
 * once, and refused in the middle the tile waits for a keyframe */
#define QDEEP      256
#define QDEEP_LEN  (8u << 20)
/* The QEMU model looks for parameter sets in the 2 KiB before a run's
 * stream; the chip reads from the stream's base. */
#define STREAM_PAD 2048
#define STREAM_MAX (2u << 20)       /* the largest access unit: a 4K keyframe fits */
#define TAB_SIZE   4096             /* a channel's tables: HEVC's tile sizes, H.264's QTABLE */

/* /dev/mmz (open_mmz, the list allocator): see vo_out.c */
struct mmz_rec {
    char     name[32];
    uint32_t size, phys, vaddr;
};
#define MMZ_FREE         0x402c4d02u
#define MMZ_GET          0x802c4d03u
#define MMZ_ALLOC_CACHED 0xc02c4d04u
#define MMZ_FLUSH        0x402c4d05u
#define MMZ_CACHED       0x402c4d06u

typedef vdec_mem_t mmz_t;

enum { MODE_OFF, MODE_PLUMBING, MODE_H265 };

/* A channel's decoder, H.264 or H.265 (vdec_h264.c, vdec_h265.c). */
typedef struct {
    vg_codec_t codec;
    void      *p;                   /* NULL: none */
} dec_t;

typedef struct {
    uint8_t *data;
    size_t   len;
} qau_t;

typedef struct {
    int              open;
    vg_codec_t       codec;
    vg_stream_info_t si;
    qau_t            q[QDEEP];
    unsigned         qh, qn;
    size_t           qlen;          /* the bytes waiting */
    int              deep;          /* QDEEP's room, until few wait again */
    catch_up_t       cu;            /* decoded, not shown, while on */
    int              need_key;      /* dropping until a keyframe */
    int              refused;       /* the decoder will never take this stream (hal_dec_send -2) */
    int              reinit;        /* the worker is to start the channel's decoder afresh */
    int              restart;       /* the worker is to forget the stream's state (hal_dec_reset) */
    mmz_t            tab;
    dec_t            dec;           /* MODE_H265: the worker's alone */
} vch_t;

static struct {
    pthread_mutex_t lock;
    pthread_cond_t  cond;           /* work queued, or stop */
    pthread_t       th;
    int             on;             /* the decoder is offered (hal_caps) */
    int             mode;
    int             up, stop;       /* the worker runs; it is to end */
    unsigned        next;           /* the channel looked at first */
    int             mmz;
    mmz_t           stream;
    vch_t           ch[VO_TILES];
} g = { .lock = PTHREAD_MUTEX_INITIALIZER, .mmz = -1 };

/* hal_dec_still's job, done by the worker between two pictures (the core
 * takes one run at a time): g.lock. */
static struct {
    int              state;         /* 0 none, 1 queued, 2 running, 3 done */
    int              abandoned;     /* the caller gave up waiting: the worker frees */
    vg_codec_t       codec;
    vg_stream_info_t si;
    qau_t            au;
    int              rc;
    hal_pic_t        pic;
    char             why[96];
    pthread_cond_t   done;
    int              cond_ok;
} g_still;

/* ---- media memory -------------------------------------------------------------------- */

static void mmz_flush(const mmz_t *m, uint32_t len);

/* A cached block of `size` named `name` (taken again when an earlier
 * vigild left it, as open_mmz keeps blocks by name), mapped. 0 or -1. */
static int mmz_get(mmz_t *m, const char *name, uint32_t size)
{
    struct mmz_rec r;
    memset(&r, 0, sizeof r);
    snprintf(r.name, sizeof r.name, "%s", name);
    if (ioctl(g.mmz, MMZ_GET, &r) != 0 || !r.phys || r.size < size) {
        memset(&r, 0, sizeof r);
        snprintf(r.name, sizeof r.name, "%s", name);
        r.size = size;
        if (ioctl(g.mmz, MMZ_ALLOC_CACHED, &r) != 0 || !r.phys) {
            fprintf(stderr, "xiongmai: no MMZ block of %u bytes for %s\n", size, name);
            return -1;
        }
    }
    ioctl(g.mmz, MMZ_CACHED, &r);
    m->phys = r.phys;
    m->size = size;
    m->len = (size + 0xfff) & ~0xfffu;
    m->map = mmap(NULL, m->len, PROT_READ | PROT_WRITE, MAP_SHARED, g.mmz, (off_t)r.phys);
    if (m->map == MAP_FAILED) {
        /* the block goes back: no caller frees what it was not given */
        perror("xiongmai: mmap a decoder block");
        memset(&r, 0, sizeof r);
        r.phys = m->phys;
        ioctl(g.mmz, MMZ_FREE, &r);
        memset(m, 0, sizeof *m);
        return -1;
    }
    memset(m->map, 0, size);
    /* the zeroes written back now: dirty lines left in the cache would be
     * evicted later, over what the core has written there since */
    mmz_flush(m, size);
    return 0;
}

static void mmz_put(mmz_t *m)
{
    if (m->map) munmap(m->map, m->len);
    if (m->phys) {
        struct mmz_rec r;
        memset(&r, 0, sizeof r);
        r.phys = m->phys;
        ioctl(g.mmz, MMZ_FREE, &r);
    }
    memset(m, 0, sizeof *m);
}

/* The first `len` bytes written back from the cache for the core to read. */
static void mmz_flush(const mmz_t *m, uint32_t len)
{
    struct mmz_rec r;
    memset(&r, 0, sizeof r);
    r.size = (len + 63) & ~63u;
    r.phys = m->phys;
    r.vaddr = (uint32_t)(uintptr_t)m->map;
    ioctl(g.mmz, MMZ_FLUSH, &r);
}

static long long now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

/* ---- one picture --------------------------------------------------------------------- */

static void q_clear(vch_t *c)
{
    for (; c->qn; --c->qn, c->qh = (c->qh + 1) % QDEEP) free(c->q[c->qh].data);
    c->qh = 0;
    c->qlen = 0;
    c->deep = 0;
    c->cu.on = 0;                   /* nothing of the past is left to hide */
}

/* Access unit `au` of channel `ch` decoded, its picture into the channel's
 * VO buffer when the channel has one free; decoded all the same when it
 * has not (no buffer to show it in), so the references stay whole. */
static int decode_one(int ch, vg_codec_t codec, const vg_stream_info_t *si, uint32_t tab, const qau_t *au)
{
    uint32_t regs[VC8KD_REGS];
    vo_chn_buf_t b;
    if (au->len > STREAM_MAX) return -1;
    memcpy(g.stream.map + STREAM_PAD, au->data, au->len);
    mmz_flush(&g.stream, STREAM_PAD + (uint32_t)au->len);
    memset(regs, 0, sizeof regs);
    regs[3] = (uint32_t)(codec == VG_CODEC_H265 ? VC8KD_MODE_HEVC : VC8KD_MODE_H264) << 27;
    regs[4] = (si->width + 7) / 8 << 19 | (si->height + 7) / 8 << 6;
    regs[6] = (uint32_t)au->len;                /* from the 16-byte aligned base */
    regs[13] = 1u << 31;                        /* START_CODE_E: Annex-B */
    regs[169] = g.stream.phys + STREAM_PAD;
    regs[258] = (uint32_t)au->len;
    /* the channel's tables: HEVC's tile sizes (swreg167), H.264's QTABLE
     * (swreg175); the QEMU model tells channels apart by them */
    regs[codec == VG_CODEC_H265 ? 167 : 175] = tab;
    vo_video_lock();
    int have = vo_chn_buf_get(ch, &b) == 0;
    if (have) {
        regs[320] = 1;                          /* PP0 on */
        regs[326] = b.y;
        regs[328] = b.c;
        regs[329] = b.stride << 16 | b.stride;
        regs[332] = b.w << 16 | b.h;
    }
    int rc = vc8kd_run(regs);
    if (have) vo_chn_buf_put(ch, &b);           /* open_vo shows what it gives out */
    vo_video_unlock();
    return rc;
}

static const vdec_mem_ops_t k_mem = { mmz_get, mmz_put, mmz_flush };

static void dec_free(dec_t *d)
{
    if (d->p && d->codec == VG_CODEC_H264) vdec_h264_free(d->p);
    else if (d->p) vdec_h265_free(d->p);
    d->p = NULL;
}

static void dec_new(dec_t *d, int ch, vg_codec_t codec, const vg_stream_info_t *si)
{
    d->codec = codec;
    d->p = codec == VG_CODEC_H264 ? (void *)vdec_h264_new(ch, si, &k_mem) : (void *)vdec_h265_new(ch, si, &k_mem);
}

/* The stream's state forgotten, the decoder's memory kept: what comes
 * next starts at a keyframe of a stream that started again. */
static void dec_restart(dec_t *d)
{
    if (d->codec == VG_CODEC_H264) vdec_h264_reset(d->p);
    else vdec_h265_reset(d->p);
}

static void dec_hide(dec_t *d, int on)
{
    if (d->codec == VG_CODEC_H264) vdec_h264_hide(d->p, on);
    else vdec_h265_hide(d->p, on);
}

static int dec_au(dec_t *d, int ch, const qau_t *au)
{
    if (!d->p) return -1;
    if (d->codec == VG_CODEC_H264) return vdec_h264_au(d->p, ch, au->data, au->len, &g.stream, STREAM_PAD);
    return vdec_h265_au(d->p, ch, au->data, au->len, &g.stream, STREAM_PAD);
}

/* The still's picture: a decoder of its own (named after channel
 * VO_TILES, a channel no tile has), the post-processor writing the whole
 * picture unscaled into a buffer of its own, read back into hal_pic_t's
 * three planes. Worker thread. */
static void still_run(void)
{
    const vg_stream_info_t *si = &g_still.si;
    unsigned w = si->width & ~1u, h = si->height & ~1u, stride = (w + 15) & ~15u;
    mmz_t out;
    memset(&out, 0, sizeof out);
    g_still.rc = -1;
    if (mmz_get(&out, "vigil_still", stride * h * 3 / 2)) {
        snprintf(g_still.why, sizeof g_still.why, "no room in the media memory for a %ux%u picture", w, h);
        return;
    }
    mmz_flush(&out, stride * h * 3 / 2);        /* the zeroes out of the cache before the core writes */
    dec_t d;
    dec_new(&d, VO_TILES, g_still.codec, si);
    if (!d.p) {
        snprintf(g_still.why, sizeof g_still.why, "no room in the media memory for a %ux%u decoder", w, h);
        mmz_put(&out);
        return;
    }
    if (d.codec == VG_CODEC_H264) vdec_h264_still(d.p, out.phys, out.phys + stride * h, stride, w, h);
    else vdec_h265_still(d.p, out.phys, out.phys + stride * h, stride, w, h);
    int rc = dec_au(&d, VO_TILES, &g_still.au);
    dec_free(&d);
    if (rc < 0) {
        snprintf(g_still.why, sizeof g_still.why, "the keyframe did not decode");
        mmz_put(&out);
        return;
    }
    /* the core's writes, not stale lines, read: the buffer was clean, the
     * flush drops it from the cache */
    mmz_flush(&out, stride * h * 3 / 2);
    hal_pic_t *pic = &g_still.pic;
    unsigned cw = w / 2, ch = h / 2;
    uint8_t *mem = malloc((size_t)w * h + 2 * (size_t)cw * ch);
    if (!mem) {
        snprintf(g_still.why, sizeof g_still.why, "no memory");
        mmz_put(&out);
        return;
    }
    *pic = (hal_pic_t){ .y = mem, .u = mem + (size_t)w * h, .v = mem + (size_t)w * h + (size_t)cw * ch, .w = w, .h = h,
                        .ys = w, .cs = cw };
    for (unsigned y = 0; y < h; ++y) memcpy(pic->y + (size_t)y * w, out.map + (size_t)y * stride, w);
    const uint8_t *c = out.map + (size_t)stride * h;
    for (unsigned y = 0; y < ch; ++y) {
        const uint8_t *row = c + (size_t)y * stride;
        uint8_t *u = pic->u + (size_t)y * cw, *v = pic->v + (size_t)y * cw;
        for (unsigned x = 0; x < cw; ++x) {
            u[x] = row[2 * x];
            v[x] = row[2 * x + 1];
        }
    }
    mmz_put(&out);
    g_still.rc = 0;
}

static void *worker(void *arg)
{
    vg_thread_name("vdec");
    (void)arg;
    pthread_mutex_lock(&g.lock);
    while (!g.stop) {
        /* a closed channel's decoder gives its media memory back */
        for (int i = 0; i < VO_TILES; ++i)
            if (!g.ch[i].open && g.ch[i].dec.p) {
                dec_t h = g.ch[i].dec;
                g.ch[i].dec.p = NULL;
                pthread_mutex_unlock(&g.lock);
                dec_free(&h);
                pthread_mutex_lock(&g.lock);
            }
        if (g_still.state == 1) {
            g_still.state = 2;
            pthread_mutex_unlock(&g.lock);
            still_run();
            pthread_mutex_lock(&g.lock);
            g_still.state = 3;
            free(g_still.au.data);
            g_still.au.data = NULL;
            if (g_still.abandoned) {
                free(g_still.pic.y);
                g_still.state = 0;
            } else {
                pthread_cond_broadcast(&g_still.done);
            }
            continue;
        }
        int ch = -1;
        for (unsigned k = 0; k < VO_TILES && ch < 0; ++k) {
            unsigned i = (g.next + k) % VO_TILES;
            if (g.ch[i].open && g.ch[i].qn) ch = (int)i;
        }
        if (ch < 0) {
            pthread_cond_wait(&g.cond, &g.lock);
            continue;
        }
        g.next = (unsigned)ch + 1;              /* round robin */
        vch_t *c = &g.ch[ch];
        qau_t au = c->q[c->qh];
        c->qh = (c->qh + 1) % QDEEP;
        c->qn--;
        c->qlen -= au.len;
        /* the last few of those waiting are shown */
        if (catch_up_done(&c->cu, now_ms()))
            fprintf(stderr, "xiongmai: CAM%d: caught up off the screen: %u of %u pictures in %lld ms\n", ch + 1,
                    c->cu.got, c->cu.sent, now_ms() - c->cu.at);
        catch_up_got(&c->cu, now_ms());
        int hide = c->cu.on != 0;
        if (!hide && c->qn < QDEPTH) c->deep = 0;
        vg_codec_t codec = c->codec;
        vg_stream_info_t si = c->si;
        uint32_t tab = c->tab.phys;
        int reinit = c->reinit, restart = c->restart;
        c->reinit = c->restart = 0;
        dec_t h = c->dec, old = { codec, NULL };
        if (reinit) {
            old = h;
            c->dec.p = h.p = NULL;
        }
        pthread_mutex_unlock(&g.lock);
        int rc;
        if (g.mode == MODE_H265) {
            if (reinit) {
                dec_free(&old);
                dec_new(&h, ch, codec, &si);
                if (!h.p) fprintf(stderr, "xiongmai: no media memory for CAM%d's decoder (%ux%u)\n", ch + 1,
                                  si.width, si.height);
            } else if (restart && h.p) {
                dec_restart(&h);
            }
            /* without a decoder the stream is refused (-2): the core takes
             * the camera's other, smaller one, rather than a black tile */
            if (h.p) dec_hide(&h, hide);
            rc = h.p ? dec_au(&h, ch, &au) : -2;
        } else {
            rc = decode_one(ch, codec, &si, tab, &au);
        }
        free(au.data);
        pthread_mutex_lock(&g.lock);
        if (reinit) c->dec = h;                 /* freed above if the channel closed meanwhile */
        if (rc == -2) {
            c->refused = 1;                     /* hal_dec_send says so: the core takes another stream */
            q_clear(c);
        } else if (rc < 0) {
            /* the references are gone: what follows waits for a keyframe */
            q_clear(c);
            c->need_key = 1;
        }
    }
    pthread_mutex_unlock(&g.lock);
    return NULL;
}

/* ---- hal_decoder.h --------------------------------------------------------------------- */

/* g.lock held */
static void worker_start(void)
{
    if (g.up) return;
    g.stop = 0;
    int rc = pthread_create(&g.th, NULL, worker, NULL);
    g.up = rc == 0;
    if (rc) fprintf(stderr, "xiongmai: no decoder thread: %s\n", strerror(rc));
}

int hal_dec_open(int ch, vg_codec_t codec, const vg_stream_info_t *si)
{
    if (!g.on || ch < 0 || ch >= VO_TILES || (codec != VG_CODEC_H264 && codec != VG_CODEC_H265)) return -1;
    if (!si->width || !si->height || si->width > hal_caps()->dec_max_w || si->height > hal_caps()->dec_max_h)
        return -1;
    vch_t *c = &g.ch[ch];
    pthread_mutex_lock(&g.lock);
    if (g.mode == MODE_PLUMBING && !c->tab.phys) {
        char name[32];
        snprintf(name, sizeof name, "vigil_vdec_tab%d", ch);
        if (mmz_get(&c->tab, name, TAB_SIZE)) {
            pthread_mutex_unlock(&g.lock);
            return -1;
        }
        mmz_flush(&c->tab, TAB_SIZE);
    }
    q_clear(c);
    c->codec = codec;
    c->si = *si;
    c->need_key = 1;
    c->refused = 0;
    c->reinit = 1;
    c->open = 1;
    worker_start();
    int up = g.up;
    if (!up) c->open = 0;
    pthread_mutex_unlock(&g.lock);
    if (!up) return -1;
    vo_chn_decoding(ch, 1);
    return 0;
}

int hal_dec_send(int ch, const vg_au_t *au)
{
    if (ch < 0 || ch >= VO_TILES || !au->len) return -1;
    vch_t *c = &g.ch[ch];
    pthread_mutex_lock(&g.lock);
    int rc = -1;
    if (c->open && c->refused) {
        rc = -2;
    } else if (!c->open || (c->need_key && !au->key) || au->len > STREAM_MAX) {
        if (c->open && au->len > STREAM_MAX) c->need_key = 1;
    } else if (c->qn >= (c->deep ? QDEEP : QDEPTH) || (c->deep && c->qlen + au->len > QDEEP_LEN)) {
        /* behind: what is queued depends on what is dropped, so all of it
         * goes, up to the next keyframe */
        q_clear(c);
        c->need_key = 1;
    } else {
        uint8_t *copy = malloc(au->len);
        if (copy) {
            memcpy(copy, au->data, au->len);
            c->q[(c->qh + c->qn) % QDEEP] = (qau_t){ copy, au->len };
            c->qn++;
            c->qlen += au->len;
            catch_up_sent(&c->cu);
            c->need_key = 0;
            pthread_cond_signal(&g.cond);
            rc = 0;
        }
    }
    pthread_mutex_unlock(&g.lock);
    return rc;
}

void hal_dec_catch_up(int ch, int on)
{
    if (ch < 0 || ch >= VO_TILES) return;
    vch_t *c = &g.ch[ch];
    pthread_mutex_lock(&g.lock);
    if (!on) {
        catch_up_end(&c->cu);
    } else if (c->open && g.mode == MODE_H265) {
        catch_up_begin(&c->cu, now_ms());
        c->deep = 1;
    }
    pthread_mutex_unlock(&g.lock);
}

int vdec_xm_catching(int ch)
{
    if (ch < 0 || ch >= VO_TILES) return 0;
    pthread_mutex_lock(&g.lock);
    int on = g.ch[ch].cu.on != 0 && g.ch[ch].qn;
    pthread_mutex_unlock(&g.lock);
    return on;
}

void hal_dec_reset(int ch)
{
    if (ch < 0 || ch >= VO_TILES) return;
    pthread_mutex_lock(&g.lock);
    q_clear(&g.ch[ch]);
    g.ch[ch].need_key = 1;
    /* the parser's state (references, picture order, frame numbers) is
     * the old connection's: forgotten before the next keyframe, which may
     * be a CRA or a recovery point that would otherwise be taken as the
     * old stream going on */
    g.ch[ch].restart = 1;
    pthread_mutex_unlock(&g.lock);
}

void hal_dec_close(int ch)
{
    if (ch < 0 || ch >= VO_TILES) return;
    pthread_mutex_lock(&g.lock);
    int was = g.ch[ch].open;
    g.ch[ch].open = 0;
    q_clear(&g.ch[ch]);
    pthread_mutex_unlock(&g.lock);
    if (was) vo_chn_decoding(ch, 0);
}

void hal_dec_stats(hal_dec_stats_t *out)
{
    int n = 0;
    pthread_mutex_lock(&g.lock);
    for (int i = 0; i < VO_TILES; ++i) n += g.ch[i].open;
    pthread_mutex_unlock(&g.lock);
    *out = (hal_dec_stats_t){ n, g.on ? VO_TILES : 0, -1, -1 };
}

int hal_dec_still(vg_codec_t codec, const vg_stream_info_t *si, const vg_au_t *key, int timeout_ms, hal_pic_t *pic,
                  char *why, size_t cap)
{
    if (!g.on || g.mode != MODE_H265 || (codec != VG_CODEC_H264 && codec != VG_CODEC_H265) || !key->len ||
        key->len > STREAM_MAX || !si->width || !si->height || si->width > hal_caps()->dec_max_w ||
        si->height > hal_caps()->dec_max_h) {
        snprintf(why, cap, "no decoder for this stream here");
        return -1;
    }
    uint8_t *copy = malloc(key->len);
    if (!copy) {
        snprintf(why, cap, "no memory");
        return -1;
    }
    memcpy(copy, key->data, key->len);
    pthread_mutex_lock(&g.lock);
    if (!g_still.cond_ok) g_still.cond_ok = cond_init_monotonic(&g_still.done) == 0;
    if (g_still.state != 0 || !g_still.cond_ok) {
        pthread_mutex_unlock(&g.lock);
        free(copy);
        snprintf(why, cap, "another still is being decoded");
        return -1;
    }
    worker_start();
    if (!g.up) {
        pthread_mutex_unlock(&g.lock);
        free(copy);
        snprintf(why, cap, "no decoder thread");
        return -1;
    }
    g_still.state = 1;
    g_still.abandoned = 0;
    g_still.codec = codec;
    g_still.si = *si;
    g_still.au = (qau_t){ copy, key->len };
    memset(&g_still.pic, 0, sizeof g_still.pic);
    g_still.why[0] = 0;
    pthread_cond_signal(&g.cond);
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    t.tv_sec += timeout_ms / 1000;
    t.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (t.tv_nsec >= 1000000000L) { t.tv_sec++; t.tv_nsec -= 1000000000L; }
    while (g_still.state != 3)
        if (pthread_cond_timedwait(&g_still.done, &g.lock, &t) == ETIMEDOUT) break;
    int rc = -1;
    if (g_still.state == 3) {
        rc = g_still.rc;
        if (rc == 0) *pic = g_still.pic;
        else snprintf(why, cap, "%s", g_still.why);
        g_still.state = 0;
    } else if (g_still.state == 1) {
        /* not started: taken back */
        free(g_still.au.data);
        g_still.au.data = NULL;
        g_still.state = 0;
        snprintf(why, cap, "the decoder was busy for %d ms", timeout_ms);
    } else {
        g_still.abandoned = 1;                  /* the worker frees what it makes */
        snprintf(why, cap, "nothing in %d ms", timeout_ms);
    }
    pthread_mutex_unlock(&g.lock);
    return rc;
}

/* ---- start, stop ------------------------------------------------------------------------- */

void vdec_xm_init(hal_caps_t *caps)
{
    const char *want = getenv("VIGIL_XM_DECODER");
    if (want && !strcmp(want, "plumbing")) g.mode = MODE_PLUMBING;
    else if (want && !strcmp(want, "h265")) g.mode = MODE_H265;
    else if (want) return;                      /* off, or not known */
    vc8kd_info_t info;
    if (vc8kd_open(&info)) return;
    /* On by default on both: the XM8536E's core decodes on a board; the
     * XM8536D's still has the faults OpenIPC/vigil#100 tracks, and a
     * decoder with faults shows more than black tiles do. */
    if (!want) g.mode = MODE_H265;
    g.mmz = open("/dev/mmz", O_RDWR | O_CLOEXEC);
    if (g.mmz < 0 || mmz_get(&g.stream, "vigil_vdec_stream", STREAM_PAD + STREAM_MAX)) {
        if (g.mmz < 0) perror("xiongmai: /dev/mmz");
        vdec_xm_shutdown();
        return;
    }
    fprintf(stderr, "xiongmai: decoder 0x%08x build 0x%08x: %s%s\n", info.id, info.build,
            g.mode == MODE_H265 ? "H.265" : "the plumbing only", want ? " (VIGIL_XM_DECODER)" : "");
    g.on = 1;
    caps->decoder = 1;
    caps->dec_shown_only = 1;
    caps->dec_still = g.mode == MODE_H265;     /* hal_dec_still: a keyframe on a decoder of its own */
    /* The XM8536E's post-processor scales up as well as down: the video
     * layer at the output's own size, each picture scaled once, to its
     * tile at the output's pixels, rather than again by the VO */
    vo_out_native_video(g.mode == MODE_H265 && vc8kd_pp_at384());
    /* the post-processor's largest output; not read on a board yet */
    caps->dec_max_w = 4096;
    caps->dec_max_h = 2304;
}

void vdec_xm_shutdown(void)
{
    pthread_mutex_lock(&g.lock);
    int up = g.up;
    g.stop = 1;
    pthread_cond_signal(&g.cond);
    pthread_mutex_unlock(&g.lock);
    if (up) pthread_join(g.th, NULL);
    pthread_mutex_lock(&g.lock);
    g.up = 0;
    for (int i = 0; i < VO_TILES; ++i) {
        g.ch[i].open = 0;
        q_clear(&g.ch[i]);
        dec_free(&g.ch[i].dec);
        if (g.mmz >= 0) mmz_put(&g.ch[i].tab);
    }
    pthread_mutex_unlock(&g.lock);
    if (g.mmz >= 0) {
        mmz_put(&g.stream);
        close(g.mmz);
    }
    g.mmz = -1;
    g.on = 0;
    vc8kd_close();
}
