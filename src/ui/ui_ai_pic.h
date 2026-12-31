/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ui_ai_pic.h — what the AI pages (ui_ai.c) and the live view's AI events
 * (ui_feed.c) share: an event's name, icon and picture. */
#ifndef UI_AI_PIC_H
#define UI_AI_PIC_H

#include "ui_app.h"

/* An event's kind (the store's, 1 motion .. 14 loitering). */
const char           *ui_ai_type_name(int type);
const lv_image_dsc_t *ui_ai_type_icon(int type);
uint32_t              ui_ai_type_color(int type);

/* An event's or a plate's picture in a list: the camera's (its target, else
 * its frame, or `pic` when given), else the snapshot taken, else the
 * recording's, made as the row is shown; "" none. */
void ui_ai_row_key(unsigned long long img, int pics, int pic, const char *snap, int recorded, int cam, long long t,
                   char *out, size_t cap);

/* A result's picture: decoded off this thread (`picture`; the AI pages'
 * unless set after ui_thumb_make), the kind's icon until then and where
 * there is none. */
typedef struct {
    lv_obj_t             *box, *img;
    lv_image_dsc_t        dsc;
    char                  key[96];
    int                   w, h, done;       /* done: 1 shown, or its icon; -1 the picture was not to be had */
    const lv_image_dsc_t *icon;
    uint32_t              color;
    int                 (*picture)(const char *key, int max_w, int max_h, ui_pic_t *out);
} ui_thumb_t;

/* A thumbnail of `w` x `h` in `parent` for `key` ("" none: the icon). */
lv_obj_t *ui_thumb_make(ui_thumb_t *t, lv_obj_t *parent, int w, int h, const char *key, const lv_image_dsc_t *icon,
                        uint32_t color);
void ui_thumb_poll(ui_thumb_t *t);

/* From the live view: the event's pictures larger where the camera sent
 * some, else its recording played (PLAYBACK). */
void ui_ai_event_open(const ui_ai_event_t *ev);

#endif /* UI_AI_PIC_H */
