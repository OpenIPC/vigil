/* SPDX-License-Identifier: GPL-3.0-or-later */
/* qr.c — see qr.h. */
#include <stdlib.h>
#include <string.h>

#include "qr.h"

/* Correction level M, by version: codewords in all, those of correction a
 * block, blocks. */
static const struct { uint8_t total, ec, blocks, align[2]; } V[9] = {
    { 0 }, { 26, 10, 1, { 0, 0 } }, { 44, 16, 1, { 18, 0 } }, { 70, 26, 1, { 22, 0 } }, { 100, 18, 2, { 26, 0 } },
    { 134, 24, 2, { 30, 0 } }, { 172, 16, 4, { 34, 0 } }, { 196, 18, 4, { 22, 38 } }, { 242, 22, 4, { 24, 42 } },
};

typedef struct {
    int     n;                          /* the side */
    uint8_t dark[QR_MAX][QR_MAX], fixed[QR_MAX][QR_MAX];
} code_t;

static void put(code_t *q, int x, int y, int dark)
{
    if (x < 0 || y < 0 || x >= q->n || y >= q->n) return;
    q->dark[y][x] = dark != 0;
    q->fixed[y][x] = 1;
}

/* A square around (cx, cy): dark but for the ring `light` away from it. */
static void square(code_t *q, int cx, int cy, int r, int light, int light2)
{
    for (int dy = -r; dy <= r; ++dy)
        for (int dx = -r; dx <= r; ++dx) {
            int d = abs(dx) > abs(dy) ? abs(dx) : abs(dy);
            put(q, cx + dx, cy + dy, d != light && d != light2);
        }
}

static void format_bits(code_t *q, int mask)
{
    unsigned data = (unsigned)mask, rem = data;     /* level M is 00 */
    for (int i = 0; i < 10; ++i) rem = rem << 1 ^ (rem >> 9) * 0x537;
    unsigned b = (data << 10 | rem) ^ 0x5412;
    int n = q->n;
    for (int i = 0; i <= 5; ++i) put(q, 8, i, b >> i & 1);
    put(q, 8, 7, b >> 6 & 1);
    put(q, 8, 8, b >> 7 & 1);
    put(q, 7, 8, b >> 8 & 1);
    for (int i = 9; i < 15; ++i) put(q, 14 - i, 8, b >> i & 1);
    for (int i = 0; i < 8; ++i) put(q, n - 1 - i, 8, b >> i & 1);
    for (int i = 8; i < 15; ++i) put(q, 8, n - 15 + i, b >> i & 1);
    put(q, 8, n - 8, 1);
}

static void patterns(code_t *q, int ver)
{
    int n = q->n;
    for (int i = 0; i < n; ++i) {
        put(q, 6, i, i % 2 == 0);
        put(q, i, 6, i % 2 == 0);
    }
    square(q, 3, 3, 4, 2, 4);
    square(q, n - 4, 3, 4, 2, 4);
    square(q, 3, n - 4, 4, 2, 4);
    int at[3] = { 6, V[ver].align[0], V[ver].align[1] }, k = !at[1] ? 0 : !at[2] ? 2 : 3;
    for (int i = 0; i < k; ++i)
        for (int j = 0; j < k; ++j)
            if (!(i == 0 && j == 0) && !(i == 0 && j == k - 1) && !(i == k - 1 && j == 0))
                square(q, at[i], at[j], 2, 1, -1);
    format_bits(q, 0);                  /* their place; the mask's come last */
    if (ver < 7) return;
    unsigned rem = (unsigned)ver;
    for (int i = 0; i < 12; ++i) rem = rem << 1 ^ (rem >> 11) * 0x1F25;
    unsigned b = (unsigned)ver << 12 | rem;
    for (int i = 0; i < 18; ++i) {
        put(q, n - 11 + i % 3, i / 3, b >> i & 1);
        put(q, i / 3, n - 11 + i % 3, b >> i & 1);
    }
}

/* ---- Reed-Solomon over GF(2^8), x^8 + x^4 + x^3 + x^2 + 1 ---- */

static uint8_t mul(uint8_t a, uint8_t b)
{
    unsigned z = 0;
    for (int i = 7; i >= 0; --i) {
        z = z << 1 ^ (z >> 7) * 0x11D;
        z ^= (b >> i & 1u) * a;
    }
    return (uint8_t)z;
}

static void correction(const uint8_t *data, int n, int deg, uint8_t *out)
{
    uint8_t div[32] = { 0 };
    div[deg - 1] = 1;
    uint8_t root = 1;
    for (int i = 0; i < deg; ++i) {
        for (int j = 0; j < deg; ++j) {
            div[j] = mul(div[j], root);
            if (j + 1 < deg) div[j] ^= div[j + 1];
        }
        root = mul(root, 2);
    }
    memset(out, 0, (size_t)deg);
    for (int i = 0; i < n; ++i) {
        uint8_t f = data[i] ^ out[0];
        memmove(out, out + 1, (size_t)deg - 1);
        out[deg - 1] = 0;
        for (int j = 0; j < deg; ++j) out[j] ^= mul(div[j], f);
    }
}

/* ---- the mask that is easiest to read ---- */

static int masked(int mask, int x, int y)
{
    switch (mask) {
    case 0: return (x + y) % 2 == 0;
    case 1: return y % 2 == 0;
    case 2: return x % 3 == 0;
    case 3: return (x + y) % 3 == 0;
    case 4: return (x / 3 + y / 2) % 2 == 0;
    case 5: return x * y % 2 + x * y % 3 == 0;
    case 6: return (x * y % 2 + x * y % 3) % 2 == 0;
    default: return ((x + y) % 2 + x * y % 3) % 2 == 0;
    }
}

static void apply(code_t *q, int mask)
{
    for (int y = 0; y < q->n; ++y)
        for (int x = 0; x < q->n; ++x)
            if (!q->fixed[y][x] && masked(mask, x, y)) q->dark[y][x] ^= 1;
}

/* Long runs, blocks, what looks like a finder pattern, an uneven whole. */
static int penalty(const code_t *q)
{
    static const uint8_t finder[2][11] = { { 1, 0, 1, 1, 1, 0, 1, 0, 0, 0, 0 }, { 0, 0, 0, 0, 1, 0, 1, 1, 1, 0, 1 } };
    int n = q->n, p = 0, all = 0;
    for (int way = 0; way < 2; ++way)
        for (int a = 0; a < n; ++a) {
            uint8_t l[QR_MAX];
            for (int b = 0; b < n; ++b) l[b] = way ? q->dark[b][a] : q->dark[a][b];
            for (int b = 0, run = 0; b < n; ++b) {
                run = b && l[b] == l[b - 1] ? run + 1 : 1;
                p += run == 5 ? 3 : run > 5;
            }
            for (int b = 0; b + 11 <= n; ++b)
                p += 40 * (!memcmp(l + b, finder[0], 11) + !memcmp(l + b, finder[1], 11));
        }
    for (int y = 0; y < n; ++y)
        for (int x = 0; x < n; ++x) {
            int d = q->dark[y][x];
            all += d;
            if (x + 1 < n && y + 1 < n && d == q->dark[y][x + 1] && d == q->dark[y + 1][x] && d == q->dark[y + 1][x + 1])
                p += 3;
        }
    return p + abs(all * 20 - n * n * 10) / (n * n) * 10;
}

int qr_encode(const char *text, uint8_t m[QR_MAX * QR_MAX])
{
    size_t len = strlen(text);
    int ver = 1;
    while (ver <= 8 && (size_t)(V[ver].total - V[ver].ec * V[ver].blocks) < len + 2) ++ver;
    if (!len || ver > 8) return 0;
    int nb = V[ver].blocks, ec = V[ver].ec, total = V[ver].total, room = total - ec * nb;

    /* 0100, the length in 8 bits, the bytes, 0000; then the filler */
    uint8_t data[160] = { 0 }, all[256];
    data[0] = (uint8_t)(0x40 | len >> 4);
    data[1] = (uint8_t)(len << 4);
    for (size_t i = 0; i < len; ++i) {
        data[i + 1] |= (uint8_t)text[i] >> 4;
        data[i + 2] = (uint8_t)((uint8_t)text[i] << 4);
    }
    for (int i = (int)len + 2, k = 0; i < room; ++i, ++k) data[i] = k % 2 ? 0x11 : 0xEC;

    /* the blocks, a codeword of each in turn; the first ones may be one shorter */
    int shorts = nb - total % nb, sl = total / nb - ec, at = 0;
    for (int b = 0; b < nb; ++b) {
        int l = sl + (b >= shorts);
        uint8_t c[32];
        correction(data + at, l, ec, c);
        for (int i = 0; i < l; ++i) all[i < sl ? i * nb + b : sl * nb + b - shorts] = data[at + i];
        for (int i = 0; i < ec; ++i) all[room + i * nb + b] = c[i];
        at += l;
    }

    code_t *q = calloc(2, sizeof *q);
    if (!q) return 0;
    q->n = 17 + 4 * ver;
    patterns(q, ver);
    int bit = 0;
    for (int right = q->n - 1; right >= 1; right -= 2) {
        if (right == 6) right = 5;
        for (int v = 0; v < q->n; ++v)
            for (int j = 0; j < 2; ++j) {
                int x = right - j, y = (right + 1) & 2 ? v : q->n - 1 - v;
                if (q->fixed[y][x] || bit >= total * 8) continue;
                q->dark[y][x] = all[bit >> 3] >> (7 - (bit & 7)) & 1;
                ++bit;
            }
    }
    int best = 0, least = 0;
    for (int k = 0; k < 8; ++k) {
        q[1] = q[0];
        apply(&q[1], k);
        format_bits(&q[1], k);
        int p = penalty(&q[1]);
        if (!k || p < least) {
            least = p;
            best = k;
        }
    }
    apply(q, best);
    format_bits(q, best);
    int n = q->n;
    for (int y = 0; y < n; ++y) memcpy(m + y * n, q->dark[y], (size_t)n);
    free(q);
    return n;
}
