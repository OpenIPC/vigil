/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Decoded pictures put in the order they are shown (pic_order.h). */
#include <stdio.h>
#include "pic_order.h"

static int g_checks, g_failed;
#define CHECK(c, ...) do { ++g_checks; if (!(c)) { ++g_failed; printf("FAIL %d: ", __LINE__); printf(__VA_ARGS__); putchar('\n'); } } while (0)

/* Decoded `in` (picture numbers, 40 ms each), shown into out. */
static int run(pic_order_t *o, const int *in, int n, int *out, int *late)
{
    int k = 0;
    for (int i = 0; i < n; ++i) {
        int s;
        if (pic_order_put(o, in[i] * 40000LL, in[i]) < 0) ++*late;
        while (pic_order_get(o, &s)) out[k++] = s;
    }
    return k;
}

int main(void)
{
    pic_order_t o;
    int out[64], late = 0;
    /* x264's three B-frames with the middle one kept: two reordered */
    static const int pyr[] = { 0, 4, 2, 1, 3, 8, 6, 5, 7, 12, 10, 9, 11, 16, 14, 13, 15 };
    int n = (int)(sizeof pyr / sizeof pyr[0]);
    pic_order_init(&o, 2);
    int k = run(&o, pyr, n, out, &late);
    CHECK(k == n - 2 && !late, "%d shown of %d, %d late", k, n, late);
    for (int i = 0; i < k; ++i) CHECK(out[i] == i, "place %d: picture %d", i, out[i]);

    /* none reordered: each at once */
    static const int plain[] = { 5, 6, 7, 8 };
    pic_order_init(&o, 0);
    CHECK(run(&o, plain, 4, out, &late) == 4 && out[0] == 5 && out[3] == 8 && !late, "in order, held back");

    /* more reordered than the stream says: never back, the late one dropped */
    pic_order_init(&o, 1);
    late = 0;
    k = run(&o, pyr, n, out, &late);
    for (int i = 1; i < k; ++i) CHECK(out[i] > out[i - 1], "back from %d to %d", out[i - 1], out[i]);
    CHECK(late > 0 && k + late >= n - 1, "%d shown, %d late of %d", k, late, n);

    /* the clock starts again (a stream joined anew), and one far ahead:
     * the pictures held go out, the new ones follow */
    static const int again[] = { 1000, 1004, 1002, 1001, 1003, 0, 4, 2, 1, 3, 9000, 9001, 9002 };
    pic_order_init(&o, 2);
    late = 0;
    k = run(&o, again, 13, out, &late);
    static const int want[] = { 1000, 1001, 1002, 1003, 1004, 0, 1, 2, 3, 4, 9000 };
    CHECK(k == 11 && !late, "%d shown, %d late", k, late);
    for (int i = 0; i < k && i < 11; ++i) CHECK(out[i] == want[i], "place %d: %d, not %d", i, out[i], want[i]);

    /* deeper than it holds */
    pic_order_init(&o, 16);
    CHECK(o.depth == PIC_ORDER_DEPTH, "depth %d", o.depth);
    for (int i = 0; i < 40; ++i) {
        int s;
        CHECK(pic_order_put(&o, i * 40000LL, i) == 0, "picture %d refused", i);
        while (pic_order_get(&o, &s)) CHECK(s == i - PIC_ORDER_DEPTH, "%d at %d", s, i);
    }
    printf("%d checks, %d failed\n", g_checks, g_failed);
    return g_failed != 0;
}
