/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_fmt.c — dates and times in the chosen formats; see ui_fmt.h. */
#include "ui_fmt.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

#include "ui_i18n.h"

static enum { YMD, DMY, MDY } g_date;
static int g_12h;

void ui_fmt_set(const char *date, const char *time)
{
    g_date = !strcmp(date, "DD.MM.YYYY") ? DMY : !strcmp(date, "MM/DD/YYYY") ? MDY : YMD;
    g_12h = !strcmp(time, "12h");
}

int ui_fmt_12h(void) { return g_12h; }

/* ---- written ---------------------------------------------------------------- */

static void date_put(int y, int m, int d, int year, char *buf, size_t cap)
{
    y %= 10000;
    m %= 100;
    d %= 100;
    if (g_date == DMY) snprintf(buf, cap, year ? "%02d.%02d.%04d" : "%02d.%02d", d, m, y);
    else if (g_date == MDY) snprintf(buf, cap, year ? "%02d/%02d/%04d" : "%02d/%02d", m, d, y);
    else if (year) snprintf(buf, cap, "%04d-%02d-%02d", y, m, d);
    else snprintf(buf, cap, "%02d-%02d", m, d);
}

static void time_put(int h, int m, int s, char *buf, size_t cap)
{
    char t[24];
    int hh = g_12h ? (h % 12 ? h % 12 : 12) : h;
    snprintf(t, sizeof t, g_12h ? "%d:%02d" : "%02d:%02d", hh, m);
    if (s >= 0) snprintf(t + strlen(t), sizeof t - strlen(t), ":%02d", s % 100);
    if (g_12h) snprintf(buf, cap, "%s %s", t, h % 24 < 12 ? _("AM") : _("PM"));
    else snprintf(buf, cap, "%s", t);
}

void ui_format_date(const struct tm *tm, char *buf, size_t cap)
{
    date_put(tm->tm_year + 1900, tm->tm_mon + 1, tm->tm_mday, 1, buf, cap);
}

void ui_format_day(const struct tm *tm, char *buf, size_t cap)
{
    date_put(tm->tm_year + 1900, tm->tm_mon + 1, tm->tm_mday, 0, buf, cap);
}

void ui_format_time(const struct tm *tm, int seconds, char *buf, size_t cap)
{
    time_put(tm->tm_hour, tm->tm_min, seconds ? tm->tm_sec : -1, buf, cap);
}

void ui_format_datetime(const struct tm *tm, int seconds, char *buf, size_t cap)
{
    char d[16], t[40];
    ui_format_date(tm, d, sizeof d);
    ui_format_time(tm, seconds, t, sizeof t);
    snprintf(buf, cap, "%s  %s", d, t);
}

void ui_time_date(long long t, char *buf, size_t cap)
{
    time_t tt = (time_t)t;
    struct tm tm;
    localtime_r(&tt, &tm);
    ui_format_date(&tm, buf, cap);
}

void ui_time_clock(long long t, int seconds, char *buf, size_t cap)
{
    time_t tt = (time_t)t;
    struct tm tm;
    localtime_r(&tt, &tm);
    ui_format_time(&tm, seconds, buf, cap);
}

void ui_ymd_text(long ymd, int year, char *buf, size_t cap)
{
    date_put((int)(ymd / 10000), (int)(ymd / 100 % 100), (int)(ymd % 100), year, buf, cap);
}

void ui_format_min(int min, char *buf, size_t cap)
{
    time_put(min / 60, min % 60, -1, buf, cap);
}

void ui_format_hour(int h, char *buf, size_t cap)
{
    if (g_12h) snprintf(buf, cap, "%d %s", h % 12 ? h % 12 : 12, h % 24 < 12 ? _("AM") : _("PM"));
    else snprintf(buf, cap, "%02d", h);
}

void ui_time_hint(int seconds, char *buf, size_t cap)
{
    time_put(14, 30, seconds ? 0 : -1, buf, cap);
}

/* ---- read ------------------------------------------------------------------- */

static const char *blanks(const char *s)
{
    while (*s == ' ') ++s;
    return s;
}

/* Up to `max` digits; how many in *len. */
static const char *digits(const char *s, int max, int *v, int *len)
{
    int n = 0;
    for (*v = 0; n < max && isdigit((unsigned char)s[n]); ++n) *v = *v * 10 + (s[n] - '0');
    *len = n;
    return n && !isdigit((unsigned char)s[n]) ? s + n : NULL;
}

const char *ui_read_date(const char *s, int *y, int *m, int *d)
{
    int v[3], len[3];
    s = blanks(s);
    for (int i = 0; i < 3; ++i) {
        if (i && !strchr("-./", *s)) return NULL;
        if (i && !*s++) return NULL;
        if (!(s = digits(s, 4, &v[i], &len[i]))) return NULL;
    }
    if (len[0] == 4) *y = v[0], *m = v[1], *d = v[2];           /* ISO, whatever is chosen */
    else if (len[2] != 4) return NULL;
    else if (g_date == MDY) *m = v[0], *d = v[1], *y = v[2];
    else *d = v[0], *m = v[1], *y = v[2];
    static const int days[] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    int leap = (*y % 4 == 0 && *y % 100 != 0) || *y % 400 == 0;
    if (*y < 1970 || *m < 1 || *m > 12 || *d < 1 || *d > days[*m - 1] + (*m == 2 && leap)) return NULL;
    return blanks(s);
}

const char *ui_read_time(const char *s, int *h, int *m, int *sec)
{
    int len;
    s = blanks(s);
    *m = *sec = 0;
    if (!(s = digits(s, 6, h, &len))) return NULL;
    if (len == 4 || len == 6) {
        if (len == 6) *sec = *h % 100, *h /= 100;
        *m = *h % 100;
        *h /= 100;
    } else if (len > 2) {
        return NULL;
    } else {
        int *to[] = { m, sec };
        for (int i = 0; i < 2 && *s && strchr(":.-", *s); ++i)
            if (!(s = digits(s + 1, 2, to[i], &len))) return NULL;
    }
    const char *e = blanks(s), *am = _("AM"), *pm = _("PM");
    int half = !strncasecmp(e, "am", 2) ? 1 : !strncasecmp(e, "pm", 2) ? 2 : 0;
    if (half) e += 2;
    else if (!strncmp(e, am, strlen(am))) half = 1, e += strlen(am);
    else if (!strncmp(e, pm, strlen(pm))) half = 2, e += strlen(pm);
    if (half) {
        if (*h < 1 || *h > 12) return NULL;
        *h = *h % 12 + (half == 2 ? 12 : 0);
    }
    if (*h > 23 || *m > 59 || *sec > 59) return NULL;
    return blanks(e);
}

int ui_read_clock(const char *s)
{
    int h, m, sec;
    const char *e = ui_read_time(s, &h, &m, &sec);
    return e && !*e ? h * 3600 + m * 60 + sec : -1;
}
