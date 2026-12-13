/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test_lpr_run.inc — a camera's reads end to end (lpr_run.h), included by
 * test_lpr.c for its helpers: the model found in a directory, a car
 * tracked and aimed at, its looks read through a backend that pretends to
 * be the engine (one plate in the spotter's maps, the reference's
 * recognizer outputs), and what the votes decide handed out. */
#include "lpr_run.h"

typedef struct {
    uint8_t spot[LPR_SPOT_W * LPR_SPOT_H * 3 / 2];
    int16_t feat[V26_T * LPR_FEAT], proj[V26_T * LPR_HIDDEN];
    int spots, stns, recs;
    bool fail_rec;
} fake_be_t;

static uint8_t *fake_spot_in(void *be) { return ((fake_be_t *)be)->spot; }

static bool fake_spot(void *be, LprMap *m8, LprMap *m16, uint64_t *us)
{
    fake_be_t *f = be;
    f->spots++;
    quiet();
    /* one plate, 120x30 spotter pixels, in the middle of the look */
    put(s8, S8_W, S8_W / 2, S8_H / 2, 6, 0.5f, 0.5f, 120, 30, 0, 8);
    *m8 = (LprMap){ s8, S8_W, S8_H, 8, PITCH, 0.001f, NULL };
    *m16 = (LprMap){ s16, S16_W, S16_H, 8, PITCH, 0.001f, NULL };
    *us += 6000;
    return true;
}

static bool fake_stn(void *be, const uint8_t *crop, float *raw, uint64_t *us)
{
    (void)crop;
    ((fake_be_t *)be)->stns++;
    for (int i = 0; i < 2 * LPR_K; i++) raw[i] = 0.8f * sinf((float)i);
    *us += 120;
    return true;
}

static bool fake_rec(void *be, const uint8_t *rect, LprMap *feat, LprMap *proj, uint64_t *us)
{
    (void)rect;
    fake_be_t *f = be;
    f->recs++;
    if (f->fail_rec) return false;
    *feat = (LprMap){ f->feat, V26_T, 1, LPR_FEAT, LPR_FEAT, 0.001f, NULL };
    *proj = (LprMap){ f->proj, V26_T, 1, LPR_HIDDEN, LPR_HIDDEN, 0.002f, NULL };
    *us += 10600;
    return true;
}

static fake_be_t *g_fake;

static void fake_free(void *be)
{
    if (be == g_fake) g_fake = NULL;
    free(be);
}

/* A directory with the first models' files: empty networks (the fake runs
 * none) and the reference decoder. */
static bool first_models(char dir[32])
{
    strcpy(dir, "/tmp/lpr-run-XXXXXX");
    if (!mkdtemp(dir)) return false;
    static const char *const nets[] = { "lpr_spotter.nvtm", "lpr_stn.nvtm", "lpr_rec.nvtm", "lpr_stn_head.bin" };
    char path[96];
    for (int i = 0; i < 4; i++) {
        snprintf(path, sizeof path, "%s/%s", dir, nets[i]);
        FILE *f = fopen(path, "wb");
        if (!f) return false;
        fclose(f);
    }
    size_t size;
    uint8_t *blob = lcg_decoder(V26_VOCAB, 12345, &size);
    snprintf(path, sizeof path, "%s/lpr_dec.bin", dir);
    FILE *f = blob ? fopen(path, "wb") : NULL;
    bool ok = f && fwrite(blob, 1, size, f) == size;
    if (f) fclose(f);
    free(blob);
    return ok;
}

static void rm_models(const char *dir)
{
    static const char *const files[] = { "lpr_spotter.nvtm", "lpr_stn.nvtm", "lpr_rec.nvtm", "lpr_stn_head.bin",
                                         "lpr_dec.bin" };
    char path[96];
    for (int i = 0; i < 5; i++) {
        snprintf(path, sizeof path, "%s/%s", dir, files[i]);
        unlink(path);
    }
    rmdir(dir);
}

static LprReader *fake_reader(const char *dir, bool fail_rec)
{
    LprFiles files;
    if (!lpr_find_model(dir, ".nvtm", true, true, &files)) return NULL;
    fake_be_t *f = calloc(1, sizeof *f);
    if (!f) return NULL;
    f->fail_rec = fail_rec;
    lcg = 777;
    for (int i = 0; i < V26_T * LPR_FEAT; i++) f->feat[i] = (int16_t)lcg_next(4000);
    for (int i = 0; i < V26_T * LPR_HIDDEN; i++) f->proj[i] = (int16_t)lcg_next(4000);
    g_fake = f;
    const LprBackend be = { .be = f, .ext = ".nvtm", .stn_head = true, .bt601 = true, .spot_in = fake_spot_in,
                            .spot = fake_spot, .stn = fake_stn, .rec = fake_rec, .free = fake_free };
    return lpr_reader_open(&be, dir, &files);
}

TEST a_set_missing_a_file_is_no_model(void)
{
    char dir[32];
    ASSERT(first_models(dir));
    LprFiles f;
    ASSERT(lpr_find_model(dir, ".nvtm", true, false, &f));
    ASSERT_STR_EQ("", f.manifest);
    ASSERT(strstr(f.path[0], "lpr_spotter.nvtm"));
    ASSERT(strstr(f.path[3], "lpr_dec.bin"));
    ASSERT_FALSE(lpr_find_model(dir, ".img", true, false, &f)); /* no networks of that engine */
    char head[96];
    snprintf(head, sizeof head, "%s/lpr_stn_head.bin", dir);
    unlink(head);
    ASSERT_FALSE(lpr_find_model(dir, ".nvtm", true, false, &f)); /* the split STN without its head */
    ASSERT(lpr_find_model(dir, ".nvtm", false, false, &f));     /* one that is not split needs none */
    rm_models(dir);
    PASS();
}

#define PW 2560
#define PH 1440

TEST a_car_is_tracked_aimed_at_and_its_plate_handed_out(void)
{
    char dir[32];
    ASSERT(first_models(dir));
    LprReader *r = fake_reader(dir, false);
    ASSERT(r);
    LprChan *c = lpr_chan_new(PW, PH);
    ASSERT(c);
    const DetectBox car = { 1000, 600, 640, 480, ACLASS_VEHICLE, 0.8f };
    const DetectBox person = { 200, 300, 100, 300, ACLASS_HUMAN, 0.9f };
    const DetectBox both[2] = { person, car };
    LprAim aim;
    /* the tracker confirms a track on its second sight: nothing to aim at before */
    ASSERT_FALSE(lpr_chan_aim(c, both, 2, 1000, &aim));
    ASSERT(lpr_chan_aim(c, both, 2, 1250, &aim));
    ASSERT_FALSE(aim.fallback);
    ASSERT(aim.key != 0);
    /* the look: the car with room around it, 13:8, inside the picture */
    ASSERT(aim.roi.x <= car.x && aim.roi.y <= car.y);
    ASSERT(aim.roi.x + aim.roi.w >= car.x + car.w && aim.roi.y + aim.roi.h >= car.y + car.h);
    ASSERT(aim.roi.x >= 0 && aim.roi.y >= 0 && aim.roi.x + aim.roi.w <= PW && aim.roi.y + aim.roi.h <= PH);
    ASSERT_IN_RANGE(13.0 / 8.0, (double)aim.roi.w / aim.roi.h, 0.02);
    static uint8_t look[LPR_ROI_W * LPR_ROI_H * 3 / 2];
    memset(look, 128, sizeof look);
    ASSERT(lpr_chan_read(r, c, &aim, look, 42, 1260));
    ASSERT(g_fake && g_fake->spots == 1 && g_fake->recs >= 1);
    uint64_t us, looks;
    lpr_reader_stats(r, &us, &looks);
    ASSERT_EQ(1, (int)looks);
    ASSERT(us >= 6000 + 120 + 10600);

    /* What the reference's recognizer outputs read as. */
    LprDecoder dec;
    size_t size;
    uint8_t *blob = lcg_decoder(V26_VOCAB, 12345, &size);
    ASSERT(blob && lpr_decoder_from_memory(&dec, blob, size));
    free(blob);
    const LprMap mf = { g_fake->feat, V26_T, 1, LPR_FEAT, LPR_FEAT, 0.001f, NULL };
    const LprMap mp = { g_fake->proj, V26_T, 1, LPR_HIDDEN, LPR_HIDDEN, 0.002f, NULL };
    char want[LPR_TEXT_MAX];
    float per[LPR_STEPS];
    int glyphs;
    const float conf = lpr_decode(&dec, &mf, &mp, want, per, &glyphs);
    lpr_decoder_free(&dec);
    ASSERT(want[0]);

    /* Read until the car is done with: confirmed when its reads are sure,
     * else, once it has left, its best read handed out unconfirmed. */
    LprOut o;
    bool got = false;
    uint64_t t = 1260;
    for (int i = 0; i < 40 && !got; i++) {
        t += 250;
        if (lpr_chan_aim(c, both, 2, t, &aim)) lpr_chan_read(r, c, &aim, look, 42, t);
        got = lpr_chan_take(c, &o);
    }
    for (int i = 0; i < 40 && !got; i++) {   /* the car gone */
        t += 250;
        lpr_chan_aim(c, &person, 1, t, &aim);
        got = lpr_chan_take(c, &o);
    }
    ASSERT(got);
    ASSERT_STR_EQ(want, o.text);
    if (o.unconfirmed)
        ASSERT_IN_RANGE(conf * 100, o.conf, 1.0);
    ASSERT(o.plate.w > 0 && o.plate.h > 0);
    ASSERT(o.plate.x >= aim.roi.x - 1 || o.unconfirmed);
    ASSERT_EQ(42, (int)o.pts_us);
    ASSERT_FALSE(lpr_chan_take(c, &o)); /* once */
    /* a stored look read on its own (VIGIL_LPR_PROBE) */
    char ptext[LPR_TEXT_MAX];
    float pconf;
    ASSERT_EQ(1, lpr_reader_probe(r, look, ptext, &pconf));
    ASSERT_STR_EQ(want, ptext);
    ASSERT(pconf > 0);
    lpr_chan_free(c);
    lpr_reader_close(r);
    ASSERT(g_fake == NULL);             /* the backend given back */
    lpr_known_clear();
    rm_models(dir);
    PASS();
}

TEST a_recognizer_that_does_not_run_ends_the_look(void)
{
    char dir[32];
    ASSERT(first_models(dir));
    LprReader *r = fake_reader(dir, true);
    ASSERT(r);
    LprChan *c = lpr_chan_new(PW, PH);
    const DetectBox car = { 1000, 600, 640, 480, ACLASS_VEHICLE, 0.8f };
    LprAim aim;
    lpr_chan_aim(c, &car, 1, 1000, &aim);
    ASSERT(lpr_chan_aim(c, &car, 1, 1250, &aim));
    static uint8_t look[LPR_ROI_W * LPR_ROI_H * 3 / 2];
    ASSERT_FALSE(lpr_chan_read(r, c, &aim, look, 0, 1260));
    LprOut o;
    ASSERT_FALSE(lpr_chan_take(c, &o));
    lpr_chan_free(c);
    lpr_reader_close(r);
    rm_models(dir);
    PASS();
}

TEST a_reader_refuses_a_decoder_of_another_alphabet(void)
{
    char dir[32];
    ASSERT(first_models(dir));
    /* a decoder of 10 glyphs beside the first models' 39 */
    size_t size;
    uint8_t *blob = lcg_decoder(13, 1, &size);
    char path[96];
    snprintf(path, sizeof path, "%s/lpr_dec.bin", dir);
    FILE *f = fopen(path, "wb");
    ASSERT(f && blob);
    fwrite(blob, 1, size, f);
    fclose(f);
    free(blob);
    ASSERT_EQ(NULL, fake_reader(dir, false));
    ASSERT(g_fake == NULL);             /* given back on the failure too */
    rm_models(dir);
    PASS();
}

static void lpr_run_suite(void)
{
    RUN_TEST(a_set_missing_a_file_is_no_model);
    RUN_TEST(a_car_is_tracked_aimed_at_and_its_plate_handed_out);
    RUN_TEST(a_recognizer_that_does_not_run_ends_the_look);
    RUN_TEST(a_reader_refuses_a_decoder_of_another_alphabet);
}
