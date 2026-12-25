/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hal_xiongmai.c — Xiongmai NVRs (XM8536D) on OpenIPC with openxiongmai's
 * open modules: the screen on HDMI and VGA (open_vo: vo_out.c) and one
 * camera's sound on HDMI and the line out (open_i2s, open_acodec).
 *
 * The decoder (vdec_xm.c, the VC8000D through open_h265d): H.265 and
 * H.264 into the tiles, on by default on the XM8536E and the XM8536D
 * (VIGIL_XM_DECODER=off turns it off; docs/platforms/xiongmai.md,
 * "Decoder").
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "hal.h"
#include "hal_analog.h"
#include "hal_audio.h"
#include "hal_capture.h"
#include "hal_decoder.h"
#include "hal_display.h"
#include "hal_zero.h"
#include "vdec_xm.h"
#include "vo_out.h"
#include "vg_thread.h"

/* The Mode's budget: only what the split at start needs. The MMZ is the
 * RAM above the kernel's mem= (load_xiongmai), so a fresh board's
 * osmem=32M leaves Linux too little for vigild: at start it is set to
 * 145M, as an XM8536E (256 MB) runs it with four channels decoding. The
 * XM8520D's boards have 128 MB (its load_xiongmai's own assumption): the
 * least, 64M, there. */
static hal_mode_budget_t g_mode_budget = {
    .ip_max = VO_TILES,
    .channels_max = VO_TILES,
    .mem_mb = 256,
    .os_min_mb = 64,
    .os_mb = 145,
};
static pthread_once_t g_caps_once = PTHREAD_ONCE_INIT;

static void caps_init(void)
{
    char line[128];
    FILE *f = fopen("/etc/os-release", "r");
    while (f && fgets(line, sizeof line, f))
        if (!strncmp(line, "BUILD_PLATFORM=", 15) && !strncmp(line + 15 + (line[15] == '"'), "xm8520d", 7)) {
            g_mode_budget.mem_mb = 128;
            g_mode_budget.os_mb = 0;
        }
    if (f) fclose(f);
}

static hal_caps_t g_caps = {
    .name = "xiongmai", .display = 1,
    .max_channels = VO_TILES,
    .mode = &g_mode_budget,
    .audio_out = 1,
    .picture = 1,                       /* open_vo's colour controls on HDMI and VGA */
};

const hal_caps_t *hal_caps(void)
{
    pthread_once(&g_caps_once, caps_init);
    return &g_caps;
}

/* The Mode's NVR table (hal_mem_budget). open_mmz's zone is the video
 * memory; every layout has the decoders' shared stream buffer, the video
 * layer's block and the UI's two buffers, read from /proc/umap/mmz once
 * they are made (mem_init). One decoder (vdec_h264.c, vdec_h265.c): its
 * DPB slots, the references and two more, each the picture with its
 * 64-aligned sides, at 58/32 bytes a pixel (H.264's: NV12 and 80 bytes a
 * macroblock of motion vectors; H.265's, 51/32 with its smallest CTBs,
 * fits under it), and its 4 KiB table buffer. Measured on an
 * NBD88X16S-KL-V3: 800x448 with three slots took 1744 KiB, 704x576 with
 * four 2532 KiB, as the rule gives. No analytics engine. With no decoder
 * (max_decoders -1) no row decodes a camera. */
static hal_mem_budget_t g_mem = {
    .max_decoders = -1, .max_w = 1920, .max_h = 1080,
    .dec = { .align = 64, .pics = 4, .pic_num = 58, .pic_den = 32, .pic_kb = 4, .work_kb = 4 },
    .main_decoders = 1, .shown_only = 1, .rate_shown_only = 1,
};

/* /proc/umap/mmz: the zone's size and the blocks named in `names`, KiB. */
static unsigned mmz_kb(const char *const *names, unsigned *zone_kb)
{
    FILE *f = fopen("/proc/umap/mmz", "r");
    if (!f) return 0;
    char line[160];
    unsigned kb = 0;
    while (fgets(line, sizeof line, f)) {
        unsigned k;
        const char *paren = strchr(line, '(');
        if (!paren || sscanf(paren + 1, "%uk", &k) != 1) continue;
        if (!strncmp(line, "SIZE:", 5)) {
            *zone_kb = k;
            continue;
        }
        for (const char *const *n = names; *n; ++n)
            if (strstr(line, *n)) kb += k;
    }
    fclose(f);
    return kb;
}

static void mem_init(void)
{
    static const char *const base[] = { "vigil_vdec_stream", NULL };
    static const char *const plane[] = { "vo_v_layer", NULL };
    static const char *const gui[] = { "vigil_ui0", "vigil_ui1", NULL };
    unsigned zone = 0;
    g_mem.base_kb = mmz_kb(base, &zone);
    g_mem.plane_kb = mmz_kb(plane, &zone);
    g_mem.gui_kb = mmz_kb(gui, &zone);
    g_mem.video_kb = zone;
    g_mem.measured = zone != 0;
    g_mem.max_decoders = g_caps.decoder ? VO_TILES : -1;
    if (g_caps.decoder) {
        g_mem.max_w = g_caps.dec_max_w;
        g_mem.max_h = g_caps.dec_max_h;
    }
}

/* ---- platform ---------------------------------------------------------------------- */

int hal_init(unsigned w, unsigned h, const vg_mode_t *out)
{
    if (vo_out_open(w, h, out) < 0) return -1;
    vdec_xm_init(&g_caps);
    mem_init();
    /* the codec's input, where open_i2s has it */
    g_caps.audio_in = access("/dev/ai", R_OK) == 0;
    return 0;
}

static int g_keep_screen;

void hal_keep_screen(void) { g_keep_screen = 1; }

void hal_shutdown(void)
{
    vdec_xm_shutdown();
    if (!g_keep_screen) vo_out_close();
}

/* ---- capture: none (an NVR) ---------------------------------------------------------- */

int  hal_cap_start(int in, int ch, hal_cap_cb cb, void *user) { (void)in; (void)ch; (void)cb; (void)user; return -1; }
void hal_cap_stop(int in) { (void)in; }
int  hal_cap_signal(int in) { (void)in; return 0; }
int  hal_cap_sub_start(int in, hal_cap_cb cb, void *user) { (void)in; (void)cb; (void)user; return -1; }
void hal_cap_sub_stop(int in) { (void)in; }
/* No encoder of its own here. */
int  hal_cap_force_idr(int in, int sub) { (void)in; (void)sub; return -1; }
void hal_cap_status(int in, hal_cap_status_t *st) { (void)in; *st = (hal_cap_status_t){ 0 }; }
int  hal_cap_jpeg(int in, unsigned char **jpeg, size_t *len, int timeout_ms) { (void)in; (void)jpeg; (void)len; (void)timeout_ms; return -1; }
unsigned hal_analog_caps(int in) { (void)in; return 0; }
unsigned hal_coax_cmds(int in) { (void)in; return 0; }
int  hal_coax_protocol(int in, const char *proto, char *now, unsigned cap)
{
    (void)in; (void)proto;
    if (now && cap) now[0] = 0;
    return -1;
}
int  hal_coax_send(int in, int cmd) { (void)in; (void)cmd; return -1; }
unsigned hal_signal_caps(int in) { (void)in; return 0; }
int  hal_signal_now(int in) { (void)in; return HAL_SIG_AUTO; }
int  hal_signal_set(int in, int sig) { (void)in; (void)sig; return -1; }
int  hal_pic_set(int in, int which, int value) { (void)in; (void)which; (void)value; return -1; }
void hal_mode_set(const hal_run_mode_t *m) { (void)m; }
const hal_mem_budget_t *hal_mem_budget(void) { return &g_mem; }

/* ---- display ------------------------------------------------------------------------- */

void hal_display_grab_keep(int on) { (void)on; }
int  hal_display_grab(const hal_pic_t *pic) { (void)pic; return -1; }
int  hal_display_still(int ch, hal_pic_t *pic, int timeout_ms) { (void)ch; (void)pic; (void)timeout_ms; return -1; }
int hal_display_set_margins(const vg_margins_t *m) { (void)m; return -1; }

/* ---- sound: open_i2s ------------------------------------------------------------------- */

/* /dev/hdmi takes 32 kHz stereo and /dev/ao, the codec's line out, 8 kHz
 * mono, both 16-bit and at no other rate; the core's 48 kHz comes down to
 * them here. /dev/ao sets the pace (256 ms of FIFO). /dev/hdmi's FIFO holds
 * 32 ms, less than one packet of some cameras (40 ms), so a thread feeds
 * it from a queue longer than /dev/ao's FIFO, which takes that much at
 * once when sound comes in a burst. The volume is applied to the
 * samples: the driver's ioctls only mute. */
#define HDMI_RATE  32000
#define HDMI_QUEUE (HDMI_RATE * 3 / 10) /* frames: 300 ms */

static int      g_ao = -1, g_hdmi = -1;
static unsigned g_gain = 256;           /* of 256 (atomic) */
static unsigned g_ao_n, g_hdmi_at;      /* frames of 48 kHz left over */
static int      g_ao_sum;
static int64_t  g_ao_late;              /* ms, see ao_send */
static int16_t  g_hdmi_prev[2];
#define HDMI_RETRY_S 5                  /* after an error, /dev/hdmi again */
static struct {
    pthread_mutex_t lock;
    pthread_cond_t  cond;               /* while up */
    pthread_t       th;
    int             up;                 /* the thread was started */
    int             stop;
    int             ok;                 /* the device is open; else the line out plays alone */
    int16_t         pcm[HDMI_QUEUE][2];
    unsigned        at, n;              /* the first frame queued, how many */
    unsigned        lost;               /* frames with no room, not yet logged */
    time_t          told;               /* when they last were */
} g_hq = { .lock = PTHREAD_MUTEX_INITIALIZER };

static uint64_t now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u;
}

/* All of `len` bytes, waiting for room: /dev/hdmi is open O_NONBLOCK, so a
 * display that takes no sound cannot hold hal_audio_close. Its FIFO holds
 * 32 ms: no byte taken in half a second and the device is stuck. */
static int hdmi_send(const void *buf, size_t len)
{
    const char *p = buf;
    uint64_t since = now_ms();
    while (len && !__atomic_load_n(&g_hq.stop, __ATOMIC_RELAXED)) {
        ssize_t n = write(g_hdmi, p, len);
        if (n > 0) {
            p += n;
            len -= (size_t)n;
            since = now_ms();
        } else if (n < 0 && errno != EAGAIN && errno != EINTR) {
            return -1;
        } else if (now_ms() - since >= 500) {
            errno = ETIMEDOUT;
            return -1;
        } else {
            nanosleep(&(struct timespec){ 0, 2000000 }, NULL);
        }
    }
    return 0;
}

/* g_hq.lock held, or no thread yet. */
static int hdmi_open(void)
{
    g_hq.n = 0;                                 /* what was queued before is stale */
    g_hdmi = open("/dev/hdmi", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    g_hq.ok = g_hdmi >= 0;
    return g_hq.ok ? 0 : -1;
}

/* /dev/hdmi closed, and open again after HDMI_RETRY_S and as often as it
 * takes, or until the sound stops. g_hq.lock held. */
static void hdmi_reopen(void)
{
    if (g_hdmi >= 0) close(g_hdmi);
    g_hdmi = -1;
    g_hq.ok = 0;
    do {
        struct timespec t;
        clock_gettime(CLOCK_MONOTONIC, &t);
        t.tv_sec += HDMI_RETRY_S;
        while (!g_hq.stop && pthread_cond_timedwait(&g_hq.cond, &g_hq.lock, &t) != ETIMEDOUT) {}
    } while (!g_hq.stop && hdmi_open() < 0);
}

static void *hdmi_thread(void *arg)
{
    vg_thread_name("hdmi");
    (void)arg;
    pthread_mutex_lock(&g_hq.lock);
    int told = !g_hq.ok;                        /* a failure, logged once until sound goes out again */
    if (!g_hq.ok) hdmi_reopen();
    for (;;) {
        while (!g_hq.n && !g_hq.stop) pthread_cond_wait(&g_hq.cond, &g_hq.lock);
        if (g_hq.stop) break;
        int16_t part[160][2];
        unsigned n = g_hq.n < 160 ? g_hq.n : 160;
        if (n > HDMI_QUEUE - g_hq.at) n = HDMI_QUEUE - g_hq.at;
        memcpy(part, g_hq.pcm[g_hq.at], n * sizeof part[0]);
        g_hq.at = (g_hq.at + n) % HDMI_QUEUE;
        g_hq.n -= n;
        pthread_mutex_unlock(&g_hq.lock);
        int rc = hdmi_send(part, n * sizeof part[0]);
        if (rc && !told) perror("xiongmai: /dev/hdmi, sound on the line out alone");
        if (!rc && told && !__atomic_load_n(&g_hq.stop, __ATOMIC_RELAXED)) fprintf(stderr, "xiongmai: /dev/hdmi plays again\n");
        told = rc != 0;
        pthread_mutex_lock(&g_hq.lock);
        if (rc) hdmi_reopen();
    }
    if (g_hdmi >= 0) close(g_hdmi);
    g_hdmi = -1;
    g_hq.ok = 0;
    pthread_mutex_unlock(&g_hq.lock);
    return NULL;
}

/* What the queue has no room for is lost: a display slower than the line
 * out must not hold it up. Logged once a minute, as it may last. */
static void hdmi_queue(const int16_t (*pcm)[2], unsigned n)
{
    unsigned lost = 0;
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    pthread_mutex_lock(&g_hq.lock);
    if (g_hq.ok) {
        unsigned i = 0;
        for (; i < n && g_hq.n < HDMI_QUEUE; ++i, ++g_hq.n)
            memcpy(g_hq.pcm[(g_hq.at + g_hq.n) % HDMI_QUEUE], pcm[i], sizeof pcm[i]);
        g_hq.lost += n - i;
        pthread_cond_signal(&g_hq.cond);
        if (g_hq.lost && (!g_hq.told || t.tv_sec - g_hq.told >= 60)) {
            lost = g_hq.lost;
            g_hq.lost = 0;
            g_hq.told = t.tv_sec;
        }
    }
    pthread_mutex_unlock(&g_hq.lock);
    if (lost) fprintf(stderr, "xiongmai: /dev/hdmi is behind: %u ms of sound lost\n", (lost + 31) / (HDMI_RATE / 1000));
}

static void hdmi_start(void)
{
    g_hq.at = g_hq.n = 0;
    g_hq.stop = 0;
    if (hdmi_open() < 0) perror("xiongmai: /dev/hdmi, sound on the line out alone");
    int rc = cond_init_monotonic(&g_hq.cond);
    if (!rc) {
        rc = pthread_create(&g_hq.th, NULL, hdmi_thread, NULL);
        if (rc) pthread_cond_destroy(&g_hq.cond);
    }
    if (rc) {
        fprintf(stderr, "xiongmai: no thread for HDMI's sound: %s\n", strerror(rc));
        if (g_hdmi >= 0) close(g_hdmi);
        g_hdmi = -1;
        g_hq.ok = 0;
    }
    g_hq.up = !rc;
}

static void hdmi_stop(void)
{
    if (g_hq.up) {
        pthread_mutex_lock(&g_hq.lock);
        __atomic_store_n(&g_hq.stop, 1, __ATOMIC_RELAXED);
        pthread_cond_signal(&g_hq.cond);
        pthread_mutex_unlock(&g_hq.lock);
        pthread_join(g_hq.th, NULL);
        pthread_cond_destroy(&g_hq.cond);
        g_hq.up = 0;
    }
}

int hal_audio_set_volume(unsigned volume, int mute)
{
    if (volume > 100) volume = 100;
    /* squared: half way is a quarter as strong, about half as loud */
    __atomic_store_n(&g_gain, mute ? 0 : volume * volume * 256 / 10000, __ATOMIC_RELAXED);
    return 0;
}

/* A fixed output format whatever the camera's (hal_audio.h). */
void hal_audio_pick(unsigned src_rate, unsigned src_channels, unsigned *rate, unsigned *channels)
{
    (void)src_rate, (void)src_channels;
    *rate = 48000;
    *channels = 2;
}

int hal_audio_open(unsigned rate, unsigned channels)
{
    if (rate != 48000 || channels != 2) return -1;
    hal_audio_close();
    g_ao = open("/dev/ao", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    if (g_ao < 0) {
        perror("xiongmai: /dev/ao");
        return -1;
    }
    hdmi_start();
    g_ao_n = g_hdmi_at = 0;
    g_ao_sum = 0;
    g_ao_late = 0;
    g_hdmi_prev[0] = g_hdmi_prev[1] = 0;
    return 0;
}

/* All of `len` bytes to the line out, waiting for room. A device that is
 * stuck, or plays at less than half speed, must not hold the audio thread,
 * and vigild's stop with it: it may fall half a second behind twice the
 * time the sound lasts. Its FIFO holds a quarter of a second. */
static int ao_send(const void *buf, size_t len)
{
    const char *p = buf;
    int64_t due = (int64_t)now_ms() + (int64_t)len / 16 * 2; /* 16 bytes a ms */
    while (len) {
        ssize_t n = write(g_ao, p, len);
        if (n > 0) {
            p += n;
            len -= (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && errno != EAGAIN) {
            perror("xiongmai: /dev/ao");
            return -1;
        }
        if (g_ao_late + (int64_t)now_ms() - due >= 500) {
            fprintf(stderr, "xiongmai: /dev/ao is stuck or too slow\n");
            return -1;
        }
        nanosleep(&(struct timespec){ 0, 5000000 }, NULL);
    }
    g_ao_late += (int64_t)now_ms() - due;
    if (g_ao_late < 0) g_ao_late = 0;
    return 0;
}

int hal_audio_write(const int16_t *pcm, unsigned frames)
{
    if (g_ao < 0) return -1;
    int gain = (int)__atomic_load_n(&g_gain, __ATOMIC_RELAXED);
    for (unsigned done = 0; done < frames; ) {
        int16_t ao[80], hd[320][2];
        unsigned n = frames - done < 480 ? frames - done : 480, na = 0, nh = 0;
        for (unsigned i = 0; i < n; ++i) {
            int l = pcm[2 * (done + i)] * gain >> 8, r = pcm[2 * (done + i) + 1] * gain >> 8;
            /* The line out is 8 kHz, a sixth of the core's 48: averaged, as
             * what 8 kHz cannot hold would come back as noise. */
            g_ao_sum += l + r;
            if (++g_ao_n == 6) {
                ao[na++] = (int16_t)(g_ao_sum / 12);
                g_ao_n = 0;
                g_ao_sum = 0;
            }
            /* two out of three: the first as it is, the second half way
             * between the other two */
            if (g_hdmi_at == 0) {
                hd[nh][0] = (int16_t)l;
                hd[nh++][1] = (int16_t)r;
            } else if (g_hdmi_at == 2) {
                hd[nh][0] = (int16_t)((g_hdmi_prev[0] + l) / 2);
                hd[nh++][1] = (int16_t)((g_hdmi_prev[1] + r) / 2);
            }
            g_hdmi_prev[0] = (int16_t)l;
            g_hdmi_prev[1] = (int16_t)r;
            if (++g_hdmi_at == 3) g_hdmi_at = 0;
        }
        hdmi_queue((const int16_t (*)[2])hd, nh);
        if (ao_send(ao, na * sizeof ao[0]) < 0) return -1;
        done += n;
    }
    return (int)frames;
}

void hal_audio_close(void)
{
    hdmi_stop();
    if (g_ao >= 0) close(g_ao);
    g_ao = -1;
}

/* The codec's input (/dev/ai): 16-bit mono at the codec's rate, which
 * open_acodec sets up at 8 kHz, as the line out. Its FIFO holds 3200 bytes
 * (200 ms) and open_i2s has no poll: a read that finds nothing waits a
 * little and tries again, up to the caller's timeout. */
#define AI_RATE 8000

static int g_ai = -1;

int hal_audio_in_open(unsigned rate)
{
    if (rate != AI_RATE || !g_caps.audio_in) return -1;
    hal_audio_in_close();
    g_ai = open("/dev/ai", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (g_ai < 0) {
        perror("xiongmai: /dev/ai");
        return -1;
    }
    return 0;
}

int hal_audio_in_read(int16_t *pcm, unsigned frames, int timeout_ms)
{
    if (g_ai < 0) return -1;
    uint64_t until = now_ms() + (uint64_t)(timeout_ms > 0 ? timeout_ms : 0);
    for (;;) {
        ssize_t n = read(g_ai, pcm, (size_t)frames * 2);
        if (n > 1) return (int)(n / 2);
        if (n < 0 && errno != EAGAIN && errno != EINTR) {
            perror("xiongmai: /dev/ai");
            return -1;
        }
        uint64_t now = now_ms();
        if (now >= until) return 0;
        /* 10 ms (80 samples) at most, and never past the caller's time */
        uint64_t nap = until - now < 10 ? until - now : 10;
        nanosleep(&(struct timespec){ 0, (long)nap * 1000000 }, NULL);
    }
}

void hal_audio_in_close(void)
{
    if (g_ai >= 0) close(g_ai);
    g_ai = -1;
}

int hal_buzzer(int on) { (void)on; return -1; }
int hal_soc_temp(void) { return HAL_TEMP_NONE; }
/* No alarm outputs vigil knows on these boards: alarm_actions.out_gpios. */
int hal_alarm_outs(void) { return 0; }
int hal_alarm_out(int n, int on) { (void)n; (void)on; return -1; }

/* ---- the zero channel in hardware: none (no encoder on an NVR) ------------------------- */

void hal_zero_caps(hal_zero_caps_t *c)
{
    memset(c, 0, sizeof *c);
    c->why = "this platform drives no video encoder";
}

int hal_zero_start(const hal_zero_cfg_t *cfg, hal_cap_cb cb, void *user, char *why, size_t cap)
{
    (void)cfg, (void)cb, (void)user;
    snprintf(why, cap, "this platform drives no video encoder");
    return -1;
}

void hal_zero_stop(void) {}

int hal_zero_push(const hal_pic_t *pic) { (void)pic; return -1; }

int hal_zero_jpeg(const unsigned char *y, const unsigned char *u, const unsigned char *v, unsigned w, unsigned h,
                  unsigned ys, unsigned cs, int quality, unsigned char **out, size_t *len)
{
    (void)y, (void)u, (void)v, (void)w, (void)h, (void)ys, (void)cs, (void)quality;
    *out = NULL;
    *len = 0;
    return -1;
}

void hal_zero_jpeg_release(void) {}
