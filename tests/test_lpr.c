/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test_lpr.c — reading licence plates around the networks
 * (src/platform/lpr): the arithmetic between them against the reference
 * pipeline's numbers (lpr_golden.h), the plate models' manifests, the
 * votes and the scheduling of looks, the vehicle tracker, and a camera's
 * reads end to end on a backend that pretends to be the engine. */
#define _DEFAULT_SOURCE
#include "lpr_greatest.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "lpr.h"
#include "lpr_head.h"
#include "lpr_model.h"
#include "lpr_run.h"

#include "lpr_golden.h"

/* Licence plates between the networks. The golden vectors come from the
 * reference pipeline (lpr_golden.h says how); the inputs are rebuilt here
 * from the same formulas. */

static uint8_t pic_y[GOLD_H * GOLD_W], pic_uv[GOLD_H / 2 * GOLD_W];

static void picture(void) {
    for (int j = 0; j < GOLD_H; j++)
        for (int i = 0; i < GOLD_W; i++)
            pic_y[j * GOLD_W + i] = (uint8_t)((i * 7 + j * 13 + (i * j) % 17) & 255);
    for (int j = 0; j < GOLD_H / 2; j++)
        for (int i = 0; i < GOLD_W / 2; i++) {
            pic_uv[j * GOLD_W + 2 * i] = (uint8_t)((i * 11 + j * 5 + 60) & 255);
            pic_uv[j * GOLD_W + 2 * i + 1] =
                (uint8_t)((i * 3 + j * 9 + (i * j) % 13 + 90) & 255);
        }
}

static int max_diff(const uint8_t *got, const uint8_t *want_sampled, int n,
    int step) {
    int worst = 0;
    for (int k = 0; k * step < n; k++) {
        const int d = abs(got[k * step] - want_sampled[k]);
        if (d > worst)
            worst = d;
    }
    return worst;
}

TEST crop_matches_the_reference(void) {
    static uint8_t crop[LPR_CROP_H * LPR_CROP_W * 3];
    picture();
    const uint8_t *want[2] = {gold_crop0, gold_crop1};
    for (int q = 0; q < 2; q++) {
        lpr_crop(pic_y, GOLD_W, pic_uv, GOLD_W, GOLD_W, GOLD_H,
            &gold_quads[q * 8], LPR_CROP_PAD, false, crop);
        /* Float here, double there: a rounding apart at most. */
        ASSERT_GTE(1, max_diff(crop, want[q], (int)sizeof crop, GOLD_STEP));
    }
    PASS();
}

static LprTps *tps;

static LprTps *the_tps(void) {
    if (!tps) {
        tps = malloc(sizeof *tps);
        lpr_tps_init(tps);
    }
    return tps;
}

TEST tps_matrix_matches_the_model(void) {
    const LprTps *t = the_tps();
    const int n = (int)(sizeof gold_g / sizeof *gold_g) / LPR_K;
    for (int i = 0; i < n; i++)
        for (int k = 0; k < LPR_K; k++)
            ASSERT_IN_RANGE(gold_g[i * LPR_K + k],
                t->g[i * GOLD_G_STEP][k], 2e-4f);
    PASS();
}

static float grid[LPR_RECT_H * LPR_RECT_W * 2];

static void the_grid(void) {
    float raw[2 * LPR_K];
    for (int i = 0; i < 2 * LPR_K; i++)
        raw[i] = 0.8f * sinf((float)i);
    lpr_tps_grid(the_tps(), raw, grid);
}

TEST grid_and_sampling_match_the_reference(void) {
    static uint8_t crop[LPR_CROP_H * LPR_CROP_W * 3];
    static uint8_t rect[LPR_RECT_H * LPR_RECT_W * 3];
    the_grid();
    const int n = (int)(sizeof gold_grid / sizeof *gold_grid) / 2;
    for (int i = 0; i < n; i++)
        for (int d = 0; d < 2; d++)
            ASSERT_IN_RANGE(gold_grid[i * 2 + d],
                grid[i * GOLD_G_STEP * 2 + d], 1e-3f);
    picture();
    lpr_crop(pic_y, GOLD_W, pic_uv, GOLD_W, GOLD_W, GOLD_H, gold_quads,
        LPR_CROP_PAD, false, crop);
    lpr_grid_sample(crop, grid, rect);
    /* A crop byte apart, and a truncation, on either side. */
    ASSERT_GTE(2, max_diff(rect, gold_rect, (int)sizeof rect, GOLD_STEP));
    PASS();
}

TEST outside_the_crop_reads_as_grey(void) {
    static uint8_t crop[LPR_CROP_H * LPR_CROP_W * 3];
    static uint8_t rect[LPR_RECT_H * LPR_RECT_W * 3];
    memset(crop, 200, sizeof crop);
    for (int p = 0; p < LPR_RECT_H * LPR_RECT_W; p++)
        grid[p * 2] = grid[p * 2 + 1] = 3.0f; /* far outside */
    lpr_grid_sample(crop, grid, rect);
    ASSERT_EQ(128, rect[0]);
    ASSERT_EQ(128, rect[sizeof rect - 1]);
    PASS();
}

/* The reference's LCG, value by value. */
static uint32_t lcg;

static float lcg_next(double s) {
    lcg = lcg * 1664525u + 1013904223u;
    return (float)(((lcg >> 8) * (1.0 / 16777216.0) - 0.5) * s);
}

/* The first models' decoder: glyph_unified's 39 glyphs and 3 tokens, over two
 * streams. */
enum { V26_VOCAB = 42, V26_T = 2 * LPR_STREAM };

TEST decoder_matches_the_reference(void) {
    static const struct {
        int n;
        double s;
    } part[] = {
        {V26_VOCAB * LPR_HIDDEN, 4}, {LPR_HIDDEN * LPR_HIDDEN, 0.3},
        {LPR_HIDDEN, 1}, {4 * LPR_HIDDEN * (LPR_HIDDEN + LPR_FEAT), 0.8},
        {4 * LPR_HIDDEN * LPR_HIDDEN, 0.8}, {4 * LPR_HIDDEN, 0.3},
        {V26_VOCAB * (LPR_HIDDEN + LPR_FEAT), 4}, {V26_VOCAB, 0.5},
    };
    size_t floats = 0;
    for (size_t i = 0; i < sizeof part / sizeof *part; i++)
        floats += (size_t)part[i].n;
    uint8_t *blob = malloc(24 + floats * 4);
    ASSERT(blob);
    const uint32_t hdr[5] = {1, V26_VOCAB, LPR_HIDDEN, LPR_FEAT, LPR_STEPS};
    memcpy(blob, "LPRD", 4);
    memcpy(blob + 4, hdr, sizeof hdr); /* the hosts are little endian */
    float *f = (float *)(void *)(blob + 24);
    lcg = 12345;
    for (size_t i = 0; i < sizeof part / sizeof *part; i++)
        for (int k = 0; k < part[i].n; k++)
            *f++ = lcg_next(part[i].s);
    LprDecoder dec;
    const bool loaded = lpr_decoder_from_memory(&dec, blob, 24 + floats * 4);
    /* a weight that is not a number: refused (a read would convert a NaN) */
    LprDecoder nan_dec;
    const float nan_w = NAN;
    memcpy(blob + 24 + 4 * (floats / 2), &nan_w, 4);
    const bool nan_refused = !lpr_decoder_from_memory(&nan_dec, blob, 24 + floats * 4) && !nan_dec.blob;
    free(blob);
    ASSERT(loaded);
    ASSERT(nan_refused);

    static int16_t feat[V26_T * LPR_FEAT], proj[V26_T * LPR_HIDDEN];
    lcg = 777;
    for (int i = 0; i < V26_T * LPR_FEAT; i++)
        feat[i] = (int16_t)lcg_next(4000);
    for (int i = 0; i < V26_T * LPR_HIDDEN; i++)
        proj[i] = (int16_t)lcg_next(4000);
    const LprMap mf = {feat, V26_T, 1, LPR_FEAT, LPR_FEAT, 0.001f};
    const LprMap mp = {proj, V26_T, 1, LPR_HIDDEN, LPR_HIDDEN, 0.002f};
    char text[LPR_TEXT_MAX], want[LPR_TEXT_MAX] = "";
    float per[LPR_STEPS];
    int glyphs = 0;
    const float conf = lpr_decode(&dec, &mf, &mp, text, per, &glyphs);
    lpr_decoder_free(&dec);

    /* Token k is glyph k - 3 of glyph_unified. */
    static const char *const g[] = {"0", "1", "2", "3", "4", "5", "6", "7",
        "8", "9", "A", "B", "C", "E", "H", "I", "K", "M", "O", "P", "T", "X",
        "Y", "Б", "Г", "Д", "Ж", "З", "И", "Л", "П", "Ф", "Ц", "Ч", "Ш", "Щ",
        "Э", "Ю", "Я"};
    size_t used = 0;
    for (int i = 0; gold_tokens[i] >= 0 && used < sizeof want; i++)
        used += (size_t)snprintf(want + used, sizeof want - used, "%s", g[gold_tokens[i] - 3]);
    ASSERT_STR_EQ(want, text);
    ASSERT_IN_RANGE(gold_conf, conf, gold_conf * 1e-3f);
    /* One confidence per glyph, each a probability, and together no less
     * sure than the read (which also multiplies in the end-of-plate step). */
    int ntok = 0;
    while (gold_tokens[ntok] >= 0)
        ntok++;
    ASSERT_EQ(ntok, glyphs);
    float prod = 1;
    for (int g = 0; g < glyphs; g++) {
        ASSERT(per[g] > 0 && per[g] <= 1.0001f);
        prod *= per[g];
    }
    ASSERT(prod >= conf * 0.999f);
    PASS();
}

TEST decoder_refuses_another_shape(void) {
    uint8_t blob[64] = "LPRD";
    LprDecoder dec;
    ASSERT_FALSE(lpr_decoder_from_memory(&dec, blob, sizeof blob));
    ASSERT_EQ(NULL, dec.blob);
    PASS();
}

static const char *format_name(const char *text);

/* An LPRD blob of vocabulary `v` from the reference's LCG at `seed`; NULL when
 * out of memory. Its size into *size. */
static uint8_t *lcg_decoder(int v, uint32_t seed, size_t *size) {
    const struct {
        int n;
        double s;
    } part[] = {
        {v * LPR_HIDDEN, 4}, {LPR_HIDDEN * LPR_HIDDEN, 0.3}, {LPR_HIDDEN, 1},
        {4 * LPR_HIDDEN * (LPR_HIDDEN + LPR_FEAT), 0.8}, {4 * LPR_HIDDEN * LPR_HIDDEN, 0.8},
        {4 * LPR_HIDDEN, 0.3}, {v * (LPR_HIDDEN + LPR_FEAT), 4}, {v, 0.5},
    };
    size_t floats = 0;
    for (size_t i = 0; i < sizeof part / sizeof *part; i++)
        floats += (size_t)part[i].n;
    uint8_t *blob = malloc(24 + floats * 4);
    if (!blob)
        return NULL;
    const uint32_t hdr[5] = {1, (uint32_t)v, LPR_HIDDEN, LPR_FEAT, LPR_STEPS};
    memcpy(blob, "LPRD", 4);
    memcpy(blob + 4, hdr, sizeof hdr);
    float *f = (float *)(void *)(blob + 24);
    lcg = seed;
    for (size_t i = 0; i < sizeof part / sizeof *part; i++)
        for (int k = 0; k < part[i].n; k++)
            *f++ = lcg_next(part[i].s);
    *size = 24 + floats * 4;
    return blob;
}

/* The world model's decoder: 90 glyphs, three streams (T 384), the alphabet
 * the manifest names. */
TEST decoder_reads_the_world_model(void) {
    static LprModel m;
    memset(&m, 0, sizeof m);
    m.glyphs = GOLD_WORLD_V - 3;
    for (int i = 0; i < m.glyphs; i++)
        snprintf(m.glyph[i], sizeof m.glyph[i], "%s", gold_world_chars[i]);
    lpr_model_use(&m);
    size_t size = 0;
    uint8_t *blob = lcg_decoder(GOLD_WORLD_V, 23456, &size);
    ASSERT(blob);
    LprDecoder dec;
    const bool loaded = lpr_decoder_from_memory(&dec, blob, size);
    free(blob);
    ASSERT(loaded);
    ASSERT_EQ(GOLD_WORLD_V, dec.vocab);
    static int16_t feat[GOLD_WORLD_T * LPR_FEAT], proj[GOLD_WORLD_T * LPR_HIDDEN];
    lcg = 888;
    for (int i = 0; i < GOLD_WORLD_T * LPR_FEAT; i++)
        feat[i] = (int16_t)lcg_next(4000);
    for (int i = 0; i < GOLD_WORLD_T * LPR_HIDDEN; i++)
        proj[i] = (int16_t)lcg_next(4000);
    const LprMap mf = {feat, GOLD_WORLD_T, 1, LPR_FEAT, LPR_FEAT, 0.001f};
    const LprMap mp = {proj, GOLD_WORLD_T, 1, LPR_HIDDEN, LPR_HIDDEN, 0.002f};
    char text[LPR_TEXT_MAX], want[LPR_TEXT_MAX] = "";
    float per[LPR_STEPS];
    int glyphs = 0;
    const float conf = lpr_decode(&dec, &mf, &mp, text, per, &glyphs);
    /* The same, its streams joined at scales of their own (a recognizer
     * compiled stream by stream): the middle one stored at twice its values
     * and half the scale reads the same. */
    static int16_t feat2[GOLD_WORLD_T * LPR_FEAT], proj2[GOLD_WORLD_T * LPR_HIDDEN];
    for (int t = 0; t < GOLD_WORLD_T; t++) {
        const int k = t / LPR_STREAM == 1 ? 2 : 1;
        for (int c = 0; c < LPR_FEAT; c++)
            feat2[t * LPR_FEAT + c] = (int16_t)(feat[t * LPR_FEAT + c] * k);
        for (int c = 0; c < LPR_HIDDEN; c++)
            proj2[t * LPR_HIDDEN + c] = (int16_t)(proj[t * LPR_HIDDEN + c] * k);
    }
    static const float fs[3] = {0.001f, 0.0005f, 0.001f}, ps[3] = {0.002f, 0.001f, 0.002f};
    const LprMap mf2 = {feat2, GOLD_WORLD_T, 1, LPR_FEAT, LPR_FEAT, 0.001f, fs};
    const LprMap mp2 = {proj2, GOLD_WORLD_T, 1, LPR_HIDDEN, LPR_HIDDEN, 0.002f, ps};
    char text2[LPR_TEXT_MAX];
    const float conf2 = lpr_decode(&dec, &mf2, &mp2, text2, NULL, NULL);
    /* Not a whole number of streams: no read. */
    const LprMap odd = {feat, GOLD_WORLD_T - 1, 1, LPR_FEAT, LPR_FEAT, 0.001f};
    const LprMap odd_p = {proj, GOLD_WORLD_T - 1, 1, LPR_HIDDEN, LPR_HIDDEN, 0.002f};
    char none[LPR_TEXT_MAX];
    const float zero = lpr_decode(&dec, &odd, &odd_p, none, NULL, NULL);
    lpr_decoder_free(&dec);
    lpr_model_use(NULL);
    size_t used = 0;
    for (int i = 0; gold_world_tokens[i] >= 0 && used < sizeof want; i++)
        used += (size_t)snprintf(want + used, sizeof want - used, "%s",
            gold_world_chars[gold_world_tokens[i] - 3]);
    ASSERT_STR_EQ(want, text);
    ASSERT_IN_RANGE(gold_world_conf, conf, gold_world_conf * 1e-3f);
    ASSERT_STR_EQ(text, text2);
    ASSERT_IN_RANGE(conf, conf2, conf * 1e-5f);
    ASSERT_EQ(0.0f, zero);
    PASS();
}

/* An LPRG blob from the reference's LCG (lpr_golden.h). */
static uint8_t *lcg_region(int k, int s, int h, size_t *size) {
    const size_t floats = (size_t)h * s * LPR_FEAT + h + (size_t)k * h + k;
    uint8_t *blob = malloc(24 + floats * 4);
    if (!blob)
        return NULL;
    const uint32_t hdr[5] = {1, (uint32_t)k, LPR_FEAT, (uint32_t)s, (uint32_t)h};
    memcpy(blob, "LPRG", 4);
    memcpy(blob + 4, hdr, sizeof hdr);
    float *f = (float *)(void *)(blob + 24);
    lcg = 4242;
    for (int i = 0; i < h * s * LPR_FEAT; i++)
        *f++ = lcg_next(0.1);
    for (int i = 0; i < h; i++)
        *f++ = lcg_next(0.1);
    for (int i = 0; i < k * h; i++)
        *f++ = lcg_next(1.0);
    for (int i = 0; i < k; i++)
        *f++ = lcg_next(0.2);
    *size = 24 + floats * 4;
    return blob;
}

TEST country_head_matches_the_reference(void) {
    size_t size = 0;
    uint8_t *blob = lcg_region(GOLD_REGION_K, GOLD_REGION_S, GOLD_REGION_H, &size);
    ASSERT(blob);
    LprRegionHead head, wrong;
    const bool loaded = lpr_region_from_memory(&head, blob, size, GOLD_REGION_K);
    /* a head of another number of regions than the manifest names */
    const bool refused = !lpr_region_from_memory(&wrong, blob, size, GOLD_REGION_K + 1);
    /* dimensions whose product would wrap: refused before it is taken */
    uint8_t *bad = malloc(size);
    ASSERT(bad);
    bool wraps = true;
    for (int at = 8; at <= 20; at += 4) {
        memcpy(bad, blob, size);
        memset(bad + at, 0xff, 4);
        wraps &= !lpr_region_from_memory(&wrong, bad, size, GOLD_REGION_K);
    }
    /* a weight that is infinite: refused */
    memcpy(bad, blob, size);
    const float inf_w = INFINITY;
    memcpy(bad + size - 4, &inf_w, 4);
    const bool inf_refused = !lpr_region_from_memory(&wrong, bad, size, GOLD_REGION_K) && !wrong.blob;
    free(bad);
    free(blob);
    ASSERT(loaded);
    ASSERT(refused);
    ASSERT(wraps);
    ASSERT(inf_refused);
    enum { T = GOLD_REGION_S * LPR_STREAM };
    static int16_t feat[T * LPR_FEAT];
    lcg = 999;
    for (int i = 0; i < T * LPR_FEAT; i++)
        feat[i] = (int16_t)lcg_next(4000);
    const LprMap mf = {feat, T, 1, LPR_FEAT, LPR_FEAT, 0.001f};
    float p[LPR_REGIONS_MAX];
    ASSERT(lpr_region_probs(&head, &mf, p));
    for (int k = 0; k < GOLD_REGION_K; k++)
        ASSERT_IN_RANGE(gold_region_p[k], p[k], 1e-4f);
    /* each stream at a scale of its own: the last at twice its values, half
     * the scale, gives the same */
    static int16_t feat2[T * LPR_FEAT];
    float sc[GOLD_REGION_S], p2[LPR_REGIONS_MAX];
    for (int i = 0; i < T * LPR_FEAT; i++)
        feat2[i] = (int16_t)(feat[i] * (i / LPR_FEAT / LPR_STREAM == GOLD_REGION_S - 1 ? 2 : 1));
    for (int k = 0; k < GOLD_REGION_S; k++)
        sc[k] = k == GOLD_REGION_S - 1 ? 0.0005f : 0.001f;
    const LprMap mf2 = {feat2, T, 1, LPR_FEAT, LPR_FEAT, 0.001f, sc};
    ASSERT(lpr_region_probs(&head, &mf2, p2));
    for (int k = 0; k < GOLD_REGION_K; k++)
        ASSERT_IN_RANGE(p[k], p2[k], 1e-5f);
    /* two streams for a head of three: not its input */
    const LprMap two = {feat, 2 * LPR_STREAM, 1, LPR_FEAT, LPR_FEAT, 0.001f};
    ASSERT_FALSE(lpr_region_probs(&head, &two, p));
    lpr_region_free(&head);
    PASS();
}

/* A manifest as the reference exports it (lpr.export.manifest), cut down: a
 * world model's, with no formats of its own and a country head of three. */
static const char world_manifest[] =
    "{\"manifest_version\":1,\"region\":\"world\",\"chars\":[\"0\",\"1\",\"2\",\"3\",\"4\","
    "\"5\",\"6\",\"7\",\"8\",\"9\",\"A\",\"B\",\"C\",\"D\",\"E\",\"F\",\"G\",\"H\",\"J\",\"K\","
    "\"L\",\"N\",\"O\",\"P\",\"R\",\"S\",\"T\",\"X\",\"Z\",\"皖\",\"沪\"],\"formats\":[],"
    "\"feat_len\":384,\"region_head\":{\"file\":\"lpr_region.bin\",\"codes\":[\"nl\",\"de\","
    "\"cn\",\"it\"],\"code_formats\":{\"nl\":[\"nl\"],\"de\":[\"de\"],\"cn\":[\"cn\"]},"
    "\"formats\":[{\"country\":\"cn\",\"class_chars\":{\"P\":\"皖沪\",\"L\":\"ABCDEFGHJKLNPRSTXZ\","
    "\"X\":\"0123456789ABCDEFGHJKLNPRSTXZ\"},\"patterns\":[\"PLX{5}\",\"PLX{6}\"]},"
    "{\"country\":\"de\",\"class_chars\":{\"L\":\"ABCDEFGHJKLNOPRSTXZ\",\"D\":\"0123456789\"},"
    "\"patterns\":[\"L{2,5}D{1,4}\"],\"max_len\":9},"
    "{\"country\":\"nl\",\"class_chars\":{\"L\":\"ABCDEFGHJKLNOPRSTXZ\",\"D\":\"0123456789\"},"
    "\"patterns\":[\"D{2}L{3}D\",\"L{2}D{2}L{2}\"]}]}}";

TEST a_manifest_names_the_alphabet_formats_and_countries(void) {
    static LprModel m;
    ASSERT(lpr_model_from_json(&m, world_manifest));
    ASSERT_EQ(31, m.glyphs);
    ASSERT_EQ(4, m.regions);
    ASSERT_STR_EQ("it", m.region[3]);
    ASSERT_EQ(0u, m.region_sets[3]); /* no formats: any text fits it */
    lpr_model_use(&m);
    ASSERT_STR_EQ("nl", format_name("12ABC3"));
    ASSERT_STR_EQ("nl", format_name("AB12CD"));
    ASSERT_STR_EQ("de", format_name("ABC123"));
    ASSERT_STR_EQ("cn", format_name("皖A12345"));
    ASSERT_STR_EQ("cn", format_name("沪AD12345")); /* a green plate's eight */
    ASSERT_STR_EQ("", format_name("1234")); /* no format of the world's has it */
    ASSERT_STR_EQ("", format_name("A12345")); /* M is no glyph of this model */
    /* A country is the head's, weighed by the formats a text fits: NL's 40%
     * outweighs DE's 60% for a text only NL has (60% x 0.5 = 30%). */
    const float sum[4] = {0.8f, 1.2f, 0.0f, 0.0f};
    char code[LPR_REGION_CODE];
    uint8_t conf = 0;
    ASSERT(lpr_region_pick(&m, sum, 2, "12ABC3", code, &conf));
    ASSERT_STR_EQ("nl", code);
    ASSERT_EQ(57, conf);
    ASSERT(lpr_region_pick(&m, sum, 2, "ABC123", code, &conf)); /* DE's only */
    ASSERT_STR_EQ("de", code);
    ASSERT_EQ(75, conf);
    ASSERT_FALSE(lpr_region_pick(&m, sum, 0, "ABC123", code, &conf));
    ASSERT_STR_EQ("", code);
    /* A region the formats know nothing of keeps its probability whatever
     * the text: a new country reads before its formats are written. */
    const float it[4] = {0.1f, 0.1f, 0.0f, 0.8f};
    ASSERT(lpr_region_pick(&m, it, 1, "12ABC3", code, &conf));
    ASSERT_STR_EQ("it", code);
    /* The vote: a vehicle's country is its reads' together. */
    static LprVote v;
    lpr_vote_init(&v, 2, 0.95f, 10);
    const float nl[4] = {0.7f, 0.2f, 0.05f, 0.05f}, de[4] = {0.3f, 0.6f, 0.05f, 0.05f};
    char got[LPR_TEXT_MAX];
    LprLookInfo look = {.look = LPR_LOOK_READ, .text = "12ABC3", .conf = 0.8f, .low = 0.8f,
        .region = nl};
    lpr_vote_read(&v, 7, &look, 1000, got);
    look.region = de;
    lpr_vote_read(&v, 7, &look, 1100, got);
    ASSERT(lpr_vote_region(&v, 7, "12ABC3", code, &conf));
    ASSERT_STR_EQ("nl", code); /* 0.5 against 0.4 x 0.5 */
    ASSERT_FALSE(lpr_vote_region(&v, 8, "12ABC3", code, &conf));
    lpr_model_use(NULL);
    PASS();
}

TEST a_model_is_a_named_set_of_files(void) {
    static LprModel m;
    ASSERT(lpr_model_from_json(&m,
        "{\"name\":\"lpr-world-v2\",\"chars\":[\"A\",\"1\"],"
        "\"files\":{\"spotter\":\"lpr-spotter-v13b\",\"stn\":\"lpr-world-v2-stn\","
        "\"rec\":\"lpr-world-v2-rec\",\"decoder\":\"lpr-world-v2-dec.bin\","
        "\"region\":\"lpr-world-v2-region.bin\"},"
        "\"region_head\":{\"file\":\"other.bin\",\"codes\":[\"nl\",\"de\"]}}"));
    ASSERT_STR_EQ("lpr-world-v2", m.name);
    ASSERT_STR_EQ("lpr-spotter-v13b", m.spotter);
    ASSERT_STR_EQ("lpr-world-v2-stn", m.stn);
    ASSERT_STR_EQ("lpr-world-v2-rec", m.rec);
    ASSERT_STR_EQ("lpr-world-v2-dec.bin", m.decoder);
    ASSERT_STR_EQ("lpr-world-v2-region.bin", m.region_file); /* the set's, not the head's */
    /* a manifest from before sets were named: no files, the head's own */
    ASSERT(lpr_model_from_json(&m, "{\"chars\":[\"A\"],\"region_head\":{\"file\":\"h.bin\","
                                   "\"codes\":[\"nl\"]}}"));
    ASSERT_STR_EQ("", m.name);
    ASSERT_STR_EQ("", m.rec);
    ASSERT_STR_EQ("h.bin", m.region_file);
    /* nothing that leaves the model directory, and no set without its files */
    ASSERT_FALSE(lpr_model_from_json(&m, "{\"chars\":[\"A\"],\"files\":{\"spotter\":\"s\","
        "\"stn\":\"t\",\"rec\":\"../r\",\"decoder\":\"d\"}}"));
    ASSERT_FALSE(lpr_model_from_json(&m, "{\"chars\":[\"A\"],\"files\":{\"stn\":\"t\","
        "\"rec\":\"r\",\"decoder\":\"d\"}}"));
    ASSERT_FALSE(lpr_model_from_json(&m, "{\"name\":\"a/b\",\"chars\":[\"A\"]}"));
    ASSERT_FALSE(lpr_model_from_json(&m, "{\"chars\":[\"A\"],\"region_head\":{"
        "\"file\":\"/etc/x\",\"codes\":[\"nl\"]}}"));
    ASSERT(lpr_model_name_ok("lpr-world-v2", LPR_MODEL_NAME));
    ASSERT_FALSE(lpr_model_name_ok(".hidden", LPR_MODEL_NAME));
    ASSERT_FALSE(lpr_model_name_ok("..", LPR_MODEL_NAME));
    ASSERT_FALSE(lpr_model_name_ok("a b", LPR_MODEL_NAME));
    ASSERT_FALSE(lpr_model_name_ok("", LPR_MODEL_NAME));
    ASSERT_FALSE(lpr_model_name_ok("abcdef", 6));
    /* a model's manifest, told from the other .json beside it */
    char dir[] = "/tmp/lpr-set-XXXXXX", path[64];
    ASSERT(mkdtemp(dir));
    snprintf(path, sizeof path, "%s/set.json", dir);
    FILE *f = fopen(path, "w");
    fputs("{\"chars\":[\"A\"],\"files\":{\"rec\":\"r\"}}", f);
    fclose(f);
    ASSERT(lpr_model_is_set(path));
    unlink(path);
    snprintf(path, sizeof path, "%s/spot.json", dir);
    f = fopen(path, "w");
    fputs("{\"model\":{\"name\":\"lpr-spotter-v13b\",\"files\":{\"lpr-spotter-v13b.img\":\"0\"}}}", f);
    fclose(f);
    ASSERT_FALSE(lpr_model_is_set(path));
    unlink(path);
    snprintf(path, sizeof path, "%s/none.json", dir);
    ASSERT_FALSE(lpr_model_is_set(path));
    rmdir(dir);
    PASS();
}

TEST a_manifest_out_of_bounds_is_refused(void) {
    static LprModel m;
    /* a code that is not a country's */
    ASSERT_FALSE(lpr_model_from_json(&m, "{\"chars\":[\"A\"],\"region_head\":{\"codes\":[\"NL\"]}}"));
    ASSERT_FALSE(lpr_model_from_json(&m, "{\"chars\":[\"A\"],\"region_head\":{\"codes\":[\"n\\\"l\"]}}"));
    /* no alphabet, or not JSON */
    ASSERT_FALSE(lpr_model_from_json(&m, "{\"formats\":[]}"));
    ASSERT_FALSE(lpr_model_from_json(&m, "{\"chars\":"));
    /* a pattern of a class it does not have */
    ASSERT_FALSE(lpr_model_from_json(&m, "{\"chars\":[\"A\"],\"formats\":[{\"country\":\"x\","
                                         "\"class_chars\":{\"L\":\"A\"},\"patterns\":[\"LQ\"]}]}"));
    /* more glyphs than this build reads */
    char big[4096] = "{\"chars\":[";
    for (int i = 0; i <= LPR_GLYPHS_MAX; i++)
        snprintf(big + strlen(big), sizeof big - strlen(big), "%s\"%c%c\"", i ? "," : "",
            'A' + i / 26, 'a' + i % 26);
    snprintf(big + strlen(big), sizeof big - strlen(big), "]}");
    ASSERT_FALSE(lpr_model_from_json(&m, big));
    ASSERT(lpr_model_from_json(&m, "{\"chars\":[\"A\",\"1\"]}"));
    ASSERT_EQ(0, m.regions);
    /* a JSON value of the wrong kind where a list or a name goes */
    static const char *const wrong[] = {
        "{\"chars\":[\"A\"],\"formats\":[{\"country\":null,\"class_chars\":{\"L\":\"A\"},"
        "\"patterns\":[\"L\"]}]}",
        "{\"chars\":[\"A\"],\"formats\":[{\"country\":\"\",\"class_chars\":{\"L\":\"A\"},"
        "\"patterns\":[\"L\"]}]}",
        "{\"chars\":[\"A\"],\"formats\":{}}",
        "{\"chars\":[\"A\"],\"formats\":null}",
        "{\"chars\":[1]}",
        "{\"chars\":[\"A\"],\"region_head\":{\"codes\":[\"nl\"],\"formats\":\"nl\"}}",
        "{\"chars\":[\"A\"],\"region_head\":{\"codes\":[\"nl\"],\"code_formats\":[]}}",
        "{\"chars\":[\"A\"],\"region_head\":{\"codes\":[\"nl\"],\"code_formats\":{\"nl\":\"nl\"}}}",
        "{\"chars\":[\"A\"],\"region_head\":[]}",
        "{\"chars\":[\"A\"],\"formats\":[{\"country\":\"x\",\"class_chars\":{\"L\":\"A\"},"
        "\"patterns\":[\"L\"],\"max_len\":-3}]}",
    };
    for (size_t i = 0; i < sizeof wrong / sizeof *wrong; i++)
        ASSERT_FALSE(lpr_model_from_json(&m, wrong[i]));
    /* repeat counts: none longer than a plate, none that wraps */
    static const char *const counts[] = {"L{2147483647}", "L{4294967297}", "L{1,99}", "L{0}",
        "L{-1}", "L{,2}", "L{2", "L{3,2}"};
    for (size_t i = 0; i < sizeof counts / sizeof *counts; i++) {
        char j[256];
        snprintf(j, sizeof j, "{\"chars\":[\"A\"],\"formats\":[{\"country\":\"x\","
            "\"class_chars\":{\"L\":\"A\"},\"patterns\":[\"%s\"]}]}", counts[i]);
        ASSERT_FALSE(lpr_model_from_json(&m, j));
    }
    /* a country's code is ISO 3166's: two letters, a subdivision after */
    static const char *const codes[] = {"n1", "nl-", "nl-abcd", "nl_x", "n", "1l"};
    for (size_t i = 0; i < sizeof codes / sizeof *codes; i++)
        ASSERT_FALSE(lpr_region_code_ok(codes[i]));
    ASSERT(lpr_region_code_ok("nl"));
    ASSERT(lpr_region_code_ok("cn-ah"));
    ASSERT(lpr_region_code_ok("ru-77"));
    PASS();
}

/* A text as read that fits one country's format is that format's: another
 * that fits it only with a 0 taken for an O does not rewrite it, and where
 * only such fits are, a position is put right only where they agree. */
TEST a_text_as_read_keeps_its_format(void) {
    static LprModel m;
    ASSERT(lpr_model_from_json(&m,
        "{\"chars\":[\"0\",\"1\",\"2\",\"3\",\"A\",\"B\",\"O\"],\"formats\":["
        "{\"country\":\"x\",\"class_chars\":{\"L\":\"ABO\",\"D\":\"0123\"},\"patterns\":[\"L{3}D{3}\"]},"
        "{\"country\":\"y\",\"class_chars\":{\"L\":\"ABO\",\"D\":\"0123\"},\"patterns\":[\"L{2}D{4}\"]}]}"));
    enum { A = 4, B = 5, O = 6 };
    char shape[LPR_STEPS];
    const int ab0123[] = {A, B, 0, 1, 2, 3}, abo123[] = {A, B, O, 1, 2, 3},
              abo12o[] = {A, B, O, 1, 2, O};
    ASSERT_EQ(1, lpr_model_match(&m, ab0123, 6, m.known, true, shape)); /* y's as read */
    ASSERT_EQ('D', shape[2]);
    ASSERT_EQ(0, lpr_model_match(&m, abo123, 6, m.known, true, shape)); /* x's as read */
    ASSERT_EQ('L', shape[2]);
    /* both only with an O for a 0: they disagree on the third, agree on the last */
    ASSERT_EQ(0, lpr_model_match(&m, abo12o, 6, m.known, true, shape));
    ASSERT_EQ('?', shape[2]);
    ASSERT_EQ('D', shape[5]);
    ASSERT_EQ(-1, lpr_model_match(&m, abo12o, 6, m.known, false, NULL));
    PASS();
}

/* The plates a camera confirmed are kept whatever model it reads with now:
 * one of another alphabet is history, not a corrupt file. */
TEST known_plates_outlive_a_model(void) {
    lpr_model_use(NULL); /* the first models': no Chinese glyph */
    char path[] = "/tmp/lpr-known-XXXXXX";
    const int fd = mkstemp(path);
    ASSERT(fd >= 0);
    FILE *f = fdopen(fd, "w");
    fputs("皖A12345 3 100 200\nA123BC77 2 100 300\n", f);
    fclose(f);
    lpr_known_clear();
    const bool loaded = lpr_known_load(path);
    unlink(path);
    ASSERT(loaded);
    ASSERT_EQ(3, lpr_known_seen("皖A12345"));
    ASSERT_EQ(2, lpr_known_seen("A123BC77"));
    lpr_known_clear();
    PASS();
}

/* What the overlay sizes a board by is the model's alphabet, copied: the
 * builtin's before any is in use, the one in use's after. */
TEST the_alphabet_is_published_whole(void) {
    static LprModel m;
    char a[LPR_ALPHABET_MAX];
    lpr_model_use(NULL);
    ASSERT_FALSE(lpr_model_published(a, sizeof a));
    ASSERT(lpr_model_from_json(&m, world_manifest));
    lpr_model_use(&m);
    ASSERT(lpr_model_published(a, sizeof a));
    ASSERT(strstr(a, "皖沪"));
    ASSERT_FALSE(lpr_model_published(a, 8)); /* too small: nothing, not part */
    lpr_model_use(NULL);
    ASSERT_FALSE(lpr_model_published(a, sizeof a));
    PASS();
}

/* --- The spotter ---------------------------------------------------------- */

#define S8_W  (LPR_SPOT_W / 8)
#define S8_H  (LPR_SPOT_H / 8)
#define S16_W (LPR_SPOT_W / 16)
#define S16_H (LPR_SPOT_H / 16)
#define PITCH 10 /* 8 channels and two of padding */

static int16_t s8[S8_W * S8_H * PITCH], s16[S16_W * S16_H * PITCH];

static void quiet(void) {
    for (int i = 0; i < S8_W * S8_H; i++)
        s8[i * PITCH] = -10000; /* objectness -10 at scale 0.001 */
    for (int i = 0; i < S16_W * S16_H; i++)
        s16[i * PITCH] = -10000;
}

static void put(int16_t *m, int w, int gx, int gy, float obj, float dx,
    float dy, float pw, float ph, float theta, int stride) {
    int16_t *e = m + (gy * w + gx) * PITCH;
    e[0] = (int16_t)lrintf(obj * 1000);
    e[1] = (int16_t)lrintf(dx * 1000);
    e[2] = (int16_t)lrintf(dy * 1000);
    e[3] = (int16_t)lrintf(logf(pw / stride) * 1000);
    e[4] = (int16_t)lrintf(logf(ph / stride) * 1000);
    e[5] = (int16_t)lrintf(sinf(2 * theta) * 1000);
    e[6] = (int16_t)lrintf(cosf(2 * theta) * 1000);
}

TEST spotter_decodes_and_suppresses(void) {
    const LprMap m8 = {s8, S8_W, S8_H, 8, PITCH, 0.001f};
    const LprMap m16 = {s16, S16_W, S16_H, 8, PITCH, 0.001f};
    LprPlate p[LPR_MAX_PLATES];
    quiet();
    ASSERT_EQ(0, lpr_spot_decode(&m8, &m16, LPR_SPOT_SCORE, LPR_SPOT_NMS, p,
                     LPR_MAX_PLATES));
    /* One plate seen at both scales, a second elsewhere at stride 16. */
    put(s8, S8_W, 20, 10, 3.0f, 0.25f, -0.1f, 48, 12, 0.1f, 8);
    put(s16, S16_W, 10, 5, 1.0f, -0.125f, -0.3f, 46, 12, 0.1f, 16);
    put(s16, S16_W, 3, 12, 2.0f, 0, 0, 40, 10, 0, 16);
    const int n = lpr_spot_decode(&m8, &m16, LPR_SPOT_SCORE, LPR_SPOT_NMS, p,
        LPR_MAX_PLATES);
    ASSERT_EQ(2, n);
    ASSERT_IN_RANGE(1 / (1 + expf(-3.0f)), p[0].score, 1e-3f);
    ASSERT_IN_RANGE((20 + 0.5f + 0.25f) * 8, p[0].cx, 0.05f);
    ASSERT_IN_RANGE((10 + 0.5f - 0.1f) * 8, p[0].cy, 0.05f);
    ASSERT_IN_RANGE(48, p[0].w, 0.2f);
    ASSERT_IN_RANGE(12, p[0].h, 0.1f);
    ASSERT_IN_RANGE(0.1f, p[0].theta, 2e-3f);
    ASSERT_IN_RANGE(3.5f * 16, p[1].cx, 0.05f);
    /* TL is up and left of BR. */
    ASSERT(p[0].quad[0] < p[0].quad[4] && p[0].quad[1] < p[0].quad[5]);
    /* Below the threshold is nothing. */
    ASSERT_EQ(0, lpr_spot_decode(&m8, &m16, 0.99f, LPR_SPOT_NMS, p,
                     LPR_MAX_PLATES));
    PASS();
}

TEST halving_averages_each_block(void) {
    uint8_t y[8 * 4], uv[8 * 2], out[4 * 2 * 3 / 2];
    for (int i = 0; i < 32; i++)
        y[i] = (uint8_t)(i * 3);
    for (int i = 0; i < 16; i++)
        uv[i] = (uint8_t)(100 + i);
    lpr_nv12_half(y, 8, uv, 8, 8, 4, out);
    ASSERT_EQ((0 + 3 + 24 + 27 + 2) / 4, out[0]);
    ASSERT_EQ((2 * 3 + 3 * 3 + 10 * 3 + 11 * 3 + 2) / 4, out[1]);
    /* U of the first block of 4x2 chroma: bytes 0, 2, 8, 10. */
    ASSERT_EQ((100 + 102 + 108 + 110 + 2) / 4, out[8]);
    ASSERT_EQ((101 + 103 + 109 + 111 + 2) / 4, out[9]);
    PASS();
}

/* --- Formats and votes ---------------------------------------------------- */

/* The name of the format list `text` fits, "" for none. */
static const char *format_name(const char *text) {
    const int f = lpr_format(text);
    return f < 0 ? "" : lpr_model_current()->set[f];
}

TEST formats_are_told_apart(void) {
    lpr_model_use(NULL); /* the first models' */
    ASSERT_STR_EQ("ru", format_name("A123BC77"));
    ASSERT_STR_EQ("ru", format_name("X001XX799"));
    ASSERT_STR_EQ("", format_name("I123BC77")); /* I is no RU letter */
    ASSERT_STR_EQ("", format_name("A123BC7"));
    ASSERT_STR_EQ("su", format_name("Ж1234ЛП"));
    ASSERT_STR_EQ("su", format_name("A1234BC"));
    ASSERT_STR_EQ("", format_name(""));
    ASSERT_STR_EQ("", format_name("A12?BC77"));
    PASS();
}

/* A read with its least sure glyph given. */
static int vote_read(LprVote *v, uint32_t key, const char *text, float conf,
    float low, uint64_t now_ms, char got[LPR_TEXT_MAX]) {
    const LprLookInfo look = {.look = LPR_LOOK_READ, .text = text, .conf = conf, .low = low};
    return lpr_vote_read(v, key, &look, now_ms, got);
}

TEST votes_confirm_once_and_then_stop(void) {
    static LprVote v;
    char got[LPR_TEXT_MAX];
    lpr_vote_init(&v, 2, 0.95f, 6);
    ASSERT(lpr_vote_wants(&v, 7));
    ASSERT_FALSE(lpr_vote_add(&v, 7, "A123BC77", 0.6f, 100, got));
    ASSERT_FALSE(lpr_vote_add(&v, 7, "A128BC77", 0.5f, 200, got));
    ASSERT(lpr_vote_add(&v, 7, "A123BC77", 0.7f, 300, got));
    ASSERT_STR_EQ("A123BC77", got);
    ASSERT_FALSE(lpr_vote_wants(&v, 7));
    ASSERT_FALSE(lpr_vote_add(&v, 7, "A123BC77", 0.9f, 400, got));
    /* One read this sure is enough; another vehicle is apart. */
    ASSERT(lpr_vote_add(&v, 9, "X001XX799", 0.97f, 400, got));
    ASSERT_STR_EQ("X001XX799", got);
    PASS();
}

/* What a person checking a plate sees agreed: the reads of the text that
 * won, not of the one that lost. */
TEST a_confirmed_plate_keeps_the_reads_that_agreed(void) {
    static LprVote v;
    char got[LPR_TEXT_MAX];
    lpr_vote_init(&v, 2, 0.95f, 6);
    ASSERT_EQ(NULL, lpr_vote_confirmed(&v, 7));
    lpr_vote_add(&v, 7, "A123BC77", 0.61f, 100, got);
    lpr_vote_add(&v, 7, "A128BC77", 0.5f, 200, got);
    ASSERT_EQ(NULL, lpr_vote_confirmed(&v, 7)); /* not yet */
    ASSERT(lpr_vote_add(&v, 7, "A123BC77", 0.73f, 300, got));
    const LprCandidate *c = lpr_vote_confirmed(&v, 7);
    ASSERT(c);
    ASSERT_STR_EQ("A123BC77", c->text);
    ASSERT_EQ(2, c->reads);
    ASSERT_EQ(100, c->at_ms[0]);
    ASSERT_EQ(300, c->at_ms[1]);
    ASSERT_EQ(61, c->conf[0]);
    ASSERT_EQ(73, c->conf[1]);
    /* one read sure enough on its own */
    ASSERT(lpr_vote_add(&v, 9, "X001XX799", 0.97f, 400, got));
    c = lpr_vote_confirmed(&v, 9);
    ASSERT(c && c->reads == 1 && c->conf[0] == 97);
    ASSERT_EQ(NULL, lpr_vote_confirmed(&v, 0));

    /* More reads than slots: a text of no known format takes twice the
     * votes at half weight, so ten reads at 50% are what confirm it. The
     * deciding read is in the last slot, and the count is the true one. */
    lpr_vote_init(&v, 4, 0.99f, 40);
    uint64_t decided = 0;
    for (int i = 0; i < 20 && !lpr_vote_confirmed(&v, 11); i++) {
        decided = 1000 + i;
        vote_read(&v, 11, "AB1234", 0.5f, 0.9f, decided, got);
    }
    c = lpr_vote_confirmed(&v, 11);
    ASSERT(c);
    ASSERT_STR_EQ("AB1234", c->text);
    ASSERT_EQ(10, c->reads);
    ASSERT_EQ(1000, c->at_ms[0]);
    ASSERT_EQ(decided, c->at_ms[LPR_AGREE_MAX - 1]); /* the deciding read */
    ASSERT_EQ(1009, decided);
    ASSERT_EQ(50, c->conf[LPR_AGREE_MAX - 1]);
    PASS();
}

TEST unknown_formats_take_longer_and_vehicles_give_up(void) {
    static LprVote v;
    char got[LPR_TEXT_MAX];
    lpr_vote_init(&v, 2, 0.95f, 5);
    ASSERT_FALSE(lpr_vote_add(&v, 3, "AB1234", 0.99f, 0, got));
    ASSERT_FALSE(lpr_vote_add(&v, 3, "AB1234", 0.99f, 1, got));
    ASSERT_FALSE(lpr_vote_add(&v, 3, "AB1234", 0.99f, 2, got));
    ASSERT(lpr_vote_add(&v, 3, "AB1234", 0.99f, 3, got));
    /* Reads that never agree end in giving up. */
    const char *noise[] = {"A111AA11", "B222BB22", "C333CC33", "E444EE44",
        "H555HH55"};
    for (int i = 0; i < 5; i++)
        ASSERT_FALSE(lpr_vote_add(&v, 4, noise[i], 0.5f, 10 + i, got));
    ASSERT_FALSE(lpr_vote_wants(&v, 4));
    /* And forgetting it makes it new again. */
    lpr_vote_expire(&v, 100000, 5000);
    ASSERT(lpr_vote_wants(&v, 4));
    PASS();
}

/* --- Where to look next ---------------------------------------------------- */

#define MW 3840
#define MH 2160

static AnalyticsEvent objects_with(int n, const AnalyticsRect *r) {
    AnalyticsEvent e = {.source = ASRC_OBJECT, .active = n > 0,
        .frame_w = MW, .frame_h = MH};
    for (int i = 0; i < n; i++) {
        analytics_event_add(&e, r[i].x, r[i].y, r[i].w, r[i].h, r[i].cls, 50);
        e.rect[i].id = r[i].id;
    }
    return e;
}

static AnalyticsEvent motion_at(int x, int y, int w, int h) {
    AnalyticsEvent e = {.source = ASRC_MOTION, .active = w > 0,
        .frame_w = MW, .frame_h = MH};
    if (w > 0)
        analytics_event_add(&e, x, y, w, h, ACLASS_UNKNOWN, 0);
    return e;
}

TEST a_moving_unread_vehicle_is_aimed_at(void) {
    static LprSched s;
    lpr_sched_init(&s, 192, true, 2, 0.9f, 8);
    const AnalyticsRect car = {1000, 900, 800, 500, ACLASS_VEHICLE, 0, 7};
    AnalyticsEvent o = objects_with(1, &car), m = motion_at(1200, 1000, 300, 300);
    LprAim a;
    ASSERT(lpr_schedule(&s, &o, &m, MW, MH, 1000, &a));
    ASSERT_EQ(7, a.key);
    ASSERT_FALSE(a.fallback);
    /* 13:8, holding the car, inside the picture. */
    ASSERT_IN_RANGE(13.0f / 8, (float)a.roi.w / a.roi.h, 0.01f);
    ASSERT(a.roi.x <= car.x && a.roi.x + a.roi.w >= car.x + car.w);
    ASSERT(a.roi.y <= car.y && a.roi.y + a.roi.h >= car.y + car.h);
    ASSERT(a.roi.x >= 0 && a.roi.y >= 0 && a.roi.x + a.roi.w <= MW &&
           a.roi.y + a.roi.h <= MH);
    PASS();
}

TEST a_still_scene_costs_no_looks(void) {
    static LprSched s;
    lpr_sched_init(&s, 192, true, 2, 0.9f, 8);
    const AnalyticsRect car = {1000, 900, 800, 500, ACLASS_VEHICLE, 0, 7};
    AnalyticsEvent o = objects_with(1, &car), still = motion_at(0, 0, 0, 0);
    LprAim a;
    /* Parked, nothing moving: not looked at, and no fallback either. */
    for (int f = 0; f < 20; f++)
        ASSERT_FALSE(lpr_schedule(&s, &o, &still, MW, MH, 1000 + f * 200, &a));
    /* Motion elsewhere does not wake it. */
    AnalyticsEvent far = motion_at(3000, 100, 200, 200);
    ASSERT_FALSE(lpr_schedule(&s, &o, &far, MW, MH, 6000, &a) && !a.fallback);
    /* Without a motion source every unread vehicle is a candidate. */
    ASSERT(lpr_schedule(&s, &o, NULL, MW, MH, 7000, &a));
    ASSERT_EQ(7, a.key);
    PASS();
}

TEST read_or_small_vehicles_are_not_looked_at(void) {
    static LprSched s;
    char got[LPR_TEXT_MAX];
    lpr_sched_init(&s, 192, false, 2, 0.9f, 8);
    const AnalyticsRect cars[2] = {
        {1000, 900, 800, 500, ACLASS_VEHICLE, 0, 7},
        {3000, 900, 100, 60, ACLASS_VEHICLE, 0, 8}, /* too small */
    };
    AnalyticsEvent o = objects_with(2, cars), m = motion_at(0, 0, MW, MH);
    LprAim a;
    ASSERT(lpr_vote_add(&s.vote, 7, "A123BC77", 0.99f, 900, got));
    ASSERT_FALSE(lpr_schedule(&s, &o, &m, MW, MH, 1000, &a));
    /* People are not vehicles; untracked boxes have no plate to vote on. */
    const AnalyticsRect other[2] = {
        {100, 100, 400, 800, ACLASS_HUMAN, 0, 9},
        {1000, 900, 800, 500, ACLASS_VEHICLE, 0, 0},
    };
    o = objects_with(2, other);
    ASSERT_FALSE(lpr_schedule(&s, &o, &m, MW, MH, 1200, &a));
    PASS();
}

TEST two_cars_share_the_port(void) {
    static LprSched s;
    lpr_sched_init(&s, 192, false, 2, 0.9f, 8);
    const AnalyticsRect cars[2] = {
        {200, 900, 900, 500, ACLASS_VEHICLE, 0, 3},
        {2000, 900, 600, 400, ACLASS_VEHICLE, 0, 4},
    };
    AnalyticsEvent o = objects_with(2, cars), m = motion_at(0, 0, MW, MH);
    LprAim a;
    char got[LPR_TEXT_MAX];
    ASSERT(lpr_schedule(&s, &o, &m, MW, MH, 1000, &a));
    ASSERT_EQ(3, a.key); /* the larger first */
    lpr_vote_add(&s.vote, 3, "A111AA11", 0.5f, 1000, got);
    ASSERT(lpr_schedule(&s, &o, &m, MW, MH, 1200, &a));
    ASSERT_EQ(4, a.key); /* then the one read less */
    PASS();
}

TEST motion_without_a_vehicle_falls_back(void) {
    static LprSched s;
    lpr_sched_init(&s, 192, true, 2, 0.9f, 8);
    AnalyticsEvent none = objects_with(0, NULL);
    AnalyticsEvent m = motion_at(1500, 1200, 600, 400);
    LprAim a;
    /* One frame of motion is not enough; the second is. */
    ASSERT_FALSE(lpr_schedule(&s, &none, &m, MW, MH, 1000, &a));
    ASSERT(lpr_schedule(&s, &none, &m, MW, MH, 1200, &a));
    ASSERT(a.fallback);
    /* Above every track id, so no vehicle ever shares its vote. */
    ASSERT(a.key >= LPR_FALLBACK_KEY && a.key > 0xffff);
    /* At most every 400 ms. */
    ASSERT_FALSE(lpr_schedule(&s, &none, &m, MW, MH, 1400, &a));
    ASSERT(lpr_schedule(&s, &none, &m, MW, MH, 1700, &a));
    /* Off, it never does. */
    static LprSched off;
    lpr_sched_init(&off, 192, false, 2, 0.9f, 8);
    for (int f = 0; f < 5; f++)
        ASSERT_FALSE(lpr_schedule(&off, &none, &m, MW, MH, 1000 + f * 500, &a));
    PASS();
}

TEST a_vehicle_in_view_keeps_its_vote(void) {
    static LprSched s;
    char got[LPR_TEXT_MAX];
    lpr_sched_init(&s, 192, false, 2, 0.9f, 0);
    const AnalyticsRect car = {1000, 900, 800, 500, ACLASS_VEHICLE, 0, 7};
    AnalyticsEvent o = objects_with(1, &car), m = motion_at(0, 0, MW, MH);
    LprAim a;
    ASSERT(lpr_vote_add(&s.vote, 7, "A123BC77", 0.99f, 1000, got));
    /* Parked in view for a minute, moving now and then: looked at again
     * once a re-check is due, and the same plate is never published
     * twice. */
    int looks = 0;
    for (uint64_t t = 2000; t < 62000; t += 500) {
        if (!lpr_schedule(&s, &o, &m, MW, MH, t, &a))
            continue;
        looks++;
        ASSERT_EQ(7, a.key);
        ASSERT_FALSE(lpr_vote_add(&s.vote, 7, "A123BC77", 0.99f, t, got));
    }
    /* One look a re-check, as one read this sure confirms. */
    ASSERT(looks >= 1 && looks <= 60000 / LPR_RECHECK_MS);
    PASS();
}

/* The tracker keeps an id when one car takes another's place before the
 * track is lost: the lab's SSC378DE, a car swapped for another in the same
 * place, kept track 1, and the second car was never looked at while the
 * first car's vote stood. */
TEST a_new_car_under_the_same_track_is_read(void) {
    static LprSched s;
    char got[LPR_TEXT_MAX];
    lpr_sched_init(&s, 192, false, 2, 0.99f, 0);
    const AnalyticsRect car = {1000, 900, 800, 500, ACLASS_VEHICLE, 0, 1};
    AnalyticsEvent o = objects_with(1, &car), m = motion_at(0, 0, MW, MH);
    LprAim a;
    ASSERT(lpr_schedule(&s, &o, &m, MW, MH, 1000, &a));
    ASSERT_FALSE(lpr_vote_add(&s.vote, 1, "X199AX977", 0.9f, 1000, got));
    ASSERT(lpr_vote_add(&s.vote, 1, "X199AX977", 0.9f, 1300, got));
    ASSERT_STR_EQ("X199AX977", got);
    /* Not before the re-check... */
    ASSERT_FALSE(lpr_schedule(&s, &o, &m, MW, MH, 1300 + LPR_RECHECK_MS - 1, &a));
    /* ...then the next car's plate, under track 1 still. */
    ASSERT(lpr_schedule(&s, &o, &m, MW, MH, 1300 + LPR_RECHECK_MS, &a));
    ASSERT_EQ(1, a.key);
    ASSERT_FALSE(lpr_vote_add(&s.vote, 1, "A666EX190", 0.9f, 11400, got));
    ASSERT(lpr_vote_add(&s.vote, 1, "A666EX190", 0.9f, 11600, got));
    ASSERT_STR_EQ("A666EX190", got);
    PASS();
}

/* A vehicle given up on (side on, no plate to see) is tried again later: it
 * may turn. */
TEST a_vehicle_given_up_on_is_tried_again_later(void) {
    static LprSched s;
    char got[LPR_TEXT_MAX];
    lpr_sched_init(&s, 192, false, 1, 0.99f, 4);
    for (int i = 0; i < 4; i++)
        lpr_vote_add(&s.vote, 3, "", 0, 100 + (uint64_t)i, got);
    ASSERT_FALSE(lpr_vote_wants(&s.vote, 3));
    lpr_vote_recheck(&s.vote, 3, (LprRect){0}, 103 + LPR_RECHECK_MS - 1);
    ASSERT_FALSE(lpr_vote_wants(&s.vote, 3));
    lpr_vote_recheck(&s.vote, 3, (LprRect){0}, 103 + LPR_RECHECK_MS);
    ASSERT(lpr_vote_wants(&s.vote, 3));
    ASSERT(lpr_vote_add(&s.vote, 3, "B225BB71", 0.9f, 20000, got));
    PASS();
}

/* A parked car is not another car: while its box stands where it was last
 * looked at, it is read again after 10 s, then 20 s, 40 s ... up to 5 min,
 * not every 10 s for ever; the moment it moves, after 10 s
 * again. */
TEST a_parked_car_is_read_again_ever_more_seldom(void) {
    static LprSched s;
    char got[LPR_TEXT_MAX];
    lpr_sched_init(&s, 192, false, 1, 0.99f, 4);
    const LprRect parked = {460, 1030, 2690, 1750};
    uint64_t t = 1000;
    uint32_t waited[8];
    for (int round = 0; round < 8; round++) {
        /* Side on: its looks find no plate, and it is given up on. */
        int looks = 0;
        while (lpr_vote_wants(&s.vote, 7) && looks < 20) {
            lpr_vote_aimed(&s.vote, 7, parked, t);
            lpr_vote_add(&s.vote, 7, "", 0, t, got);
            t += 1000;
            looks++;
        }
        ASSERT_FALSE(lpr_vote_wants(&s.vote, 7));
        const uint64_t done = t - 1000;
        uint64_t when = done;
        while (!lpr_vote_wants(&s.vote, 7) && when < done + 10 * LPR_RECHECK_MAX_MS) {
            when += 1000;
            lpr_vote_seen(&s.vote, 7, when);
            lpr_vote_recheck(&s.vote, 7, parked, when);
        }
        waited[round] = (uint32_t)(when - done);
        t = when;
    }
    ASSERT_EQ_FMT(10000u, waited[0], "%u");
    ASSERT_EQ_FMT(20000u, waited[1], "%u");
    ASSERT_EQ_FMT(40000u, waited[2], "%u");
    ASSERT_EQ_FMT((uint32_t)LPR_RECHECK_MAX_MS, waited[7], "%u");
    /* At a gate one car leaves and the next stops where it stood, under the
     * same track id: its box moves for a moment, then stands where the old
     * one's did. That is read again 10 s after, not after the parked car's
     * 5 min. */
    {
        for (int i = 0; i < 20 && lpr_vote_wants(&s.vote, 7); i++) {
            lpr_vote_aimed(&s.vote, 7, parked, t);
            lpr_vote_add(&s.vote, 7, "", 0, t, got);
        }
        ASSERT_FALSE(lpr_vote_wants(&s.vote, 7));
        const uint64_t done = t;
        const LprRect passing = {900, 1030, 2690, 1750};
        lpr_vote_seen(&s.vote, 7, done + 2000);
        lpr_vote_recheck(&s.vote, 7, passing, done + 2000);   /* too soon, but seen moving */
        ASSERT_FALSE(lpr_vote_wants(&s.vote, 7));
        lpr_vote_seen(&s.vote, 7, done + LPR_RECHECK_MS);
        lpr_vote_recheck(&s.vote, 7, parked, done + LPR_RECHECK_MS);
        ASSERT(lpr_vote_wants(&s.vote, 7));
        t = done + LPR_RECHECK_MS;
        for (int i = 0; i < 20 && lpr_vote_wants(&s.vote, 7); i++) {
            lpr_vote_aimed(&s.vote, 7, parked, t);
            lpr_vote_add(&s.vote, 7, "", 0, t, got);
        }
    }
    /* It drives off: read again 10 s after, not 5 min. */
    for (int i = 0; i < 20 && lpr_vote_wants(&s.vote, 7); i++) {
        lpr_vote_aimed(&s.vote, 7, parked, t);
        lpr_vote_add(&s.vote, 7, "", 0, t, got);
    }
    const LprRect left = {1400, 1030, 2690, 1750};
    lpr_vote_seen(&s.vote, 7, t + LPR_RECHECK_MS);
    lpr_vote_recheck(&s.vote, 7, left, t + LPR_RECHECK_MS);
    ASSERT(lpr_vote_wants(&s.vote, 7));
    PASS();
}

/* A parked car's re-check is quiet (lpr_vote_quiet): its reads wait for the
 * camera's own keyframes. A new vehicle, or the parked one moving, is not. */
TEST a_parked_cars_recheck_asks_the_camera_nothing(void) {
    static LprSched s;
    char got[LPR_TEXT_MAX];
    lpr_sched_init(&s, 192, false, 1, 0.99f, 4);
    const LprRect parked = {460, 1030, 2690, 1750}, jitter = {466, 1032, 2684, 1748};
    uint64_t t = 1000;
    ASSERT_FALSE(lpr_vote_quiet(&s.vote, 7, parked));   /* not known yet */
    for (int i = 0; i < 20 && lpr_vote_wants(&s.vote, 7); i++, t += 1000) {
        lpr_vote_aimed(&s.vote, 7, parked, t);
        lpr_vote_add(&s.vote, 7, "", 0, t, got);
    }
    ASSERT_FALSE(lpr_vote_quiet(&s.vote, 7, parked));   /* finished, not re-checked */
    lpr_vote_seen(&s.vote, 7, t + LPR_RECHECK_MS);
    lpr_vote_recheck(&s.vote, 7, parked, t + LPR_RECHECK_MS);
    ASSERT(lpr_vote_wants(&s.vote, 7));
    ASSERT(lpr_vote_quiet(&s.vote, 7, jitter));         /* re-checked standing still */
    /* It drives off: the re-check is no longer quiet, for good. */
    const LprRect left = {1400, 1030, 2690, 1750};
    ASSERT_FALSE(lpr_vote_quiet(&s.vote, 7, left));
    ASSERT_FALSE(lpr_vote_quiet(&s.vote, 7, parked));
    /* A re-check of one that moved since it finished is not quiet either. */
    for (int i = 0; i < 20 && lpr_vote_wants(&s.vote, 7); i++, t += 1000) {
        lpr_vote_aimed(&s.vote, 7, left, t);
        lpr_vote_add(&s.vote, 7, "", 0, t, got);
    }
    lpr_vote_seen(&s.vote, 7, t + 2000);
    lpr_vote_recheck(&s.vote, 7, parked, t + 2000);
    lpr_vote_seen(&s.vote, 7, t + LPR_RECHECK_MS + 2000);
    lpr_vote_recheck(&s.vote, 7, parked, t + LPR_RECHECK_MS + 2000);
    ASSERT(lpr_vote_wants(&s.vote, 7));
    ASSERT_FALSE(lpr_vote_quiet(&s.vote, 7, parked));
    PASS();
}

/* The fallback's key stays while motion goes on, as at a busy gate: the
 * next car there is read all the same. */
TEST the_fallback_reads_the_next_plate_at_a_busy_gate(void) {
    static LprSched s;
    char got[LPR_TEXT_MAX];
    lpr_sched_init(&s, 192, true, 1, 0.99f, 0);
    AnalyticsEvent none = objects_with(0, NULL);
    AnalyticsEvent m = motion_at(1500, 1200, 600, 400);
    LprAim a;
    ASSERT_FALSE(lpr_schedule(&s, &none, &m, MW, MH, 1000, &a));
    ASSERT(lpr_schedule(&s, &none, &m, MW, MH, 1200, &a));
    ASSERT(lpr_vote_add(&s.vote, a.key, "X199AX977", 0.9f, 1200, got));
    const uint32_t key = a.key;
    ASSERT_FALSE(lpr_schedule(&s, &none, &m, MW, MH, 2000, &a));
    ASSERT(lpr_schedule(&s, &none, &m, MW, MH, 1200 + LPR_RECHECK_MS, &a));
    ASSERT_EQ(key, a.key);
    ASSERT(lpr_vote_add(&s.vote, a.key, "A666EX190", 0.9f, 11300, got));
    PASS();
}

TEST a_busy_scene_keeps_the_votes_of_vehicles_in_view(void) {
    static LprSched s;
    char got[LPR_TEXT_MAX];
    lpr_sched_init(&s, 10, false, 1, 0.9f, 0);
    const AnalyticsRect car = {1000, 900, 800, 500, ACLASS_VEHICLE, 0, 7};
    AnalyticsEvent o = objects_with(1, &car), m = motion_at(0, 0, MW, MH);
    LprAim a;
    ASSERT(lpr_vote_add(&s.vote, 7, "A123BC77", 0.99f, 1000, got));
    /* Many cars pass while car 7 stays: its slot is the freshest. */
    for (int k = 0; k < 3 * LPR_VOTE_SLOTS; k++) {
        lpr_schedule(&s, &o, &m, MW, MH, 2000 + (uint64_t)k * 10, &a);
        lpr_vote_add(&s.vote, (uint32_t)(100 + k), "", 0,
            2000 + (uint64_t)k * 10 + 5, got);
    }
    ASSERT_FALSE(lpr_vote_wants(&s.vote, 7));
    PASS();
}

TEST a_plate_met_again_is_not_published_twice(void) {
    static LprSched s;
    lpr_sched_init(&s, 192, true, 2, 0.9f, 0);
    ASSERT(lpr_sched_fresh(&s, "A123BC77", 1000));
    ASSERT_FALSE(lpr_sched_fresh(&s, "A123BC77", 30000));
    ASSERT(lpr_sched_fresh(&s, "X001XX799", 30000));
    ASSERT(lpr_sched_fresh(&s, "A123BC77", 1000 + LPR_REPEAT_MS));
    PASS();
}

TEST enough_looks_for_every_confirm_setting(void) {
    static LprSched s;
    char got[LPR_TEXT_MAX];
    for (int need = 1; need <= 4; need++) {
        lpr_sched_init(&s, 192, false, need, 0.99f, 0);
        /* A text of no known format, with two empty looks among the reads,
         * is still confirmed. */
        lpr_vote_add(&s.vote, 5, "", 0, 0, got);
        lpr_vote_add(&s.vote, 5, "", 0, 1, got);
        bool ok = false;
        for (int r = 0; r < 2 * need && !ok; r++)
            ok = lpr_vote_add(&s.vote, 5, "AB1234", 0.7f, 2 + (uint64_t)r, got);
        ASSERT(ok);
    }
    PASS();
}

/* Agreement is not enough: the field's two wrong plates were each two
 * agreeing reads, a headlight at 0% and a far car at 7%. */
TEST agreeing_unsure_reads_do_not_confirm(void) {
    static LprVote v;
    char got[LPR_TEXT_MAX];
    lpr_vote_init(&v, 2, 0.9f, 8);
    /* glare read as a plate, twice */
    ASSERT_FALSE(vote_read(&v, 1, "A272AT25", 0.004f, 0.2f, 100, got) & LPR_VOTE_CONFIRMED);
    ASSERT_FALSE(vote_read(&v, 1, "A272AT25", 0.004f, 0.2f, 200, got) & LPR_VOTE_CONFIRMED);
    /* a far car: sure enough on the whole, one glyph a guess */
    ASSERT_FALSE(vote_read(&v, 2, "E315KH197", 0.70f, 0.40f, 100, got) & LPR_VOTE_CONFIRMED);
    ASSERT_FALSE(vote_read(&v, 2, "E315KH197", 0.70f, 0.40f, 200, got) & LPR_VOTE_CONFIRMED);
    ASSERT(lpr_vote_wants(&v, 2)); /* still wants reading */
    /* the same car nearer: two good reads confirm */
    ASSERT_FALSE(vote_read(&v, 2, "E315KH197", 0.62f, 0.80f, 300, got) & LPR_VOTE_CONFIRMED);
    ASSERT(vote_read(&v, 2, "E315KH197", 0.65f, 0.85f, 400, got) & LPR_VOTE_CONFIRMED);
    ASSERT_STR_EQ("E315KH197", got);
    /* two that agree, but not sure enough on average: a third makes it */
    ASSERT_FALSE(vote_read(&v, 3, "K777KK99", 0.52f, 0.9f, 100, got) & LPR_VOTE_CONFIRMED);
    ASSERT_FALSE(vote_read(&v, 3, "K777KK99", 0.55f, 0.9f, 200, got) & LPR_VOTE_CONFIRMED);
    ASSERT(vote_read(&v, 3, "K777KK99", 0.75f, 0.9f, 300, got) & LPR_VOTE_CONFIRMED);
    /* a plate too small to trust is a look, however sure the read */
    LprLookInfo tiny = {.look = LPR_LOOK_READ, .text = "M001MM01", .conf = 0.85f, .low = 0.9f,
        .plate = {100, 100, 40, 10}};
    ASSERT_FALSE(lpr_vote_read(&v, 5, &tiny, 100, got) & LPR_VOTE_CONFIRMED);
    ASSERT_FALSE(lpr_vote_read(&v, 5, &tiny, 200, got) & LPR_VOTE_CONFIRMED);
    tiny.plate.h = 24;
    ASSERT_FALSE(lpr_vote_read(&v, 5, &tiny, 300, got) & LPR_VOTE_CONFIRMED);
    ASSERT(lpr_vote_read(&v, 5, &tiny, 400, got) & LPR_VOTE_CONFIRMED);
    /* one read sure enough on its own still is */
    ASSERT(vote_read(&v, 4, "X001XX799", 0.95f, 0.95f, 100, got) & LPR_VOTE_CONFIRMED);
    PASS();
}

/* "If it is in doubt, look at one more frame": a car that comes closer
 * reads better, and is looked at while it does; one that stands still is
 * given up on. */
TEST a_nearing_vehicle_is_looked_at_until_it_reads(void) {
    static LprSched s;
    char got[LPR_TEXT_MAX];
    lpr_sched_init(&s, 10, false, 2, 0.95f, 4);
    AnalyticsEvent m = motion_at(0, 0, MW, MH);
    LprAim a;
    int looks = 0;
    uint64_t t = 1000;
    for (int i = 0; i < 12; i++, t += 400) {
        /* the box grows by a fifth each frame */
        const int w = 300 + 60 * i, h = 200 + 40 * i;
        const AnalyticsRect car = {1000, 900, w, h, ACLASS_VEHICLE, 0, 9};
        AnalyticsEvent o = objects_with(1, &car);
        if (!lpr_schedule(&s, &o, &m, MW, MH, t, &a))
            continue;
        looks++;
        vote_read(&s.vote, 9, "E315KH197", 0.07f, 0.40f, t, got);
    }
    ASSERT(looks > s.vote.max_reads); /* past max_reads */
    ASSERT(looks <= 12);
    /* the same, standing still: max_reads looks, spaced out once it has
     * had confirm_reads of them */
    lpr_sched_init(&s, 10, false, 2, 0.95f, 4);
    looks = 0;
    const AnalyticsRect still = {1000, 900, 600, 400, ACLASS_VEHICLE, 0, 9};
    AnalyticsEvent o = objects_with(1, &still);
    for (t = 1000; t < 1000 + 10 * 1000; t += 100) {
        if (!lpr_schedule(&s, &o, &m, MW, MH, t, &a))
            continue;
        looks++;
        vote_read(&s.vote, 9, "E315KH197", 0.07f, 0.40f, t, got);
    }
    ASSERT_EQ_FMT(s.vote.max_reads, looks, "%d");
    PASS();
}

/* A car driving across the picture keeps its size: it is not standing
 * still, and is looked at as often as one coming closer. It crosses in
 * 1.5 s; its first two looks read badly, the next ones well. */
TEST a_crossing_vehicle_is_not_taken_for_a_standing_one(void) {
    static LprSched s;
    char got[LPR_TEXT_MAX];
    lpr_sched_init(&s, 10, false, 2, 0.95f, 8);
    AnalyticsEvent m = motion_at(0, 0, MW, MH);
    LprAim a;
    int looks = 0;
    bool confirmed = false;
    for (int i = 0; i < 15 && !confirmed; i++) {
        const uint64_t t = 1000 + 100 * (uint64_t)i;
        const AnalyticsRect car = {200 + 150 * i, 900, 600, 400, ACLASS_VEHICLE, 0, 9};
        AnalyticsEvent o = objects_with(1, &car);
        if (!lpr_schedule(&s, &o, &m, MW, MH, t, &a))
            continue;
        looks++;
        if (looks <= 2)
            vote_read(&s.vote, 9, "E315KH197", 0.07f, 0.40f, t, got);
        else
            confirmed = vote_read(&s.vote, 9, "E315KH197", 0.80f, 0.90f, t, got) & LPR_VOTE_CONFIRMED;
    }
    ASSERT(confirmed);
    ASSERT_STR_EQ("E315KH197", got);
    ASSERT_EQ_FMT(4, looks, "%d");
    PASS();
}


/* --- Reads combined, and plates this camera knows --- */

/* The recognizer's glyphs, as lpr.c has them. */
#define LPR_GLYPHS 39 /* glyph_unified */
static const char *const G[LPR_GLYPHS] = {"0", "1", "2", "3", "4", "5", "6", "7", "8", "9", "A", "B", "C",
    "E", "H", "I", "K", "M", "O", "P", "T", "X", "Y", "Б", "Г", "Д", "Ж", "З", "И", "Л", "П", "Ф", "Ц",
    "Ч", "Ш", "Щ", "Э", "Ю", "Я"};

static int gi(const char *g) {
    for (int i = 0; i < LPR_GLYPHS; i++)
        if (!strcmp(G[i], g))
            return i;
    return -1;
}

/* A read of `text` (one glyph a char, ASCII), each glyph at `p`, but at
 * position `at` the glyph `wrong` at `pw` and the right one at 1 - pw: the
 * rest spread over the other glyphs. Into probs; its text into out. */
static void make_read(const char *text, float p, int at, const char *wrong, float pw,
    float probs[LPR_STEPS][LPR_GLYPHS_MAX], char out[LPR_TEXT_MAX]) {
    const int n = (int)strlen(text);
    for (int i = 0; i < n; i++) {
        const char right[2] = {text[i], 0};
        for (int q = 0; q < LPR_GLYPHS; q++)
            probs[i][q] = (1 - p) / (LPR_GLYPHS - 1);
        if (i == at) {
            for (int q = 0; q < LPR_GLYPHS; q++)
                probs[i][q] = 0.0001f;
            probs[i][gi(wrong)] = pw;
            probs[i][gi(right)] = 1 - pw - 0.0001f * (LPR_GLYPHS - 2);
            out[i] = wrong[0];
        } else {
            probs[i][gi(right)] = p;
            out[i] = text[i];
        }
    }
    out[n] = 0;
}

static int read_probs(LprVote *v, uint32_t key, const char *text, float conf,
    const float (*probs)[LPR_GLYPHS_MAX], uint64_t t, char got[LPR_TEXT_MAX]) {
    float gc[LPR_STEPS];
    const int n = (int)strlen(text);
    float low = 1;
    for (int i = 0; i < n; i++) {
        float m = 0;
        for (int q = 0; q < LPR_GLYPHS; q++)
            m = probs[i][q] > m ? probs[i][q] : m;
        gc[i] = m;
        low = m < low ? m : low;
    }
    const LprLookInfo look = {.look = LPR_LOOK_READ, .text = text, .conf = conf, .low = low,
        .glyph_conf = gc, .glyphs = n, .probs = probs, .plate = {100, 100, 120, 26}};
    return lpr_vote_read(v, key, &look, t, got);
}

/* lpr-1: a plate in plain view read 14 times, each read wrong somewhere
 * else, never two agreeing: combined, the plate. */
TEST looks_combined_read_the_plate_no_look_read(void) {
    static LprVote v;
    lpr_known_clear();
    lpr_vote_init(&v, 2, 0.90f, 20);
    static float probs[LPR_STEPS][LPR_GLYPHS_MAX];
    char text[LPR_TEXT_MAX], got[LPR_TEXT_MAX] = "";
    const char *wrong[] = {"4", "8", "7", "1", "X", "K", "8", "4", "3"};
    int confirmed = 0;
    for (int i = 0; i < 9 && !confirmed; i++) {
        make_read("O518KM142", 0.80f, i, wrong[i], 0.55f, probs, text);
        confirmed = read_probs(&v, 5, text, 0.08f, probs, 1000 + 100 * (uint64_t)i, got) & LPR_VOTE_CONFIRMED;
    }
    ASSERT(confirmed);
    ASSERT_STR_EQ("O518KM142", got);
    ASSERT_EQ(LPR_HOW_CONSENSUS, lpr_vote_slot_how(&v, 5));
    PASS();
}

/* A zero where a letter goes is the letter O: the read keeps its format. */
TEST a_zero_where_a_letter_goes_is_o(void) {
    static LprVote v;
    lpr_known_clear();
    lpr_vote_init(&v, 2, 0.90f, 6);
    char got[LPR_TEXT_MAX] = "";
    ASSERT_FALSE(vote_read(&v, 3, "0264KM142", 0.70f, 0.80f, 100, got) & LPR_VOTE_CONFIRMED);
    ASSERT(vote_read(&v, 3, "O264KM142", 0.70f, 0.80f, 200, got) & LPR_VOTE_CONFIRMED);
    ASSERT_STR_EQ("O264KM142", got); /* the two agreed */
    PASS();
}

/* lpr-2: a car this camera confirmed twice, read again under another track,
 * one glyph unsure: it is that car. Not when the differing glyph is sure, or
 * the plate was seen once. */
TEST an_unsure_read_of_a_known_plate_is_that_plate(void) {
    static LprVote v;
    static float probs[LPR_STEPS][LPR_GLYPHS_MAX];
    char text[LPR_TEXT_MAX], got[LPR_TEXT_MAX] = "";
    lpr_known_clear();
    lpr_known_add("B907YT150", 1000);
    lpr_known_add("B907YT150", 1600);
    lpr_vote_init(&v, 2, 0.90f, 6);
    make_read("B907YT150", 0.95f, 4, "X", 0.61f, probs, text);
    ASSERT_STR_EQ("B907XT150", text);
    ASSERT(read_probs(&v, 86, text, 0.29f, probs, 2000, got) & LPR_VOTE_CONFIRMED);
    ASSERT_STR_EQ("B907YT150", got);
    ASSERT_EQ(LPR_HOW_KNOWN, lpr_vote_slot_how(&v, 86));
    /* matched, not counted: a car does not make itself known */
    ASSERT_EQ(2, lpr_known_seen("B907YT150"));
    /* the X read surely: another car */
    lpr_vote_init(&v, 2, 0.90f, 6);
    make_read("B907YT150", 0.95f, 4, "X", 0.98f, probs, text);
    ASSERT_FALSE(read_probs(&v, 87, text, 0.29f, probs, 3000, got) & LPR_VOTE_CONFIRMED);
    /* seen once: not known enough */
    lpr_known_clear();
    lpr_known_add("B907YT150", 1000);
    lpr_vote_init(&v, 2, 0.90f, 6);
    make_read("B907YT150", 0.95f, 4, "X", 0.61f, probs, text);
    ASSERT_FALSE(read_probs(&v, 88, text, 0.29f, probs, 4000, got) & LPR_VOTE_CONFIRMED);
    lpr_known_clear();
    PASS();
}

/* A plate too small to trust is no evidence: its reads never confirm. */
TEST a_plate_too_small_gives_no_evidence(void) {
    static LprVote v;
    static float probs[LPR_STEPS][LPR_GLYPHS_MAX];
    char text[LPR_TEXT_MAX], got[LPR_TEXT_MAX] = "";
    lpr_known_clear();
    lpr_known_add("B907YT150", 1000);
    lpr_known_add("B907YT150", 1600);
    lpr_vote_init(&v, 2, 0.90f, 6);
    make_read("B907YT150", 0.95f, 4, "X", 0.61f, probs, text);
    float gc[LPR_STEPS];
    for (int i = 0; i < 9; i++)
        gc[i] = 0.9f;
    const LprLookInfo look = {.look = LPR_LOOK_READ, .text = text, .conf = 0.29f, .low = 0.61f,
        .glyph_conf = gc, .glyphs = 9, .probs = probs, .plate = {100, 100, 60, LPR_SMALL_PLATE - 2}};
    ASSERT_FALSE(lpr_vote_read(&v, 90, &look, 2000, got) & LPR_VOTE_CONFIRMED);
    lpr_known_clear();
    PASS();
}

/* Only a read of a plate's shape has its 0s and Os put where they go. */
TEST zero_and_o_kept_in_a_read_of_no_format(void) {
    static LprVote v;
    lpr_known_clear();
    lpr_vote_init(&v, 2, 0.90f, 6);
    char got[LPR_TEXT_MAX] = "";
    /* 8 glyphs, but a digit where letters go: not RU, left as read */
    int confirmed = 0;
    for (int i = 0; i < 5 && !confirmed; i++)
        confirmed = vote_read(&v, 4, "0123456O", 0.95f, 0.95f, 100 + 100 * (uint64_t)i, got) & LPR_VOTE_CONFIRMED;
    ASSERT(confirmed);
    ASSERT_STR_EQ("0123456O", got);
    PASS();
}

/* A plates file that does not read whole leaves the plates known as they were. */
TEST a_damaged_plates_file_is_not_taken(void) {
    char path[] = "/tmp/lpr-known-XXXXXX";
    const int fd = mkstemp(path);
    ASSERT(fd >= 0);
    const char bad[] = "B907YT150 2 1000 1600\ngarbage\n";
    ASSERT_EQ((ssize_t)sizeof bad - 1, write(fd, bad, sizeof bad - 1));
    close(fd);
    lpr_known_clear();
    lpr_known_add("K111KK11", 5);
    ASSERT_FALSE(lpr_known_load(path));
    ASSERT_EQ(1, lpr_known_seen("K111KK11"));
    ASSERT_EQ(0, lpr_known_seen("B907YT150"));
    unlink(path);
    lpr_known_clear();
    PASS();
}

/* A plate confirmed by its reads combined says their confidence. */
TEST a_consensus_says_its_own_confidence(void) {
    static LprVote v;
    lpr_known_clear();
    lpr_vote_init(&v, 2, 0.90f, 20);
    static float probs[LPR_STEPS][LPR_GLYPHS_MAX];
    char text[LPR_TEXT_MAX], got[LPR_TEXT_MAX] = "";
    const char *wrong[] = {"4", "8", "7", "1", "X", "K", "8", "4", "3"};
    int confirmed = 0;
    for (int i = 0; i < 9 && !confirmed; i++) {
        make_read("O518KM142", 0.80f, i, wrong[i], 0.55f, probs, text);
        confirmed = read_probs(&v, 6, text, 0.08f, probs, 1000 + 100 * (uint64_t)i, got) & LPR_VOTE_CONFIRMED;
    }
    ASSERT(confirmed);
    float conf = 0, gc[LPR_STEPS];
    int glyphs = 0;
    ASSERT(lpr_vote_how_conf(&v, 6, &conf, gc, &glyphs));
    ASSERT_EQ(9, glyphs);
    ASSERT(conf >= 0.90f);
    const LprCandidate *c = lpr_vote_confirmed(&v, 6);
    ASSERT(c && c->reads == 1); /* no read agreed whole: one, the deciding */
    PASS();
}

TEST the_known_plates_outlive_a_restart(void) {
    char path[] = "/tmp/lpr-known-XXXXXX";
    const int fd = mkstemp(path);
    ASSERT(fd >= 0);
    close(fd);
    lpr_known_clear();
    lpr_known_add("B907YT150", 1000);
    lpr_known_add("B907YT150", 1600);
    lpr_known_add("Б123ГД77", 1700);
    ASSERT(lpr_known_dirty());
    ASSERT(lpr_known_save(path));
    ASSERT_FALSE(lpr_known_dirty());
    lpr_known_clear();
    ASSERT_EQ(0, lpr_known_seen("B907YT150"));
    ASSERT(lpr_known_load(path));
    ASSERT_EQ(2, lpr_known_seen("B907YT150"));
    ASSERT_EQ(1, lpr_known_seen("Б123ГД77"));
    unlink(path);
    lpr_known_clear();
    PASS();
}

TEST a_box_not_shaped_like_a_plate_is_not_read(void) {
    LprPlate p = {.w = 46, .h = 10};
    ASSERT(lpr_plate_shape_ok(&p));     /* a single line */
    p.w = 29, p.h = 17;
    ASSERT(lpr_plate_shape_ok(&p));     /* two lines */
    p.w = 10, p.h = 46;
    ASSERT(lpr_plate_shape_ok(&p));     /* turned: the long side is the long side */
    p.w = 20, p.h = 18;
    ASSERT_FALSE(lpr_plate_shape_ok(&p)); /* a round headlight */
    p.w = 90, p.h = 8;
    ASSERT_FALSE(lpr_plate_shape_ok(&p)); /* a stripe */
    p.w = 6, p.h = 2;
    ASSERT_FALSE(lpr_plate_shape_ok(&p)); /* a speck */
    PASS();
}

TEST a_blown_out_crop_is_told_from_a_bright_plate(void) {
    static uint8_t crop[LPR_CROP_H * LPR_CROP_W * 3];
    float sat = 1;
    memset(crop, 128, sizeof crop);
    ASSERT_FALSE(lpr_crop_blown(crop, &sat));
    ASSERT(sat < 0.01f);
    /* the left half white, as glare fills a crop: nothing dark is left */
    for (int y = 0; y < LPR_CROP_H; y++)
        for (int x = 0; x < LPR_CROP_W / 2; x++)
            crop[(y * LPR_CROP_W + x) * 3] = 255;
    ASSERT(lpr_crop_blown(crop, &sat));
    ASSERT(sat > LPR_BLOWN);
    /* a white plate clipped in daylight, its glyphs still dark: read it */
    for (int y = 20; y < 50; y++)
        for (int x = 10; x < 120; x += 12)
            for (int k = 0; k < 4; k++)
                crop[(y * LPR_CROP_W + x + k) * 3] = 30;
    ASSERT_FALSE(lpr_crop_blown(crop, &sat));
    ASSERT(sat > LPR_BLOWN);
    PASS();
}

/* A BT.601 frame (the NT9856x's) is cropped as it is; a BT.709 one is turned
 * to BT.601 on the way, which moves a coloured pixel's luma and chroma. */
/* lpr_try_reads(): the reads a fake recognizer gives, in the spotter's
 * order; -1 conf for a network that does not run. */
typedef struct {
    LprTry give[5];
    int fail_at;
    int calls;
} FakeReads;

static bool fake_read(void *ctx, int k, LprTry *t) {
    FakeReads *f = ctx;
    f->calls++;
    if (k == f->fail_at)
        return false;
    *t = f->give[k];
    return true;
}

#define SURE(h) ((LprTry){true, 0.90f, 0.90f, (h), false})
#define UNSURE(c) ((LprTry){true, (c), (c), 40, false})
#define GLARE(c) ((LprTry){true, (c), (c), 40, true})

TEST the_next_candidate_is_read_when_the_first_is_unsure(void) {
    LprTry tries[LPR_READ_TRIES];
    int done;
    /* A grille the spotter rates above the plate reads as nothing sure. */
    FakeReads f = {{UNSURE(0.0f), SURE(40)}, -1, 0};
    ASSERT_EQ(1, lpr_try_reads(2, fake_read, &f, LPR_VOTE_MIN, LPR_GLYPH_MIN, tries, &done));
    ASSERT_EQ(2, done);
    /* A first read that counts is the only one. */
    FakeReads g = {{SURE(40), SURE(40)}, -1, 0};
    ASSERT_EQ(0, lpr_try_reads(2, fake_read, &g, LPR_VOTE_MIN, LPR_GLYPH_MIN, tries, &done));
    ASSERT_EQ(1, done);
    ASSERT_EQ(1, g.calls);
    /* Too small a plate is not a vote however sure: the next is read. */
    FakeReads h = {{SURE(LPR_SMALL_PLATE - 1), SURE(40)}, -1, 0};
    ASSERT_EQ(1, lpr_try_reads(2, fake_read, &h, LPR_VOTE_MIN, LPR_GLYPH_MIN, tries, &done));
    PASS();
}

TEST with_no_read_that_counts_the_surest_is_voted_with(void) {
    LprTry tries[LPR_READ_TRIES];
    int done;
    FakeReads f = {{UNSURE(0.2f), UNSURE(0.45f), UNSURE(0.3f), SURE(40), SURE(40)}, -1, 0};
    /* At most LPR_READ_TRIES, though a fourth would have counted. */
    ASSERT_EQ(1, lpr_try_reads(5, fake_read, &f, LPR_VOTE_MIN, LPR_GLYPH_MIN, tries, &done));
    ASSERT_EQ(LPR_READ_TRIES, done);
    ASSERT_EQ(LPR_READ_TRIES, f.calls);
    /* Of equals, the earlier. */
    FakeReads g = {{UNSURE(0.3f), UNSURE(0.3f)}, -1, 0};
    ASSERT_EQ(0, lpr_try_reads(2, fake_read, &g, LPR_VOTE_MIN, LPR_GLYPH_MIN, tries, &done));
    /* Nothing read at all still gives the read to vote with. */
    FakeReads h = {{{false, 0, 0, 40, false}}, -1, 0};
    ASSERT_EQ(0, lpr_try_reads(1, fake_read, &h, LPR_VOTE_MIN, LPR_GLYPH_MIN, tries, &done));
    PASS();
}

TEST glare_is_not_voted_over_an_unsure_plate(void) {
    LprTry tries[LPR_READ_TRIES];
    int done;
    /* The plate unsure, then glare surer but still short of a vote. */
    FakeReads f = {{UNSURE(0.30f), GLARE(0.45f)}, -1, 0};
    ASSERT_EQ(0, lpr_try_reads(2, fake_read, &f, LPR_VOTE_MIN, LPR_GLYPH_MIN, tries, &done));
    ASSERT_EQ(2, done);
    /* Every crop blown: the surest of them. */
    FakeReads g = {{GLARE(0.10f), GLARE(0.40f)}, -1, 0};
    ASSERT_EQ(1, lpr_try_reads(2, fake_read, &g, LPR_VOTE_MIN, LPR_GLYPH_MIN, tries, &done));
    /* A blown crop whose glyphs survive reads surely and counts first. */
    FakeReads h = {{GLARE(0.95f), SURE(40)}, -1, 0};
    ASSERT_EQ(0, lpr_try_reads(2, fake_read, &h, LPR_VOTE_MIN, LPR_GLYPH_MIN, tries, &done));
    ASSERT_EQ(1, done);
    PASS();
}

TEST a_network_that_does_not_run_ends_the_look(void) {
    LprTry tries[LPR_READ_TRIES];
    int done;
    FakeReads f = {{UNSURE(0.2f), SURE(40)}, 1, 0};
    ASSERT_EQ(-1, lpr_try_reads(2, fake_read, &f, LPR_VOTE_MIN, LPR_GLYPH_MIN, tries, &done));
    ASSERT_EQ(1, done);
    FakeReads g = {{SURE(40)}, 0, 0};
    ASSERT_EQ(-1, lpr_try_reads(1, fake_read, &g, LPR_VOTE_MIN, LPR_GLYPH_MIN, tries, &done));
    ASSERT_EQ(0, done);
    PASS();
}

/* An NCHW output turned into the reader's NHWC map: element (y, x, c) of the
 * map is channel c's (y, x), less the zero point for uint8, as it is for
 * int16, and worth the scale either way. */
TEST an_nchw_output_becomes_an_nhwc_map(void) {
    enum { C = 3, H = 2, W = 4 };
    uint8_t u8[C * H * W];
    int16_t i16[C * H * W], buf[C * H * W];
    for (int k = 0; k < C; k++)
        for (int i = 0; i < H * W; i++) {
            u8[k * H * W + i] = (uint8_t)(100 + k * 10 + i);
            i16[k * H * W + i] = (int16_t)(-1000 * (k + 1) + i);
        }
    LprMap m;
    lpr_map_from_nchw(&m, buf, u8, false, C, H, W, 0.5f, 100);
    ASSERT_EQ(W, m.w);
    ASSERT_EQ(H, m.h);
    ASSERT_EQ(C, m.c);
    ASSERT_EQ(C, m.pitch);
    ASSERT_IN_RANGE(0.5f, m.scale, 1e-9f);
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++)
            for (int k = 0; k < C; k++)
                ASSERT_EQ(k * 10 + y * W + x, m.data[(y * W + x) * m.pitch + k]);
    lpr_map_from_nchw(&m, buf, i16, true, C, H, W, 1.0f / 1024, 0);
    ASSERT_EQ(-1000, m.data[0]);
    ASSERT_EQ(-2000, m.data[1]);
    ASSERT_EQ(-3000 + 5, m.data[5 * C + 2]);
    PASS();
}

TEST a_bt601_frame_is_cropped_unconverted(void) {
    enum { W = 64, H = 32 };
    static uint8_t y[W * H], uv[W * H / 2], crop[LPR_CROP_H * LPR_CROP_W * 3];
    memset(y, 100, sizeof y);
    for (int i = 0; i < W * H / 2; i += 2) {
        uv[i] = 160; /* U */
        uv[i + 1] = 90; /* V */
    }
    const float quad[8] = {16, 8, 48, 8, 48, 24, 16, 24};
    lpr_crop(y, W, uv, W, W, H, quad, LPR_CROP_PAD, true, crop);
    for (int i = 0; i < LPR_CROP_H * LPR_CROP_W; i++) {
        ASSERT_EQ(100, crop[i * 3]);
        ASSERT_EQ(160, crop[i * 3 + 1]);
        ASSERT_EQ(90, crop[i * 3 + 2]);
    }
    lpr_crop(y, W, uv, W, W, H, quad, LPR_CROP_PAD, false, crop);
    /* Y + 0.1016 * 32 + 0.1961 * -38 */
    ASSERT_EQ(96, crop[0]);
    ASSERT(crop[1] != 160 && crop[2] != 90);
    PASS();
}

/* A vehicle that ends without a confirmed plate: told of once, marked, with
 * its best read -- unless that read was nothing worth saying. */
TEST a_vehicle_that_left_unsure_is_reported_once(void) {
    static LprVote v;
    char got[LPR_TEXT_MAX];
    LprUnconfirmed u;
    lpr_outcomes_clear();
    lpr_vote_init(&v, 2, 0.95f, 6);
    const float g[9] = {0.9f, 0.9f, 0.9f, 0.4f, 0.9f, 0.9f, 0.9f, 0.9f, 0.9f};
    LprLookInfo look = {.look = LPR_LOOK_READ, .text = "E315KH197", .conf = 0.07f,
        .low = 0.4f, .glyph_conf = g, .glyphs = 9, .plate = {100, 200, 80, 20}};
    ASSERT(lpr_vote_read(&v, 5, &look, 1000, got) & LPR_VOTE_BEST);
    look.conf = 0.20f;
    ASSERT(lpr_vote_read(&v, 5, &look, 1400, got) & LPR_VOTE_BEST);
    look.conf = 0.10f;
    ASSERT_FALSE(lpr_vote_read(&v, 5, &look, 1800, got) & LPR_VOTE_BEST);
    /* still in view: nothing yet */
    ASSERT_FALSE(lpr_vote_take_unconfirmed(&v, 1800 + LPR_LEAVE_MS - 1, &u));
    /* gone: its best read, once */
    ASSERT(lpr_vote_take_unconfirmed(&v, 1800 + LPR_LEAVE_MS, &u));
    ASSERT_EQ(5, u.key);
    ASSERT_STR_EQ("E315KH197", u.text);
    ASSERT(u.conf > 0.19f && u.conf < 0.21f);
    ASSERT_EQ(LPR_OUT_UNCONFIRMED, u.outcome);
    ASSERT_EQ(3, u.looks);
    ASSERT_EQ(20, u.plate_h);
    ASSERT_EQ(9, u.glyphs);
    ASSERT_EQ(40, u.glyph_conf[3]);
    ASSERT_EQ(1400, u.at_ms);
    ASSERT_EQ(1, u.cand.reads); /* no vote: the best read alone */
    ASSERT_FALSE(lpr_vote_take_unconfirmed(&v, 1800 + LPR_LEAVE_MS + 1, &u));

    /* glare: a 0% read is nothing to say; it ends counted as blown out */
    LprLookInfo glare = {.look = LPR_LOOK_BLOWN, .plate = {100, 200, 60, 40}};
    lpr_vote_read(&v, 6, &glare, 1000, got);
    lpr_vote_read(&v, 6, &glare, 1400, got);
    ASSERT_FALSE(lpr_vote_take_unconfirmed(&v, 1400 + LPR_LEAVE_MS, &u));
    /* a small plate, read too unsure */
    LprLookInfo small = {.look = LPR_LOOK_READ, .text = "A123BC77", .conf = 0.02f,
        .low = 0.2f, .plate = {100, 200, 40, 9}};
    lpr_vote_read(&v, 7, &small, 1000, got);
    ASSERT_FALSE(lpr_vote_take_unconfirmed(&v, 1000 + LPR_LEAVE_MS, &u));
    /* one confirmed is counted as read */
    ASSERT(vote_read(&v, 8, "X001XX799", 0.97f, 0.97f, 1000, got) & LPR_VOTE_CONFIRMED);

    char json[256];
    ASSERT(lpr_outcomes_json(json, sizeof json, 5000) > 0);
    ASSERT(strstr(json, "\"read\":1,\"unconfirmed\":1,\"blownOut\":1,\"tooSmall\":1"));
    /* an hour on, none of them */
    ASSERT(lpr_outcomes_json(json, sizeof json, 5000 + 3600 * 1000ull) > 0);
    ASSERT(strstr(json, "\"read\":0,\"unconfirmed\":0,\"blownOut\":0"));

    /* The scheduler's "now" can be a little before the frame a read was
     * made of: a vehicle read at 2000 is not gone at 1900, nor expired, nor
     * re-checked. */
    lpr_vote_init(&v, 2, 0.95f, 8);
    look.conf = 0.20f;
    lpr_vote_read(&v, 12, &look, 2000, got);
    ASSERT_FALSE(lpr_vote_take_unconfirmed(&v, 1900, &u));
    lpr_vote_expire(&v, 1900, 10000);
    ASSERT(lpr_vote_wants(&v, 12));
    ASSERT(vote_read(&v, 13, "X001XX799", 0.97f, 0.97f, 2000, got) & LPR_VOTE_CONFIRMED);
    lpr_vote_recheck(&v, 13, (LprRect){0}, 1900);
    ASSERT_FALSE(lpr_vote_wants(&v, 13));
    lpr_outcomes_clear();

    /* a parked car re-checked is not told of again */
    lpr_vote_init(&v, 2, 0.95f, 2);
    look.conf = 0.20f;
    lpr_vote_read(&v, 9, &look, 1000, got);
    lpr_vote_read(&v, 9, &look, 1100, got); /* given up */
    ASSERT(lpr_vote_take_unconfirmed(&v, 1100, &u));
    lpr_vote_seen(&v, 9, 1100 + LPR_RECHECK_MS);
    lpr_vote_recheck(&v, 9, (LprRect){0}, 1100 + LPR_RECHECK_MS);
    lpr_vote_read(&v, 9, &look, 1200 + LPR_RECHECK_MS, got);
    lpr_vote_read(&v, 9, &look, 1300 + LPR_RECHECK_MS, got);
    ASSERT_FALSE(lpr_vote_take_unconfirmed(&v, 1300 + LPR_RECHECK_MS, &u));
    lpr_outcomes_clear();
    PASS();
}

/* What happens after a vehicle is reported unconfirmed: its confirmation
 * is still news, a new car under its track id is told of, and a small
 * plate's guess is counted as a small plate. */
TEST after_an_unconfirmed_report(void) {
    static LprVote v;
    static LprSched sch;
    char got[LPR_TEXT_MAX];
    LprUnconfirmed u;
    lpr_outcomes_clear();
    lpr_vote_init(&v, 2, 0.95f, 2);
    LprLookInfo look = {.look = LPR_LOOK_READ, .text = "E315KH197", .conf = 0.20f, .low = 0.4f,
        .plate = {100, 200, 80, 30}, .pts_us = 123456};
    ASSERT_FALSE(lpr_vote_pending(&v, 21));
    lpr_vote_read(&v, 21, &look, 1000, got);
    ASSERT(lpr_vote_pending(&v, 21));
    look.pts_us = 999; /* a later, weaker look: not the best */
    look.conf = 0.10f;
    lpr_vote_read(&v, 21, &look, 1100, got);
    ASSERT(lpr_vote_take_unconfirmed(&v, 1100, &u));
    ASSERT_EQ(123456, u.pts_us); /* the best read's frame */
    ASSERT_EQ(LPR_OUT_UNCONFIRMED, u.outcome);
    ASSERT_FALSE(lpr_vote_pending(&v, 21));
    /* the same car re-checked, now read surely: confirmed, news */
    lpr_vote_recheck(&v, 21, (LprRect){0}, 1100 + LPR_RECHECK_MS);
    ASSERT(lpr_vote_pending(&v, 21) == false); /* no read since */
    ASSERT_FALSE(vote_read(&v, 21, "E315KH197", 0.8f, 0.9f, 1200 + LPR_RECHECK_MS, got) & LPR_VOTE_CONFIRMED);
    ASSERT(vote_read(&v, 21, "E315KH197", 0.8f, 0.9f, 1300 + LPR_RECHECK_MS, got) & LPR_VOTE_CONFIRMED);
    /* and the repeat filter lets the confirmation of a guess through, once */
    lpr_sched_init(&sch, 10, false, 2, 0.95f, 0);
    ASSERT(lpr_sched_fresh_as(&sch, "E315KH197", 1000, true));
    ASSERT_FALSE(lpr_sched_fresh_as(&sch, "E315KH197", 2000, true)); /* no second guess */
    ASSERT(lpr_sched_fresh(&sch, "E315KH197", 3000));                /* its confirmation */
    ASSERT_FALSE(lpr_sched_fresh(&sch, "E315KH197", 4000));
    ASSERT_FALSE(lpr_sched_fresh_as(&sch, "E315KH197", 5000, true)); /* nor a guess after it */

    /* a new car under a reused track id, itself unsure: told of, counted */
    lpr_vote_init(&v, 2, 0.95f, 2);
    look.text = "A111AA11";
    look.conf = 0.20f;
    lpr_vote_read(&v, 22, &look, 1000, got);
    lpr_vote_read(&v, 22, &look, 1100, got);
    ASSERT(lpr_vote_take_unconfirmed(&v, 1100, &u));
    lpr_vote_recheck(&v, 22, (LprRect){0}, 1100 + LPR_RECHECK_MS);
    look.text = "B222BB22";
    look.conf = 0.15f; /* weaker than the first car's best: still its own */
    lpr_vote_read(&v, 22, &look, 1200 + LPR_RECHECK_MS, got);
    lpr_vote_read(&v, 22, &look, 1300 + LPR_RECHECK_MS, got);
    ASSERT(lpr_vote_take_unconfirmed(&v, 1300 + LPR_RECHECK_MS, &u));
    ASSERT_STR_EQ("B222BB22", u.text);
    ASSERT_EQ(2, u.looks);

    /* a small plate's guess: reported, and counted as a small plate */
    look.text = "C333CC33";
    look.conf = 0.30f;
    look.plate.h = 11;
    lpr_vote_read(&v, 23, &look, 1000, got);
    lpr_vote_read(&v, 23, &look, 1100, got);
    ASSERT(lpr_vote_take_unconfirmed(&v, 1100, &u));
    ASSERT_EQ(LPR_OUT_SMALL, u.outcome);
    char json[256];
    ASSERT(lpr_outcomes_json(json, sizeof json, 20000) > 0);
    /* E315KH197 is counted once, as it first ended (unconfirmed), not again
     * when its re-check confirmed it */
    ASSERT(strstr(json, "\"read\":0,\"unconfirmed\":3,\"blownOut\":0,\"tooSmall\":1"));
    lpr_outcomes_clear();
    PASS();
}

TEST a_framed_rect_keeps_its_aspect_inside_the_picture(void) {
    LprRect r = lpr_frame_rect((LprRect){3700, 2000, 100, 100}, 0.25f, 13, 8,
        MW, MH);
    ASSERT_IN_RANGE(13.0f / 8, (float)r.w / r.h, 0.02f);
    ASSERT(r.x + r.w <= MW && r.y + r.h <= MH && r.x >= 0 && r.y >= 0);
    r = lpr_frame_rect((LprRect){0, 0, MW, MH}, 0.25f, 13, 8, MW, MH);
    ASSERT(r.w <= MW && r.h <= MH);
    PASS();
}

TEST a_quad_is_drawn_inside_the_picture_only(void) {
    static uint8_t y[64 * 32];
    memset(y, 0, sizeof y);
    /* Half of it outside the picture: drawn where it can be, nothing past. */
    const float q[8] = {-20, 4, 40, 4, 40, 50, -20, 50};
    lpr_draw_quad(y, 64, 64, 32, q, 200, 3);
    ASSERT_EQ(200, y[4 * 64 + 10]);  /* the top edge */
    ASSERT_EQ(200, y[20 * 64 + 40]); /* the right edge */
    ASSERT_EQ(0, y[20 * 64 + 20]);   /* inside is untouched */
    PASS();
}

/* `name` (lpr_stn_head.bin) beside the STN, as the models repositories write
 * it, in a directory of its own; `out` the outputs it claims, `extra` bytes
 * after. */
static void head_write_as(const char *dir, const char *name, int in, int hid, int out, int extra) {
    char path[256];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    FILE *f = fopen(path, "wb");
    const uint32_t hdr[4] = {1, (uint32_t)in, (uint32_t)hid, (uint32_t)out};
    fwrite("LPRS", 1, 4, f);
    fwrite(hdr, 4, 4, f);
    const int n = hid * in + hid + out * hid + out + extra;
    for (int i = 0; i < n; i++) {
        const float v = (float)((i * 37) % 11 - 5) / 8.0f;
        fwrite(&v, 4, 1, f);
    }
    fclose(f);
}

static void head_write(const char *dir, int in, int hid, int out, int extra) {
    head_write_as(dir, "lpr_stn_head.bin", in, hid, out, extra);
}

/* A named set's head is named after its STN, not the first models'. */
TEST a_named_stn_has_its_own_head(void) {
    char dir[] = "/tmp/lpr_head_XXXXXX", stn[300], path[300];
    ASSERT(mkdtemp(dir));
    snprintf(stn, sizeof stn, "%s/lpr-world-v2-stn.nvtm", dir);
    static LprStnHead h;
    head_write(dir, 3, 4, 2 * LPR_K, 0); /* the first models': not this STN's */
    ASSERT_FALSE(lpr_stn_head_load(&h, stn));
    head_write_as(dir, "lpr-world-v2-stn_head.bin", 3, 4, 2 * LPR_K, 0);
    ASSERT(lpr_stn_head_load(&h, stn));
    ASSERT_EQ(3, h.in);
    snprintf(path, sizeof path, "%s/lpr-world-v2-stn_head.bin", dir);
    unlink(path);
    snprintf(path, sizeof path, "%s/lpr_stn_head.bin", dir);
    unlink(path);
    rmdir(dir);
    PASS();
}

TEST the_stn_head_is_read_and_run_in_float(void) {
    char dir[] = "/tmp/lpr_head_XXXXXX", stn[300];
    ASSERT(mkdtemp(dir));
    snprintf(stn, sizeof stn, "%s/lpr_stn.dpu", dir);
    const int in = 3, hid = 4;
    head_write(dir, in, hid, 2 * LPR_K, 0);
    static LprStnHead h;
    ASSERT(lpr_stn_head_load(&h, stn));
    ASSERT_EQ(in, h.in);
    ASSERT_EQ(hid, h.hidden);
    /* the same weights, in the file's order: W1, b1, W2, b2 */
    float w[1024];
    for (int i = 0; i < 1024; i++)
        w[i] = (float)((i * 37) % 11 - 5) / 8.0f;
    const float *w1 = w, *b1 = w + hid * in, *w2 = b1 + hid, *b2 = w2 + 2 * LPR_K * hid;
    const float x[3] = {0.5f, -1.25f, 2.0f};
    float raw[2 * LPR_K], y[4];
    lpr_stn_head_run(&h, x, raw);
    for (int r = 0; r < hid; r++) {
        float a = b1[r];
        for (int k = 0; k < in; k++)
            a += w1[r * in + k] * x[k];
        y[r] = a > 0 ? a : 0; /* the ReLU between the layers */
    }
    for (int r = 0; r < 2 * LPR_K; r++) {
        float a = b2[r];
        for (int k = 0; k < hid; k++)
            a += w2[r * hid + k] * y[k];
        ASSERT_IN_RANGE(a, raw[r], 1e-5f);
    }
    char path[300];
    snprintf(path, sizeof path, "%s/lpr_stn_head.bin", dir);
    unlink(path);
    rmdir(dir);
    PASS();
}

TEST a_head_that_is_not_one_is_refused(void) {
    char dir[] = "/tmp/lpr_head_XXXXXX", stn[300], path[300];
    ASSERT(mkdtemp(dir));
    snprintf(stn, sizeof stn, "%s/lpr_stn.dpu", dir);
    snprintf(path, sizeof path, "%s/lpr_stn_head.bin", dir);
    static LprStnHead h;
    ASSERT_FALSE(lpr_stn_head_load(&h, stn)); /* none there */
    head_write(dir, 3, 4, 2 * LPR_K - 2, 0);  /* not 2 * LPR_K outputs */
    ASSERT_FALSE(lpr_stn_head_load(&h, stn));
    head_write(dir, 3, 4, 2 * LPR_K, 1); /* a float too many */
    ASSERT_FALSE(lpr_stn_head_load(&h, stn));
    head_write(dir, 3, 4, 2 * LPR_K, -1); /* one short */
    ASSERT_FALSE(lpr_stn_head_load(&h, stn));
    head_write(dir, LPR_HEAD_MAX + 1, 4, 2 * LPR_K, 0); /* wider than it holds */
    ASSERT_FALSE(lpr_stn_head_load(&h, stn));
    head_write(dir, 3, 4, 2 * LPR_K, 0);
    ASSERT(lpr_stn_head_load(&h, stn));
    FILE *f = fopen(path, "r+b"); /* a weight that is not a number */
    const float nan_w = NAN;
    ASSERT(f && fseek(f, 20 + 4 * 5, SEEK_SET) == 0 && fwrite(&nan_w, 4, 1, f) == 1);
    fclose(f);
    ASSERT_FALSE(lpr_stn_head_load(&h, stn));
    unlink(path);
    rmdir(dir);
    PASS();
}

/* A set's directory too long for its files' paths: refused, not read as the
 * files the paths cut short would name. */
TEST a_set_too_long_a_path_is_refused(void) {
    char top[] = "/tmp/lpr_long_XXXXXX", dir[LPR_PATH + 16], path[LPR_PATH + 64];
    ASSERT(mkdtemp(top));
    /* cut at LPR_PATH - 1, "<dir>/lpr_spotter.nvtm" is "<dir>/lpr_sp" */
    const int pad = LPR_PATH - 1 - 7 - (int)strlen(top) - 1;
    ASSERT(pad > 0 && pad < 250);
    snprintf(dir, sizeof dir, "%s/%.*s", top, pad, "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
             "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
             "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa");
    ASSERT_EQ(LPR_PATH - 1 - 7, (int)strlen(dir));
    ASSERT(mkdir(dir, 0700) == 0);
    static const char *const cut[] = {"lpr_sp", "lpr_st", "lpr_re", "lpr_de"};
    for (int i = 0; i < 4; i++) {
        snprintf(path, sizeof path, "%s/%s", dir, cut[i]);
        FILE *f = fopen(path, "wb");
        ASSERT(f);
        fclose(f);
    }
    static LprFiles files;
    const bool took = lpr_set_files(dir, NULL, ".nvtm", false, false, &files);
    for (int i = 0; i < 4; i++) {
        snprintf(path, sizeof path, "%s/%s", dir, cut[i]);
        unlink(path);
    }
    rmdir(dir);
    rmdir(top);
    ASSERT_FALSE(took);
    PASS();
}

GREATEST_SUITE(detect_lpr) {
    RUN_TEST(crop_matches_the_reference);
    RUN_TEST(tps_matrix_matches_the_model);
    RUN_TEST(grid_and_sampling_match_the_reference);
    RUN_TEST(outside_the_crop_reads_as_grey);
    RUN_TEST(decoder_matches_the_reference);
    RUN_TEST(decoder_refuses_another_shape);
    RUN_TEST(decoder_reads_the_world_model);
    RUN_TEST(country_head_matches_the_reference);
    RUN_TEST(a_manifest_names_the_alphabet_formats_and_countries);
    RUN_TEST(a_manifest_out_of_bounds_is_refused);
    RUN_TEST(a_text_as_read_keeps_its_format);
    RUN_TEST(known_plates_outlive_a_model);
    RUN_TEST(the_alphabet_is_published_whole);
    RUN_TEST(a_model_is_a_named_set_of_files);
    RUN_TEST(spotter_decodes_and_suppresses);
    RUN_TEST(halving_averages_each_block);
    RUN_TEST(formats_are_told_apart);
    RUN_TEST(votes_confirm_once_and_then_stop);
    RUN_TEST(a_confirmed_plate_keeps_the_reads_that_agreed);
    RUN_TEST(unknown_formats_take_longer_and_vehicles_give_up);
    RUN_TEST(a_moving_unread_vehicle_is_aimed_at);
    RUN_TEST(a_still_scene_costs_no_looks);
    RUN_TEST(read_or_small_vehicles_are_not_looked_at);
    RUN_TEST(two_cars_share_the_port);
    RUN_TEST(motion_without_a_vehicle_falls_back);
    RUN_TEST(a_framed_rect_keeps_its_aspect_inside_the_picture);
    RUN_TEST(a_vehicle_in_view_keeps_its_vote);
    RUN_TEST(a_new_car_under_the_same_track_is_read);
    RUN_TEST(a_vehicle_given_up_on_is_tried_again_later);
    RUN_TEST(a_parked_car_is_read_again_ever_more_seldom);
    RUN_TEST(a_parked_cars_recheck_asks_the_camera_nothing);
    RUN_TEST(the_fallback_reads_the_next_plate_at_a_busy_gate);
    RUN_TEST(a_busy_scene_keeps_the_votes_of_vehicles_in_view);
    RUN_TEST(a_plate_met_again_is_not_published_twice);
    RUN_TEST(enough_looks_for_every_confirm_setting);
    RUN_TEST(agreeing_unsure_reads_do_not_confirm);
    RUN_TEST(a_nearing_vehicle_is_looked_at_until_it_reads);
    RUN_TEST(a_crossing_vehicle_is_not_taken_for_a_standing_one);
    RUN_TEST(looks_combined_read_the_plate_no_look_read);
    RUN_TEST(a_zero_where_a_letter_goes_is_o);
    RUN_TEST(an_unsure_read_of_a_known_plate_is_that_plate);
    RUN_TEST(the_known_plates_outlive_a_restart);
    RUN_TEST(a_plate_too_small_gives_no_evidence);
    RUN_TEST(zero_and_o_kept_in_a_read_of_no_format);
    RUN_TEST(a_damaged_plates_file_is_not_taken);
    RUN_TEST(a_consensus_says_its_own_confidence);
    RUN_TEST(a_box_not_shaped_like_a_plate_is_not_read);
    RUN_TEST(a_blown_out_crop_is_told_from_a_bright_plate);
    RUN_TEST(a_bt601_frame_is_cropped_unconverted);
    RUN_TEST(an_nchw_output_becomes_an_nhwc_map);
    RUN_TEST(the_next_candidate_is_read_when_the_first_is_unsure);
    RUN_TEST(with_no_read_that_counts_the_surest_is_voted_with);
    RUN_TEST(a_network_that_does_not_run_ends_the_look);
    RUN_TEST(glare_is_not_voted_over_an_unsure_plate);
    RUN_TEST(a_vehicle_that_left_unsure_is_reported_once);
    RUN_TEST(after_an_unconfirmed_report);
    RUN_TEST(a_quad_is_drawn_inside_the_picture_only);
    RUN_TEST(the_stn_head_is_read_and_run_in_float);
    RUN_TEST(a_head_that_is_not_one_is_refused);
    RUN_TEST(a_named_stn_has_its_own_head);
    RUN_TEST(a_set_too_long_a_path_is_refused);
    free(tps);
    tps = NULL;
}

/* ---- the vehicle tracker ---- */

#include "track.h"

/* The tracker (src/detect/track.c) on scripted frames at the NPU's 5 fps:
 * people walking, standing, crossing, hidden for a moment, and a detector's
 * one-frame flukes. What is asserted is the id each box gets. */

#define FRAME_MS 200

static DetectBox box(int x, int y, int w, int h, float score) {
    return (DetectBox){x, y, w, h, ACLASS_HUMAN, score};
}

static uint16_t step(DetectTracker *t, long *now, const DetectBox *b, int n, uint16_t *ids) {
    *now += FRAME_MS;
    detect_tracker_update(t, b, n, *now, ids);
    return n ? ids[0] : 0;
}

TEST a_person_walking_across_keeps_one_id(void) {
    DetectTracker *t = detect_tracker_new(NULL);
    long now = 0;
    uint16_t ids[2], id = 0;
    for (int f = 0; f < 30; f++) {
        DetectBox b = box(100 + f * 30, 400, 120, 300, 0.8f);
        step(t, &now, &b, 1, ids);
        if (f == 0)
            ASSERT_EQ_FMTm("not confirmed on its first frame", 0, ids[0], "%d");
        else if (f == 1)
            id = ids[0];
        else
            ASSERT_EQ_FMT(id, ids[0], "%d");
    }
    ASSERT(id != 0);
    detect_tracker_free(t);
    PASS();
}

TEST a_one_frame_fluke_never_gets_an_id(void) {
    DetectTracker *t = detect_tracker_new(NULL);
    long now = 0;
    uint16_t ids[1];
    DetectBox fluke = box(0, 345, 80, 40, 0.6f);
    step(t, &now, &fluke, 1, ids);
    ASSERT_EQ(0, ids[0]);
    step(t, &now, NULL, 0, ids);
    step(t, &now, &fluke, 1, ids);
    ASSERT_EQm("a fluke every other frame is never two in a row", 0, ids[0]);
    DetectTrack tr[4];
    ASSERT_EQ(0, detect_tracker_tracks(t, tr, 4));
    detect_tracker_free(t);
    PASS();
}

TEST a_short_occlusion_keeps_the_id_a_long_one_does_not(void) {
    DetectTracker *t = detect_tracker_new(NULL);
    long now = 0;
    uint16_t ids[1];
    int x = 100;
    for (int f = 0; f < 5; f++, x += 30) {
        DetectBox b = box(x, 400, 120, 300, 0.8f);
        step(t, &now, &b, 1, ids);
    }
    const uint16_t id = ids[0];
    ASSERT(id != 0);
    /* Behind a shelf for a second, still walking. */
    for (int f = 0; f < 5; f++, x += 30)
        step(t, &now, NULL, 0, ids);
    DetectBox back = box(x, 400, 120, 300, 0.8f);
    step(t, &now, &back, 1, ids);
    ASSERT_EQ_FMTm("predicted through the gap", id, ids[0], "%d");
    /* Gone for longer than the lost time: a new person when they appear. */
    for (int f = 0; f < 12; f++)
        step(t, &now, NULL, 0, ids);
    DetectBox again = box(x, 400, 120, 300, 0.8f);
    step(t, &now, &again, 1, ids);
    step(t, &now, &again, 1, ids);
    ASSERT(ids[0] != 0 && ids[0] != id);
    detect_tracker_free(t);
    PASS();
}

TEST a_frame_after_a_long_gap_starts_afresh(void) {
    DetectTracker *t = detect_tracker_new(NULL);
    long now = 0;
    uint16_t ids[1];
    DetectBox b = box(400, 300, 120, 300, 0.8f);
    step(t, &now, &b, 1, ids);
    step(t, &now, &b, 1, ids);
    const uint16_t id = ids[0];
    ASSERT(id != 0);
    /* No frame at all for longer than the lost time -- the detector had
     * nothing to look at -- and someone is standing in the same place. */
    now += 2500;
    detect_tracker_update(t, &b, 1, now, ids);
    ASSERT_EQm("an expired track is not revived", 0, ids[0]);
    step(t, &now, &b, 1, ids);
    ASSERT(ids[0] != 0 && ids[0] != id);
    detect_tracker_free(t);
    PASS();
}

TEST a_wrapped_id_skips_one_still_in_use(void) {
    /* Ids on the first frame, and a track missed for two frames is gone: a
     * new id every other update, so the counter wraps within the test. */
    DetectTracker *t = detect_tracker_new(&(DetectTrackerParams){0.5f, 0.1f, 1, 300});
    long now = 0;
    uint16_t ids[2];
    DetectBox d[2] = {box(100, 300, 120, 300, 0.8f), box(900, 300, 120, 300, 0.8f)};
    step(t, &now, d, 2, ids);
    const uint16_t stays = ids[0];
    for (int i = 0; i < 70000; i++) {
        step(t, &now, d, 1, ids);
        ASSERT_EQ_FMT(stays, ids[0], "%d");
        step(t, &now, d, 2, ids);
        ASSERT_EQ_FMT(stays, ids[0], "%d");
        ASSERT(ids[1] != 0 && ids[1] != stays);
    }
    detect_tracker_free(t);
    PASS();
}

TEST two_people_crossing_keep_their_own_ids(void) {
    DetectTracker *t = detect_tracker_new(NULL);
    long now = 0;
    uint16_t ids[2], a = 0, b = 0;
    /* One walks right, the other left, at the same height, passing through
     * each other at frame 10. */
    for (int f = 0; f < 20; f++) {
        DetectBox d[2] = {box(100 + f * 40, 400, 100, 280, 0.8f),
                          box(900 - f * 40, 420, 100, 280, 0.8f)};
        step(t, &now, d, 2, ids);
        if (f == 1) {
            a = ids[0];
            b = ids[1];
            ASSERT(a && b && a != b);
        } else if (f > 1) {
            ASSERT_EQ_FMT(a, ids[0], "%d");
            ASSERT_EQ_FMT(b, ids[1], "%d");
        }
    }
    detect_tracker_free(t);
    PASS();
}

TEST a_weak_box_keeps_a_track_but_never_starts_one(void) {
    DetectTracker *t = detect_tracker_new(NULL);
    long now = 0;
    uint16_t ids[1];
    DetectBox strong = box(400, 300, 120, 300, 0.8f), weak = box(404, 300, 120, 300, 0.2f);
    step(t, &now, &strong, 1, ids);
    step(t, &now, &strong, 1, ids);
    const uint16_t id = ids[0];
    step(t, &now, &weak, 1, ids);
    ASSERT_EQ_FMTm("half hidden: still the same person", id, ids[0], "%d");
    DetectTracker *u = detect_tracker_new(NULL);
    now = 0;
    for (int f = 0; f < 5; f++)
        step(u, &now, &weak, 1, ids);
    ASSERT_EQm("weak boxes alone are no one", 0, ids[0]);
    detect_tracker_free(t);
    detect_tracker_free(u);
    PASS();
}

TEST a_box_only_joins_a_track_of_its_class(void) {
    DetectTracker *t = detect_tracker_new(NULL);
    long now = 0;
    uint16_t ids[1];
    DetectBox person = box(400, 300, 120, 300, 0.8f);
    step(t, &now, &person, 1, ids);
    step(t, &now, &person, 1, ids);
    const uint16_t id = ids[0];
    DetectBox car = person;
    car.cls = ACLASS_VEHICLE;
    step(t, &now, &car, 1, ids);
    ASSERT(ids[0] != id);
    detect_tracker_free(t);
    PASS();
}

TEST the_tracks_report_where_and_how_fast(void) {
    DetectTracker *t = detect_tracker_new(NULL);
    long now = 0;
    uint16_t ids[1];
    for (int f = 0; f < 20; f++) {
        DetectBox b = box(100 + f * 20, 400, 120, 300, 0.8f); /* 100 px a second */
        step(t, &now, &b, 1, ids);
    }
    DetectTrack tr[2];
    ASSERT_EQ(1, detect_tracker_tracks(t, tr, 2));
    ASSERT_IN_RANGE(100.0f, tr[0].vx, 15.0f);
    ASSERT_IN_RANGE(0.0f, tr[0].vy, 15.0f);
    ASSERT_IN_RANGE(480.0f, tr[0].x, 15.0f);
    ASSERT_EQ(20, tr[0].hits);
    ASSERT(tr[0].seen);
    detect_tracker_free(t);
    PASS();
}

/* Boxes from a camera over a car park at 5 fps: a
 * parked car's box as the detector drew it frame after frame, and clothes on
 * a car seat that it took, weakly, for a person -- on its 640x384 input, the
 * same box give or take a pixel, and now and then a smaller one inside it. */
static const DetectBox parked[] = {
    {4, 1078, 2018, 1076, ACLASS_VEHICLE, 0.82f},
    {7, 1075, 2018, 1082, ACLASS_VEHICLE, 0.85f},
    {2, 1076, 2020, 1083, ACLASS_VEHICLE, 0.85f},
    {4, 1083, 2018, 1070, ACLASS_VEHICLE, 0.85f},
    {4, 1085, 2020, 1067, ACLASS_VEHICLE, 0.86f},
    {2, 1070, 2019, 1089, ACLASS_VEHICLE, 0.84f},
};
static const int clothes_in[10][4] = {
    {111, 277, 171, 316}, {112, 275, 172, 317}, {112, 276, 171, 316},
    {112, 276, 171, 317}, {112, 277, 172, 317}, {113, 277, 171, 317},
    {112, 276, 172, 316}, {112, 277, 171, 316}, {112, 276, 171, 317},
    {135, 290, 168, 315},
};

/* An input box (x1, y1, x2, y2 on 640x384) on the 3840x2160 main stream. */
static DetectBox scaled(const int *c, float score) {
    return (DetectBox){c[0] * 6, (int)(c[1] * 5.625f), (c[2] - c[0]) * 6,
        (int)((c[3] - c[1]) * 5.625f), ACLASS_HUMAN, score};
}

TEST what_stands_in_place_never_moves(void) {
    DetectTracker *t = detect_tracker_new(NULL);
    long now = 0;
    uint16_t ids[2];
    for (int f = 0; f < 100; f++) {
        const DetectBox b[2] = {parked[f % 6], scaled(clothes_in[f % 10], 0.8f)};
        step(t, &now, b, 2, ids);
    }
    DetectTrack tr[8];
    const int n = detect_tracker_tracks(t, tr, 8);
    ASSERT(n >= 2);
    for (int i = 0; i < n; i++)
        ASSERT_FALSEm(tr[i].cls == ACLASS_VEHICLE ? "the parked car" : "the clothes",
            tr[i].moved);
    detect_tracker_free(t);
    PASS();
}

/* The person who walked past those cars, the same minute. */
TEST a_walker_moves_and_then_stands(void) {
    static const int walk[][4] = {
        {447, 288, 521, 383}, {427, 269, 504, 384}, {405, 258, 485, 384},
        {407, 238, 470, 384}, {398, 221, 457, 366}, {386, 214, 445, 366},
        {379, 201, 432, 347}, {370, 189, 421, 324}, {346, 183, 408, 325},
        {347, 173, 396, 310}, {338, 163, 384, 293}, {325, 159, 371, 294},
    };
    DetectTracker *t = detect_tracker_new(NULL);
    long now = 0;
    uint16_t ids[1];
    DetectTrack tr[2];
    DetectBox b = {0};
    int first_moved = -1;
    for (int f = 0; f < 12; f++) {
        b = scaled(walk[f], 0.8f);
        step(t, &now, &b, 1, ids);
        if (first_moved < 0 && detect_tracker_tracks(t, tr, 2) == 1 && tr[0].moved)
            first_moved = f;
    }
    ASSERTm("never moved", first_moved >= 0);
    ASSERT_LTm("moved within a second of being seen", first_moved, 5);
    ASSERT_EQ(1, detect_tracker_tracks(t, tr, 2));
    const long last_step = tr[0].moved_ms;
    ASSERT_GT(last_step, now - 1000);
    /* Then stands, the box jittering as the parked car's does. */
    for (int f = 0; f < 75; f++) {
        DetectBox s = b;
        s.x += parked[f % 6].x - 4;
        s.y += parked[f % 6].y - 1078;
        step(t, &now, &s, 1, ids);
    }
    ASSERT_EQ(1, detect_tracker_tracks(t, tr, 2));
    ASSERT(tr[0].moved);
    ASSERT_LTm("standing is not moving", tr[0].moved_ms, now - 10000);
    detect_tracker_free(t);
    PASS();
}

SUITE(detect_track) {
    RUN_TEST(a_person_walking_across_keeps_one_id);
    RUN_TEST(a_one_frame_fluke_never_gets_an_id);
    RUN_TEST(a_short_occlusion_keeps_the_id_a_long_one_does_not);
    RUN_TEST(a_frame_after_a_long_gap_starts_afresh);
    RUN_TEST(a_wrapped_id_skips_one_still_in_use);
    RUN_TEST(two_people_crossing_keep_their_own_ids);
    RUN_TEST(a_weak_box_keeps_a_track_but_never_starts_one);
    RUN_TEST(a_box_only_joins_a_track_of_its_class);
    RUN_TEST(the_tracks_report_where_and_how_fast);
    RUN_TEST(what_stands_in_place_never_moves);
    RUN_TEST(a_walker_moves_and_then_stands);
}

#include "test_lpr_run.inc"

int main(void)
{
    detect_lpr();
    detect_track();
    lpr_run_suite();
    printf("lpr: %d tests, %d failed\n", g_tests, g_failed);
    return g_failed ? 1 : 0;
}
