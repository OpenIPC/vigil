/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_fmt.h — dates and times as the operator chose them (ui.date_format,
 * ui.time_format), written and read: every page says and takes them
 * through here. Files (their names, logs exported, mails) keep ISO. */
#ifndef UI_FMT_H
#define UI_FMT_H

#include <stddef.h>
#include <time.h>

/* "YYYY-MM-DD", "DD.MM.YYYY" or "MM/DD/YYYY"; "24h" or "12h". */
void ui_fmt_set(const char *date, const char *time);
int  ui_fmt_12h(void);      /* times with AM and PM: wider */

void ui_format_date(const struct tm *tm, char *buf, size_t cap);        /* 26.11.2026 */
void ui_format_day(const struct tm *tm, char *buf, size_t cap);         /* 26.11: where the year is plain */
void ui_format_time(const struct tm *tm, int seconds, char *buf, size_t cap);   /* 14:32[:05], 2:32[:05] PM */
void ui_format_datetime(const struct tm *tm, int seconds, char *buf, size_t cap);
/* The same of a Unix time, local. */
void ui_time_date(long long t, char *buf, size_t cap);
void ui_time_clock(long long t, int seconds, char *buf, size_t cap);
void ui_ymd_text(long ymd, int year, char *buf, size_t cap);    /* 20261126; `year` 0: without it */
void ui_format_min(int min, char *buf, size_t cap);             /* minutes into the day: 22:00, 10:00 PM */
/* An axis' hour, 0..24: "14", "2 PM". */
void ui_format_hour(int h, char *buf, size_t cap);

/* What was typed, in the chosen format or ISO's; blanks around it are
 * passed over. The end of it, or NULL when it is not one. */
const char *ui_read_date(const char *s, int *y, int *m, int *d);
/* HH:MM[:SS], HHMM[SS], each with AM or PM or without (then 24-hour). */
const char *ui_read_time(const char *s, int *h, int *m, int *sec);
/* A whole field's time: seconds into the day, or -1. */
int ui_read_clock(const char *s);
/* A time of day such as is typed here, for a hint: "14:30", "2:30 PM". */
void ui_time_hint(int seconds, char *buf, size_t cap);

#endif
