/* SPDX-License-Identifier: GPL-3.0-or-later */
/* afe_nvp6134_coax.c — NVP6134C: the cameras' own controls over the coax.
 *
 * The chip's coax transmitter puts a command into the vertical blanking
 * of each channel's line, through its MPP1-4 pins ("Coaxial Output",
 * p14): Pelco's Coaxitron for CVBS (4.1, p33), A-CP for AHD (4.2, p34),
 * and the TVI and CVI ones the datasheet does not describe. Registers:
 * banks 3 and 4, 0x00-0x7F channel 1/3, 0x80-0xFF channel 2/4 (6.1.13-16,
 * p47-p50).
 *
 * The values and their order are the vendor driver's, the one that ran
 * this board's chip (OpenIPC/openhisilicon kernel/nvp6134c, commit 396a491;
 * "vendor" below): acp.c acp_each_setting() and acp_set_baudrate() for the
 * set-up, coax.c nvp6134_coax_command(), nvp6134_presend_comm() and
 * nvp6134_send_comm() for a command, their byte tables per protocol.
 * Written here as data, not its code. The vendor builds with
 * AHD_PELCO_16BIT (common.h), so AHD 720P speaks 16-bit Pelco; its #else
 * branch, 8-bit A-CP, is the datasheet's Table 7.4 (p88) for 720P and is
 * kept as a second protocol for 720P (AFE_COAX_ACP8).
 *
 * Not here: 720P50/60 (the vendor writes the command to the Pelco
 * registers and starts the A-CP transmitter), 4M and 5M (it sends eight
 * bytes from a four-byte table), the vendor's scan and pattern commands,
 * and reading what the camera answers (A-CP's receiver is set up as the
 * vendor does, never read). */
#include <stddef.h>

#include "afe_nvp.h"

/* ---- the formats' classes ------------------------------------------------- */

enum { K_NONE, K_CVBS, K_AHD720, K_AHD1080, K_AHD3M, K_TVI720, K_TVI1080, K_CVI720, K_CVI1080 };

static int klass(afe_fmt_t f)
{
    switch (f) {
    case AFE_FMT_CVBS_NTSC_D1: case AFE_FMT_CVBS_PAL_D1:
    case AFE_FMT_CVBS_NTSC_960H: case AFE_FMT_CVBS_PAL_960H: return K_CVBS;
    case AFE_FMT_AHD_720P25: case AFE_FMT_AHD_720P30: return K_AHD720;
    case AFE_FMT_AHD_1080P25: case AFE_FMT_AHD_1080P30: return K_AHD1080;
    case AFE_FMT_AHD_3M18: return K_AHD3M;
    case AFE_FMT_TVI_720P25: case AFE_FMT_TVI_720P30: return K_TVI720;
    case AFE_FMT_TVI_1080P25: case AFE_FMT_TVI_1080P30: return K_TVI1080;
    case AFE_FMT_CVI_720P25: case AFE_FMT_CVI_720P30: return K_CVI720;
    case AFE_FMT_CVI_1080P25: case AFE_FMT_CVI_1080P30: return K_CVI1080;
    default: return K_NONE;
    }
}

/* The vendor's NTSC/PAL argument: 25 fps formats are its PAL. */
static int pal(afe_fmt_t f)
{
    const afe_fmt_info_t *i = afe_fmt_info(f);
    return i->fps_den == 1 ? i->fps_num == 25 : i->fps_num == 25000;
}

/* Which protocols a class takes (vendor nvp6134_coax_command()'s branches
 * by ch_mode_status). */
static int proto_ok(int k, int p)
{
    switch (k) {
    case K_CVBS: return p == AFE_COAX_PELCO;
    case K_AHD720: return p == AFE_COAX_ACP16 || p == AFE_COAX_ACP8;
    case K_AHD1080: case K_AHD3M: return p == AFE_COAX_ACP8;
    case K_TVI720: case K_TVI1080: return p == AFE_COAX_TVI;
    case K_CVI720: case K_CVI1080: return p == AFE_COAX_CVI;
    default: return 0;
    }
}

int nvp6134_coax_auto(const afe_dev_t *d, int in)
{
    static const int def[] = { 0, AFE_COAX_PELCO, AFE_COAX_ACP16, AFE_COAX_ACP8, AFE_COAX_ACP8,
                               AFE_COAX_TVI, AFE_COAX_TVI, AFE_COAX_CVI, AFE_COAX_CVI };
    return def[klass(d->fmt[in])];
}

/* ---- commands ------------------------------------------------------------------ */

#define B(c) (1u << (c))
#define ALL_BUT_CLOSE ((B(AFE_COAX_CMDS) - 1) & ~B(AFE_COAX_MENU_CLOSE))
#define PRESETS (B(AFE_COAX_PRESET1) | B(AFE_COAX_PRESET2) | B(AFE_COAX_PRESET3))

typedef struct {
    uint8_t has;
    uint8_t b[14];
} cmd_bytes_t;

/* CVBS: the vendor's last branch, its "Pelco" table (PELCO_CMD_*): four
 * bytes into PELCO_TXDAT (0x20-0x23, p49). OSD is its "set preset 95";
 * Enter its Set (iris open). */
static const cmd_bytes_t t_pelco[AFE_COAX_CMDS] = {
    [AFE_COAX_STOP] = { 1, { 0x00, 0x00, 0x00, 0x00 } },
    [AFE_COAX_MENU] = { 1, { 0x00, 0xC0, 0x00, 0xFA } },
    [AFE_COAX_UP] = { 1, { 0x00, 0x10, 0x00, 0x4C } },
    [AFE_COAX_DOWN] = { 1, { 0x00, 0x08, 0x00, 0x4C } },
    [AFE_COAX_LEFT] = { 1, { 0x00, 0x20, 0x4C, 0x00 } },
    [AFE_COAX_RIGHT] = { 1, { 0x00, 0x40, 0x4C, 0x00 } },
    [AFE_COAX_ENTER] = { 1, { 0x40, 0x00, 0x00, 0x00 } },
    [AFE_COAX_ZOOM_TELE] = { 1, { 0x00, 0x04, 0x00, 0x00 } },
    [AFE_COAX_ZOOM_WIDE] = { 1, { 0x00, 0x02, 0x00, 0x00 } },
    [AFE_COAX_FOCUS_NEAR] = { 1, { 0x80, 0x00, 0x00, 0x00 } },
    [AFE_COAX_FOCUS_FAR] = { 1, { 0x00, 0x01, 0x00, 0x00 } },
    [AFE_COAX_IRIS_OPEN] = { 1, { 0x40, 0x00, 0x00, 0x00 } },
    [AFE_COAX_IRIS_CLOSE] = { 1, { 0x20, 0x00, 0x00, 0x00 } },
    [AFE_COAX_PRESET1] = { 1, { 0x00, 0xE0, 0x00, 0x80 } },
    [AFE_COAX_PRESET2] = { 1, { 0x00, 0xE0, 0x00, 0x40 } },
    [AFE_COAX_PRESET3] = { 1, { 0x00, 0xE0, 0x00, 0xC0 } },
};

/* AHD 720P, AHD_PELCO_16BIT: the same commands with the second byte
 * repeated in the third (vendor's 720P_2530 table under #ifdef). */
static const cmd_bytes_t t_acp16[AFE_COAX_CMDS] = {
    [AFE_COAX_STOP] = { 1, { 0x00, 0x00, 0x00, 0x00 } },
    [AFE_COAX_MENU] = { 1, { 0x00, 0xC0, 0xC0, 0xFA } },
    [AFE_COAX_UP] = { 1, { 0x00, 0x10, 0x10, 0x4C } },
    [AFE_COAX_DOWN] = { 1, { 0x00, 0x08, 0x08, 0x4C } },
    [AFE_COAX_LEFT] = { 1, { 0x00, 0x20, 0x20, 0x00 } },
    [AFE_COAX_RIGHT] = { 1, { 0x00, 0x40, 0x40, 0x00 } },
    [AFE_COAX_ENTER] = { 1, { 0x40, 0x00, 0x00, 0x00 } },
    [AFE_COAX_ZOOM_TELE] = { 1, { 0x00, 0x04, 0x04, 0x00 } },
    [AFE_COAX_ZOOM_WIDE] = { 1, { 0x00, 0x02, 0x02, 0x00 } },
    [AFE_COAX_FOCUS_NEAR] = { 1, { 0x80, 0x00, 0x00, 0x00 } },
    [AFE_COAX_FOCUS_FAR] = { 1, { 0x00, 0x01, 0x01, 0x00 } },
    [AFE_COAX_IRIS_OPEN] = { 1, { 0x40, 0x00, 0x00, 0x00 } },
    [AFE_COAX_IRIS_CLOSE] = { 1, { 0x20, 0x00, 0x00, 0x00 } },
    [AFE_COAX_PRESET1] = { 1, { 0x00, 0xE0, 0xE0, 0x80 } },
    [AFE_COAX_PRESET2] = { 1, { 0x00, 0xE0, 0xE0, 0x40 } },
    [AFE_COAX_PRESET3] = { 1, { 0x00, 0xE0, 0xE0, 0xC0 } },
};

/* 8-bit A-CP (1080P, 3M, and 720P without AHD_PELCO_16BIT): Pelco-D's
 * command and data bytes as they are, into TX_DATA (0x10-0x13, p48). */
static const cmd_bytes_t t_acp8[AFE_COAX_CMDS] = {
    [AFE_COAX_STOP] = { 1, { 0x00, 0x00, 0x00, 0x00 } },
    [AFE_COAX_MENU] = { 1, { 0x00, 0x03, 0x00, 0x5F } },
    [AFE_COAX_UP] = { 1, { 0x00, 0x08, 0x00, 0x32 } },
    [AFE_COAX_DOWN] = { 1, { 0x00, 0x10, 0x00, 0x32 } },
    [AFE_COAX_LEFT] = { 1, { 0x00, 0x04, 0x32, 0x00 } },
    [AFE_COAX_RIGHT] = { 1, { 0x00, 0x02, 0x32, 0x00 } },
    [AFE_COAX_ENTER] = { 1, { 0x02, 0x00, 0x00, 0x00 } },
    [AFE_COAX_ZOOM_TELE] = { 1, { 0x00, 0x20, 0x00, 0x00 } },
    [AFE_COAX_ZOOM_WIDE] = { 1, { 0x00, 0x40, 0x00, 0x00 } },
    [AFE_COAX_FOCUS_NEAR] = { 1, { 0x01, 0x00, 0x00, 0x00 } },
    [AFE_COAX_FOCUS_FAR] = { 1, { 0x00, 0x80, 0x00, 0x00 } },
    [AFE_COAX_IRIS_OPEN] = { 1, { 0x02, 0x00, 0x00, 0x00 } },
    [AFE_COAX_IRIS_CLOSE] = { 1, { 0x04, 0x00, 0x00, 0x00 } },
};

/* TVI (vendor EXT_CMD_*): ten bytes from 0x10. Its OSD, Set and Iris open
 * are one command (0x0F); Stop is its motor stop (= reset, 0x14). */
#define TVI(c, k) { 1, { 0xB5, 0x00, c, 0x00, 0x80, 0x00, 0x00, 0x00, k, 0x80 } }
static const cmd_bytes_t t_tvi[AFE_COAX_CMDS] = {
    [AFE_COAX_STOP] = TVI(0x14, 0xC9),
    [AFE_COAX_MENU] = TVI(0x0F, 0xC4),
    [AFE_COAX_UP] = { 1, { 0xB5, 0x00, 0x06, 0x24, 0x80, 0x00, 0x00, 0x00, 0xDF, 0x80 } },
    [AFE_COAX_DOWN] = { 1, { 0xB5, 0x00, 0x07, 0x24, 0x80, 0x00, 0x00, 0x00, 0xE0, 0x80 } },
    [AFE_COAX_LEFT] = { 1, { 0xB5, 0x00, 0x09, 0x00, 0x80, 0x24, 0x00, 0x00, 0xE2, 0x80 } },
    [AFE_COAX_RIGHT] = { 1, { 0xB5, 0x00, 0x08, 0x00, 0x80, 0x24, 0x00, 0x00, 0xE1, 0x80 } },
    [AFE_COAX_ENTER] = TVI(0x0F, 0xC4),
    [AFE_COAX_ZOOM_TELE] = TVI(0x13, 0xC8),
    [AFE_COAX_ZOOM_WIDE] = TVI(0x12, 0xC7),
    [AFE_COAX_FOCUS_NEAR] = TVI(0x10, 0xC5),
    [AFE_COAX_FOCUS_FAR] = TVI(0x11, 0xC6),
    [AFE_COAX_IRIS_OPEN] = TVI(0x0F, 0xC4),
    [AFE_COAX_IRIS_CLOSE] = TVI(0x0E, 0xC3),
};
#undef TVI

/* CVI (vendor EXC_CMD_*): fourteen bytes, the first twelve from 0x10, the
 * last two after the pre-send. The menu's moves are its "fulhan CFHD UTC
 * osd control" codes (EXC_CMD_OSD_UP...), which the vendor's ioctl sends
 * for CVI 1080P; vigil sends them for 720P too (its PTZ codes move a
 * head, not a menu). */
#define CVI(a, b, c, d, e, f) { 1, { 0x80, 0xA5, 0x81, 0x80, a, b, c, d, 0x80, 0x00, 0x80, 0x00, e, f } }
static const cmd_bytes_t t_cvi[AFE_COAX_CMDS] = {
    [AFE_COAX_STOP] = CVI(0x80, 0x00, 0x80, 0x00, 0x80, 0x65),
    [AFE_COAX_MENU] = CVI(0x81, 0x91, 0x81, 0x80, 0x80, 0x0C),
    [AFE_COAX_MENU_CLOSE] = CVI(0x81, 0x91, 0x80, 0x00, 0x81, 0xF4),
    [AFE_COAX_UP] = CVI(0x81, 0x91, 0x81, 0x20, 0x80, 0xCC),
    [AFE_COAX_DOWN] = CVI(0x81, 0x91, 0x80, 0xA0, 0x81, 0x2C),
    [AFE_COAX_LEFT] = CVI(0x81, 0x91, 0x80, 0x60, 0x80, 0xAC),
    [AFE_COAX_RIGHT] = CVI(0x81, 0x91, 0x81, 0xE0, 0x80, 0x6C),
    [AFE_COAX_ENTER] = CVI(0x81, 0x91, 0x81, 0x10, 0x81, 0xEC),
    [AFE_COAX_ZOOM_TELE] = CVI(0x80, 0x82, 0x80, 0x00, 0x80, 0xE7),
    [AFE_COAX_ZOOM_WIDE] = CVI(0x80, 0x42, 0x80, 0x00, 0x80, 0x17),
    [AFE_COAX_FOCUS_NEAR] = CVI(0x80, 0x12, 0x80, 0x00, 0x80, 0x77),
    [AFE_COAX_FOCUS_FAR] = CVI(0x80, 0x22, 0x80, 0x00, 0x81, 0x57),
    [AFE_COAX_IRIS_OPEN] = CVI(0x80, 0x0A, 0x80, 0x00, 0x80, 0x6F),
    [AFE_COAX_IRIS_CLOSE] = CVI(0x80, 0x06, 0x80, 0x00, 0x80, 0x60),
};
#undef CVI

static const cmd_bytes_t *table(int p)
{
    switch (p) {
    case AFE_COAX_PELCO: return t_pelco;
    case AFE_COAX_ACP16: return t_acp16;
    case AFE_COAX_ACP8: return t_acp8;
    case AFE_COAX_TVI: return t_tvi;
    case AFE_COAX_CVI: return t_cvi;
    default: return NULL;
    }
}

uint32_t nvp6134_coax_cmds(const afe_dev_t *d, int in, int p)
{
    const cmd_bytes_t *t = table(p);
    if (!t || !proto_ok(klass(d->fmt[in]), p)) return 0;
    uint32_t m = 0;
    for (int c = 0; c < AFE_COAX_CMDS; ++c)
        if (t[c].has) m |= B(c);
    return m;
}

/* ---- registers ------------------------------------------------------------------- */

/* Channel `ch`'s coax register `reg` (0x00-0x7F): bank 3 for channels 1-2,
 * 4 for 3-4, +0x80 for the second of each pair (p47). */
static int cx(afe_dev_t *d, int ch, uint8_t reg, uint8_t val)
{
    return nvp_wr(d, (uint8_t)(3 + ch / 2), (uint8_t)(reg + 0x80 * (ch & 1)), val);
}

/* A set-up entry: bank 5+ch (B5) or the coax bank (CX), the value at
 * 25 fps (the vendor's PAL) and at 30. */
enum { CX, B5 };
typedef struct {
    uint8_t where, reg, v25, v30;
} setw_t;

static int run(afe_dev_t *d, int ch, const setw_t *t, unsigned n, int is25)
{
    for (unsigned i = 0; i < n; ++i) {
        uint8_t v = is25 ? t[i].v25 : t[i].v30;
        int rc = t[i].where == B5 ? nvp_wr(d, (uint8_t)(5 + ch), t[i].reg, v) : cx(d, ch, t[i].reg, v);
        if (rc) return rc;
    }
    return 0;
}
#define RUN(t) run(d, ch, t, sizeof t / sizeof t[0], is25)

/* acp_set_baudrate(): the transmitter per format. Names (p48-p50): 0x00
 * BAUD, 0x02 PELCO_BAUD, 0x03 BL_TXST (start line), 0x05 ACT_LEN, 0x07
 * PELCO_TXST, 0x0A TX_BYTE_LENGTH, 0x0B PACKET_MODE, 0x0D/0x0E BL_HSP,
 * 0x2F EVEN_SUM; bank 5+ch 0x7C the receiver's sync source, 0x7D its
 * threshold. */
static const setw_t s_pelco[] = {
    { B5, 0x7C, 0x11, 0x11 }, { CX, 0x02, 0x1B, 0x1B }, { CX, 0x07, 0x0E, 0x0E }, { CX, 0x0B, 0x06, 0x06 },
    { CX, 0x0D, 0x20, 0xD4 }, { CX, 0x0E, 0x06, 0x05 }, { CX, 0x2F, 0x01, 0x01 },
};
static const setw_t s_acp16[] = {
    { B5, 0x7C, 0x01, 0x01 }, { CX, 0x02, 0x12, 0x12 }, { CX, 0x07, 0x0D, 0x0E }, { CX, 0x0D, 0x50, 0x50 },
    { CX, 0x0E, 0x00, 0x00 }, { CX, 0x0B, 0x06, 0x06 }, { CX, 0x2F, 0x00, 0x00 },
};
/* Also the datasheet's Table 7.4 (p88) for 720P. */
static const setw_t s_acp8_720[] = {
    { B5, 0x7C, 0x11, 0x11 }, { CX, 0x00, 0x15, 0x15 }, { CX, 0x03, 0x0D, 0x0E }, { CX, 0x0D, 0x35, 0x30 },
    { CX, 0x0E, 0x00, 0x00 }, { CX, 0x05, 0x03, 0x03 }, { CX, 0x0A, 0x03, 0x03 }, { CX, 0x0B, 0x10, 0x10 },
    { CX, 0x2F, 0x00, 0x00 },
};
/* Table 7.4 has 1080P30 BL_TXST 0x0E and BL_HSP 0x248; the vendor 0xBB. */
static const setw_t s_acp8_1080[] = {
    { B5, 0x7C, 0x11, 0x11 }, { CX, 0x00, 0x27, 0x27 }, { CX, 0x03, 0x0E, 0x0E }, { CX, 0x0D, 0xB4, 0xBB },
    { CX, 0x0E, 0x00, 0x00 }, { CX, 0x05, 0x03, 0x03 }, { CX, 0x0A, 0x03, 0x03 }, { CX, 0x0B, 0x10, 0x10 },
    { CX, 0x2F, 0x00, 0x00 },
};
static const setw_t s_acp8_3m[] = {
    { B5, 0x7C, 0x01, 0x01 }, { B5, 0x7D, 0x80, 0x80 }, { CX, 0x00, 0x33, 0x33 }, { CX, 0x03, 0x0E, 0x0E },
    { CX, 0x05, 0x03, 0x03 }, { CX, 0x0D, 0x30, 0x30 }, { CX, 0x0E, 0x01, 0x01 }, { CX, 0x0A, 0x07, 0x07 },
    { CX, 0x0B, 0x10, 0x10 }, { CX, 0x2F, 0x00, 0x00 },
};
static const setw_t s_tvi720[] = {
    { B5, 0x7C, 0x01, 0x01 }, { B5, 0x7D, 0x80, 0x80 }, { CX, 0x00, 0x34, 0x34 }, { CX, 0x03, 0x0A, 0x0A },
    { CX, 0x05, 0x04, 0x04 }, { CX, 0x0D, 0x52, 0x52 }, { CX, 0x0E, 0x00, 0x00 }, { CX, 0x0A, 0x08, 0x08 },
    { CX, 0x0B, 0x08, 0x08 }, { CX, 0x2F, 0x00, 0x00 },
};
static const setw_t s_tvi1080[] = {
    { B5, 0x7C, 0x11, 0x11 }, { B5, 0x7D, 0x80, 0x80 }, { CX, 0x00, 0x34, 0x34 }, { CX, 0x03, 0x0A, 0x0A },
    { CX, 0x05, 0x04, 0x04 }, { CX, 0x0D, 0x00, 0x00 }, { CX, 0x0E, 0x00, 0x00 }, { CX, 0x0A, 0x08, 0x08 },
    { CX, 0x0B, 0x08, 0x08 }, { CX, 0x2F, 0x00, 0x00 },
};
static const setw_t s_cvi720[] = {
    { B5, 0x7C, 0x01, 0x01 }, { B5, 0x7D, 0x80, 0x80 }, { CX, 0x00, 0x0B, 0x0B }, { CX, 0x03, 0x10, 0x10 },
    { CX, 0x05, 0x05, 0x05 }, { CX, 0x0A, 0x08, 0x08 }, { CX, 0x0B, 0x40, 0x40 }, { CX, 0x0D, 0x00, 0x00 },
    { CX, 0x0E, 0x02, 0x02 }, { CX, 0x2F, 0x00, 0x00 },
};
/* The vendor writes BL_HSP's low byte twice (0x00, then 0x40). */
static const setw_t s_cvi1080[] = {
    { B5, 0x7C, 0x11, 0x11 }, { B5, 0x7D, 0x80, 0x80 }, { CX, 0x00, 0x17, 0x17 }, { CX, 0x03, 0x10, 0x10 },
    { CX, 0x05, 0x05, 0x05 }, { CX, 0x0A, 0x08, 0x08 }, { CX, 0x0B, 0x40, 0x40 }, { CX, 0x0D, 0x00, 0x00 },
    { CX, 0x0D, 0x40, 0x40 }, { CX, 0x0E, 0x01, 0x02 }, { CX, 0x2F, 0x00, 0x00 },
};

/* acp_each_setting()'s receiver per format (p50): 0x62 RX_AREA (start
 * line), 0x66 A_DUTY_ON, 0x68 RX_SZ, 0x69 M_DUTY. CVBS has none. */
static const setw_t r_ahd720[] = { { CX, 0x66, 0x80, 0x80 }, { CX, 0x62, 0x05, 0x05 }, { CX, 0x68, 0x70, 0x70 } };
static const setw_t r_ahd1080[] = { { CX, 0x66, 0x80, 0x80 }, { CX, 0x62, 0x06, 0x06 }, { CX, 0x68, 0x70, 0x70 } };
static const setw_t r_tvi720[] = { { CX, 0x66, 0x03, 0x03 }, { CX, 0x62, 0x15, 0x15 }, { CX, 0x68, 0x30, 0x30 },
                                   { CX, 0x69, 0x2D, 0x2D } };
static const setw_t r_tvi1080[] = { { CX, 0x66, 0x83, 0x83 }, { CX, 0x62, 0x15, 0x15 }, { CX, 0x68, 0x30, 0x30 } };
static const setw_t r_cvi720[] = { { CX, 0x66, 0x03, 0x03 }, { CX, 0x62, 0x16, 0x16 }, { CX, 0x68, 0x30, 0x30 },
                                   { CX, 0x69, 0x2B, 0x2C } };
static const setw_t r_cvi1080[] = { { CX, 0x66, 0x83, 0x83 }, { CX, 0x62, 0x16, 0x16 }, { CX, 0x68, 0x30, 0x30 } };

int nvp6134_coax_init(afe_dev_t *d, int ch, int p)
{
    afe_fmt_t f = d->fmt[ch];
    int k = klass(f), is25 = pal(f), rc;
    if (!proto_ok(k, p)) return AFE_EUNSUP;
    /* The MPP pins as coax outputs (bank 1 0xA8+ch, 0xBC+ch: the vendor's
     * "mpp setting"; past the datasheet's map, which ends at 0xB7). */
    if ((rc = nvp_wr(d, 1, (uint8_t)(0xA8 + ch), ch < 2 ? 0x01 : 0x02)) ||
        (rc = nvp_wr(d, 1, (uint8_t)(0xBC + ch), ch & 1 ? 0x0F : 0x07)))
        return rc;
    /* bank 5+ch: MPP sync inversion and H sync window, the receiver's
     * source and threshold (the vendor's comments). */
    static const setw_t common[] = { { B5, 0x2F, 0x00, 0x00 }, { B5, 0x30, 0x00, 0x00 }, { B5, 0x31, 0x43, 0x43 },
                                     { B5, 0x32, 0xA2, 0xA2 }, { B5, 0x7C, 0x11, 0x11 }, { B5, 0x7D, 0x80, 0x80 } };
    if ((rc = RUN(common))) return rc;
    switch (p == AFE_COAX_ACP16 ? -1 : k) {
    case -1: rc = RUN(s_acp16); break;
    case K_CVBS: rc = RUN(s_pelco); break;
    case K_AHD720: rc = RUN(s_acp8_720); break;
    case K_AHD1080: rc = RUN(s_acp8_1080); break;
    case K_AHD3M: rc = RUN(s_acp8_3m); break;
    case K_TVI720: rc = RUN(s_tvi720); break;
    case K_TVI1080: rc = RUN(s_tvi1080); break;
    case K_CVI720: rc = RUN(s_cvi720); break;
    default: rc = RUN(s_cvi1080); break;
    }
    if (rc) return rc;
    /* the receiver: header 0x55 (A-CP's camera status), A-CP mode */
    if ((rc = cx(d, ch, 0x60, 0x55)) || (rc = cx(d, ch, 0x0B, 0x10))) return rc;
    switch (k) {
    case K_AHD720: rc = RUN(r_ahd720); break;
    case K_AHD1080: case K_AHD3M: rc = RUN(r_ahd1080); break;
    case K_TVI720: rc = RUN(r_tvi720); break;
    case K_TVI1080: rc = RUN(r_tvi1080); break;
    case K_CVI720: rc = RUN(r_cvi720); break;
    case K_CVI1080: rc = RUN(r_cvi1080); break;
    default: break;
    }
    if (rc) return rc;
    /* COMM_ON, DELAY_CNT 0, INT_MODE (p50); then acp_reg_rx_clear():
     * CLEAN (0x3A) pulsed, 10 ms, and 200 ms for the receiver. */
    if ((rc = cx(d, ch, 0x63, 0x01)) || (rc = cx(d, ch, 0x64, 0x00)) || (rc = cx(d, ch, 0x67, 0x01)) ||
        (rc = cx(d, ch, 0x3A, 0x01)))
        return rc;
    nvp_sleep(d, 10);
    if ((rc = cx(d, ch, 0x3A, 0x00))) return rc;
    nvp_sleep(d, 200);
    return 0;
}

/* nvp6134_send_comm()/presend_comm()'s pulse on a start register: `on`,
 * `ms`, then reset (0x10) and clear; `after` ms more when not 0. */
static int pulse(afe_dev_t *d, int ch, uint8_t reg, uint8_t on, unsigned ms, int reset, unsigned after)
{
    int rc;
    if ((rc = cx(d, ch, reg, on))) return rc;
    nvp_sleep(d, ms);
    if (reset && (rc = cx(d, ch, reg, 0x10))) return rc;
    if ((rc = cx(d, ch, reg, 0x00))) return rc;
    if (after) nvp_sleep(d, after);
    return 0;
}

static int fill(afe_dev_t *d, int ch, uint8_t base, const uint8_t *b, int n)
{
    for (int i = 0; i < n; ++i) {
        int rc = cx(d, ch, (uint8_t)(base + i), b ? b[i] : 0x00);
        if (rc) return rc;
    }
    return 0;
}

int nvp6134_coax_send(afe_dev_t *d, int ch, int p, int cmd)
{
    const cmd_bytes_t *t = table(p);
    int k = klass(d->fmt[ch]), rc;
    if (!t || !proto_ok(k, p)) return AFE_EUNSUP;
    if (cmd < 0 || cmd >= AFE_COAX_CMDS || !t[cmd].has) return AFE_EUNSUP;
    const uint8_t *b = t[cmd].b;
    /* __nvp6134_set_each_coax_mode(): PACKET_MODE for the protocol, 20 ms. */
    static const uint8_t mode[AFE_COAX_PROTOS] = { 0, 0x06, 0x06, 0x10, 0x08, 0x40 };
    if ((rc = cx(d, ch, 0x0B, mode[p]))) return rc;
    nvp_sleep(d, 20);
    switch (p) {
    case AFE_COAX_PELCO:
    case AFE_COAX_ACP16:
        /* PELCO_TXDAT cleared and shot (PELCO_CTEN 0x0C, 30 ms), then the
         * command, shot for 30 ms (CVBS) or 70 ms (16-bit), reset. */
        if ((rc = fill(d, ch, 0x20, NULL, 4)) || (rc = pulse(d, ch, 0x0C, 0x01, 30, 0, 0)) ||
            (rc = fill(d, ch, 0x20, b, 4)) ||
            (rc = pulse(d, ch, 0x0C, 0x01, p == AFE_COAX_PELCO ? 30 : 70, 1, 30)))
            return rc;
        break;
    case AFE_COAX_ACP8:
        /* TX_DATA cleared, shot (0x09 = 0x08, 25 ms, reset), the command,
         * shot: 25 ms and 25 after; 3M NRT 55 ms and none after. */
        if ((rc = fill(d, ch, 0x10, NULL, 4)) || (rc = pulse(d, ch, 0x09, 0x08, 25, 1, 0)) ||
            (rc = fill(d, ch, 0x10, b, 4)) ||
            (rc = pulse(d, ch, 0x09, 0x08, k == K_AHD3M ? 55 : 25, 1, k == K_AHD3M ? 0 : 25)))
            return rc;
        break;
    case AFE_COAX_TVI:
        if ((rc = fill(d, ch, 0x10, b, 10)) || (rc = pulse(d, ch, 0x09, 0x08, 25, 1, 25))) return rc;
        break;
    case AFE_COAX_CVI: {
        /* Twelve bytes, a pre-send, then bytes 13-14 at 0x10/0x11 and
         * 0xC1/0xFF pairs to 0x1B, and the shot. */
        static const uint8_t tail[10] = { 0xC1, 0xFF, 0xC1, 0xFF, 0xC1, 0xFF, 0xC1, 0xFF, 0xC1, 0xFF };
        if ((rc = fill(d, ch, 0x10, b, 12)) || (rc = pulse(d, ch, 0x09, 0x08, 25, 1, 0)) ||
            (rc = fill(d, ch, 0x10, b + 12, 2)) || (rc = fill(d, ch, 0x12, tail, 10)) ||
            (rc = pulse(d, ch, 0x09, 0x08, 25, 1, 25)))
            return rc;
        break;
    }
    default: return AFE_EUNSUP;
    }
    /* back to A-CP mode, the receiver's (nvp6134_send_comm's end) */
    return cx(d, ch, 0x0B, 0x10);
}
