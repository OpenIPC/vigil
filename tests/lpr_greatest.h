/* SPDX-License-Identifier: GPL-3.0-or-later */
/* lpr_greatest.h — the few assertions of the greatest test framework the
 * plate reader's tests are written in, on this tree's plain counters:
 * a TEST returns 0 when it passes, 1 at its first failed assertion. */
#ifndef LPR_GREATEST_H
#define LPR_GREATEST_H

#include <math.h>
#include <stdio.h>
#include <string.h>

static int g_tests, g_failed;

#define TEST static int
#define PASS() return 0
#define G_FAIL_(...) do { fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); \
    fputc('\n', stderr); return 1; } while (0)

#define ASSERTm(msg, c) do { if (!(c)) G_FAIL_("%s (%s)", #c, msg); } while (0)
#define ASSERT(c) ASSERTm("", c)
#define ASSERT_FALSEm(msg, c) do { if (c) G_FAIL_("!(%s) (%s)", #c, msg); } while (0)
#define ASSERT_FALSE(c) ASSERT_FALSEm("", c)
#define ASSERT_EQm(msg, a, b) do { if ((a) != (b)) G_FAIL_("%s != %s (%s)", #a, #b, msg); } while (0)
#define ASSERT_EQ(a, b) ASSERT_EQm("", a, b)
#define ASSERT_EQ_FMTm(msg, a, b, fmt) do { if ((a) != (b)) { \
    fprintf(stderr, "expected " fmt ", got " fmt ": ", (a), (b)); G_FAIL_("%s != %s (%s)", #a, #b, msg); } } while (0)
#define ASSERT_EQ_FMT(a, b, fmt) ASSERT_EQ_FMTm("", a, b, fmt)
#define ASSERT_GT(a, b) do { if (!((a) > (b))) G_FAIL_("%s > %s", #a, #b); } while (0)
#define ASSERT_GTE(a, b) do { if (!((a) >= (b))) G_FAIL_("%s >= %s", #a, #b); } while (0)
#define ASSERT_LTm(msg, a, b) do { if (!((a) < (b))) G_FAIL_("%s < %s (%s)", #a, #b, msg); } while (0)
#define ASSERT_LT(a, b) ASSERT_LTm("", a, b)
#define ASSERT_IN_RANGE(want, got, tol) do { double w_ = (want), g_ = (got); \
    if (!(fabs(w_ - g_) <= (tol))) G_FAIL_("%s = %g, not %g within %g", #got, g_, w_, (double)(tol)); } while (0)
#define ASSERT_STR_EQ(a, b) do { const char *a_ = (a), *b_ = (b); \
    if (!a_ || !b_ || strcmp(a_, b_)) G_FAIL_("\"%s\" != \"%s\"", a_ ? a_ : "(null)", b_ ? b_ : "(null)"); } while (0)

#define RUN_TEST(t) do { ++g_tests; if (t()) { ++g_failed; fprintf(stderr, "  in %s\n", #t); } } while (0)
#define SUITE(name) static void name(void)
#define GREATEST_SUITE(name) static void name(void)

#endif /* LPR_GREATEST_H */
