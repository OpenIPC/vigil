/* SPDX-License-Identifier: GPL-3.0-or-later */
/* What a plate model reads, and of which country (lpr_model.h). */

#include "lpr_model.h"
#include "lpr_compat.h"

#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"

/* json-c's lookups, on cJSON: member `k` of object `o` (any member, NULL
 * `v` just asks); a string's text or NULL; a whole number. */
static bool get_ex(const cJSON *o, const char *k, const cJSON **v) {
    const cJSON *it = cJSON_IsObject(o) ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
    if (v)
        *v = it;
    return it != NULL;
}

static const char *str_of(const cJSON *o) {
    return cJSON_IsString(o) ? o->valuestring : NULL;
}

static bool is_int(const cJSON *o) {
    return cJSON_IsNumber(o) && o->valuedouble >= -1e9 && o->valuedouble <= 1e9 &&
        o->valuedouble == (double)(int)o->valuedouble;
}

/* --- Glyph sets ----------------------------------------------------------- */

static void set_add(LprGlyphSet *s, int g) { s->bit[g / 64] |= 1ull << (g % 64); }
static bool set_has(const LprGlyphSet *s, int g) {
    return g >= 0 && (s->bit[g / 64] >> (g % 64)) & 1;
}

int lpr_model_glyph(const LprModel *m, const char *s, int *len) {
    /* The longest glyph that matches: none is a prefix of another today,
     * but a glyph of more than one code point must not lose to its first. */
    int best = -1, best_len = 0;
    for (int i = 0; i < m->glyphs; i++) {
        const int l = (int)strlen(m->glyph[i]);
        if (l > best_len && !strncmp(s, m->glyph[i], (size_t)l)) {
            best = i;
            best_len = l;
        }
    }
    if (len)
        *len = best_len;
    return best;
}

/* `chars` (UTF-8) as a class of the model's glyphs; a character the
 * alphabet lacks is left out. -1 when there is no room. */
static int class_of(LprModel *m, const char *chars) {
    if (m->classes >= LPR_CLASSES)
        return -1;
    LprGlyphSet *s = &m->cls[m->classes];
    memset(s, 0, sizeof *s);
    while (*chars) {
        int len = 0;
        const int g = lpr_model_glyph(m, chars, &len);
        if (g >= 0) {
            set_add(s, g);
            chars += len;
        } else {
            /* one UTF-8 character on */
            chars++;
            while ((*chars & 0xC0) == 0x80)
                chars++;
        }
    }
    return m->classes++;
}

/* --- Patterns ------------------------------------------------------------- */

typedef struct {
    int cls, lo, hi;
} Token;

/* A repeat count of a pattern, 1..LPR_STEPS (no plate is longer), from
 * `p`, the end into *end; -1 for one that is not. */
static int count_of(const char *p, char **end) {
    if (*p < '0' || *p > '9')
        return -1;
    errno = 0;
    const long n = strtol(p, end, 10);
    return errno || n < 1 || n > LPR_STEPS ? -1 : (int)n;
}

/* "L{2}D{3,4}" with each letter's class in `cls` (by letter) into tokens;
 * -1 for a pattern that does not read. */
static int tokens_of(const char *p, const int cls[128], Token *t, int max) {
    int n = 0;
    while (*p) {
        const unsigned char c = (unsigned char)*p++;
        if (c >= 128 || cls[c] < 0 || n == max)
            return -1;
        int lo = 1, hi = 1;
        if (*p == '{') {
            char *end;
            lo = hi = count_of(p + 1, &end);
            if (lo > 0 && *end == ',')
                hi = count_of(end + 1, &end);
            if (lo < 1 || hi < lo || *end != '}')
                return -1;
            p = end + 1;
        }
        t[n++] = (Token){cls[c], lo, hi};
    }
    return n;
}

/* Every length of tokens[i..] after the `len` positions in `v`, as variants
 * of list `set` no longer than `max_len`. False when they do not fit. */
static bool spell(LprModel *m, const Token *t, int nt, int i, LprVariant *v, int len,
    int max_len, int set) {
    if (i == nt) {
        if (m->variants >= LPR_VARIANTS)
            return false;
        v->len = (uint8_t)len;
        v->set = (uint8_t)set;
        m->var[m->variants++] = *v;
        return true;
    }
    for (int k = t[i].lo; k <= t[i].hi && len + k <= max_len; k++) {
        for (int j = 0; j < k; j++)
            v->cls[len + j] = (uint8_t)t[i].cls;
        if (!spell(m, t, nt, i + 1, v, len + k, max_len, set))
            return false;
    }
    return true;
}

/* One format list: {"country":..,"class_chars":{letter: glyphs},
 * "patterns":[..],"max_len":n}. Its index, or -1. */
static int add_set(LprModel *m, const char *name, const cJSON *classes, const cJSON *patterns,
    int max_len) {
    for (int i = 0; i < m->sets; i++)
        if (!strcmp(m->set[i], name))
            return i;
    if (m->sets >= LPR_FORMAT_SETS || strlen(name) >= LPR_FORMAT_NAME) {
        log_e("LPR model: no room for the formats of %s", name);
        return -1;
    }
    const int set = m->sets++;
    snprintf(m->set[set], LPR_FORMAT_NAME, "%s", name);
    int cls[128];
    for (int i = 0; i < 128; i++)
        cls[i] = -1;
    const cJSON *val;
    cJSON_ArrayForEach(val, classes) {
        const char *key = val->string;
        const unsigned char c = (unsigned char)key[0];
        if (c >= 128 || key[1] || !cJSON_IsString(val) ||
                (cls[c] = class_of(m, val->valuestring)) < 0) {
            log_e("LPR model: the formats of %s have a class that does not read", name);
            return -1;
        }
    }
    const int np = cJSON_GetArraySize(patterns);
    for (int i = 0; i < np; i++) {
        const char *p = str_of(cJSON_GetArrayItem(patterns, i));
        Token t[LPR_STEPS];
        LprVariant v = {0};
        const int nt = p ? tokens_of(p, cls, t, LPR_STEPS) : -1;
        if (nt < 0 || !spell(m, t, nt, 0, &v, 0, max_len, set)) {
            log_e("LPR model: %s's pattern %s does not read, or there is no room for it",
                name, p ? p : "?");
            return -1;
        }
    }
    return set;
}

static bool add_sets(LprModel *m, const cJSON *list, uint32_t *mask) {
    if (!cJSON_IsArray(list)) {
        log_e("LPR model: its formats are not a list");
        return false;
    }
    const int n = cJSON_GetArraySize(list);
    for (int i = 0; i < n; i++) {
        const cJSON *f = cJSON_GetArrayItem(list, i), *name, *classes, *patterns, *ml;
        const char *country;
        if (!get_ex(f, "country", &name) || !cJSON_IsString(name) ||
                !*(country = name->valuestring) ||
                !get_ex(f, "class_chars", &classes) ||
                !get_ex(f, "patterns", &patterns) ||
                !cJSON_IsObject(classes) || !cJSON_IsArray(patterns)) {
            log_e("LPR model: a format list without its country, classes or patterns");
            return false;
        }
        int max_len = LPR_STEPS;
        if (get_ex(f, "max_len", &ml)) {
            const int want = is_int(ml) ? (int)ml->valuedouble : 0;
            if (want < 1) {
                log_e("LPR model: the formats of %s have no length a plate has", country);
                return false;
            }
            max_len = want < max_len ? want : max_len;
        }
        const int set = add_set(m, country, classes, patterns, max_len);
        if (set < 0)
            return false;
        if (mask)
            *mask |= 1u << set;
    }
    return true;
}

/* --- The model ------------------------------------------------------------ */

void lpr_model_builtin(LprModel *m) {
    /* 0123456789, the 13 Latin letters a Cyrillic plate shares, then the 16
     * Cyrillic-only ones: glyph_unified, the first recognizer's alphabet. */
    static const char *const glyph[] = {"0", "1", "2", "3", "4", "5", "6", "7", "8", "9",
        "A", "B", "C", "E", "H", "I", "K", "M", "O", "P", "T", "X", "Y", "Б", "Г", "Д", "Ж",
        "З", "И", "Л", "П", "Ф", "Ц", "Ч", "Ш", "Щ", "Э", "Ю", "Я"};
    static const char ru[] = "{\"country\":\"ru\",\"class_chars\":{\"L\":\"ABEKMHOPCTYX\","
                             "\"D\":\"0123456789\"},\"patterns\":[\"LD{3}L{2}D{2,3}\"]}";
    static const char su[] = "{\"country\":\"su\",\"class_chars\":{\"L\":"
                             "\"ABCEHIKMOPTXYБГДЖЗИЛПФЦЧШЩЭЮЯ\",\"D\":\"0123456789\"},"
                             "\"patterns\":[\"LD{4}L{2}\"]}";
    memset(m, 0, sizeof *m);
    m->glyphs = (int)(sizeof glyph / sizeof *glyph);
    for (int i = 0; i < m->glyphs; i++)
        snprintf(m->glyph[i], sizeof m->glyph[i], "%s", glyph[i]);
    char list[sizeof ru + sizeof su + 4];
    snprintf(list, sizeof list, "[%s,%s]", ru, su);
    cJSON *j = cJSON_Parse(list);
    add_sets(m, j, &m->known);
    cJSON_Delete(j);
}

bool lpr_region_code_ok(const char *c) {
    /* ISO 3166-1 alpha-2, lower case, and an ISO 3166-2 subdivision of up
     * to three after a dash: "nl", "cn-ah". What the API says as is, and
     * ONVIF's CountryCode is its first two letters. */
    if (!c || c[0] < 'a' || c[0] > 'z' || c[1] < 'a' || c[1] > 'z')
        return false;
    if (!c[2])
        return true;
    const size_t sub = strlen(c + 3);
    if (c[2] != '-' || sub < 1 || sub > 3)
        return false;
    for (const char *q = c + 3; *q; q++)
        if (!((*q >= 'a' && *q <= 'z') || (*q >= '0' && *q <= '9')))
            return false;
    return true;
}

bool lpr_model_name_ok(const char *s, size_t max) {
    if (!s || !*s || *s == '.' || strlen(s) >= max)
        return false;
    for (; *s; s++)
        if (!((*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z') || (*s >= '0' && *s <= '9') ||
                *s == '.' || *s == '_' || *s == '-'))
            return false;
    return true;
}

/* `key` of `o` into `dst`, when it is a name a file can have; `need`: false
 * without it too. */
static bool file_name(const cJSON *o, const char *key, char *dst, size_t n, bool need) {
    const cJSON *v;
    if (!get_ex(o, key, &v))
        return !need;
    const char *s = str_of(v);
    if (!lpr_model_name_ok(s, n)) {
        log_e("LPR model: its %s is not a name a file in its directory has", key);
        return false;
    }
    snprintf(dst, n, "%s", s);
    return true;
}

/* The set's name and files: none, for a manifest from before sets had them. */
static bool files_of(LprModel *m, const cJSON *root) {
    const cJSON *files;
    if (!file_name(root, "name", m->name, sizeof m->name, false))
        return false;
    if (!get_ex(root, "files", &files) || !get_ex(files, "rec", NULL))
        return true;
    return file_name(files, "spotter", m->spotter, sizeof m->spotter, true) &&
        file_name(files, "stn", m->stn, sizeof m->stn, true) &&
        file_name(files, "rec", m->rec, sizeof m->rec, true) &&
        file_name(files, "decoder", m->decoder, sizeof m->decoder, true) &&
        file_name(files, "region", m->region_file, sizeof m->region_file, false);
}

static bool from_object(LprModel *m, const cJSON *root) {
    const cJSON *chars, *formats, *head;
    if (!files_of(m, root))
        return false;
    if (!get_ex(root, "chars", &chars) || !cJSON_IsArray(chars)) {
        log_e("LPR model: the manifest has no alphabet");
        return false;
    }
    m->glyphs = cJSON_GetArraySize(chars);
    if (m->glyphs < 1 || m->glyphs > LPR_GLYPHS_MAX) {
        log_e("LPR model: %d glyphs; this build reads %d at most", m->glyphs, LPR_GLYPHS_MAX);
        return false;
    }
    for (int i = 0; i < m->glyphs; i++) {
        const char *g = str_of(cJSON_GetArrayItem(chars, i));
        if (!g || !*g || strlen(g) >= sizeof m->glyph[i]) {
            log_e("LPR model: glyph %d is not one", i);
            return false;
        }
        snprintf(m->glyph[i], sizeof m->glyph[i], "%s", g);
    }
    if (get_ex(root, "formats", &formats) && !add_sets(m, formats, &m->known))
        return false;
    if (!get_ex(root, "region_head", &head))
        return true;
    const cJSON *codes, *code_formats = NULL, *hf, *file;
    if (!cJSON_IsObject(head) || !get_ex(head, "codes", &codes) || !cJSON_IsArray(codes)) {
        log_e("LPR model: the country head has no regions");
        return false;
    }
    m->regions = cJSON_GetArraySize(codes);
    if (m->regions < 1 || m->regions > LPR_REGIONS_MAX) {
        log_e("LPR model: %d regions; this build tells %d apart at most", m->regions,
            LPR_REGIONS_MAX);
        return false;
    }
    uint32_t all = 0;
    if (get_ex(head, "formats", &hf) && !add_sets(m, hf, &all))
        return false;
    if (get_ex(head, "code_formats", &code_formats) && !cJSON_IsObject(code_formats)) {
        log_e("LPR model: the country head's formats by region are not an object");
        return false;
    }
    for (int i = 0; i < m->regions; i++) {
        const char *c = str_of(cJSON_GetArrayItem(codes, i));
        if (!lpr_region_code_ok(c)) {
            log_e("LPR model: region %d has no code a country is named by", i);
            return false;
        }
        snprintf(m->region[i], LPR_REGION_CODE, "%s", c);
        const cJSON *names;
        if (!code_formats || !get_ex(code_formats, c, &names))
            continue;
        if (!cJSON_IsArray(names)) {
            log_e("LPR model: the formats of region %s are not a list", c);
            return false;
        }
        for (int k = 0; k < cJSON_GetArraySize(names); k++) {
            const char *n = str_of(cJSON_GetArrayItem(names, k));
            for (int s = 0; n && s < m->sets; s++)
                if (!strcmp(m->set[s], n))
                    m->region_sets[i] |= 1u << s;
        }
    }
    /* The head's file: as the set's files name it, else as the head does. */
    if (!*m->region_file && get_ex(head, "file", &file) &&
            !file_name(head, "file", m->region_file, sizeof m->region_file, true))
        return false;
    /* A model for the world has no formats of its own: a text is of a known
     * format when it fits any of its regions'. */
    if (!m->known)
        m->known = all;
    return true;
}

bool lpr_model_from_json(LprModel *m, const char *json) {
    memset(m, 0, sizeof *m);
    cJSON *root = cJSON_Parse(json);
    const bool ok = root && from_object(m, root);
    if (!root)
        log_e("LPR model: the manifest is not JSON");
    cJSON_Delete(root);
    return ok;
}

/* The file at `path`, NUL-terminated, or NULL; a manifest is under 1 MB. */
static char *slurp(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    char *buf = NULL;
    long size = -1;
    if (!fseek(f, 0, SEEK_END) && (size = ftell(f)) > 0 && size < (1 << 20) &&
            !fseek(f, 0, SEEK_SET) && (buf = malloc((size_t)size + 1)) &&
            fread(buf, 1, (size_t)size, f) == (size_t)size)
        buf[size] = 0;
    else {
        free(buf);
        buf = NULL;
    }
    fclose(f);
    return buf;
}

bool lpr_model_is_set(const char *path) {
    char *buf = slurp(path);
    cJSON *root = buf ? cJSON_Parse(buf) : NULL;
    const cJSON *files;
    const bool set = root && get_ex(root, "chars", NULL) && get_ex(root, "files", &files) &&
        get_ex(files, "rec", NULL);
    cJSON_Delete(root);
    free(buf);
    return set;
}

bool lpr_model_load(LprModel *m, const char *path) {
    memset(m, 0, sizeof *m);
    errno = 0;
    char *buf = slurp(path);
    const bool ok = buf && lpr_model_from_json(m, buf);
    if (!buf)
        log_e("LPR: cannot read %s: %s", path, errno ? strerror(errno) : "too big or empty");
    free(buf);
    return ok;
}

static LprModel builtin;
static pthread_once_t builtin_once = PTHREAD_ONCE_INIT;
static const LprModel *current;
/* The alphabet of the model in use, copied: what another thread (the
 * overlay's) asks for, which must not touch the reader's model. */
static pthread_mutex_t published_mu = PTHREAD_MUTEX_INITIALIZER;
static char published[LPR_ALPHABET_MAX];

static void builtin_init(void) { lpr_model_builtin(&builtin); }

size_t lpr_model_alphabet(const LprModel *m, char *out, size_t size) {
    size_t n = 0;
    if (!size)
        return 0;
    for (int i = 0; i < m->glyphs; i++) {
        const size_t len = strlen(m->glyph[i]);
        if (n + len >= size) {
            out[0] = '\0';
            return 0;
        }
        memcpy(out + n, m->glyph[i], len);
        n += len;
    }
    out[n] = '\0';
    return n;
}

void lpr_model_use(const LprModel *m) {
    current = m;
    pthread_mutex_lock(&published_mu);
    if (m)
        lpr_model_alphabet(m, published, sizeof published);
    else
        published[0] = 0;
    pthread_mutex_unlock(&published_mu);
}

bool lpr_model_published(char *out, size_t size) {
    pthread_mutex_lock(&published_mu);
    const size_t len = strlen(published);
    const bool ok = len && len < size;
    if (ok)
        memcpy(out, published, len + 1);
    pthread_mutex_unlock(&published_mu);
    return ok;
}

const LprModel *lpr_model_current(void) {
    if (!current) {
        pthread_once(&builtin_once, builtin_init);
        return &builtin;
    }
    return current;
}

/* Whether glyphs `g` fit variant `var`, a 0 and an O alike with `o_as_0`. */
static bool fits(const LprModel *m, const LprVariant *var, const int *g, int n, int o, int zero,
    bool o_as_0) {
    for (int i = 0; i < n; i++) {
        const LprGlyphSet *c = &m->cls[var->cls[i]];
        const bool alike = o_as_0 && (g[i] == o || g[i] == zero) &&
                           (set_has(c, o) || set_has(c, zero));
        if (!set_has(c, g[i]) && !alike)
            return false;
    }
    return true;
}

/* Each position's kind in `var`: 'L' where it takes an O and no 0, 'D'
 * where a 0 and no O, '?' else. */
static void shape_of(const LprModel *m, const LprVariant *var, int n, int o, int zero,
    char shape[LPR_STEPS]) {
    for (int i = 0; i < n; i++) {
        const LprGlyphSet *c = &m->cls[var->cls[i]];
        const bool ho = set_has(c, o), hz = set_has(c, zero);
        shape[i] = ho && !hz ? 'L' : hz && !ho ? 'D' : '?';
    }
}

int lpr_model_match(const LprModel *m, const int *g, int n, uint32_t sets, bool o_as_0,
    char shape[LPR_STEPS]) {
    const int o = lpr_model_glyph(m, "O", NULL), zero = lpr_model_glyph(m, "0", NULL);
    /* A text as read that fits a format is that format's, whatever another
     * would make of a 0 or an O in it. */
    for (int v = 0; v < m->variants; v++) {
        const LprVariant *var = &m->var[v];
        if (var->len != n || !(sets >> var->set & 1) || !fits(m, var, g, n, o, zero, false))
            continue;
        if (shape)
            shape_of(m, var, n, o, zero, shape);
        return var->set;
    }
    if (!o_as_0)
        return -1;
    /* Else the first that fits with a 0 taken for an O or the other way
     * round; a position's kind only where every format that fits so agrees
     * on it, so no format rewrites what another reads as is. */
    int found = -1;
    char other[LPR_STEPS];
    for (int v = 0; v < m->variants; v++) {
        const LprVariant *var = &m->var[v];
        if (var->len != n || !(sets >> var->set & 1) || !fits(m, var, g, n, o, zero, true))
            continue;
        if (!shape)
            return var->set;
        if (found < 0) {
            found = var->set;
            shape_of(m, var, n, o, zero, shape);
            continue;
        }
        shape_of(m, var, n, o, zero, other);
        for (int i = 0; i < n; i++)
            if (shape[i] != other[i])
                shape[i] = '?';
    }
    return found;
}

/* --- The country head ----------------------------------------------------- */

static uint32_t le32(const uint8_t *p) {
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

void lpr_region_free(LprRegionHead *r) {
    free(r->blob);
    memset(r, 0, sizeof *r);
}

bool lpr_region_from_memory(LprRegionHead *r, const void *data, size_t size, int regions) {
    const uint8_t *p = data;
    memset(r, 0, sizeof *r);
    if (size < 24 || memcmp(p, "LPRG", 4) || le32(p + 4) != 1) {
        log_e("LPR: the country head file is not one (%zu bytes)", size);
        return false;
    }
    const uint32_t k = le32(p + 8), f = le32(p + 12), s = le32(p + 16), h = le32(p + 20);
    /* Each bounded before any is multiplied: a corrupt file is refused,
     * not sized by a product that wraps. */
    if (regions < 1 || regions > LPR_REGIONS_MAX || k != (uint32_t)regions || f != LPR_FEAT ||
            s < 1 || s > LPR_T_MAX / LPR_STREAM || h < 1 || h > 1024 ||
            size != 24 + ((size_t)h * s * f + h + (size_t)k * h + k) * 4) {
        log_e("LPR: the country head tells %u regions from %u streams of %u features; "
              "the model has %d regions of %d features",
            k, s, f, regions, LPR_FEAT);
        return false;
    }
    const size_t floats = (size_t)h * s * f + h + (size_t)k * h + k;
    if (!(r->blob = malloc(floats * sizeof(float))))
        return false;
    memcpy(r->blob, p + 24, floats * sizeof(float)); /* every target is little endian */
    if (!lpr_floats_finite(r->blob, floats)) {
        log_e("LPR: the country head has a weight that is not a number");
        lpr_region_free(r);
        return false;
    }
    r->k = (int)k, r->f = (int)f, r->s = (int)s, r->h = (int)h;
    const float *w = r->blob;
    r->w1 = w, w += (size_t)h * s * f;
    r->b1 = w, w += h;
    r->w2 = w, w += (size_t)k * h;
    r->b2 = w;
    return true;
}

bool lpr_region_load(LprRegionHead *r, const char *path, int regions) {
    memset(r, 0, sizeof *r);
    FILE *f = fopen(path, "rb");
    if (!f) {
        log_e("LPR: cannot open %s: %s", path, strerror(errno));
        return false;
    }
    uint8_t *buf = NULL;
    long size = -1;
    bool ok = !fseek(f, 0, SEEK_END) && (size = ftell(f)) > 0 && size < (8 << 20) &&
              !fseek(f, 0, SEEK_SET) && (buf = malloc((size_t)size)) &&
              fread(buf, 1, (size_t)size, f) == (size_t)size;
    fclose(f);
    ok = ok && lpr_region_from_memory(r, buf, (size_t)size, regions);
    free(buf);
    return ok;
}

bool lpr_region_probs(const LprRegionHead *r, const LprMap *feat, float p[LPR_REGIONS_MAX]) {
    if (!r->blob || feat->w * feat->h != r->s * LPR_STREAM || feat->c != r->f)
        return false;
    float x[LPR_T_MAX / LPR_STREAM * LPR_FEAT], hid[1024], z[LPR_REGIONS_MAX];
    for (int s = 0; s < r->s; s++)
        for (int c = 0; c < r->f; c++) {
            const float mean = lpr_map_scale(feat, s * LPR_STREAM) / LPR_STREAM;
            int32_t acc = 0;
            for (int t = s * LPR_STREAM; t < (s + 1) * LPR_STREAM; t++)
                acc += feat->data[(size_t)t * feat->pitch + c];
            x[s * r->f + c] = (float)acc * mean;
        }
    const int in = r->s * r->f;
    for (int j = 0; j < r->h; j++) {
        const float *w = r->w1 + (size_t)j * in;
        float a = r->b1[j];
        for (int i = 0; i < in; i++)
            a += w[i] * x[i];
        hid[j] = a > 0 ? a : 0;
    }
    float top = -INFINITY;
    for (int k = 0; k < r->k; k++) {
        float a = r->b2[k];
        for (int j = 0; j < r->h; j++)
            a += r->w2[(size_t)k * r->h + j] * hid[j];
        z[k] = a;
        top = a > top ? a : top;
    }
    float sum = 0;
    for (int k = 0; k < r->k; k++)
        sum += p[k] = expf(z[k] - top);
    for (int k = 0; k < r->k; k++)
        p[k] /= sum;
    return true;
}

bool lpr_region_pick(const LprModel *m, const float *sum, int n, const char *text,
    char code[LPR_REGION_CODE], uint8_t *conf) {
    code[0] = 0;
    *conf = 0;
    if (!m->regions || n < 1)
        return false;
    int g[LPR_STEPS], ng = 0, len = 0;
    for (const char *s = text; *s && ng < LPR_STEPS; s += len)
        if ((g[ng++] = lpr_model_glyph(m, s, &len)) < 0)
            break;
    const bool readable = ng && g[ng - 1] >= 0;
    float w[LPR_REGIONS_MAX], total = 0;
    int best = 0;
    for (int k = 0; k < m->regions; k++) {
        const uint32_t sets = m->region_sets[k];
        const bool fits = !sets || (readable && lpr_model_match(m, g, ng, sets, false, NULL) >= 0);
        total += w[k] = sum[k] / n * (fits ? 1.0f : LPR_REGION_EPS);
        if (w[k] > w[best])
            best = k;
    }
    /* not a number when the head's sums overflowed */
    if (!(total > 0) || !(w[best] >= 0))
        return false;
    snprintf(code, LPR_REGION_CODE, "%s", m->region[best]);
    const float c = w[best] / total * 100 + 0.5f;
    *conf = (uint8_t)(c > 100 ? 100 : c);
    return true;
}
