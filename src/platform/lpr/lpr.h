/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

/* Licence plate reading, the arithmetic any NPU backend shares. Three
 * networks run on the NPU and everything between them runs here:
 *
 *   ROI picture (NV12) --half--> spotter --decode, NMS--> plate quads
 *   quad --crop, BT.709->601--> 130x70 YUV --> STN --tanh, TPS--> grid
 *   crop --grid_sample--> 128x64 YUV --> backbone --> feat, proj
 *   feat, proj --attention decoder--> text
 *
 * The models and their contract: docs/detection.md ("Licence plates");
 * they are built from the same checkpoints as the reference pipeline, whose
 * numbers each step here reproduces. Nothing in this file touches an SDK, so
 * all of it is host-tested (tests/test_lpr.c). */

#include "lpr_compat.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define LPR_SPOT_W 416
#define LPR_SPOT_H 256
#define LPR_ROI_W  (2 * LPR_SPOT_W) /* the port's picture of a vehicle */
#define LPR_ROI_H  (2 * LPR_SPOT_H)
#define LPR_CROP_W 130 /* the STN's input */
#define LPR_CROP_H 70
#define LPR_RECT_W 128 /* the backbone's input */
#define LPR_RECT_H 64
#define LPR_K      20  /* TPS control points */
/* The encoder's time steps: streams of LPR_STREAM over the rectified plate,
 * two (its top and bottom rows: T 256) or three (the whole plate as well: T
 * 384). The recognizer says which by its output's size. */
#define LPR_STREAM 128
#define LPR_T_MAX  384
#define LPR_FEAT   256
#define LPR_HIDDEN 128
#define LPR_STEPS  10

#define LPR_MAX_PLATES 8
#define LPR_TEXT_MAX   (LPR_STEPS * 4 + 1) /* UTF-8, NUL included: 10 glyphs of up to 4 bytes */
/* The glyphs a recognizer reads at most (lpr_model.h: the model's own
 * alphabet), and its decoder's vocabulary: PAD, EOS, SOS, then the glyphs. */
#define LPR_GLYPHS_MAX 96
#define LPR_VOCAB_MAX  (LPR_GLYPHS_MAX + 3)
/* The regions (countries) a model's country head tells apart at most, and
 * a region's code with its NUL: ISO 3166 "cc" or "cc-sub", lower case. */
#define LPR_REGIONS_MAX 32
#define LPR_REGION_CODE 8

#define LPR_SPOT_SCORE 0.40f
#define LPR_SPOT_NMS   0.40f
#define LPR_CROP_PAD   0.08f

/* An int16 NHWC output (what the SigmaStar toolchain emits with
 * dequantizations=FALSE): element (y, x, c) is data[(y * w + x) * pitch + c],
 * worth that times `scale`. */
typedef struct {
    const int16_t *data;
    int w, h, c, pitch;
    float scale;
    /* A recognizer's output joined from streams of LPR_STREAM steps, each run
     * at its own scale (lpr_map_scale()): stream k's in streams[k]. NULL, as a
     * map of one scale has it: `scale` throughout. */
    const float *streams;
} LprMap;

/* What element (step t, any channel) of `m` is worth a unit. */
static inline float lpr_map_scale(const LprMap *m, int t) {
    return m->streams ? m->streams[t / LPR_STREAM] : m->scale;
}

typedef struct {
    float cx, cy, w, h, theta, score; /* in spotter input pixels */
    float quad[8];                    /* TL, TR, BR, BL */
} LprPlate;

/* The spotter's two scales (stride 8 and 16, 8 channels: objectness, dx, dy,
 * log w, log h, sin 2θ, cos 2θ, unused) to plates above `score`, suppressed
 * by rotated IoU and best first. */
int lpr_spot_decode(const LprMap *s8, const LprMap *s16, float score,
    float nms_iou, LprPlate *out, int max);

/* An NPU's NCHW output (c maps of h x w) as the int16 NHWC map above, in
 * `buf` (c * h * w elements): uint8 with zero point `zp`, or int16 (`s16`,
 * `zp` 0) as it is; worth `scale` an element either way. For an NPU whose
 * outputs are neither NHWC nor int16, as the RV1126's are. */
void lpr_map_from_nchw(LprMap *m, int16_t *buf, const void *src, bool s16, int c, int h,
    int w, float scale, int zp);

/* An NV12 picture halved by 2x2 averages, into a packed NV12 of w/2 x h/2
 * (w, h multiples of 4). */
void lpr_nv12_half(const uint8_t *y, int y_stride, const uint8_t *uv,
    int uv_stride, int w, int h, uint8_t *dst);

/* The quad's bounding box grown by `pad` of its size on each side, cut to
 * the picture and stretched to 130x70 (bilinear, half-pixel centres; chroma
 * from the half-resolution plane), turned from BT.709 to BT.601 full range
 * unless the frame is `bt601` already: packed Y, U, V bytes, what the
 * recognizer was trained on. */
void lpr_crop(const uint8_t *y, int y_stride, const uint8_t *uv,
    int uv_stride, int w, int h, const float quad[8], float pad, bool bt601,
    uint8_t out[LPR_CROP_H * LPR_CROP_W * 3]);

/* The fixed thin-plate-spline matrix: grid = G @ C for the 20 control points
 * C the STN predicts. */
typedef struct {
    float g[LPR_RECT_H * LPR_RECT_W][LPR_K];
} LprTps;

void lpr_tps_init(LprTps *t);
/* The STN's 40 raw outputs to the sampling grid, x and y per output pixel in
 * [-1, 1] of the crop. */
void lpr_tps_grid(const LprTps *t, const float raw[2 * LPR_K],
    float grid[LPR_RECT_H * LPR_RECT_W * 2]);
/* The crop sampled on the grid (bilinear, align_corners off, outside reads as
 * the zero of the normalised input, i.e. 128): packed YUV 128x64. */
void lpr_grid_sample(const uint8_t crop[LPR_CROP_H * LPR_CROP_W * 3],
    const float grid[LPR_RECT_H * LPR_RECT_W * 2],
    uint8_t out[LPR_RECT_H * LPR_RECT_W * 3]);

/* The attention decoder's weights, from lpr_dec.bin (see lpr_decoder_load). */
typedef struct {
    float *blob;
    int vocab; /* the alphabet's glyphs plus 3 */
    const float *embed, *attn_h, *attn_v, *w_ih, *w_hh, *b, *out_w, *out_b;
} LprDecoder;

/* False, with the reason in the log, for a file that is not a decoder of the
 * shape above. lpr_decoder_free() either way. */
bool lpr_decoder_load(LprDecoder *d, const char *path);
bool lpr_decoder_from_memory(LprDecoder *d, const void *data, size_t size);
void lpr_decoder_free(LprDecoder *d);

/* Whether a recognizer output of `t` time steps is one the decoder reads:
 * whole streams, at most LPR_T_MAX of them. */
bool lpr_steps_ok(int t);

/* Reads a plate from the backbone's two outputs, both [1, 1, T, C] int16
 * NHWC: `feat` C=256 and `proj` (its attention projection) C=128, T
 * lpr_steps_ok(). Glyphs are the model's alphabet (lpr_model_use()). Writes the
 * text and returns its confidence, the product of each step's probability,
 * EOS included; 0 for no text. With `glyph_conf`, each glyph's own
 * probability goes there, one per glyph of `text` in order (not per byte:
 * a Cyrillic glyph is two), and `glyphs` says how many. */
float lpr_decode(const LprDecoder *d, const LprMap *feat, const LprMap *proj,
    char text[LPR_TEXT_MAX], float glyph_conf[LPR_STEPS], int *glyphs);
float lpr_decode_probs(const LprDecoder *d, const LprMap *feat, const LprMap *proj,
    char text[LPR_TEXT_MAX], float glyph_conf[LPR_STEPS], int *glyphs,
    float probs[LPR_STEPS][LPR_GLYPHS_MAX]);

/* A quad's outline drawn into a luma plane, `thick` pixels wide, clipped to
 * the plane: what the evidence picture of a read marks the plate with. */
void lpr_draw_quad(uint8_t *y, int stride, int w, int h, const float quad[8],
    uint8_t value, int thick);

/* The plate formats the model knows (lpr_model.h): which one `text` has, as
 * an index into the model's formats, -1 for none. A text of no format weighs
 * half in the vote. */
int lpr_format(const char *text);

/* --- Several reads of one vehicle ------------------------------------------- */

typedef struct {
    int x, y, w, h; /* main-stream pixels */
} LprRect;

/* What a read must be to count towards a plate. Agreement alone is not
 * enough: a glare blob the spotter boxes is "read" as the same plausible text
 * every time, and two blurry reads of a car still far away agree as easily.
 * A read is a vote only if the whole plate is at least LPR_VOTE_MIN sure and
 * its least sure glyph at least LPR_GLYPH_MIN; a plate is confirmed by one
 * read at confirm_conf, or by confirm_reads agreeing votes that are
 * LPR_CONFIRM_MEAN sure on average (they weigh confirm_reads times it). Set from scripts/calib_lpr_conf.py on the
 * recognizer's validation plates (bench/lpr_conf_v26.jsonl). */
#define LPR_VOTE_MIN        0.50f
#define LPR_GLYPH_MIN       0.60f
#define LPR_CONFIRM_MEAN    0.60f
/* A vehicle that ends without a confirmed plate is reported once, marked
 * unconfirmed, if its best read was at least this sure; below it there is
 * nothing worth saying (a 0% read of glare). */
#define LPR_UNCONFIRMED_MIN 0.05f
/* A plate less than this many main-stream pixels tall has too little detail
 * to read: its reads are looks, not votes (a third of the reads of 10 px
 * plates that pass the thresholds above are wrong), and the camera says so
 * rather than guess. */
#define LPR_SMALL_PLATE     16
/* A vehicle not seen nor read for this long has left: longer than a
 * recorder's looks at a still picture are apart (a forced one every 3 s,
 * lpr_run.h's LPR_TRACK_LOST_MS), or a parked car would be said to leave
 * between them. */
#define LPR_LEAVE_MS        5000
/* A vehicle whose box has not grown is looked at no more often than this
 * once it has had its confirm_reads looks: a parked car does not hold the
 * port. */
#define LPR_IDLE_LOOK_MS    1000
/* The revision of the rules after the plate models -- which plate is
 * picked, what counts as a vote, when a plate is confirmed -- as samples
 * name it (src/dataset/). Bumped whenever one of them changes. */
#define LPR_LOGIC_REV       12

/* What one look at a vehicle found. */
enum LprLook {
    LPR_LOOK_READ = 0, /* a plate, read */
    LPR_LOOK_NOPLATE,  /* no plate on the vehicle */
    LPR_LOOK_BLOWN,    /* one blown out (lpr_crop_blown()) and not read surely:
                        * IR glare, a headlight */
    LPR_LOOK_SHAPE,    /* a box not shaped like a plate */
};

/* How a vehicle ended, for /api/v1/plates' account of the last hour. */
enum LprOutcome {
    LPR_OUT_READ = 0,    /* a plate confirmed */
    LPR_OUT_UNCONFIRMED, /* reported, marked unconfirmed */
    LPR_OUT_BLOWN,       /* every plate it showed was blown out */
    LPR_OUT_SMALL,       /* its plate was too small to read */
    LPR_OUT_NOPLATE,     /* no plate was found on it */
    LPR_OUT_UNREADABLE,  /* plates found, none read surely enough */
    LPR_OUTCOMES,
};

typedef struct {
    enum LprLook look;
    const char *text;       /* LPR_LOOK_READ: what was read, "" for nothing */
    float conf;             /* the whole plate, 0..1 */
    float low;              /* its least sure glyph, 0..1 */
    const float *glyph_conf; /* each glyph's, `glyphs` of them; may be NULL */
    int glyphs;
    /* Each glyph step's probability of every glyph, `glyphs` of them, as
     * lpr_decode_probs() gives them; NULL without. A vehicle's looks are
     * combined from these (lpr_vote_consensus()). */
    const float (*probs)[LPR_GLYPHS_MAX];
    /* The country head's probability of each of the model's regions
     * (lpr_model.h), NULL without one. */
    const float *region;
    LprRect plate;          /* main-stream pixels; zero where none */
    uint64_t pts_us;        /* the frame's, for an unconfirmed report of this read */
} LprLookInfo;

/* The lengths a vehicle's reads are combined for: 5 to 9 glyphs (NL 6, SU
 * and most of Europe 7, RU and CN 8 and 9). */
#define LPR_EV_MIN_LEN 5
#define LPR_EV_MAX_LEN 9
#define LPR_EV_LENS    (LPR_EV_MAX_LEN - LPR_EV_MIN_LEN + 1)

/* What confirmed a plate: agreeing reads, a vehicle's reads combined glyph
 * by glyph, or a plate this camera confirmed before that an unsure read is
 * a glyph or two from. */
enum LprHow { LPR_HOW_VOTES = 0, LPR_HOW_CONSENSUS, LPR_HOW_KNOWN };
const char *lpr_how_name(int how);

#define LPR_VOTE_SLOTS 64
#define LPR_VOTE_TEXTS 4
/* The agreeing reads a candidate remembers: confirmReads is at most 4, and a
 * text of no known format takes twice that. */
#define LPR_AGREE_MAX 8

typedef struct {
    char text[LPR_TEXT_MAX];
    float weight;
    uint8_t reads;
    /* Reads of this text, when and how sure (0..100): the first
     * LPR_AGREE_MAX - 1, and in the last slot the newest, so the read that
     * decided the vote is always among them however many came before. */
    uint64_t at_ms[LPR_AGREE_MAX];
    uint8_t conf[LPR_AGREE_MAX];
} LprCandidate;

typedef struct {
    uint32_t key; /* a track id, or a fallback key; 0 for a free slot */
    uint8_t reads;
    uint8_t limit; /* looks before giving up: max_reads, more while it nears */
    bool confirmed;
    uint64_t last_ms;
    LprCandidate cand[LPR_VOTE_TEXTS];
    /* The vehicle's box and the time at its last look: whether it is
     * coming closer, or moving at all (lpr_vote_aimed(), lpr_vote_due()). */
    LprRect look_box;
    uint64_t look_ms;
    bool grew;
    /* Reported -- confirmed, or unconfirmed when it ended -- since its last
     * re-check. A re-check reads the vehicle afresh, as a car that took
     * another's track id is a new vehicle; what tells a parked car from
     * one is the text: done_text (confirmed) and unconf_text (reported
     * unconfirmed) outlive it, and so do what was counted -- an ending with
     * no text once (counted), one with a text once per text
     * (counted_text): a guess later confirmed stays counted as it first
     * ended. */
    bool reported, counted;
    char unconf_text[LPR_TEXT_MAX];
    char counted_text[LPR_TEXT_MAX];
    /* What its looks found, for how it ended. */
    uint8_t found_none, blown, shapes, weak;
    uint16_t plate_h; /* the tallest plate seen, main-stream pixels */
    /* Its best read, what an unconfirmed report says. */
    char best_text[LPR_TEXT_MAX];
    float best_conf, best_low;
    uint8_t best_glyphs;
    uint8_t best_glyph_conf[LPR_STEPS];
    LprRect best_plate;
    uint64_t best_ms;
    uint64_t best_pts_us;
    /* Finished -- confirmed or given up on -- and when, and the plate it
     * confirmed last: what a re-check (lpr_vote_recheck()) compares a new
     * confirmation with. */
    bool done;
    uint64_t done_ms;
    /* How long after it finished it is read again while its box stands
     * still: LPR_RECHECK_MS, doubled each time up to LPR_RECHECK_MAX_MS. */
    uint32_t recheck_ms;
    /* Its box moved since it finished, if only for a frame: another car may
     * have taken its place, so the next re-check is not put off. */
    bool stirred;
    /* Reopened by a re-check while it stood still (a parked car tried
     * before), and not moved since: its reads need no picture asked of the
     * camera, its own next keyframe does (lpr_vote_quiet()). Where it stood. */
    bool quiet;
    LprRect quiet_box;
    char done_text[LPR_TEXT_MAX];
    uint8_t ev;  /* its evidence in LprVote's pool, plus one; 0 none */
    uint8_t how; /* enum LprHow: what confirmed it */
    /* A plate confirmed other than by agreeing reads: its confidence and
     * its glyphs', from the combined evidence. */
    float how_conf;
    uint8_t how_glyphs;
    float how_glyph_conf[LPR_STEPS];
    /* The country head's probabilities, summed over the vehicle's reads
     * since its last re-check, and how many: a plate's country is what the
     * looks at it say together (lpr_region_pick()). */
    float region_sum[LPR_REGIONS_MAX];
    uint8_t region_n;
} LprVoteSlot;

/* A vehicle's reads, combined: for each length a plate has (7, 8 or 9
 * glyphs), each position's summed log-probability of every glyph, and how
 * many reads went in (lpr_vote_consensus()). Only the vehicles being read
 * have one: LPR_EV_POOL of them, the least recently used given to another. */
#define LPR_EV_POOL 16
typedef struct {
    uint32_t key; /* the vehicle it is, 0 free */
    uint64_t used_ms;
    /* [LPR_EV_LENS][LPR_EV_MAX_LEN][g], in LprVote's pool: the model's
     * glyphs, not the most a model can have. */
    float *lp;
    int g;
    uint8_t n[LPR_EV_LENS];
} LprEvidence;

typedef struct {
    int confirm_reads;  /* agreeing votes that confirm a plate */
    float confirm_conf; /* or one read this confident */
    int max_reads;      /* reads after which a vehicle is given up on */
    float vote_min, glyph_min, confirm_mean; /* LPR_VOTE_MIN and the rest */
    LprVoteSlot slot[LPR_VOTE_SLOTS];
    LprEvidence ev[LPR_EV_POOL];
    /* The evidence's log-probabilities, allocated at the first look that
     * has some, for `pool_glyphs` glyphs (lpr_vote_free()). */
    float *pool;
    int pool_glyphs;
} LprVote;

/* `v` zeroed, or one initialised before, whose evidence's memory is kept. */
void lpr_vote_init(LprVote *v, int confirm_reads, float confirm_conf,
    int max_reads);
/* Its evidence's memory; lpr_vote_init() it again to use it again. */
void lpr_vote_free(LprVote *v);
/* Adds a look at vehicle `key`. LPR_VOTE_CONFIRMED when it confirms that
 * vehicle's plate, once, into `confirmed` -- and not when a re-check confirms
 * the plate it had already: `confirm_reads` agreeing votes `confirm_mean`
 * sure on average, or one read at `confirm_conf`, with no other
 * text as heavy. A read under `vote_min`, or with a glyph under `glyph_min`,
 * is a look and not a vote. A text of no known format weighs half and takes
 * twice the votes. LPR_VOTE_BEST when the read is the vehicle's best so far
 * and it is not confirmed: what an unconfirmed report would show. Every look
 * counts towards the vehicle's limit of looks. */
#define LPR_VOTE_CONFIRMED 1
#define LPR_VOTE_BEST      2
int lpr_vote_read(LprVote *v, uint32_t key, const LprLookInfo *look,
    uint64_t now_ms, char confirmed[LPR_TEXT_MAX]);
/* lpr_vote_read() of a read whose glyphs are not known (as sure as the
 * whole), or of a look that found no plate (an empty text). True when it
 * confirms. */
bool lpr_vote_add(LprVote *v, uint32_t key, const char *text, float conf,
    uint64_t now_ms, char confirmed[LPR_TEXT_MAX]);

/* A vehicle's reads combined: of the length most of
 * them have, each position's most likely glyph over all of them, and the
 * product of those glyphs' probabilities. False with none. A consensus of
 * LPR_CONSENSUS_READS reads or more at confirm_conf confirms the plate; one
 * that never does is what an unconfirmed report says. */
#define LPR_CONSENSUS_READS 3
/* What confirmed vehicle `key`'s plate (enum LprHow), and for a plate
 * confirmed other than by agreeing reads its confidence and its glyphs'
 * (any of the out pointers may be NULL). */
int lpr_vote_slot_how(const LprVote *v, uint32_t key);
bool lpr_vote_how_conf(const LprVote *v, uint32_t key, float *conf, float glyph_conf[LPR_STEPS],
    int *glyphs);
bool lpr_vote_consensus(const LprVote *v, uint32_t key, char text[LPR_TEXT_MAX], float *conf,
    int *reads);

/* The plates this camera confirmed: an unsure read a
 * glyph or two from one of them is that plate when the read's own glyph
 * probabilities make it likely enough. Taken only for a plate confirmed at
 * least LPR_KNOWN_SEEN times, at most LPR_KNOWN_DIFF glyphs from the read,
 * each differing glyph read under LPR_KNOWN_SURE, and at least
 * LPR_KNOWN_RATIO as likely as the read itself. LPR_KNOWN_MAX of them, the
 * least recently seen giving way. Thread: the reader's. */
#define LPR_KNOWN_MAX   256
#define LPR_KNOWN_SEEN  2
#define LPR_KNOWN_DIFF  2
#define LPR_KNOWN_SURE  0.90f
#define LPR_KNOWN_RATIO 0.05f
void lpr_known_add(const char *text, int64_t wall_s);
int lpr_known_seen(const char *text);
void lpr_known_clear(void);
/* Changed since the last save. */
bool lpr_known_dirty(void);
/* One line a plate: text, times confirmed, first and last seen (Unix s).
 * A load takes the file only when every line of it reads; else the plates
 * known are left as they were and it is false. */
bool lpr_known_save(const char *path);
bool lpr_known_load(const char *path);

/* lpr_decode(), with each glyph step's probability of every glyph into
 * `probs` (`glyphs` of them). */
/* The scheduler is about to look at vehicle `key`, now at `box`: a box
 * larger than at the last look by a tenth is a vehicle coming closer, whose
 * plate will read better, and it is given two more looks, up to three
 * times max_reads. */
void lpr_vote_aimed(LprVote *v, uint32_t key, LprRect box, uint64_t now_ms);
/* Whether vehicle `key`, now at `box`, should be looked at now: it wants
 * reading, and -- once it has had confirm_reads looks -- it has moved or
 * grown since its last look, or that was LPR_IDLE_LOOK_MS ago. Only a
 * vehicle standing still waits: one driving across the picture keeps the
 * same size, and is looked at as often as one coming closer. */
bool lpr_vote_due(const LprVote *v, uint32_t key, LprRect box, uint64_t now_ms);

/* A vehicle that ended -- given up on, or gone LPR_LEAVE_MS -- without a
 * confirmed plate. */
typedef struct {
    uint32_t key;
    enum LprOutcome outcome;
    char text[LPR_TEXT_MAX]; /* its best read; "" for none worth saying */
    float conf, low;
    uint8_t glyphs;
    uint8_t glyph_conf[LPR_STEPS];
    LprRect plate;
    uint64_t at_ms;          /* when the best read was made (the vote's clock) */
    uint64_t pts_us;         /* the best read's frame */
    uint8_t looks;
    uint16_t plate_h;
    LprCandidate cand;       /* the best read's text and the reads of it */
    float region_sum[LPR_REGIONS_MAX]; /* the vehicle's, as LprVoteSlot's */
    uint8_t region_n;
} LprUnconfirmed;
/* Vehicle `key`'s country, its reads' country head probabilities weighed by
 * `text` (lpr_region_pick()): false with no head, or no reads of it. */
bool lpr_vote_region(const LprVote *v, uint32_t key, const char *text, char code[LPR_REGION_CODE],
    uint8_t *conf);
/* Each vehicle that ended unconfirmed is counted once (lpr_outcome_add());
 * true, once, for one whose best read is worth reporting
 * (LPR_UNCONFIRMED_MIN), into `out`. Call until false. */
bool lpr_vote_take_unconfirmed(LprVote *v, uint64_t now_ms, LprUnconfirmed *out);

/* Whether a plate the spotter found can be one by its shape: a plate is
 * between 1.3 and 7 times as wide as it is tall (2-line and moto plates to
 * long single lines), and at least a few pixels tall. */
bool lpr_plate_shape_ok(const LprPlate *p);

/* The plates a look reads at most. The spotter's best on the vehicle can be
 * something else shaped like a plate -- a grille, a sign -- that it rates
 * above the plate itself; read alone, it costs the vehicle every look. So
 * when a read does not count, the next candidate is read, in the spotter's
 * order, each at the cost of the STN and the recognizer once more. */
#define LPR_READ_TRIES 3

/* One read of a candidate, as far as choosing between reads goes. */
typedef struct {
    bool text;        /* something was read */
    float conf, low;  /* the whole plate, its least sure glyph */
    int h;            /* the plate's height, main-stream pixels */
    bool blown;       /* its crop is blown out (lpr_crop_blown()) */
} LprTry;

/* Whether a read is a vote: something read, at both bars, on a plate tall
 * enough (LPR_SMALL_PLATE). */
bool lpr_try_counts(const LprTry *t, float vote_min, float glyph_min);
/* Reads candidates 0..n-1 (at most LPR_READ_TRIES) through `read`, which
 * fills tries[k] and returns false when a network did not run, until one
 * counts. The read to vote with: the first that counts, else the surest
 * (by conf; the earlier of equals) whose crop is not blown out -- glare
 * would be voted as glare and take an unsure read of the plate with it --
 * and the surest of all only when every crop was blown. -1 when `read`
 * failed; *done is how many were read either way. */
int lpr_try_reads(int n, bool (*read)(void *ctx, int k, LprTry *t), void *ctx,
    float vote_min, float glyph_min, LprTry tries[LPR_READ_TRIES], int *done);
/* Whether a crop (BT.601 YUV, packed) is blown out: more than LPR_BLOWN of
 * its luma at 250 or above, and less than LPR_BLOWN_DARK of it below 100.
 * A white plate whose background clips in daylight keeps its dark glyphs
 * and is read; glare, or a plate whitened by IR, keeps nothing dark. */
#define LPR_BLOWN      0.35f
#define LPR_BLOWN_DARK 0.04f
bool lpr_crop_blown(const uint8_t crop[LPR_CROP_H * LPR_CROP_W * 3], float *saturated);

/* How vehicles ended over the last hour, for /api/v1/plates (the vote's
 * monotonic clock). */
void lpr_outcome_add(enum LprOutcome o, uint64_t now_ms);
size_t lpr_outcomes_json(char *out, size_t cap, uint64_t now_ms);
void lpr_outcomes_clear(void);
/* The candidate lpr_vote_add() just confirmed for vehicle `key`, its
 * agreeing reads with it; NULL when that vehicle has none confirmed. */
const LprCandidate *lpr_vote_confirmed(const LprVote *v, uint32_t key);
/* Whether a vehicle still wants reading: not confirmed, not given up on. */
bool lpr_vote_wants(const LprVote *v, uint32_t key);
/* A track id is not a car. The tracker carries an id over when one car takes
 * another's place before the track is lost -- the next car at a gate, a box
 * that overlaps -- and the fallback key stays the same while motion goes on.
 * So a finished vehicle is opened again LPR_RECHECK_MS after it finished:
 * read again, and published only if it confirms a different plate. One whose
 * box (`box`; empty for the fallback, which has none) stood still since its
 * last look is a parked car, not another: it waits twice as long each time,
 * up to LPR_RECHECK_MAX_MS, so parked cars do not keep the reader from the
 * ones driving past. */
#define LPR_RECHECK_MS     10000
#define LPR_RECHECK_MAX_MS 300000
void lpr_vote_recheck(LprVote *v, uint32_t key, LprRect box, uint64_t now_ms);
/* Whether vehicle `key`, at `box` now, is a parked car's re-check: reopened
 * while it stood still and not moved since (a move ends it for good, until
 * a later re-check of it standing still). */
bool lpr_vote_quiet(LprVote *v, uint32_t key, LprRect box);
/* The vehicle is still in view: its vote is kept, confirmed or not. */
void lpr_vote_seen(LprVote *v, uint32_t key, uint64_t now_ms);
/* Forgets vehicles neither read nor seen for `idle_ms`. A full table gives
 * up the one seen longest ago. */
void lpr_vote_expire(LprVote *v, uint64_t now_ms, uint64_t idle_ms);

/* --- Where to look next ---------------------------------------------------- */

/* The detector's port is shared: most frames show the whole picture for
 * object detection and motion, and between them one is aimed at a vehicle
 * still to be read, at full sensor detail. This picks that vehicle from the
 * last object event, gated the way the platform gates its detectors -- on
 * motion -- so a scene that does not change, or holds only vehicles already
 * read, costs nothing. With nothing to aim at it says so. */

#define LPR_RECENT    16
#define LPR_REPEAT_MS 60000

/* Vote keys of plates read with no vehicle: above every track id, which is
 * 16 bits. */
#define LPR_FALLBACK_KEY 0x10000u

typedef struct {
    LprRect roi;     /* what to show the port, 13:8, inside the picture */
    LprRect vehicle; /* the vehicle (or for the fallback, the motion) */
    uint32_t key;    /* the vehicle's track id, or a fallback key */
    bool fallback;
} LprAim;

typedef struct {
    LprVote vote;
    int min_w;     /* vehicles narrower than this are not aimed at */
    bool fallback; /* aim at motion no vehicle accounts for */
    int quiet_frames, moving_frames;
    /* The last lpr_schedule_due() that was true had only parked cars'
     * re-checks due (lpr_vote_quiet()): a read that can wait for the
     * camera's own keyframe. */
    bool due_quiet;
    uint64_t last_fallback_ms;
    uint32_t fallback_key;
    /* Plates published lately, so a vehicle met again -- its track lost
     * and found, or the fallback's key moved on -- is not published twice. */
    struct {
        char text[LPR_TEXT_MAX];
        uint64_t ms;
        bool unconfirmed; /* published unconfirmed: a confirmation is news */
    } recent[LPR_RECENT];
    struct {
        uint16_t id;
        LprRect r;
        uint64_t ms;
    } seen[LPR_VOTE_SLOTS];
} LprSched;

/* `s` zeroed, or initialised before (lpr_vote_init()). `max_reads` 0 is
 * enough looks for `confirm_reads` of either kind of text, and some to miss. */
void lpr_sched_init(LprSched *s, int min_w, bool fallback, int confirm_reads,
    float confirm_conf, int max_reads);

/* A confirmed plate to publish, or false for one published in the last
 * LPR_REPEAT_MS: then it is the same vehicle met again. */
bool lpr_sched_fresh(LprSched *s, const char *text, uint64_t now_ms);
/* The same for a plate published `unconfirmed`: one is not repeated, and a
 * confirmed plate is not followed by a guess at it; but a guess is
 * followed by its confirmation, which lpr_sched_fresh() lets through. */
bool lpr_sched_fresh_as(LprSched *s, const char *text, uint64_t now_ms, bool unconfirmed);
/* Whether vehicle `key` may yet be reported: read, not confirmed and not
 * reported since its last re-check. What the pictures of its best read
 * are kept for. */
bool lpr_vote_pending(const LprVote *v, uint32_t key);

/* After an object frame: `objects` is what object detection published (the
 * tracked boxes, main-stream pixels), `motion` the motion source's last event
 * or NULL where there is none. True with somewhere to aim. */
bool lpr_schedule(LprSched *s, const AnalyticsEvent *objects,
    const AnalyticsEvent *motion, int main_w, int main_h, uint64_t now_ms,
    LprAim *aim);

/* lpr_schedule() without aiming: the same bookkeeping of the vehicles (their
 * votes kept, re-checked, expired), and true when it would aim now. For a
 * reader whose picture comes later than the look that found the vehicles
 * (a keyframe asked of the camera): the look says one is due, the picture's
 * own call aims. */
bool lpr_schedule_due(LprSched *s, const AnalyticsEvent *objects,
    const AnalyticsEvent *motion, int main_w, int main_h, uint64_t now_ms);

/* A rectangle grown by `pad` of its size on each side and to the aspect
 * aw:ah about its centre, then moved (and only if it must, cut) to lie in
 * the picture. */
LprRect lpr_frame_rect(LprRect r, float pad, int aw, int ah, int main_w,
    int main_h);
