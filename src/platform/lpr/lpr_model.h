/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

/* What a plate model reads, and of which country: its alphabet, the plate
 * formats it knows and its country head's regions, from its manifest
 * (docs/npu-detection.md, "Licence plates"). A model is a named set of files,
 * the manifest its entry point: lpr-world-v2.json names lpr-world-v2-rec.img,
 * lpr-world-v2-dec.bin and the rest, and the spotter it was made with. A
 * model directory without a manifest holds the first models, under fixed
 * names (lpr_rec.img, ...), which read Russian and Soviet-era plates:
 * lpr_model_builtin() is theirs.
 *
 * A format is a pattern over classes of glyphs, as the manifest spells it:
 * "L{2}D{3}L" is two of class L, three of D, one of L. Each pattern is spelled
 * out to every length it has (a variant) when the manifest is read, so a text
 * is matched by walking the variants of its length. */

#include "lpr.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define LPR_FORMAT_SETS  32  /* countries' format lists ("nl", "ru_special") */
#define LPR_FORMAT_NAME  16
#define LPR_CLASSES      64  /* glyph classes, over every format */
#define LPR_VARIANTS     256 /* patterns spelled out to each length */
#define LPR_MODEL_NAME   48  /* "lpr-world-v2" */
#define LPR_FILE_NAME    64
/* A model's alphabet as one string, its NUL included: every glyph of up to
 * four bytes (UTF-8). */
#define LPR_ALPHABET_MAX (LPR_GLYPHS_MAX * 4 + 1)
/* How much a region's probability counts for a text none of its formats
 * fits: the reference's eps (lpr.postproc.plate_read). */
#define LPR_REGION_EPS   0.5f

/* A set of the alphabet's glyphs, one bit each. */
typedef struct {
    uint64_t bit[(LPR_GLYPHS_MAX + 63) / 64];
} LprGlyphSet;

typedef struct {
    uint8_t len;
    uint8_t set;              /* the format list it is of */
    uint8_t cls[LPR_STEPS];   /* each position's class */
} LprVariant;

typedef struct {
    int glyphs;
    char glyph[LPR_GLYPHS_MAX][5]; /* UTF-8 */
    int classes;
    LprGlyphSet cls[LPR_CLASSES];
    int sets;
    char set[LPR_FORMAT_SETS][LPR_FORMAT_NAME];
    int variants;
    LprVariant var[LPR_VARIANTS];
    /* The format lists a text must fit to be of a known format: a regional
     * model's own; for one that reads the world, every list its regions
     * have. One bit a list. */
    uint32_t known;
    /* The country head: its regions, in the order of its outputs, and the
     * format lists each fits (none: any text). 0 regions without a head. */
    int regions;
    char region[LPR_REGIONS_MAX][LPR_REGION_CODE];
    uint32_t region_sets[LPR_REGIONS_MAX];
    /* The set's name and its files, in the manifest's directory: networks
     * without their extension (.img, .om: the backend's), the decoder and
     * the country head as they are. Empty for the builtin and for a
     * manifest that names none; region_file empty without a head. */
    char name[LPR_MODEL_NAME];
    char spotter[LPR_FILE_NAME];
    char stn[LPR_FILE_NAME];
    char rec[LPR_FILE_NAME];
    char decoder[LPR_FILE_NAME];
    char region_file[LPR_FILE_NAME];
} LprModel;

/* Glyph_unified and the RU and SU formats, without a country head. */
void lpr_model_builtin(LprModel *m);
/* From a manifest; false, with the reason in the log, for one that does not
 * read or that holds more than the limits above. */
bool lpr_model_from_json(LprModel *m, const char *json);
bool lpr_model_load(LprModel *m, const char *path);
/* Whether the file at `path` is a model's manifest -- JSON naming the set's
 * files -- and not some other .json beside it (a spotter's, say). Logs
 * nothing: it is asked of every lpr-*.json in a directory. */
bool lpr_model_is_set(const char *path);
/* A name a model or its file can have: [A-Za-z0-9._-], not starting with a
 * dot, shorter than `max`. Nothing that leaves the model directory. */
bool lpr_model_name_ok(const char *s, size_t max);
/* A region's code as the API and ONVIF say it: ISO 3166-1 alpha-2, lower
 * case, with an optional subdivision of 1..3 letters or digits ("cn-ah"). */
bool lpr_region_code_ok(const char *c);
/* `m`'s glyphs, one after another, into `out`; its length, 0 (and "") when
 * it does not fit. */
size_t lpr_model_alphabet(const LprModel *m, char *out, size_t size);

/* The model lpr.c reads with: the builtin until a model is put in use. The
 * pointer is kept, not the model copied: the reader's thread only. Its
 * alphabet is copied too, for other threads: lpr_model_published(). */
void lpr_model_use(const LprModel *m);
const LprModel *lpr_model_current(void);
/* The alphabet of the model in use, copied into `out` under a lock; false
 * while none is in use (or it does not fit). Any thread. */
bool lpr_model_published(char *out, size_t size);

/* The glyph `s` starts with: its index in the model's alphabet, its length
 * in bytes into *len; -1 for none. */
int lpr_model_glyph(const LprModel *m, const char *s, int *len);

/* The first variant of `n` glyphs `g` fits, among the lists in `sets`, or -1.
 * With `o_as_0`, a 0 or an O fits where either does: they are drawn alike.
 * With `shape`, each position's kind goes there: 'L' where the variant takes
 * an O and no 0, 'D' where a 0 and no O, '?' else. */
int lpr_model_match(const LprModel *m, const int *g, int n, uint32_t sets, bool o_as_0,
    char shape[LPR_STEPS]);

/* --- The country head ---------------------------------------------------- */

/* lpr_region.bin: "LPRG", u32 version 1, regions K, features F, streams S,
 * hidden H, then float32 fc1_w [H, S*F], fc1_b [H], fc2_w [K, H], fc2_b [K];
 * little endian. Its input is the mean of each stream of the recognizer's
 * `feat`, the streams one after another. */
typedef struct {
    float *blob;
    int k, f, s, h;
    const float *w1, *b1, *w2, *b2;
} LprRegionHead;

/* False, with the reason in the log, for a file that is not a head of
 * `regions` outputs over LPR_FEAT features. lpr_region_free() either way. */
bool lpr_region_from_memory(LprRegionHead *r, const void *data, size_t size, int regions);
bool lpr_region_load(LprRegionHead *r, const char *path, int regions);
void lpr_region_free(LprRegionHead *r);
/* Each region's probability for one read, into `p` (k of them); false when
 * `feat` is not the head's streams of LPR_FEAT. */
bool lpr_region_probs(const LprRegionHead *r, const LprMap *feat, float p[LPR_REGIONS_MAX]);

/* A plate's country: of the head's probabilities summed over `n` reads, each
 * region's weighed by whether `text` fits one of its formats (1; a region
 * with no formats fits any text) or not (LPR_REGION_EPS), the most likely,
 * and how sure, 0..100, renormalised over the regions. False with no reads
 * or no head. */
bool lpr_region_pick(const LprModel *m, const float *sum, int n, const char *text,
    char code[LPR_REGION_CODE], uint8_t *conf);
