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
    CHECK(strstr(w, "not published in a release or on master") != NULL, "models: faces, checked, none published (%s)", w);
    models_face_why(0, "", 1, "v4", w, sizeof w);
    CHECK(strstr(w, "download it in Plate models") && strstr(w, "release v4"), "models: faces, published in v4 (%s)", w);
    models_face_why(0, "", 1, MODELS_MASTER, w, sizeof w);
    CHECK(strstr(w, "download it in Plate models") && strstr(w, "from master, unreleased"),
          "models: faces, only on master (%s)", w);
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

/* Master's files where no release has a model (the face networks merged
 * before a release): the tree as a release of its own, the hashes from
 * SHA256SUMS or the manifests, the face networks as offers marked
 * unreleased. */
static void test_models_master(void)
{
    static const char tree[] =
        "{\"sha\": \"x\", \"truncated\": false, \"tree\": ["
        "{\"path\": \".github/workflows/check.yml\", \"type\": \"blob\", \"size\": 1947},"
        "{\"path\": \"FORMAT.md\", \"type\": \"blob\", \"size\": 3726},"
        "{\"path\": \"SHA256SUMS\", \"type\": \"blob\", \"size\": 300},"
        "{\"path\": \"manifests.json\", \"type\": \"blob\", \"size\": 4373},"
        "{\"path\": \"nvtc/ops.json\", \"type\": \"blob\", \"size\": 10},"
        "{\"path\": \"scripts/x.json\", \"type\": \"blob\", \"size\": 10},"
        "{\"path\": \"out\", \"type\": \"tree\"},"
        "{\"path\": \"out/bad name.nvtm\", \"type\": \"blob\", \"size\": 10},"
        "{\"path\": \"out/sface-112.json\", \"type\": \"blob\", \"size\": 900},"
        "{\"path\": \"out/sface-112.nvtm\", \"type\": \"blob\", \"size\": 21606896},"
        "{\"path\": \"out/yunet-160x160.json\", \"type\": \"blob\", \"size\": 800},"
        "{\"path\": \"out/yunet-160x160.nvtm\", \"type\": \"blob\", \"size\": 1300000},"
        "{\"path\": \"out/empty.bin\", \"type\": \"blob\", \"size\": 0}]}";
    models_release_t *m = calloc(1, sizeof *m);
    int n = models_tree_parse(tree, sizeof tree - 1, "https://raw.example/master", m);
    int y = models_release_asset(m, MODELS_FACE), sf = models_release_asset(m, MODELS_FACE_EMB);
    CHECK(n == 6 && m->unreleased && !strcmp(m->tag, MODELS_MASTER) && y >= 0 && sf >= 0 &&
              models_release_asset(m, "check.yml") < 0 && models_release_asset(m, "ops.json") < 0 &&
              models_release_asset(m, "x.json") < 0 && models_release_asset(m, "empty.bin") < 0,
          "models: master's tree, its models' files only (%d)", n);
    CHECK(y >= 0 && !strcmp(m->a[y].url, "https://raw.example/master/out/yunet-160x160.nvtm") && m->a[y].size == 1300000 &&
              !m->a[y].sha256[0],
          "models: a file of master's at its raw URL, no sha256 yet (%s)", y >= 0 ? m->a[y].url : "");
    CHECK(models_tree_parse("[]", 2, "x", m) < 0, "models: not a tree");
    n = models_tree_parse(tree, sizeof tree - 1, "https://raw.example/master", m);
    models_set_t o;
    CHECK(models_face_offer(m, MODELS_FACE, NULL, 0, &o) < 0, "models: no sha256 anywhere: no offer");
    /* the manifest's record of the network: offered, the manifest itself left out */
    static const char sman[] = "{\"model\": {\"name\": \"sface-112\", \"output\": \"embedding\", \"files\": "
                               "{\"sface-112.nvtm\": \"DC50E5A1C8A98D9C0EDF2845D5C99CAC671BF8FA86D1E449AB109C131791C852\"}}}";
    CHECK(models_face_offer(m, MODELS_FACE_EMB, sman, sizeof sman - 1, &o) == 0 && o.n_files == 1 &&
              o.kind == MODELS_KIND_FACE_EMB && o.unreleased && !strcmp(o.id, "master/sface-112") &&
              !strcmp(o.file[0].sha256, "dc50e5a1c8a98d9c0edf2845d5c99cac671bf8fa86d1e449ab109c131791c852") &&
              o.bytes == 21606896,
          "models: sface-112 from master, its sha256 the manifest's (%d files)", o.n_files);
    /* SHA256SUMS: sha256sum's lines, a path or binary mark, one per file */
    static const char sums[] = "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA  out/yunet-160x160.nvtm\r\n"
                               "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb *yunet-160x160.json\n"
                               "cccc  short.nvtm\n"
                               "dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd  not-there.nvtm";
    CHECK(models_sums_apply(m, sums, sizeof sums - 1) == 2 &&
              !strcmp(m->a[y].sha256, "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"),
          "models: SHA256SUMS gives two files theirs (%s)", m->a[y].sha256);
    CHECK(models_face_offer(m, MODELS_FACE, NULL, 0, &o) == 0 && o.n_files == 2 && o.kind == MODELS_KIND_FACE &&
              !strcmp(o.file[1].name, "yunet-160x160.json") && !strcmp(o.name, "yunet-160x160"),
          "models: yunet-160x160 from master with its manifest, the manifest last (%d)", o.n_files);
    /* manifests.json: a model's files as name: sha256 give theirs; a list says nothing */
    static const char mans[] = "{\"_\": \"what each model is\", \"yolov8n\": {\"files\": [\"yolov8n.nvtm\"]},"
                               "\"sface-112\": {\"files\": {\"sface-112.json\": "
                               "\"eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee\", \"sface-112.nvtm\": \"zz\"}}}";
    CHECK(models_manifests_apply(m, mans, sizeof mans - 1) == 1 && models_face_offer(m, MODELS_FACE_EMB, sman, sizeof sman - 1, &o) == 0 &&
              o.n_files == 2,
          "models: manifests.json gives sface-112.json its sha256 (%d files)", o.n_files);
    CHECK(models_face_kind("yunet-160x160") == MODELS_KIND_FACE && models_face_kind(MODELS_FACE_EMB) == MODELS_KIND_FACE_EMB &&
              models_face_kind("yunet-160x16") == MODELS_KIND_PLATES && models_face_kind("lpr-world-v2") == MODELS_KIND_PLATES &&
              !strcmp(models_kind_name(MODELS_KIND_FACE_EMB), "face_embed"),
          "models: the face networks' kinds by file and name");
    /* a release's own digest wins over master's: the releases come first,
     * and a face network in one is offered from it (models_face_offer of a
     * release: not unreleased) */
    size_t len;
    char *rel = (char *)load("models_releases.json", &len);
    models_release_t *r = calloc(8, sizeof *r);
    int nr = rel && r ? models_releases_parse(rel, len, r, 8) : 0;
    if (nr) {
        models_release_t *v4 = &r[0];
        models_file_t *f = &v4->a[v4->n++];
        snprintf(f->name, sizeof f->name, "%s", MODELS_FACE);
        snprintf(f->sha256, sizeof f->sha256, "%064d", 1);
        f->size = 5;
        CHECK(models_face_offer(v4, MODELS_FACE, NULL, 0, &o) == 0 && !o.unreleased && !strcmp(o.id, "v3/yunet-160x160") &&
                  o.n_files == 1,
              "models: a release's face network is offered as released (%s)", o.id);
    }
    free(rel);
    free(r);
    free(m);
}
