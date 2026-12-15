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
    if (!lpr_set_files(dir, NULL, ".nvtm", true, true, &files)) return NULL;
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
    ASSERT(lpr_set_files(dir, NULL, ".nvtm", true, false, &f));
    ASSERT_STR_EQ("", f.manifest);
    ASSERT(strstr(f.path[0], "lpr_spotter.nvtm"));
    ASSERT(strstr(f.path[3], "lpr_dec.bin"));
    ASSERT_FALSE(lpr_set_files(dir, NULL, ".img", true, false, &f)); /* no networks of that engine */
    ASSERT_FALSE(lpr_set_files(dir, "lpr-world-v2.json", ".nvtm", true, false, &f)); /* no such manifest */
    char head[96];
    snprintf(head, sizeof head, "%s/lpr_stn_head.bin", dir);
    unlink(head);
    ASSERT_FALSE(lpr_set_files(dir, NULL, ".nvtm", true, false, &f)); /* the split STN without its head */
    ASSERT(lpr_set_files(dir, NULL, ".nvtm", false, false, &f));     /* one that is not split needs none */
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

TEST a_sub_stream_box_maps_to_the_main_streams_pixels(void)
{
    /* the detector's 640x384 of a 640x360 sub-stream, in a 3840x2160 main */
    DetectBox b = lpr_box_scale(160, 96, 320, 288, 640, 384, 3840, 2160, 0.7f);
    ASSERT_EQ(960, b.x);
    ASSERT_EQ(540, b.y);
    ASSERT_EQ(960, b.w);
    ASSERT_EQ(1080, b.h);
    ASSERT_EQ(ACLASS_VEHICLE, b.cls);
    ASSERT_IN_RANGE(0.7, b.score, 1e-6);
    /* past the picture's edges: cut to it */
    b = lpr_box_scale(-10, 300, 700, 400, 640, 384, 2560, 1440, 0.5f);
    ASSERT_EQ(0, b.x);
    ASSERT_EQ(2560, b.w);
    ASSERT_EQ(1125, b.y);
    ASSERT_EQ(1440 - 1125, b.h);
    PASS();
}

TEST a_box_moves_on_at_its_tracks_speed(void)
{
    const LprRect r = { 1000, 800, 400, 300 };
    LprRect m = lpr_box_at(r, 200, -100, 500, PW, PH);
    ASSERT_EQ(1100, m.x);
    ASSERT_EQ(750, m.y);
    ASSERT_EQ(400, m.w);
    ASSERT_EQ(300, m.h);
    m = lpr_box_at(r, 200, -100, -500, PW, PH);     /* a keyframe before the look: back */
    ASSERT_EQ(900, m.x);
    ASSERT_EQ(850, m.y);
    m = lpr_box_at(r, 200, 0, 10000, PW, PH);       /* at most LPR_AHEAD_MAX_MS on */
    ASSERT_EQ(1000 + 200 * LPR_AHEAD_MAX_MS / 1000, m.x);
    m = lpr_box_at(r, 5000, 5000, 1000, PW, PH);    /* kept whole in the picture */
    ASSERT_EQ(PW - 400, m.x);
    ASSERT_EQ(PH - 300, m.y);
    PASS();
}

TEST a_keyframe_reads_the_vehicles_the_looks_found(void)
{
    char dir[32];
    ASSERT(first_models(dir));
    LprReader *r = fake_reader(dir, false);
    ASSERT(r);
    LprChan *c = lpr_chan_new(PW, PH);
    ASSERT(c);
    const DetectBox cars[3] = { { 1000, 600, 640, 480, ACLASS_VEHICLE, 0.8f },
                                { 100, 700, 500, 400, ACLASS_VEHICLE, 0.8f },
                                { 1800, 200, 500, 400, ACLASS_VEHICLE, 0.8f } };
    LprAim aim;
    /* a track is confirmed on its second sight: none due before, but the
     * car only just seen will be (its keyframe worth asking for now) */
    ASSERT_EQ(LPR_TRACK_SOON, lpr_chan_track(c, cars, 1, 1000));
    ASSERT_EQ(1, lpr_chan_fresh(c));
    ASSERT_EQ(LPR_TRACK_DUE, lpr_chan_track(c, cars, 1, 1250));
    ASSERT_EQ(0, lpr_chan_fresh(c));
    /* the looks only say so: nothing aimed at until a keyframe comes */
    ASSERT_EQ(LPR_TRACK_DUE, lpr_chan_track(c, cars, 1, 1500));
    ASSERT(lpr_chan_aim_at(c, 1600, &aim));
    ASSERT(aim.key != 0 && !aim.fallback);
    ASSERT(aim.roi.x <= cars[0].x && aim.roi.x + aim.roi.w >= cars[0].x + cars[0].w);
    /* one picture is one read of a vehicle, however often it is asked */
    LprAim again;
    ASSERT_FALSE(lpr_chan_aim_at(c, 1600, &again));
    static uint8_t look[LPR_ROI_W * LPR_ROI_H * 3 / 2];
    memset(look, 128, sizeof look);
    ASSERT(lpr_chan_read(r, c, &aim, look, 7, 1600));
    /* three cars: two read in one keyframe (LPR_KEY_READS), each another */
    uint64_t t = 1750;
    for (int i = 0; i < 3; i++, t += 250) lpr_chan_track(c, cars, 3, t);
    LprAim a1, a2, a3;
    ASSERT(lpr_chan_aim_at(c, t, &a1));
    ASSERT(lpr_chan_aim_at(c, t, &a2));
    ASSERT(a1.key != a2.key);
    ASSERT_FALSE(lpr_chan_aim_at(c, t, &a3));
    ASSERT(lpr_chan_aim_at(c, t + 1000, &a3)); /* the next keyframe */
    /* read a keyframe a second until the first car is decided */
    LprOut o;
    bool got = false;
    for (int i = 0; i < 40 && !got; i++) {
        t += 250;
        lpr_chan_track(c, cars, 1, t);
        if (i % 4 == 3)
            for (int k = 0; k < LPR_KEY_READS && lpr_chan_aim_at(c, t + 100, &aim); k++)
                lpr_chan_read(r, c, &aim, look, 9, t + 100);
        got = lpr_chan_take(c, &o);
    }
    for (int i = 0; i < 40 && !got; i++) {   /* gone */
        t += 250;
        lpr_chan_track(c, NULL, 0, t);
        got = lpr_chan_take(c, &o);
    }
    ASSERT(got);
    ASSERT(o.text[0]);
    lpr_chan_free(c);
    lpr_reader_close(r);
    lpr_known_clear();
    rm_models(dir);
    PASS();
}

TEST a_car_that_came_after_the_keyframe_is_not_read_in_it(void)
{
    /* a keyframe kept from 1000 (asked for ahead); a second car comes at
     * 1100: the keyframe has only the first */
    LprChan *c = lpr_chan_new(PW, PH);
    ASSERT(c);
    const DetectBox cars[2] = { { 1000, 600, 640, 480, ACLASS_VEHICLE, 0.8f },
                                { 100, 700, 800, 600, ACLASS_VEHICLE, 0.8f } };
    lpr_chan_track(c, cars, 1, 900);
    lpr_chan_track(c, cars, 2, 1100);
    lpr_chan_track(c, cars, 2, 1350);
    LprAim a1, a2;
    ASSERT(lpr_chan_aim_at(c, 1000, &a1));
    ASSERT(a1.vehicle.x > 500);
    ASSERT_FALSE(lpr_chan_aim_at(c, 1000, &a2));
    /* a keyframe after it came has both */
    ASSERT(lpr_chan_aim_at(c, 1400, &a1));
    ASSERT(lpr_chan_aim_at(c, 1400, &a2));
    lpr_chan_free(c);
    PASS();
}

TEST only_a_sure_wide_new_car_asks_for_its_keyframe_ahead(void)
{
    /* PW / 20 = 128 px is the least a vehicle is read at */
    LprChan *c = lpr_chan_new(PW, PH);
    ASSERT(c);
    const DetectBox weak = { 1000, 600, 640, 480, ACLASS_VEHICLE, 0.3f },
                    narrow = { 100, 700, 100, 80, ACLASS_VEHICLE, 0.9f },
                    person = { 1800, 200, 300, 600, ACLASS_HUMAN, 0.9f };
    ASSERT_EQ(LPR_TRACK_NONE, lpr_chan_track(c, &weak, 1, 1000));
    ASSERT_EQ(LPR_TRACK_NONE, lpr_chan_track(c, &narrow, 1, 1250));
    ASSERT_EQ(LPR_TRACK_NONE, lpr_chan_track(c, &person, 1, 1500));
    ASSERT_EQ(LPR_TRACK_NONE, lpr_chan_track(c, NULL, 0, 1750));
    lpr_chan_free(c);
    PASS();
}

TEST a_keyframe_after_the_look_sees_the_car_further_on(void)
{
    /* the same car driving right at about 600 px/s, looked at four times a
     * second; a keyframe 500 ms after the last look aims further right
     * than one at the look's own time */
    LprChan *c1 = lpr_chan_new(PW, PH), *c2 = lpr_chan_new(PW, PH);
    ASSERT(c1 && c2);
    uint64_t t = 1000;
    for (int i = 0; i < 6; i++, t += 250) {
        const DetectBox car = { 400 + i * 150, 600, 640, 480, ACLASS_VEHICLE, 0.8f };
        lpr_chan_track(c1, &car, 1, t);
        lpr_chan_track(c2, &car, 1, t);
    }
    t -= 250;
    LprAim now, later;
    ASSERT(lpr_chan_aim_at(c1, t, &now));
    ASSERT(lpr_chan_aim_at(c2, t + 500, &later));
    ASSERT(later.vehicle.x - now.vehicle.x > 150);
    ASSERT(later.vehicle.x - now.vehicle.x < 450);
    lpr_chan_free(c1);
    lpr_chan_free(c2);
    PASS();
}

TEST a_parked_car_keeps_its_track_between_forced_looks(void)
{
    /* the recorder's gate looks at a still picture in a forced cycle every
     * 3 s (4 s at the low rate's one picture a second): the car standing
     * there is the same car each cycle, not a new one asking for its
     * keyframe ahead; gone longer, a car there is new */
    LprChan *c = lpr_chan_new(PW, PH);
    ASSERT(c);
    const DetectBox car = { 1000, 600, 640, 480, ACLASS_VEHICLE, 0.8f };
    ASSERT_EQ(LPR_TRACK_SOON, lpr_chan_track(c, &car, 1, 1000));
    ASSERT_EQ(LPR_TRACK_DUE, lpr_chan_track(c, &car, 1, 1250));
    uint64_t t = 1250;
    for (int i = 0; i < 6; i++) {
        t += i % 2 ? 4000 : 3300;
        ASSERT(lpr_chan_track(c, &car, 1, t) != LPR_TRACK_SOON);
        t += 250;
        ASSERT(lpr_chan_track(c, &car, 1, t) != LPR_TRACK_SOON);
    }
    t += LPR_TRACK_LOST_MS + 1000;
    ASSERT_EQ(LPR_TRACK_SOON, lpr_chan_track(c, &car, 1, t));
    lpr_chan_free(c);
    PASS();
}

static void lpr_run_suite(void)
{
    RUN_TEST(a_parked_car_keeps_its_track_between_forced_looks);
    RUN_TEST(a_sub_stream_box_maps_to_the_main_streams_pixels);
    RUN_TEST(a_box_moves_on_at_its_tracks_speed);
    RUN_TEST(a_keyframe_reads_the_vehicles_the_looks_found);
    RUN_TEST(only_a_sure_wide_new_car_asks_for_its_keyframe_ahead);
    RUN_TEST(a_car_that_came_after_the_keyframe_is_not_read_in_it);
    RUN_TEST(a_keyframe_after_the_look_sees_the_car_further_on);
    RUN_TEST(a_set_missing_a_file_is_no_model);
    RUN_TEST(a_car_is_tracked_aimed_at_and_its_plate_handed_out);
    RUN_TEST(a_recognizer_that_does_not_run_ends_the_look);
    RUN_TEST(a_reader_refuses_a_decoder_of_another_alphabet);
}
