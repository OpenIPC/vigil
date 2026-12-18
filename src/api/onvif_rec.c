/* SPDX-License-Identifier: GPL-3.0-or-later */
/* onvif_rec.c — the recordings over ONVIF (docs/onvif.md, "Recordings
 * (Profile G)"): Recording Search (tse), Recording Control read-only
 * (trc) and Replay Control (trp), the parts a VMS needs to find a
 * recorder's recordings and play them.
 *
 * One recording per camera ("rec<N>"), its tracks the main stream's video
 * (VIDEO001), its recorded sound (AUDIO001) and the sub-stream's video
 * when it is recorded (VIDEO002). They are vigil's own and fixed: no
 * recording or track is created or deleted over ONVIF, and a recording
 * job is vigil's schedule (record.schedule), not ONVIF's.
 *
 * The answers come from the store's queries (rec_read.h: the chunk
 * table in RAM, the event log), fast enough to make a search's results
 * at once: a Find... keeps them in a search session that the Get...
 * Results hand out in parts. Replay is the RTSP server's playback
 * (rtsp_play.c): GetReplayUri gives rtsp://<host>/playback/ch<N>/main.
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdint.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include "channel.h"
#include "log.h"
#include "onvif_int.h"
#include "rec_read.h"
#include "rec_replay.h"
#include "rec_store.h"

#define SEARCHES       8                /* search sessions at once */
#define RESULTS_MAX    20000            /* a search's results, at most */
#define ANSWER_MAX     1000             /* results in one answer when the client sets no MaxResults */
#define KEEP_DEF_S     10
#define KEEP_MAX_S     600
#define LIVE_EDGE_US   (15ull * 1000000) /* a stretch ending this near now, being recorded: not ended */

/* ---- the recordings ------------------------------------------------------------------- */

typedef struct {
    int         cam;                    /* 1-based */
    char        name[64];
    uint64_t    from, to;               /* the main stream's video, oldest and newest; 0: none */
    uint64_t    sfrom, sto;             /* the sub-stream's */
    vg_acodec_t acodec;                 /* its recorded sound */
    int         recording;              /* being recorded now */
    int         fps;
} recn_t;

static int store_ok(rec_store_status_t *st)
{
    rec_store_status(st);
    return st->state == RP_READY || st->state == RP_READONLY || st->state == RP_OFFLINE;
}

/* The recordings: every camera set up, and every camera with video in the
 * store (a camera removed since). With `sound`, whether each has its
 * sound recorded (one small read each). Returns how many. */
static int recordings(const req_t *q, recn_t *out, int sound)
{
    rec_store_status_t *st = malloc(sizeof *st);
    if (!st) return 0;
    int ok = store_ok(st), n = 0;
    rec_pool_t *pool = ok ? rec_store_pool() : NULL;
    for (int i = 0; i < REC_CAMS && i < CHANNEL_MAX; ++i) {
        int set_up = i < q->cfg->n_cameras && q->cfg->cameras[i].addr.protocol[0];
        int has = ok && (st->cam[i].newest_us || st->sub[i].newest_us);
        if (!set_up && !has) continue;
        recn_t *r = &out[n++];
        memset(r, 0, sizeof *r);
        r->cam = i + 1;
        if (set_up && q->cfg->cameras[i].name[0]) snprintf(r->name, sizeof r->name, "%s", q->cfg->cameras[i].name);
        else snprintf(r->name, sizeof r->name, "CAM%d", i + 1);
        if (ok && st->cam[i].newest_us) {
            r->from = st->cam[i].oldest_us;
            r->to = st->cam[i].newest_us;
        }
        if (ok && st->sub[i].newest_us) {
            r->sfrom = st->sub[i].oldest_us;
            r->sto = st->sub[i].newest_us;
        }
        rec_stream_status_t ss;
        rec_store_stream(i, 0, &ss);
        r->recording = ss.writing || ss.open;
        channel_status_t cs;
        channels_status(i, &cs);
        r->fps = cs.streams[0].fps ? (int)cs.streams[0].fps : 25;
        rr_format_t f;
        if (sound && pool && r->to && rr_probe(pool, r->cam, 0, r->to, -1, &f, NULL) == 0) r->acodec = f.ai.codec;
    }
    free(st);
    return n;
}

static int token_cam(const char *tok)
{
    char *end;
    if (strncmp(tok, "rec", 3) != 0) return 0;
    long c = strtol(tok + 3, &end, 10);
    return end != tok + 3 && !*end && c >= 1 && c <= REC_CAMS ? (int)c : 0;
}

static const recn_t *by_token(const recn_t *rs, int n, const char *tok)
{
    int cam = token_cam(tok);
    for (int i = 0; i < n; ++i)
        if (rs[i].cam == cam) return &rs[i];
    return NULL;
}

static int no_recording(req_t *q) { return bad_arg(q, "ter:NoRecording", "No such recording"); }

/* xs:dateTime, UTC with milliseconds */
static void put_time(buf_t *b, uint64_t us)
{
    time_t t = (time_t)(us / 1000000);
    struct tm tm;
    gmtime_r(&t, &tm);
    bput(b, "%04d-%02d-%02dT%02d:%02d:%02d.%03uZ", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour,
         tm.tm_min, tm.tm_sec, (unsigned)(us % 1000000 / 1000));
}

static uint64_t now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

/* xs:dateTime (no zone: UTC) to microseconds: 0, or -1. */
static int xs_time(const char *s, uint64_t *us)
{
    time_t t;
    if (!s[0] || onvif_time_parse(s, &t) < 0 || t < 0) return -1;
    uint64_t frac = 0;
    const char *tt = strchr(s, 'T'), *dot = tt ? strchr(tt, '.') : NULL;
    if (dot) {
        uint64_t scale = 100000;
        for (const char *p = dot + 1; *p >= '0' && *p <= '9'; ++p, scale /= 10) frac += (uint64_t)(*p - '0') * scale;
    }
    *us = (uint64_t)t * 1000000u + frac;
    return 0;
}

static void put_uri(buf_t *b, const req_t *q, const char *path, int cam)
{
    bput(b, "rtsp://");
    besc(b, q->hostname);
    bput(b, ":%d/%sch%d/main", q->cfg->rtsp_server.port, path, cam);
}

/* tt:RecordingSourceInformation: the camera (its live stream's address
 * on this recorder: the camera's own carries its password). */
static void put_source(buf_t *b, const req_t *q, const recn_t *r, const char *el)
{
    bput(b, "<%s><tt:SourceId>", el);
    put_uri(b, q, "", r->cam);
    bput(b, "</tt:SourceId><tt:Name>");
    besc(b, r->name);
    bput(b, "</tt:Name><tt:Location></tt:Location><tt:Description>CAM%d</tt:Description><tt:Address>", r->cam);
    put_uri(b, q, "", r->cam);
    bput(b, "</tt:Address></%s>", el);
}

static const char *acodec_name(vg_acodec_t c)
{
    return c == VG_AUDIO_AAC ? "AAC" : c == VG_AUDIO_OPUS ? "OPUS" : "G711";
}

/* Its tracks (only those with recorded data, as the search spec has it;
 * GetRecordings lists the main stream's even before it has some). */
static void put_tracks_info(buf_t *b, const recn_t *r)
{
    if (r->to) {
        bput(b, "<tt:Track><tt:TrackToken>VIDEO001</tt:TrackToken><tt:TrackType>Video</tt:TrackType>"
                "<tt:Description>Main stream</tt:Description><tt:DataFrom>");
        put_time(b, r->from);
        bput(b, "</tt:DataFrom><tt:DataTo>");
        put_time(b, r->to);
        bput(b, "</tt:DataTo></tt:Track>");
    }
    if (r->to && r->acodec != VG_AUDIO_NONE) {
        bput(b, "<tt:Track><tt:TrackToken>AUDIO001</tt:TrackToken><tt:TrackType>Audio</tt:TrackType>"
                "<tt:Description>Sound</tt:Description><tt:DataFrom>");
        put_time(b, r->from);
        bput(b, "</tt:DataFrom><tt:DataTo>");
        put_time(b, r->to);
        bput(b, "</tt:DataTo></tt:Track>");
    }
    if (r->sto) {
        bput(b, "<tt:Track><tt:TrackToken>VIDEO002</tt:TrackToken><tt:TrackType>Video</tt:TrackType>"
                "<tt:Description>Sub-stream</tt:Description><tt:DataFrom>");
        put_time(b, r->sfrom);
        bput(b, "</tt:DataFrom><tt:DataTo>");
        put_time(b, r->sto);
        bput(b, "</tt:DataTo></tt:Track>");
    }
}

static void put_information(buf_t *b, const req_t *q, const recn_t *r, const char *el)
{
    bput(b, "<%s><tt:RecordingToken>rec%d</tt:RecordingToken>", el, r->cam);
    put_source(b, q, r, "tt:Source");
    if (r->to || r->sto) {
        uint64_t e = r->to && (!r->sto || r->from < r->sfrom) ? r->from : r->sfrom;
        uint64_t l = r->to > r->sto ? r->to : r->sto;
        bput(b, "<tt:EarliestRecording>");
        put_time(b, e);
        bput(b, "</tt:EarliestRecording><tt:LatestRecording>");
        put_time(b, l);
        bput(b, "</tt:LatestRecording>");
    }
    bput(b, "<tt:Content>");
    besc(b, r->name);
    bput(b, "</tt:Content>");
    put_tracks_info(b, r);
    bput(b, "<tt:RecordingStatus>%s</tt:RecordingStatus></%s>",
         r->recording ? "Recording" : r->to || r->sto ? "Stopped" : "Initiated", el);
}

/* ---- search sessions ----------------------------------------------------------------- */

enum { EV_REC = 0x100, EV_TRACK = 0x101 };

typedef struct {
    uint64_t t;
    uint16_t type;                      /* REC_EV_*, or EV_REC / EV_TRACK */
    uint8_t  cam, value, start_state;
    uint8_t  track;                     /* EV_TRACK: 0 VIDEO001, 1 VIDEO002 */
    uint32_t seq;                       /* the event's in the log (a plate's text) */
} sev_t;

typedef struct {
    int       used, events;
    char      token[24];
    long      keep, expires;
    int       cams[REC_CAMS], ncams, pos;
    sev_t    *ev;
    int       nev;
    uint64_t  end_point;
} search_t;

static pthread_mutex_t g_smu = PTHREAD_MUTEX_INITIALIZER;
static search_t        g_s[SEARCHES];
static unsigned        g_serial;

static long mono_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long)ts.tv_sec;
}

static void s_free(search_t *s)
{
    free(s->ev);
    memset(s, 0, sizeof *s);
}

/* Sessions whose keep-alive ran out (locked). */
static void s_sweep(void)
{
    long now = mono_s();
    for (int i = 0; i < SEARCHES; ++i)
        if (g_s[i].used && g_s[i].expires < now) s_free(&g_s[i]);
}

/* A new session (locked), or NULL: as many as there may be. */
static search_t *s_new(long keep)
{
    s_sweep();
    for (int i = 0; i < SEARCHES; ++i) {
        if (g_s[i].used) continue;
        search_t *s = &g_s[i];
        memset(s, 0, sizeof *s);
        s->used = 1;
        snprintf(s->token, sizeof s->token, "search%u", ++g_serial);
        s->keep = keep;
        s->expires = mono_s() + keep;
        return s;
    }
    return NULL;
}

static search_t *s_find(const char *tok)
{
    s_sweep();
    for (int i = 0; i < SEARCHES; ++i)
        if (g_s[i].used && !strcmp(g_s[i].token, tok)) {
            g_s[i].expires = mono_s() + g_s[i].keep;
            return &g_s[i];
        }
    return NULL;
}

static int invalid_token(req_t *q) { return bad_arg(q, "ter:InvalidToken", "No such search (ended, or timed out)"); }
static int no_room(req_t *q)
{
    return fault(q, 500, "s:Receiver", "ter:Action", "ter:ResourceProblem", "Too many searches at once");
}

static long keep_alive(const req_t *q)
{
    char v[32] = "";
    if (arg(q, "KeepAliveTime", v, sizeof v) < 0 && arg(q, "KeepAliveTimeout", v, sizeof v) < 0) return KEEP_DEF_S;
    long s = onvif_duration(v, KEEP_DEF_S);
    return s < KEEP_DEF_S ? KEEP_DEF_S : s > KEEP_MAX_S ? KEEP_MAX_S : s;
}

static int int_arg(const req_t *q, const char *name, int def)
{
    char v[16];
    if (arg(q, name, v, sizeof v) < 0 || !v[0]) return def;
    long n = strtol(v, NULL, 10);
    return n < 0 ? def : n > RESULTS_MAX ? RESULTS_MAX : (int)n;
}

/* The scope's recordings (tt:SearchScope): the tokens of IncludedRecordings
 * and of IncludedSources (a video source "vs<N>", or a recording's own),
 * every recording when it names none. Marks in `want` (by camera);
 * -1 with a fault for a token that is no recording. */
static int scope(req_t *q, const recn_t *rs, int n, int want[REC_CAMS + 1])
{
    const char *x = q->xml + q->soap.arg0;
    size_t len = q->soap.arg1 - q->soap.arg0, sc0, sc1;
    memset(want, 0, sizeof(int) * (REC_CAMS + 1));
    int named = 0;
    if (disc_xml_elem(x, len, "Scope", 0, NULL, &sc0, &sc1, NULL) == 0) {
        const char *s = x + sc0;
        size_t sl = sc1 - sc0, from = 0;
        char v[64];
        while (disc_xml_text(s, sl, "IncludedRecordings", v, sizeof v, &from) == 0) {
            const recn_t *r = by_token(rs, n, v);
            if (!r) return bad_arg(q, "ter:InvalidToken", "No such recording");
            want[r->cam] = 1;
            named = 1;
        }
        size_t at = 0, c0, c1, after;
        while (disc_xml_elem(s, sl, "IncludedSources", at, NULL, &c0, &c1, &after) == 0) {
            if (disc_xml_text(s + c0, c1 - c0, "Token", v, sizeof v, NULL) == 0) {
                int cam = 0;
                char *end;
                if (!strncmp(v, "vs", 2)) cam = (int)strtol(v + 2, &end, 10);
                else cam = token_cam(v);
                const recn_t *r = NULL;
                for (int i = 0; i < n && cam; ++i)
                    if (rs[i].cam == cam) r = &rs[i];
                if (!r) return bad_arg(q, "ter:InvalidSource", "No such source");
                want[r->cam] = 1;
                named = 1;
            }
            at = after;
        }
    }
    if (!named)
        for (int i = 0; i < n; ++i) want[rs[i].cam] = 1;
    return 0;
}

/* ---- Recording Search: tse ---------------------------------------------------------------- */

void onvif_rec_search_caps(buf_t *b)
{
    bput(b, "<tse:Capabilities MetadataSearch=\"false\" GeneralStartEvents=\"false\"/>");
}

int srch_caps(req_t *q, buf_t *b)
{
    (void)q;
    bput(b, "<tse:GetServiceCapabilitiesResponse>");
    onvif_rec_search_caps(b);
    bput(b, "</tse:GetServiceCapabilitiesResponse>");
    return 0;
}

static recn_t *load(req_t *q, int *n, int sound)
{
    recn_t *rs = calloc(REC_CAMS, sizeof *rs);
    if (!rs) {
        fault(q, 500, "s:Receiver", "ter:Action", NULL, "out of memory");
        return NULL;
    }
    *n = recordings(q, rs, sound);
    return rs;
}

int srch_summary(req_t *q, buf_t *b)
{
    int n;
    recn_t *rs = load(q, &n, 0);
    if (!rs) return -1;
    uint64_t from = 0, until = 0;
    for (int i = 0; i < n; ++i) {
        const recn_t *r = &rs[i];
        if (r->to && (!from || r->from < from)) from = r->from;
        if (r->sto && (!from || r->sfrom < from)) from = r->sfrom;
        if (r->to > until) until = r->to;
        if (r->sto > until) until = r->sto;
    }
    if (!from) from = until = now_us();
    bput(b, "<tse:GetRecordingSummaryResponse><tse:Summary><tt:DataFrom>");
    put_time(b, from);
    bput(b, "</tt:DataFrom><tt:DataUntil>");
    put_time(b, until);
    bput(b, "</tt:DataUntil><tt:NumberRecordings>%d</tt:NumberRecordings></tse:Summary>"
            "</tse:GetRecordingSummaryResponse>", n);
    free(rs);
    return 0;
}

int srch_info(req_t *q, buf_t *b)
{
    char tok[64] = "";
    arg(q, "RecordingToken", tok, sizeof tok);
    int n;
    recn_t *rs = load(q, &n, 1);
    if (!rs) return -1;
    const recn_t *r = by_token(rs, n, tok);
    if (r) {
        bput(b, "<tse:GetRecordingInformationResponse>");
        put_information(b, q, r, "tse:RecordingInformation");
        bput(b, "</tse:GetRecordingInformationResponse>");
    }
    free(rs);
    return r ? 0 : bad_arg(q, "ter:InvalidToken", "No such recording");
}

int srch_media(req_t *q, buf_t *b)
{
    char when[48] = "";
    uint64_t at;
    arg(q, "Time", when, sizeof when);
    if (xs_time(when, &at) < 0) return bad_arg(q, "ter:InvalidArgVal", "Time: not a time");
    int n;
    recn_t *rs = load(q, &n, 0);
    if (!rs) return -1;
    int want[REC_CAMS + 1] = { 0 }, named = 0;
    const char *x = q->xml + q->soap.arg0;
    size_t len = q->soap.arg1 - q->soap.arg0, from = 0;
    char v[64];
    while (disc_xml_text(x, len, "RecordingTokens", v, sizeof v, &from) == 0) {
        const recn_t *r = by_token(rs, n, v);
        if (!r) {
            free(rs);
            return bad_arg(q, "ter:InvalidToken", "No such recording");
        }
        want[r->cam] = named = 1;
    }
    rec_store_status_t *st = malloc(sizeof *st);
    rec_pool_t *pool = st && store_ok(st) ? rec_store_pool() : NULL;
    free(st);
    bput(b, "<tse:GetMediaAttributesResponse>");
    for (int i = 0; i < n && pool; ++i) {
        const recn_t *r = &rs[i];
        if (named && !want[r->cam]) continue;
        /* recorded at that time: one MediaAttributes, else none */
        rec_span_t *sp = NULL, *ss = NULL;
        int vn = rec_q_spans(pool, r->cam, 0, at, at + 1, &sp), sn = rec_q_spans(pool, r->cam, 1, at, at + 1, &ss);
        free(sp);
        free(ss);
        rr_format_t f, fs;
        int main_ok = vn > 0 && rr_probe(pool, r->cam, 0, at, 1, &f, NULL) == 0;
        int sub_ok = sn > 0 && rr_probe(pool, r->cam, 1, at, 1, &fs, NULL) == 0;
        if (!main_ok && !sub_ok) continue;
        bput(b, "<tse:MediaAttributes><tt:RecordingToken>rec%d</tt:RecordingToken>", r->cam);
        if (main_ok) {
            bput(b, "<tt:TrackAttributes><tt:TrackInformation><tt:TrackToken>VIDEO001</tt:TrackToken>"
                    "<tt:TrackType>Video</tt:TrackType><tt:Description>Main stream</tt:Description><tt:DataFrom>");
            put_time(b, r->from);
            bput(b, "</tt:DataFrom><tt:DataTo>");
            put_time(b, r->to);
            bput(b, "</tt:DataTo></tt:TrackInformation><tt:VideoAttributes><tt:Width>%u</tt:Width>"
                    "<tt:Height>%u</tt:Height><tt:Encoding>%s</tt:Encoding><tt:Framerate>%d</tt:Framerate>"
                    "</tt:VideoAttributes></tt:TrackAttributes>",
                 f.si.width, f.si.height, f.codec == VG_CODEC_H265 ? "H265" : "H264", r->fps);
            if (f.ai.codec != VG_AUDIO_NONE) {
                bput(b, "<tt:TrackAttributes><tt:TrackInformation><tt:TrackToken>AUDIO001</tt:TrackToken>"
                        "<tt:TrackType>Audio</tt:TrackType><tt:Description>Sound</tt:Description><tt:DataFrom>");
                put_time(b, r->from);
                bput(b, "</tt:DataFrom><tt:DataTo>");
                put_time(b, r->to);
                bput(b, "</tt:DataTo></tt:TrackInformation><tt:AudioAttributes><tt:Encoding>%s</tt:Encoding>"
                        "<tt:Samplerate>%u</tt:Samplerate></tt:AudioAttributes></tt:TrackAttributes>",
                     acodec_name(f.ai.codec), f.ai.rate);
            }
        }
        if (sub_ok) {
            bput(b, "<tt:TrackAttributes><tt:TrackInformation><tt:TrackToken>VIDEO002</tt:TrackToken>"
                    "<tt:TrackType>Video</tt:TrackType><tt:Description>Sub-stream</tt:Description><tt:DataFrom>");
            put_time(b, r->sfrom);
            bput(b, "</tt:DataFrom><tt:DataTo>");
            put_time(b, r->sto);
            bput(b, "</tt:DataTo></tt:TrackInformation><tt:VideoAttributes><tt:Width>%u</tt:Width>"
                    "<tt:Height>%u</tt:Height><tt:Encoding>%s</tt:Encoding><tt:Framerate>%d</tt:Framerate>"
                    "</tt:VideoAttributes></tt:TrackAttributes>",
                 fs.si.width, fs.si.height, fs.codec == VG_CODEC_H265 ? "H265" : "H264", r->fps);
        }
        /* the attributes hold at that moment (no blocking search for how long) */
        bput(b, "<tt:From>");
        put_time(b, at);
        bput(b, "</tt:From><tt:Until>");
        put_time(b, at);
        bput(b, "</tt:Until></tse:MediaAttributes>");
    }
    bput(b, "</tse:GetMediaAttributesResponse>");
    free(rs);
    return 0;
}

int srch_find_recordings(req_t *q, buf_t *b)
{
    int n;
    recn_t *rs = load(q, &n, 0);
    if (!rs) return -1;
    int want[REC_CAMS + 1];
    if (scope(q, rs, n, want) < 0) {
        free(rs);
        return -1;
    }
    int max = int_arg(q, "MaxMatches", RESULTS_MAX);
    pthread_mutex_lock(&g_smu);
    search_t *s = s_new(keep_alive(q));
    if (s) {
        for (int i = 0; i < n && s->ncams < max; ++i)
            if (want[rs[i].cam]) s->cams[s->ncams++] = rs[i].cam;
        s->end_point = now_us();
        bput(b, "<tse:FindRecordingsResponse><tse:SearchToken>%s</tse:SearchToken></tse:FindRecordingsResponse>",
             s->token);
    }
    pthread_mutex_unlock(&g_smu);
    free(rs);
    return s ? 0 : no_room(q);
}

int srch_recording_results(req_t *q, buf_t *b)
{
    char tok[32] = "";
    arg(q, "SearchToken", tok, sizeof tok);
    int max = int_arg(q, "MaxResults", ANSWER_MAX);
    int n;
    recn_t *rs = load(q, &n, 1);
    if (!rs) return -1;
    pthread_mutex_lock(&g_smu);
    search_t *s = s_find(tok);
    if (s && s->events) s = NULL;
    if (s) {
        int k = s->ncams - s->pos < max ? s->ncams - s->pos : max;
        int done = s->pos + k >= s->ncams;
        bput(b, "<tse:GetRecordingSearchResultsResponse><tse:ResultList><tt:SearchState>%s</tt:SearchState>",
             done ? "Completed" : "Searching");
        for (int i = 0; i < k; ++i) {
            const recn_t *r = NULL;
            for (int j = 0; j < n; ++j)
                if (rs[j].cam == s->cams[s->pos + i]) r = &rs[j];
            if (r) put_information(b, q, r, "tt:RecordingInformation");
        }
        s->pos += k;
        bput(b, "</tse:ResultList></tse:GetRecordingSearchResultsResponse>");
        /* all handed out: the session is over (5.2.3) */
        if (done) s_free(s);
    }
    pthread_mutex_unlock(&g_smu);
    free(rs);
    return s ? 0 : invalid_token(q);
}

/* The topics of the events in a recording, without "tns1:". */
static const char *ev_topic(int type)
{
    switch (type) {
    case EV_REC: return "RecordingHistory/Recording/State";
    case EV_TRACK: return "RecordingHistory/Track/State";
    case REC_EV_MOTION: return "VideoSource/MotionAlarm";
    case REC_EV_LINE: return "RuleEngine/LineDetector/Crossed";
    case REC_EV_INTRUSION: return "RuleEngine/FieldDetector/ObjectsInside";
    case REC_EV_VIDEO_LOSS: return "VideoSource/SignalLoss";
    case REC_EV_TAMPER: return "VideoSource/GlobalSceneChange/ImagingService";
    case REC_EV_ALARM_IN: return "Device/Trigger/DigitalInput";
    case REC_EV_PLATE: return "RuleEngine/LicensePlateRecognition/Plate";
    case REC_EV_HUMAN: case REC_EV_FACE: case REC_EV_VEHICLE: case REC_EV_ANIMAL: case REC_EV_LOITER: case REC_EV_OTHER:
        return "RuleEngine/ObjectDetection/Object";
    default: return NULL;
    }
}

static int ev_add(search_t *s, int *cap, const sev_t *e)
{
    if (s->nev >= RESULTS_MAX) return -1;
    if (s->nev == *cap) {
        int c = *cap ? *cap * 2 : 64;
        sev_t *ev = realloc(s->ev, (size_t)c * sizeof *ev);
        if (!ev) return -1;
        s->ev = ev;
        *cap = c;
    }
    s->ev[s->nev++] = *e;
    return 0;
}

static int cmp_fwd(const void *a, const void *b)
{
    const sev_t *x = a, *y = b;
    return x->t < y->t ? -1 : x->t > y->t ? 1 : (int)y->start_state - (int)x->start_state;
}
static int cmp_back(const void *a, const void *b) { return -cmp_fwd(a, b); }

/* The search's events (unlocked): each recording in `want` with its
 * recorded stretches as RecordingHistory states, and its camera's
 * events from the store's log, between lo and hi, matching `expr`. */
static void find_events(search_t *s, const recn_t *rs, int n, const int *want, uint64_t lo, uint64_t hi,
                        uint64_t start, int start_state, const char *expr)
{
    rec_store_status_t *st = malloc(sizeof *st);
    rec_pool_t *pool = st && store_ok(st) ? rec_store_pool() : NULL;
    free(st);
    if (!pool) return;
    int cap = 0;
    uint64_t now = now_us();
    int want_track = onvif_topic_match(expr, ev_topic(EV_TRACK)), want_rec = onvif_topic_match(expr, ev_topic(EV_REC));
    for (int i = 0; i < n; ++i) {
        const recn_t *r = &rs[i];
        if (!want[r->cam]) continue;
        for (int stream = 0; stream < 2 && (want_track || want_rec); ++stream) {
            rec_span_t *sp = NULL;
            int k = rec_q_spans(pool, r->cam, stream, lo, hi, &sp);
            int at_start = 0;
            for (int j = 0; j < k; ++j) {
                if (sp[j].from_us <= start && start < sp[j].to_us) at_start = 1;
                /* a stretch cut by the range began before it, or ends after it */
                if (sp[j].from_us > lo) {
                    sev_t e = { .t = sp[j].from_us, .type = EV_TRACK, .cam = (uint8_t)r->cam, .value = 1,
                                .track = (uint8_t)stream };
                    if (want_track) ev_add(s, &cap, &e);
                    e.type = EV_REC;
                    if (want_rec && !stream) ev_add(s, &cap, &e);
                }
                int live = r->recording && j == k - 1 && sp[j].to_us + LIVE_EDGE_US > now;
                if (sp[j].to_us < hi && !live) {
                    sev_t e = { .t = sp[j].to_us, .type = EV_TRACK, .cam = (uint8_t)r->cam, .value = 0,
                                .track = (uint8_t)stream };
                    if (want_track) ev_add(s, &cap, &e);
                    e.type = EV_REC;
                    if (want_rec && !stream) ev_add(s, &cap, &e);
                }
            }
            free(sp);
            if (start_state && (k > 0 || !stream)) {
                /* the state at the start point, as it was (5.2.2) */
                sev_t e = { .t = start, .type = EV_TRACK, .cam = (uint8_t)r->cam, .value = (uint8_t)at_start,
                            .start_state = 1, .track = (uint8_t)stream };
                if (want_track) ev_add(s, &cap, &e);
                e.type = EV_REC;
                if (want_rec && !stream) ev_add(s, &cap, &e);
            }
        }
        rec_event_t *ev = NULL;
        int k = rec_q_events(pool, r->cam, 0, lo, hi, 0, RESULTS_MAX, &ev);
        for (int j = 0; j < k; ++j) {
            const char *t = ev_topic(ev[j].type);
            if (!t || !onvif_topic_match(expr, t)) continue;
            sev_t e = { .t = ev[j].time_us, .type = ev[j].type, .cam = (uint8_t)r->cam, .value = 1, .seq = ev[j].seq };
            ev_add(s, &cap, &e);
            /* a state that lasted: its end too (a plate is a moment) */
            uint64_t end = ev[j].time_us + (uint64_t)ev[j].dur_ms * 1000;
            if (ev[j].dur_ms && ev[j].type != REC_EV_PLATE && ev[j].type != REC_EV_LINE && end < hi) {
                e.t = end;
                e.value = 0;
                ev_add(s, &cap, &e);
            }
        }
        free(ev);
    }
}

int srch_find_events(req_t *q, buf_t *b)
{
    char sp[48] = "", ep[48] = "", st[16] = "", expr[512] = "";
    uint64_t start, end = 0;
    arg(q, "StartPoint", sp, sizeof sp);
    if (xs_time(sp, &start) < 0) return bad_arg(q, "ter:InvalidArgVal", "StartPoint: not a time");
    if (arg(q, "EndPoint", ep, sizeof ep) == 0 && ep[0] && xs_time(ep, &end) < 0)
        return bad_arg(q, "ter:InvalidArgVal", "EndPoint: not a time");
    arg(q, "IncludeStartState", st, sizeof st);
    arg(q, "TopicExpression", expr, sizeof expr);
    int start_state = !strcmp(st, "true") || !strcmp(st, "1");
    int back = end && end < start;
    uint64_t lo = back ? end : start, hi = back ? start : end ? end : UINT64_MAX;
    int max = int_arg(q, "MaxMatches", RESULTS_MAX);
    int n;
    recn_t *rs = load(q, &n, 0);
    if (!rs) return -1;
    int want[REC_CAMS + 1];
    if (scope(q, rs, n, want) < 0) {
        free(rs);
        return -1;
    }
    search_t tmp;
    memset(&tmp, 0, sizeof tmp);
    find_events(&tmp, rs, n, want, lo, hi, start, start_state, expr);
    free(rs);
    if (tmp.nev) qsort(tmp.ev, (size_t)tmp.nev, sizeof *tmp.ev, back ? cmp_back : cmp_fwd);
    if (tmp.nev > max) tmp.nev = max;
    pthread_mutex_lock(&g_smu);
    search_t *s = s_new(keep_alive(q));
    if (s) {
        s->events = 1;
        s->ev = tmp.ev;
        s->nev = tmp.nev;
        s->end_point = end ? end : now_us();
        bput(b, "<tse:FindEventsResponse><tse:SearchToken>%s</tse:SearchToken></tse:FindEventsResponse>", s->token);
    } else {
        free(tmp.ev);
    }
    pthread_mutex_unlock(&g_smu);
    return s ? 0 : no_room(q);
}

static void put_item(buf_t *b, const char *name, const char *value)
{
    bput(b, "<tt:SimpleItem Name=\"%s\" Value=\"", name);
    besc(b, value);
    bput(b, "\"/>");
}

/* One FindEventResult: its recording, track, time and the notification
 * (a plate's text from the store's plates log, through `pool`). */
static void put_event(buf_t *b, const sev_t *e, rec_pool_t *pool)
{
    static const char *const cls[REC_EV_TYPES] = {
        [REC_EV_HUMAN] = "Human", [REC_EV_FACE] = "Face", [REC_EV_VEHICLE] = "Vehicle",
        [REC_EV_ANIMAL] = "Animal", [REC_EV_LOITER] = "Loitering", [REC_EV_OTHER] = "Other",
    };
    char rec[16], src[16];
    snprintf(rec, sizeof rec, "rec%u", e->cam);
    const char *track = e->type == EV_TRACK && e->track ? "VIDEO002" : "VIDEO001";
    const char *val = e->value ? "true" : "false";
    bput(b, "<tt:Result><tt:RecordingToken>%s</tt:RecordingToken><tt:TrackToken>%s</tt:TrackToken><tt:Time>", rec,
         track);
    put_time(b, e->t);
    bput(b, "</tt:Time><tt:Event><wsnt:Topic Dialect=\"http://www.onvif.org/ver10/tev/topicExpression/ConcreteSet\">"
            "tns1:%s</wsnt:Topic><wsnt:Message><tt:Message UtcTime=\"", ev_topic(e->type));
    put_time(b, e->t);
    bput(b, "\" PropertyOperation=\"%s\"><tt:Source>", e->start_state ? "Initialized" : "Changed");
    switch (e->type) {
    case EV_REC:
        put_item(b, "RecordingToken", rec);
        bput(b, "</tt:Source><tt:Data>");
        put_item(b, "IsRecording", val);
        break;
    case EV_TRACK:
        put_item(b, "RecordingToken", rec);
        put_item(b, "Track", track);
        bput(b, "</tt:Source><tt:Data>");
        put_item(b, "IsDataPresent", val);
        break;
    case REC_EV_ALARM_IN:
        snprintf(src, sizeof src, "%u", e->cam);
        put_item(b, "InputToken", src);
        bput(b, "</tt:Source><tt:Data>");
        put_item(b, "LogicalState", val);
        break;
    default:
        snprintf(src, sizeof src, e->type == REC_EV_MOTION || e->type == REC_EV_VIDEO_LOSS ||
                                  e->type == REC_EV_TAMPER ? "vs%u" : "src%u", e->cam);
        put_item(b, e->type == REC_EV_MOTION || e->type == REC_EV_VIDEO_LOSS || e->type == REC_EV_TAMPER
                        ? "Source" : "VideoSourceConfigurationToken", src);
        bput(b, "</tt:Source><tt:Data>");
        if (e->type == REC_EV_LINE) {
            put_item(b, "ObjectId", "0");
        } else if (e->type == REC_EV_INTRUSION) {
            put_item(b, "IsInside", val);
        } else if (e->type == REC_EV_PLATE) {
            rec_event_t re = { .time_us = e->t, .cam = e->cam, .type = REC_EV_PLATE, .seq = e->seq };
            rec_plate_t pl;
            put_item(b, "PlateNumber", pool && rec_q_plate_of(pool, &re, &pl) == 0 ? pl.text : "");
        } else if (e->type < REC_EV_TYPES && cls[e->type]) {
            put_item(b, "ClassTypes", cls[e->type]);
            put_item(b, "State", val);
        } else {
            put_item(b, "State", val);
        }
        break;
    }
    bput(b, "</tt:Data></tt:Message></wsnt:Message></tt:Event><tt:StartStateEvent>%s</tt:StartStateEvent></tt:Result>",
         e->start_state ? "true" : "false");
}

int srch_event_results(req_t *q, buf_t *b)
{
    char tok[32] = "";
    arg(q, "SearchToken", tok, sizeof tok);
    int max = int_arg(q, "MaxResults", ANSWER_MAX);
    rec_store_status_t *st = malloc(sizeof *st);
    rec_pool_t *pool = st && store_ok(st) ? rec_store_pool() : NULL;
    free(st);
    pthread_mutex_lock(&g_smu);
    search_t *s = s_find(tok);
    if (s && !s->events) s = NULL;
    if (s) {
        int k = s->nev - s->pos < max ? s->nev - s->pos : max;
        int done = s->pos + k >= s->nev;
        bput(b, "<tse:GetEventSearchResultsResponse><tse:ResultList><tt:SearchState>%s</tt:SearchState>",
             done ? "Completed" : "Searching");
        for (int i = 0; i < k; ++i) put_event(b, &s->ev[s->pos + i], pool);
        s->pos += k;
        bput(b, "</tse:ResultList></tse:GetEventSearchResultsResponse>");
        if (done) s_free(s);
    }
    pthread_mutex_unlock(&g_smu);
    return s ? 0 : invalid_token(q);
}

/* GetSearchState: deprecated (16.06), still asked by older clients. */
int srch_state(req_t *q, buf_t *b)
{
    char tok[32] = "";
    arg(q, "SearchToken", tok, sizeof tok);
    pthread_mutex_lock(&g_smu);
    search_t *s = s_find(tok);
    int searching = s && (s->events ? s->pos < s->nev : s->pos < s->ncams);
    if (s)
        bput(b, "<tse:GetSearchStateResponse><tse:State>%s</tse:State></tse:GetSearchStateResponse>",
             searching ? "Searching" : "Completed");
    pthread_mutex_unlock(&g_smu);
    return s ? 0 : invalid_token(q);
}

int srch_end(req_t *q, buf_t *b)
{
    char tok[32] = "";
    arg(q, "SearchToken", tok, sizeof tok);
    pthread_mutex_lock(&g_smu);
    search_t *s = s_find(tok);
    if (s) {
        /* the results were all made at the Find: the search had reached its end point */
        bput(b, "<tse:EndSearchResponse><tse:Endpoint>");
        put_time(b, s->end_point);
        bput(b, "</tse:Endpoint></tse:EndSearchResponse>");
        s_free(s);
    }
    pthread_mutex_unlock(&g_smu);
    return s ? 0 : invalid_token(q);
}

/* ---- Recording Control, read-only: trc ---------------------------------------------------- */

void onvif_rec_recording_caps(buf_t *b)
{
    bput(b, "<trc:Capabilities DynamicRecordings=\"false\" DynamicTracks=\"false\" Encoding=\"H264 H265 G711 AAC\" "
            "MaxRecordings=\"%d\" MaxRecordingJobs=\"0\" Options=\"false\" MetadataRecording=\"false\"/>",
         REC_CAMS < CHANNEL_MAX ? REC_CAMS : CHANNEL_MAX);
}

int rec_caps(req_t *q, buf_t *b)
{
    (void)q;
    bput(b, "<trc:GetServiceCapabilitiesResponse>");
    onvif_rec_recording_caps(b);
    bput(b, "</trc:GetServiceCapabilitiesResponse>");
    return 0;
}

static void put_configuration(buf_t *b, const req_t *q, const recn_t *r, const char *el)
{
    bput(b, "<%s>", el);
    put_source(b, q, r, "tt:Source");
    bput(b, "<tt:Content>");
    besc(b, r->name);
    /* kept as long as the disk has room for it (record.quota aside) */
    bput(b, "</tt:Content><tt:MaximumRetentionTime>PT0S</tt:MaximumRetentionTime></%s>", el);
}

static void put_track_cfg(buf_t *b, const char *el, const char *type, const char *desc)
{
    bput(b, "<%s><tt:TrackType>%s</tt:TrackType><tt:Description>%s</tt:Description></%s>", el, type, desc, el);
}

int rec_recordings(req_t *q, buf_t *b)
{
    int n;
    recn_t *rs = load(q, &n, 1);
    if (!rs) return -1;
    bput(b, "<trc:GetRecordingsResponse>");
    for (int i = 0; i < n; ++i) {
        const recn_t *r = &rs[i];
        bput(b, "<trc:RecordingItem><tt:RecordingToken>rec%d</tt:RecordingToken>", r->cam);
        put_configuration(b, q, r, "tt:Configuration");
        bput(b, "<tt:Tracks><tt:Track><tt:TrackToken>VIDEO001</tt:TrackToken>");
        put_track_cfg(b, "tt:Configuration", "Video", "Main stream");
        bput(b, "</tt:Track>");
        if (r->acodec != VG_AUDIO_NONE) {
            bput(b, "<tt:Track><tt:TrackToken>AUDIO001</tt:TrackToken>");
            put_track_cfg(b, "tt:Configuration", "Audio", "Sound");
            bput(b, "</tt:Track>");
        }
        if (r->sto) {
            bput(b, "<tt:Track><tt:TrackToken>VIDEO002</tt:TrackToken>");
            put_track_cfg(b, "tt:Configuration", "Video", "Sub-stream");
            bput(b, "</tt:Track>");
        }
        bput(b, "</tt:Tracks></trc:RecordingItem>");
    }
    bput(b, "</trc:GetRecordingsResponse>");
    free(rs);
    return 0;
}

int rec_configuration(req_t *q, buf_t *b)
{
    char tok[64] = "";
    arg(q, "RecordingToken", tok, sizeof tok);
    int n;
    recn_t *rs = load(q, &n, 0);
    if (!rs) return -1;
    const recn_t *r = by_token(rs, n, tok);
    if (r) {
        bput(b, "<trc:GetRecordingConfigurationResponse>");
        put_configuration(b, q, r, "trc:RecordingConfiguration");
        bput(b, "</trc:GetRecordingConfigurationResponse>");
    }
    free(rs);
    return r ? 0 : no_recording(q);
}

int rec_track_configuration(req_t *q, buf_t *b)
{
    char tok[64] = "", track[32] = "";
    arg(q, "RecordingToken", tok, sizeof tok);
    arg(q, "TrackToken", track, sizeof track);
    int n;
    recn_t *rs = load(q, &n, 1);
    if (!rs) return -1;
    const recn_t *r = by_token(rs, n, tok);
    int ok = r != NULL;
    if (r) {
        const char *type = NULL, *desc = NULL;
        if (!strcmp(track, "VIDEO001")) type = "Video", desc = "Main stream";
        else if (!strcmp(track, "AUDIO001") && r->acodec != VG_AUDIO_NONE) type = "Audio", desc = "Sound";
        else if (!strcmp(track, "VIDEO002") && r->sto) type = "Video", desc = "Sub-stream";
        if (type) {
            bput(b, "<trc:GetTrackConfigurationResponse>");
            put_track_cfg(b, "trc:TrackConfiguration", type, desc);
            bput(b, "</trc:GetTrackConfigurationResponse>");
        } else {
            ok = -1;
        }
    }
    free(rs);
    return ok > 0 ? 0 : ok < 0 ? bad_arg(q, "ter:NoTrack", "No such track") : no_recording(q);
}

/* Recording is vigil's schedule (record.schedule), not an ONVIF job. */
int rec_jobs(req_t *q, buf_t *b)
{
    (void)q;
    bput(b, "<trc:GetRecordingJobsResponse></trc:GetRecordingJobsResponse>");
    return 0;
}

/* ---- Replay Control: trp ------------------------------------------------------------------- */

void onvif_rec_replay_caps(buf_t *b)
{
    bput(b, "<trp:Capabilities ReversePlayback=\"true\" SessionTimeoutRange=\"60 60\" RTP_RTSP_TCP=\"true\"/>");
}

int rpl_caps(req_t *q, buf_t *b)
{
    (void)q;
    bput(b, "<trp:GetServiceCapabilitiesResponse>");
    onvif_rec_replay_caps(b);
    bput(b, "</trp:GetServiceCapabilitiesResponse>");
    return 0;
}

int rpl_uri(req_t *q, buf_t *b)
{
    char tok[64] = "", stream[32] = "";
    arg(q, "RecordingToken", tok, sizeof tok);
    arg(q, "Stream", stream, sizeof stream);
    if (!strcmp(stream, "RTP-Multicast"))
        return bad_arg(q, "ter:InvalidStreamSetup", "Only unicast streams (RTSP over UDP or TCP)");
    if (!q->cfg->rtsp_server.enabled)
        return fault(q, 500, "s:Receiver", "ter:ActionNotSupported", NULL,
                     "The RTSP server is off (rtsp_server.enabled)");
    int n;
    recn_t *rs = load(q, &n, 0);
    if (!rs) return -1;
    const recn_t *r = by_token(rs, n, tok);
    if (r) {
        bput(b, "<trp:GetReplayUriResponse><trp:Uri>");
        put_uri(b, q, "playback/", r->cam);
        bput(b, "</trp:Uri></trp:GetReplayUriResponse>");
    }
    free(rs);
    return r ? 0 : no_recording(q);
}

int rpl_config(req_t *q, buf_t *b)
{
    (void)q;
    bput(b, "<trp:GetReplayConfigurationResponse><trp:Configuration><tt:SessionTimeout>PT60S</tt:SessionTimeout>"
            "</trp:Configuration></trp:GetReplayConfigurationResponse>");
    return 0;
}

/* The session timeout is the RTSP server's (60 s, said in each Session
 * header): nothing else to set. */
int rpl_set_config(req_t *q, buf_t *b)
{
    (void)q;
    bput(b, "<trp:SetReplayConfigurationResponse></trp:SetReplayConfigurationResponse>");
    return 0;
}

/* ---- GetCapabilities' extension ---------------------------------------------------------- */

void onvif_rec_capabilities(buf_t *b, const req_t *q)
{
    bput(b, "<tt:Extension><tt:Recording><tt:XAddr>");
    put_xaddr(b, q, "recording_service");
    bput(b, "</tt:XAddr><tt:ReceiverSource>false</tt:ReceiverSource><tt:MediaProfileSource>false"
            "</tt:MediaProfileSource><tt:DynamicRecordings>false</tt:DynamicRecordings><tt:DynamicTracks>false"
            "</tt:DynamicTracks><tt:MaxStringLength>64</tt:MaxStringLength></tt:Recording><tt:Search><tt:XAddr>");
    put_xaddr(b, q, "search_service");
    bput(b, "</tt:XAddr><tt:MetadataSearch>false</tt:MetadataSearch></tt:Search><tt:Replay><tt:XAddr>");
    put_xaddr(b, q, "replay_service");
    bput(b, "</tt:XAddr></tt:Replay></tt:Extension>");
}
