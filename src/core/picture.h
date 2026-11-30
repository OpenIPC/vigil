/* SPDX-License-Identifier: GPL-3.0-or-later */
/* picture.h — the output's picture presets (vigil.yaml display.picture):
 * the colour controls the display applies to what it sends to HDMI and
 * VGA, the way a TV's picture modes do.
 *
 * Values are the vendor displays' common scale: 0..100, 50 the picture
 * unchanged (the SigmaStar display maps them onto its own ranges; HiSilicon
 * VO's CSC takes the same 0..100).
 *
 *              luma contrast hue saturation sharpness
 *   standard    50     50     50     50        50     as the display starts
 *   bright      50     60     50     50        50     for a dim picture or a bright room
 *   soft        50     44     50     45        25     less contrast and edge, for long viewing
 *   vivid       50     58     50     64        60     punchy colour
 *
 * Only contrast and saturation make the looks: both scale the colour
 * engine's YUV->RGB matrix, which keeps a grey grey whatever the hardware
 * does around it. Luma and hue stay at 50 and there is no gamma curve: on
 * the SSR621Q's display the gamma table changed the hue of the whole
 * screen (it acts on YCbCr there), and where its brightness offset acts is
 * not established (docs/platforms/sigmastar.md, "Picture").
 */
#ifndef PICTURE_H
#define PICTURE_H

typedef struct {
    unsigned luma, contrast, hue, saturation;   /* 0..100, 50: unchanged */
    unsigned sharpness;                         /* 0..100, 50: the display's own */
} vg_picture_t;

/* The presets' names, as stored, NULL-terminated: "standard" first. */
extern const char *const picture_presets[];

/* Preset `name`'s values into `out`: 0, or -1 for an unknown name (`out`
 * then holds standard's). */
int picture_preset(const char *name, vg_picture_t *out);

#endif /* PICTURE_H */
