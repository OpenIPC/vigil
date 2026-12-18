/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test_models.c — models.h: the catalogue from a real copy of GitHub's
 * release list of OpenIPC/nvtnpu-models (v1 to v3, trimmed to the fields
 * read) and its set manifests, the sets on disk, the lookup's order.
 * Included by test_core.c. */
#include "models.h"

static void put_file(const char *dir, const char *name, const void *data, size_t len)
{
    char p[600];
    snprintf(p, sizeof p, "%s/%s", dir, name);
    FILE *f = fopen(p, "wb");
    if (f) {
        fwrite(data, 1, len, f);
        fclose(f);
    }
}

static void test_models_catalogue(void)
{
    size_t len, wl, rl;
    char *rel = (char *)load("models_releases.json", &len);
    char *world = (char *)load("models_lpr-world-v2.json", &wl);
    char *ru = (char *)load("models_lpr_recognizer.json", &rl);
    models_release_t *r = calloc(8, sizeof *r);
    int n = models_releases_parse(rel, len, r, 8);
    CHECK(n == 3 && !strcmp(r[0].tag, "v3") && !strcmp(r[2].tag, "v1") && !strcmp(r[0].published, "2026-12-10"),
          "models: three releases, newest first (%d)", n);
    CHECK(n >= 1 && r[0].n == 13 && strlen(r[0].a[0].sha256) == 64 && r[0].a[0].size > 0 &&
              !strncmp(r[0].a[0].url, "https://github.com/OpenIPC/nvtnpu-models/releases/download/v3/", 62),
          "models: v3's assets with their sizes, digests and URLs (%d)", n >= 1 ? r[0].n : -1);
    int idx[8];
    int c3 = models_manifest_candidates(&r[0], idx, 8);
    CHECK(c3 == 1 && !strcmp(r[0].a[idx[0]].name, "lpr-world-v2.json"),
          "models: v3's one set manifest candidate (%d)", c3);
    int w = idx[0];
    int c2 = models_manifest_candidates(&r[1], idx, 8);
    CHECK(c2 == 1 && !strcmp(r[1].a[idx[0]].name, "lpr_recognizer.json"), "models: v2's (%d)", c2);
    int ri = idx[0];
    CHECK(models_manifest_candidates(&r[2], idx, 8) == 0, "models: v1 has none (yolov8n.json is its network's)");

    models_set_t o;
    CHECK(models_offer_from(&r[0], w, world, wl, &o) == 0, "models: lpr-world-v2 is an offer");
    static const char *const want3[] = { "lpr-spotter-v13b.nvtm", "lpr-spotter-v13b.json", "lpr-world-v2-stn.nvtm",
                                         "lpr-world-v2-stn_head.bin", "lpr-world-v2-rec.nvtm", "lpr-world-v2-dec.bin",
                                         "lpr-world-v2-region.bin", "lpr-world-v2.json" };
    int same = o.n_files == 8;
    for (int i = 0; same && i < 8; ++i) same = !strcmp(o.file[i].name, want3[i]);
    CHECK(same && !strcmp(o.name, "lpr-world-v2") && !strcmp(o.id, "v3/lpr-world-v2") && !o.fixed &&
              !strcmp(o.codes, "ru,cn,nl,de,be,fr,pl,es,it") && o.bytes == 11604453ull,
          "models: its files in order, the manifest last; nine countries; %llu bytes", o.bytes);
    CHECK(!strcmp(o.file[4].sha256, "10df413182f9962a55524ef91a00be3a4f220527ae5d57068731615ee57f256a"),
          "models: the recognizer's sha256 is the release's");
    models_set_t f;
    CHECK(models_offer_from(&r[1], ri, ru, rl, &f) == 0, "models: v2's fixed names are an offer");
    static const char *const want2[] = { "lpr_spotter.nvtm", "lpr_spotter.json", "lpr_stn.nvtm", "lpr_stn_head.bin",
                                         "lpr_rec.nvtm", "lpr_dec.bin", "lpr_recognizer.json" };
    same = f.n_files == 7;
    for (int i = 0; same && i < 7; ++i) same = !strcmp(f.file[i].name, want2[i]);
    CHECK(same && f.fixed && !strcmp(f.name, MODELS_FIXED_NAME) && !strcmp(f.id, "v2/lpr") && !f.codes[0],
          "models: lpr_spotter, lpr_stn, lpr_rec, lpr_dec and the recognizer's manifest last (%d)", f.n_files);
    /* a manifest naming files its release does not have */
    CHECK(models_offer_from(&r[1], ri, world, wl, &f) < 0, "models: lpr-world-v2 against v2's assets: no offer");
    CHECK(models_offer_from(&r[0], w, "{\"name\": \"x\"}", 13, &f) < 0, "models: a JSON that is no set: no offer");
    CHECK(models_releases_parse("{}", 2, r, 8) < 0, "models: not a release list");
    /* a file whose sha256 neither the release nor the manifest gives: no
     * offer (nothing would check its bytes); the fixed-names manifest's own
     * hashes stand in for the release's */
    models_release_t *nr = malloc(sizeof *nr);
    if (nr) {
        *nr = r[0];
        int sp = -1;
        for (int i = 0; i < nr->n; ++i)
            if (!strcmp(nr->a[i].name, "lpr-spotter-v13b.nvtm")) sp = i;
        if (sp >= 0) nr->a[sp].sha256[0] = 0;
        CHECK(sp >= 0 && models_offer_from(nr, w, world, wl, &f) < 0, "models: a file with no sha256: no offer");
        *nr = r[1];
        int dc = -1;
        for (int i = 0; i < nr->n; ++i)
            if (!strcmp(nr->a[i].name, "lpr_dec.bin")) dc = i;
        if (dc >= 0) nr->a[dc].sha256[0] = 0;
        CHECK(dc >= 0 && models_offer_from(nr, ri, ru, rl, &f) == 0 && strlen(f.file[5].sha256) == 64,
              "models: the release's digest missing, the manifest's sha256 used (%s)", f.file[5].name);
        free(nr);
    }

    /* the set on disk: incomplete until its files are there */
    char dir[] = "/tmp/vigil-models-test-XXXXXX";
    if (!mkdtemp(dir)) return;
    put_file(dir, "lpr-world-v2.json", world, wl);
    put_file(dir, "yolov8n.json", "{\"model\": {\"output\": \"boxes\"}}", 30);
    models_set_t s[4];
    int k = models_sets_scan(dir, s, 4);
    CHECK(k == 1 && !s[0].complete && !strcmp(s[0].missing, "lpr-spotter-v13b.nvtm"),
          "models: a manifest without its files: incomplete (%d %s)", k, k ? s[0].missing : "");
    for (int i = 0; i < 8; ++i)
        if (strcmp(want3[i], "lpr-world-v2.json") && strcmp(want3[i], "lpr-spotter-v13b.json")) put_file(dir, want3[i], "x", 1);
    k = models_sets_scan(dir, s, 4);
    CHECK(k == 1 && s[0].complete && s[0].n_files == 7 && !strcmp(s[0].codes, o.codes),
          "models: with its files, complete (%d)", k);
    CHECK(!strcmp(models_offer_state(&o, s, k), "differs"), "models: files that are not the release's: differs");
    /* the index of a download: sizes and hashes as fetched */
    CHECK(models_index_put(dir, "lpr-world-v2-rec.nvtm", 5, "ab", "v3") == 0, "models: index written");
    unsigned long long isz = 0;
    char sha[65], tag[8];
    CHECK(models_index_get(dir, "lpr-world-v2-rec.nvtm", &isz, sha, tag, sizeof tag) == 0 && isz == 5 &&
              !strcmp(tag, "v3"), "models: index read back");
    k = models_sets_scan(dir, s, 4);
    CHECK(k == 1 && !s[0].complete, "models: a file whose size is not the index's: incomplete");
    models_index_put(dir, "lpr-world-v2-rec.nvtm", 0, NULL, NULL);
    CHECK(models_index_get(dir, "lpr-world-v2-rec.nvtm", &isz, sha, tag, sizeof tag) < 0, "models: index entry forgotten");

    /* the lookup: models.path, then the firmware's (VIGIL_MODELS); no disk here */
    char fw[] = "/tmp/vigil-models-fw-XXXXXX";
    if (mkdtemp(fw)) {
        setenv("VIGIL_MODELS", fw, 1);
        put_file(fw, "yolov8n.nvtm", "y", 1);
        put_file(fw, "lpr-world-v2-dec.bin", "fw", 2);
        vigil_config_t *cfg = calloc(1, sizeof *cfg);
        config_defaults(cfg);
        snprintf(cfg->models.path, sizeof cfg->models.path, "%s", dir);
        snprintf(cfg->record.path, sizeof cfg->record.path, "/nonexistent-disk/rec");
        models_apply(cfg);
        models_dir_t d[MODELS_DIRS];
        int nd = models_dirs(d);
        CHECK(nd == 2 && d[0].kind == MODELS_DIR_CUSTOM && d[1].kind == MODELS_DIR_BUILTIN && !strcmp(d[1].path, fw),
              "models: the user's directory, then the firmware's (%d)", nd);
        char p[512];
        CHECK(models_path("lpr-world-v2-dec.bin", p, sizeof p) == 0 && !strncmp(p, dir, strlen(dir)),
              "models: a file in both found in the user's directory (%s)", p);
        CHECK(models_path("yolov8n.nvtm", p, sizeof p) == 0 && !strncmp(p, fw, strlen(fw)),
              "models: one only the firmware has found there");
        CHECK(models_path("../etc/passwd", p, sizeof p) < 0 && models_path("none.bin", p, sizeof p) < 0,
              "models: a path, or a file nowhere: none");
        models_dir_kind_t kind;
        char why[200];
        CHECK(models_install_dir(p, sizeof p, &kind, why, sizeof why) == 0 && kind == MODELS_DIR_CUSTOM,
              "models: downloads go to the user's directory");
        unsigned long long fb = 0;
        char gone[600];
        snprintf(gone, sizeof gone, "%s/not-yet/vigil-models", dir);
        CHECK(models_free_bytes(gone, &fb) == 0 && fb > 0 && models_free_bytes("relative", &fb) < 0,
              "models: the room of a directory not made yet: its parent's (%llu)", fb);
        cfg->models.path[0] = 0;
        models_apply(cfg);
        CHECK(models_install_dir(p, sizeof p, &kind, why, sizeof why) < 0 && strstr(why, "no recording disk"),
              "models: no disk and no directory of the user's: nowhere to download (%s)", why);
        unsetenv("VIGIL_MODELS");
        free(cfg);
        char cmd[700];
        snprintf(cmd, sizeof cmd, "rm -rf '%s'", fw);
        if (system(cmd)) {}
    }
    char cmd[700];
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", dir);
    if (system(cmd)) {}
    free(r);
    free(rel);
    free(world);
    free(ru);
}

/* Why faces and plates are not looked for: the texts Recorder events and
 * the API show. The releases so far (v1..v3) have no face model, so a
 * check says none is published, not that one is missing to download; a
 * board whose memory holds no plates says so, whatever sets are there. */
static void test_models_why(void)
{
    size_t len;
    char *rel = (char *)load("models_releases.json", &len);
    models_release_t *r = calloc(8, sizeof *r);
    int n = rel && r ? models_releases_parse(rel, len, r, 8) : 0, face = 0;
    for (int i = 0; i < n; ++i) face |= models_release_asset(&r[i], MODELS_FACE) >= 0;
    CHECK(n == 3 && !face && models_release_asset(&r[0], "lpr-world-v2.json") >= 0,
          "models: no release has the face model (%d releases)", n);
    if (n) {
        models_release_t v4 = r[0];
        snprintf(v4.a[v4.n].name, sizeof v4.a[0].name, "%s", MODELS_FACE);
        v4.a[v4.n++].size = 1;
        CHECK(models_release_asset(&v4, MODELS_FACE) == v4.n - 1, "models: a release with it is found");
    }
    char w[200];
    models_face_why(0, "", 1, "", w, sizeof w);
    CHECK(strstr(w, "none published") != NULL, "models: faces, checked, none published (%s)", w);
    models_face_why(0, "", 1, "v4", w, sizeof w);
    CHECK(strstr(w, "copy " MODELS_FACE) && strstr(w, "release v4"), "models: faces, published in v4 (%s)", w);
    models_face_why(0, "", 0, "", w, sizeof w);
    CHECK(strstr(w, MODELS_FACE) && !strstr(w, "published"), "models: faces, not checked (%s)", w);
    models_face_why(1, "The face model did not load (see the log)", 1, "", w, sizeof w);
    CHECK(strstr(w, "did not load") != NULL, "models: faces, there but refused: the platform's (%s)", w);
    /* plates: the memory first (a download would not help), then the set */
    models_plate_why("lpr", 1, 0, 52u << 10, 64u << 10, 0, w, sizeof w);
    CHECK(strstr(w, "memory") && strstr(w, "52 of 64 MiB"), "models: plates, no room (%s)", w);
    models_plate_why("lpr", 0, 0, 52u << 10, 64u << 10, 0, w, sizeof w);
    CHECK(strstr(w, "memory") != NULL, "models: plates, no room and no set: the room (%s)", w);
    models_plate_why("lpr-x", 0, 1, 0, 0, 0, w, sizeof w);
    CHECK(strstr(w, "lpr-x is not installed") != NULL, "models: plates, the chosen set not there (%s)", w);
    models_plate_why("", 0, 1, 0, 0, 0, w, sizeof w);
    CHECK(strstr(w, "No plate model set installed") != NULL, "models: plates, none at all (%s)", w);
    models_plate_why("lpr", 1, 1, 0, 0, 1, w, sizeof w);
    CHECK(strstr(w, "lpr did not load") != NULL, "models: plates, refused (%s)", w);
    models_plate_why("lpr", 1, 1, 0, 0, 0, w, sizeof w);
    CHECK(!w[0], "models: plates read: no why");

    /* release v2's fixed names and v3's lpr-world-v2 in one directory (as
     * downloaded one after the other): both sets, "lpr" the v2 one */
    size_t wl, rl;
    char *world = (char *)load("models_lpr-world-v2.json", &wl), *ru = (char *)load("models_lpr_recognizer.json", &rl);
    char dir[] = "/tmp/vigil-models-why-XXXXXX";
    if (world && ru && mkdtemp(dir)) {
        static const char *const files[] = { "lpr_spotter.nvtm", "lpr_spotter.json", "lpr_stn.nvtm", "lpr_stn_head.bin",
                                             "lpr_rec.nvtm", "lpr_dec.bin", "lpr-spotter-v13b.nvtm",
                                             "lpr-spotter-v13b.json", "lpr-world-v2-stn.nvtm",
                                             "lpr-world-v2-stn_head.bin", "lpr-world-v2-rec.nvtm",
                                             "lpr-world-v2-dec.bin", "lpr-world-v2-region.bin" };
        for (size_t i = 0; i < sizeof files / sizeof files[0]; ++i) put_file(dir, files[i], "x", 1);
        put_file(dir, "lpr_recognizer.json", ru, rl);
        put_file(dir, "lpr-world-v2.json", world, wl);
        models_set_t s[4];
        int k = models_sets_scan(dir, s, 4);
        CHECK(k == 2 && !strcmp(s[0].name, MODELS_FIXED_NAME) && s[0].fixed && s[0].complete &&
                  !strcmp(s[1].name, "lpr-world-v2") && s[1].complete,
              "models: v2's and v3's sets side by side, both whole (%d)", k);
        char cmd[100];
        snprintf(cmd, sizeof cmd, "rm -rf '%s'", dir);
        if (system(cmd)) {}
    }
    free(world);
    free(ru);
    free(r);
    free(rel);
}
