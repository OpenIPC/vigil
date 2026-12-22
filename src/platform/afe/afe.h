/* SPDX-License-Identifier: GPL-3.0-or-later */
/* afe.h — the analog front end of a DVR board: its video decoder chips.
 *
 * A DVR's analog cameras reach the SoC through decoder chips (Nextchip
 * NVP61xx/NVP19xx, Techpoint TP2823, Techwell TW286x/TW296x) on an I2C bus: each takes 4 or 8 analog inputs
 * (CVBS, AHD) and sends them as BT.656 byte streams on 2 or 4 output
 * ports, one to four inputs time-multiplexed per port. This layer finds
 * the chips, tells what each can do, sets each input's format and each
 * port's multiplexing, and reads back what is coming in. It knows no SoC:
 * the platform opens the bus (afe_i2c_*), then wires the ports to its
 * video capture as afe_port_cfg_t describes them.
 *
 * Plain C11; the Linux I2C transports are the only system calls
 * (afe_i2c_linux.c). docs/afe.md has the per-chip support matrix.
 */
#ifndef VIGIL_AFE_H
#define VIGIL_AFE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- formats --------------------------------------------------------------
 * One vocabulary for analog inputs and the pictures the chips make of
 * them. An input format is what a camera sends; a half-width format
 * ("1080N", "720N") is what a chip's X-format output makes of one. */
typedef enum {
    AFE_FMT_NONE = 0,           /* no video, or not set */
    AFE_FMT_CVBS_NTSC_D1,       /* CVBS NTSC sampled 720 wide */
    AFE_FMT_CVBS_PAL_D1,
    AFE_FMT_CVBS_NTSC_960H,     /* CVBS NTSC sampled 960 wide */
    AFE_FMT_CVBS_PAL_960H,
    AFE_FMT_AHD_720P25,
    AFE_FMT_AHD_720P30,
    AFE_FMT_AHD_720P50,
    AFE_FMT_AHD_720P60,
    AFE_FMT_AHD_1080P25,
    AFE_FMT_AHD_1080P30,
    AFE_FMT_AHD_3M18,           /* 2048x1536 at 18 fps */
    AFE_FMT_AHD_4M15,           /* 2560x1440 at 15 fps */
    AFE_FMT_AHD_5M12,           /* 2592x1944 at 12.5 fps */
    AFE_FMT_AHD_720N25,         /* half-width outputs of the above */
    AFE_FMT_AHD_720N30,
    AFE_FMT_AHD_1080N25,
    AFE_FMT_AHD_1080N30,
    /* Added with the vendor drivers' set-ups (NVP6134C, NVP6158C): */
    AFE_FMT_AHD_8M7,            /* 3840x2160 at 7.5 fps */
    AFE_FMT_TVI_720P25,         /* HD-TVI (Techpoint) 720P, the "A" timing */
    AFE_FMT_TVI_720P30,
    AFE_FMT_TVI_1080P25,
    AFE_FMT_TVI_1080P30,
    AFE_FMT_CVI_720P25,         /* HD-CVI (Dahua) */
    AFE_FMT_CVI_720P30,
    AFE_FMT_CVI_1080P25,
    AFE_FMT_CVI_1080P30,
    /* Techpoint: added with the TP2822/TP2825B/TP2850/TP2860 drivers' set-ups
     * (docs/afe.md, "Techpoint"); the AHD 3M-8M ones the Nextchip NVP6168,
     * NVP6188 and Jaguar1 drivers take too. */
    AFE_FMT_TVI_720P50,
    AFE_FMT_TVI_720P60,
    AFE_FMT_TVI_3M18,           /* 2048x1536 at 18.75 fps */
    AFE_FMT_TVI_4M15,           /* 2688x1520 at 15 fps */
    AFE_FMT_TVI_5M12,           /* 2592x1944 at 12.5 fps */
    AFE_FMT_TVI_4M25,           /* 2560x1440 (QHD) */
    AFE_FMT_TVI_4M30,
    AFE_FMT_TVI_5M20,           /* 2592x1944 at 20 fps */
    AFE_FMT_TVI_8M15,           /* 3840x2160 at 15 fps */
    AFE_FMT_AHD_3M25,           /* 2048x1536 (QXGA) real time */
    AFE_FMT_AHD_3M30,
    AFE_FMT_AHD_4M25,           /* 2560x1440 (QHD) real time */
    AFE_FMT_AHD_4M30,
    AFE_FMT_AHD_5M20,           /* 2592x1944 at 20 fps */
    AFE_FMT_AHD_8M15,
    AFE_FMT_CVI_4M25,
    AFE_FMT_CVI_4M30,
    AFE_FMT_CVI_5M20,
    AFE_FMT_CVI_8M12,           /* 3840x2160 at 12.5 fps */
    AFE_FMT_CVI_8M15,
    /* Nextchip: added with the NVP6168, NVP6188 and Jaguar1 drivers. */
    AFE_FMT_AHD_1080P50,
    AFE_FMT_AHD_1080P60,
    AFE_FMT_AHD_960P25,         /* 1280x960, AHD's 1.3M */
    AFE_FMT_AHD_960P30,
    AFE_FMT_AHD_8M12,           /* 3840x2160 at 12.5 fps */
    /* CVBS 960H sampled four times over (3840 bytes a line, 148.5 MB/s),
     * the NVP6158/6168 driver's SD_H960_2EX_Btype: what a port of mixed
     * slots carries a CVBS camera in, halved to the 74.25 MHz slot a
     * halved 1080P or a whole 720P fills (afe_fmt_info_t.ovs). The same
     * picture as cvbs_*_960h; detection reports those. */
    AFE_FMT_CVBS_NTSC_960H_4X,
    AFE_FMT_CVBS_PAL_960H_4X,
    /* An AHD 1080P camera at half its rate ("NRT", 74.25 MHz on the wire,
     * the rate of a 720P25), after A-CP's RT/NRT command (afe_coax_rate):
     * the NVP6158/6168 driver's AHD20_1080P_12_5P_EX and _15P_EX. */
    AFE_FMT_AHD_1080P12,        /* 1920x1080 at 12.5 fps */
    AFE_FMT_AHD_1080P15,
    /* Half-width pictures of the reduced-rate formats over 2M (the stock
     * firmwares' "3M-N", "4M-N", "5M-N"): 148.5 MB/s halved into a 74.25
     * MHz slot. */
    AFE_FMT_AHD_3MN18,          /* 1024x1536 of ahd_3m18 */
    AFE_FMT_AHD_4MN15,          /* 1280x1440 of ahd_4m15 */
    AFE_FMT_AHD_5MN12,          /* 1296x1944 of ahd_5m12 */
    AFE_FMT_COUNT               /* at most 64: the caps masks are 64 bits */
} afe_fmt_t;

enum { AFE_SIG_NONE, AFE_SIG_CVBS, AFE_SIG_AHD, AFE_SIG_TVI, AFE_SIG_CVI };

typedef struct {
    const char *id;         /* stable token for files and the CLI: "ahd_1080p25" */
    const char *name;       /* short column name: "1080P", "1080N", "720P", "960H", "D1" */
    const char *label;      /* "AHD 1080P25", "CVBS PAL 960H", "TVI 720P30" */
    uint16_t w, h;          /* active picture of a frame */
    uint16_t fps_num, fps_den;
    uint8_t signal;         /* AFE_SIG_* */
    uint8_t interlaced;
    afe_fmt_t full;         /* the input it is a picture of: itself for an input */
    /* Samples a pixel on the wire (0 or 1: one): a line of w pixels is
     * w x ovs samples, which the capture takes back to w (its horizontal
     * duplication drop); halved on a port's X-format slot, w x ovs / 2. */
    uint8_t ovs;
} afe_fmt_info_t;

const afe_fmt_info_t *afe_fmt_info(afe_fmt_t f);   /* never NULL */
afe_fmt_t afe_fmt_by_id(const char *id);           /* AFE_FMT_NONE when unknown */
/* The half-width picture of an input format, AFE_FMT_NONE when it has none. */
afe_fmt_t afe_fmt_half(afe_fmt_t in);
/* The oversampled form of input format `in` (the same picture, rate and
 * signal, ovs > 1: cvbs_pal_960h_4x for cvbs_pal_960h); AFE_FMT_NONE when
 * it has none. */
afe_fmt_t afe_fmt_wide(afe_fmt_t in);
/* The same AHD camera at its other rate, the one A-CP's RT/NRT command
 * switches it to (afe_coax_rate): 1080P25 <-> 1080P12.5, 1080P30 <->
 * 1080P15, 3M25/30 <-> 3M18, 4M25/30 <-> 4M15, 5M20 <-> 5M12.5 (the
 * real-time form of a reduced one: its 25 fps one where it has one);
 * AFE_FMT_NONE for any other. *nrt (may be NULL): 1 when the twin is the
 * reduced one. */
afe_fmt_t afe_fmt_rate_twin(afe_fmt_t f, int *nrt);
#define AFE_FMT_BIT(f) ((uint64_t)1 << (f))

/* ---- the I2C bus ------------------------------------------------------------
 * Register access at a 7-bit device address. Bank selection (register
 * 0xFF on every one of these chips) is the drivers' business. */
typedef struct {
    int (*read)(void *ctx, uint8_t addr7, uint8_t reg, uint8_t *val);
    int (*write)(void *ctx, uint8_t addr7, uint8_t reg, uint8_t val);
    void (*close)(void *ctx);
    /* A pause the chips' set-up sequences ask for (the NVP6134C's 35 ms
     * after a decoder reset). NULL: afe_sleep_ms(), a real sleep. */
    void (*sleep_ms)(void *ctx, unsigned ms);
} afe_i2c_ops_t;

typedef struct {
    const afe_i2c_ops_t *ops;
    void *ctx;
} afe_bus_t;

/* HiSilicon's GPIO bit-banged bus, /dev/gpioi2c (path NULL for that);
 * Linux i2c-dev, /dev/i2c-N. 0, or -1 with errno. */
int afe_i2c_open_gpioi2c(afe_bus_t *bus, const char *path);
int afe_i2c_open_dev(afe_bus_t *bus, const char *path);
/* i2c-dev on HiSilicon's i2c-hisilicon controller driver (Hi3521A,
 * Hi3531A, Hi3536 kernels): one message a transfer, 8-bit addresses, a
 * read's register in its buffer (afe_i2c_linux.c). */
int afe_i2c_open_hisi(afe_bus_t *bus, const char *path);
void afe_i2c_close(afe_bus_t *bus);
void afe_sleep_ms(unsigned ms);

/* ---- chips and what they can do ------------------------------------------- */
#define AFE_MAX_INPUTS 8
#define AFE_MAX_PORTS  4
#define AFE_MAX_CHIPS  4        /* SA1/SA0: four addresses on one bus */
#define AFE_ADDR_FIRST 0x30     /* 7-bit 0b01100xx: Nextchip's (8-bit 0x60-0x66) */
#define AFE_ADDR_TP_FIRST 0x44  /* 7-bit 0b10001xx: Techpoint's (8-bit 0x88-0x8E) */
#define AFE_ADDR_TW_FIRST 0x28  /* 7-bit 0b01010xx: Techwell's (8-bit 0x50-0x56) */
#define AFE_ADDR_TI_FIRST 0x5C  /* 7-bit 0x5C/0x5D: TI's TVP5150 (8-bit 0xB8/0xBA, I2CSEL) */
#define AFE_ADDR_TI_COUNT 2

typedef enum {
    AFE_CHIP_NVP6114,
    AFE_CHIP_NVP6134,
    AFE_CHIP_NVP6158,
    AFE_CHIP_NVP1914,
    AFE_CHIP_NVP1918,
    AFE_CHIP_NVP1918C,
    AFE_CHIP_NVP6124,
    AFE_CHIP_NVP6124B,
    AFE_CHIP_TP2823,
    /* Techwell (Intersil, now Renesas): afe_tw286x.c */
    AFE_CHIP_TW2864, AFE_CHIP_TW2865, AFE_CHIP_TW2866, AFE_CHIP_TW2868,
    AFE_CHIP_TW2960, AFE_CHIP_TW2964, AFE_CHIP_TW2968,
    /* Techpoint (docs/afe.md, "Techpoint") */
    AFE_CHIP_TP2802,            /* TP2802C/D */
    AFE_CHIP_TP2822,
    AFE_CHIP_TP2825,            /* TP2825B */
    AFE_CHIP_TP2850,            /* TP2850 / TP9950: one ID */
    AFE_CHIP_TP2860,            /* TP2860 / TP9951 */
    AFE_CHIP_TP2855,            /* MIPI CSI-2 only */
    AFE_CHIP_TP2815,            /* MIPI CSI-2 only */
    AFE_CHIP_TP9930,            /* TP9930 / TP2832 */
    /* Nextchip's newer parts (docs/afe.md): */
    AFE_CHIP_NVP6168C,
    AFE_CHIP_NVP6168,
    AFE_CHIP_NVP6188,
    AFE_CHIP_JAGUAR1,
    AFE_CHIP_NVP6158_4P,        /* the NVP6158C's 4-port sibling */
    AFE_CHIP_NVP6114A,          /* the NVP6124's 2-port sibling (afe_nvp6124.c) */
    AFE_CHIP_TVP5150,           /* TI TVP5150A/AM1, TVP5151: one CVBS input */
} afe_chip_t;

typedef struct {
    afe_chip_t chip;
    const char *name;           /* "NVP6134C" */
    uint8_t inputs, ports;
    uint64_t in_fmts;           /* AFE_FMT_BIT() of the inputs it takes */
    /* Of in_fmts, those whose setup the datasheet leaves incomplete (mode
     * codes without the rest, "contact Nextchip", banks it calls not for
     * users, values carried over from a sibling chip): written as far as
     * documented, expect work on hardware. docs/afe.md says which and why. */
    uint64_t partial_fmts;
    uint64_t detect_fmts;       /* what afe_detect() can tell apart */
    uint8_t mux_mask;           /* the multiplexings it has, OR'ed: 1 | 2 | 4 */
    uint8_t half_width;         /* X-format ports: 720N/1080N pictures */
    /* One format for every input of the chip: the datasheet's settings
     * are whole-chip tables (CVBS standard and width, the NVP6114's AHD
     * frame rate). */
    uint8_t one_format;
    uint32_t clocks_khz[6];     /* output clocks, 0-terminated */
    uint8_t audio_in, mic_in, audio_out;
    /* MIPI CSI-2 instead of BT.656 (NVP6188, Jaguar1): the lanes of its
     * link, 0 for a BT.656 chip. Such a chip has one "port", the link: a
     * slot is a virtual channel (slot n: VC n, its input fixed to n by the
     * chip), clocks_khz and afe_port_rate_khz() are the lane bit rate, and
     * half, dual_edge, phase and delay do not apply. */
    uint8_t mipi_lanes;
    /* Its half-width ports halve each slot on its own (afe_port_cfg_t's
     * slot_khz): inputs of different sizes on one port. */
    uint8_t mixed_slots;
    /* The picture a channel in the no-video mode (afe_input_detect) sends
     * its port, as a format of the same timing (AFE_FMT_NONE: nothing);
     * the capture takes that while the channel waits for a camera. */
    uint8_t novideo_fmt;
} afe_caps_t;

typedef struct {
    uint8_t mux;                /* 1, 2 or 4 inputs time-multiplexed */
    int8_t in[4];               /* the inputs in their slot order (0-based) */
    uint8_t half;               /* X-format: half-width pictures (720N, 1080N) */
    /* The SoC samples on both clock edges: the chip runs its clock at
     * half the byte rate (the NVP6134C's 297 MHz modes need it). */
    uint8_t dual_edge;
    /* Clock phase: 0 the driver's default (the vendor driver's choice
     * where one is known), n > 0 the selector's step n-1. */
    uint8_t phase;
    int8_t delay;               /* clock delay step 0-15, -1: the chip's default */
    /* A half-width port's slot, kHz (0: every input halved, the port's
     * clock its inputs'): the port runs at slot_khz x mux whatever its
     * inputs send, an input faster than the slot halved (1080P: 1080N),
     * one that fits sent whole (720P beside them), as the vendor's
     * 4MUX_MIX. Only where caps->mixed_slots. */
    uint32_t slot_khz;
    /* The SoC takes each clock edge of a 4-mux dual-edge port with a
     * 2-channel VI of its own (NA51068): the slots' channel IDs then go
     * 0, 2, 1, 3, so the two on each edge differ in the ID's low bit,
     * which such a VI's demux reads (as the vendor's application sets
     * them); 0: the slot order. */
    uint8_t split_edges;
} afe_port_cfg_t;

struct afe_driver;
typedef struct afe_dev {
    afe_bus_t *bus;
    uint8_t addr;               /* 7-bit */
    uint8_t dev_id, rev_id;
    const struct afe_driver *drv;
    const afe_caps_t *caps;
    int bank;                   /* selected bank as last written, -1 unknown */
    afe_fmt_t fmt[AFE_MAX_INPUTS];
    afe_port_cfg_t port[AFE_MAX_PORTS];
    uint8_t ports_set;          /* bit per port configured, re-applied after mode tables */
    /* Per input: the coax protocol set up (afe_coax_proto_t), 0 none.
     * A format set on the input forgets it. */
    uint8_t coax[AFE_MAX_INPUTS];
    /* Per input: the picture adjustments (afe_pic_*) as offsets from the
     * format's own values (0: as set up), those values once read back
     * (bit per adjustment in pic_known). */
    int8_t pic_off[AFE_MAX_INPUTS][8];
    uint8_t pic_base[AFE_MAX_INPUTS][8];
    uint8_t pic_known[AFE_MAX_INPUTS];
    /* The chip's ports the board wires to the SoC's capture, in the
     * order it takes them (afe_plan uses them so); nwired 0: ports 0, 1,
     * ... The platform sets them after the probe (an NVP6124 on the
     * Hi3521A's reference board sends on its ports 3 and 4). */
    uint8_t wired[AFE_MAX_PORTS];
    uint8_t nwired;
    /* The board's numbering of the chip's inputs: its input k (of this
     * chip, in the board's order, as its connectors are labelled) is the
     * chip's channel inmap[k]; ninmap 0: the chip's own order. Set by the
     * platform after the probe, with `wired`. */
    uint8_t inmap[AFE_MAX_INPUTS];
    uint8_t ninmap;
    /* The driver's own state since afe_init (a whole-chip mode in force). */
    uint8_t drv_state;
} afe_dev_t;

/* Errors: negative. */
enum {
    AFE_EIO = -1,               /* the bus failed */
    AFE_EINVAL = -2,            /* bad argument */
    AFE_EUNSUP = -3,            /* the chip does not take this format or mode */
    AFE_ECOMBO = -4,            /* each is supported, not together */
};
const char *afe_strerror(int err);

/* Scan the addresses of `bus` (Nextchip's 0x30-0x33, then Techpoint's
 * 0x44-0x47, then Techwell's 0x28-0x2B: pins SA1/SA0 on all three); fills
 * up to `max` devices with the chips that answer with a known ID. Returns
 * their number. An address that does not answer is no chip, whatever the
 * transport makes of it (a NACK, or 0xFF). A Techpoint or Techwell
 * address is only read (their IDs at 0xFE/0xFF), a Nextchip one gets its
 * bank register written: no family is asked at another's addresses. */
int afe_probe(afe_bus_t *bus, afe_dev_t *devs, int max);
/* One address: 0 and `dev` filled; AFE_EUNSUP when it answers with no
 * known ID, AFE_EIO when it does not answer. */
int afe_identify(afe_bus_t *bus, uint8_t addr7, afe_dev_t *dev);
/* The chips the last afe_probe() found answering with an ID that no
 * driver takes, with the name a source gives the ID (Techpoint parts by
 * 0xFF/0xFD, Nextchip ones by a DEV_ID with bit 7 set, at a Techwell
 * address the TW2815 by its 0x59). Up to `max` into `out`; returns their
 * number. */
typedef struct {
    uint8_t addr;               /* 7-bit */
    char    name[40];
} afe_unknown_t;
int afe_probe_unknown(afe_unknown_t *out, int max);
/* A chip whose ID a smaller one shares is identified as the smaller one:
 * DEV_ID 0x80 with its REV_ID is an NVP1918 or an NVP1914 R0/R1 alike
 * (HiSilicon's Hi3521 SDK nvp1918.h: NVP1914_R0 == NVP1918_R0 0x8000,
 * NVP1914_R1 == NVP1918_R1 0x8080), so it counts four inputs, the ones
 * both have. A board known to carry the NVP1918 says so here: all eight.
 * 0, or AFE_EINVAL when the chip has nothing more. */
int afe_full_inputs(afe_dev_t *d);
/* The chip's name with its revision where the ID tells it ("NVP6134C"). */
const char *afe_name(const afe_dev_t *d);

/* Power the decoders up and set what every mode shares. */
int afe_init(afe_dev_t *d);
/* Every input's format at once (AFE_FMT_NONE: leave the input as it is);
 * a chip with caps->one_format takes one format for all. Ports set
 * before are written again: the chips' mode tables overwrite them, and
 * their clock follows the formats. AFE_ECOMBO, with nothing written,
 * when a port set before cannot carry the new formats: forget it first
 * (afe_set_port with NULL) or change it. */
int afe_set_inputs(afe_dev_t *d, const afe_fmt_t *fmts);
int afe_set_input(afe_dev_t *d, int in, afe_fmt_t f);
/* What a port of the chip can carry: the pictures of input format `in`
 * (full, and half width where the chip has X-format). Returns how many. */
int afe_outputs(const afe_dev_t *d, afe_fmt_t in, afe_fmt_t *out, int max);
/* Output port `port` (0-based): its inputs, multiplexing and clock. The
 * inputs' formats decide the byte rate, so set them first. cfg NULL
 * forgets the port (its registers stay as they are). */
int afe_set_port(afe_dev_t *d, int port, const afe_port_cfg_t *cfg);
/* Whether afe_set_port(port, cfg) would be taken, without writing. */
int afe_port_check(const afe_dev_t *d, int port, const afe_port_cfg_t *cfg);
/* The byte rate a port would run at in kHz (before dual-edge halving),
 * or an error when the chip cannot. */
int afe_port_rate_khz(const afe_dev_t *d, const afe_port_cfg_t *cfg);
/* The picture input `in` sends to its port now: its format's, half as
 * wide where its port halves it. 0, or -1 (no format, on no port). */
int afe_input_size(const afe_dev_t *d, int in, unsigned *w, unsigned *h);
/* Input `in` put in its chip's no-video mode, where the chip's format
 * classifier reads any camera (its picture the chip's background, its
 * format AFE_FMT_NONE after): a channel set to one format does not tell
 * another kind (the NVP6168's classifier reads a CVBS camera on a channel
 * set to AHD 1080P as nothing), so the vendor's driver puts a channel
 * there when its video is lost, then sets the camera's format. 0, or
 * AFE_EUNSUP where the chip has no such mode. */
int afe_input_detect(afe_dev_t *d, int in);
/* Input `in`'s line on its port: `samples` a line (its picture's width,
 * or an oversampled format's w x ovs, halved on an X-format slot), of
 * which the capture keeps one in `dup` (1, 2 or 4: its horizontal
 * duplication drop). 0, or -1 as afe_input_size. */
int afe_input_line(const afe_dev_t *d, int in, unsigned *samples, unsigned *dup);

typedef struct {
    afe_fmt_t fmt;              /* detected format, AFE_FMT_NONE without one */
    uint8_t novideo;            /* no signal on the input */
    uint8_t locked;             /* horizontal sync locked */
    /* Read from registers whose meaning comes from a sibling chip's
     * datasheet (NVP6158C: NVP6134C's format classifier). */
    uint8_t guessed;
    /* The classifier's raw code where the driver reads one (has_code),
     * for the log when it names no format. */
    uint8_t code, has_code;
} afe_status_t;

int afe_detect(afe_dev_t *d, int in, afe_status_t *st);
/* Bit n set: input n has no video. One register read once the bank is
 * selected: cheap enough to poll every second. */
int afe_video_loss(afe_dev_t *d, uint32_t *mask);

/* The chip's audio set up for the board's sound: its record side the
 * I2S/TDM master at 8 kHz, 16-bit (the SoC's port a slave to it), its
 * playback input (the SoC's PCM) on its audio DAC, the line out. `idx`
 * of `n` chips sharing the audio bus (the cascade's stage). The vendor
 * driver's sequence where vigil has one; AFE_EUNSUP elsewhere. */
int afe_audio_out(afe_dev_t *d, int idx, int n);

/* The common DVR set-up in one call: every chip initialised, every input
 * of every chip set to `fmt`, and each chip's port p carrying its inputs
 * p*mux .. p*mux+mux-1 (half: X-format pictures). Stops at the first
 * error and returns it, with the chip's index in *failed when not NULL. */
int afe_setup(afe_dev_t *devs, int n, afe_fmt_t fmt, int mux, int half, int *failed);

/* ---- the cameras' own controls over the coax ("up the coax", UTC) --------
 * The chip puts a command into the vertical blanking of the line it
 * receives the camera on: Pelco's Coaxitron for CVBS, A-CP (Nextchip's
 * AHD coaxial protocol) for AHD, the TVI and CVI equivalents. A camera
 * that listens opens its own OSD menu, moves through it, or moves its lens
 * and head. The protocol follows the input's format; AHD 720P has two
 * (the vendor driver's 16-bit Pelco, its default, and 8-bit A-CP).
 * docs/afe.md, "Coax", has which chip and format takes which. */
typedef enum {
    AFE_COAX_AUTO = 0,          /* the input's format decides */
    AFE_COAX_PELCO,             /* CVBS: Pelco Coaxitron */
    AFE_COAX_ACP16,             /* AHD 720P: 16-bit Pelco in A-CP's lines */
    AFE_COAX_ACP8,              /* AHD: 8-bit A-CP (Pelco-D bytes) */
    AFE_COAX_TVI,               /* HD-TVI's coax commands */
    AFE_COAX_CVI,               /* HD-CVI's */
    AFE_COAX_PROTOS
} afe_coax_proto_t;

typedef enum {
    AFE_COAX_STOP = 0,          /* whatever moves stops */
    AFE_COAX_MENU,              /* the camera's OSD menu opens */
    AFE_COAX_MENU_CLOSE,        /* ... closes (protocols that have it) */
    AFE_COAX_UP, AFE_COAX_DOWN, AFE_COAX_LEFT, AFE_COAX_RIGHT,
    AFE_COAX_ENTER,             /* the menu's item chosen (Set) */
    AFE_COAX_ZOOM_TELE, AFE_COAX_ZOOM_WIDE,
    AFE_COAX_FOCUS_NEAR, AFE_COAX_FOCUS_FAR,
    AFE_COAX_IRIS_OPEN, AFE_COAX_IRIS_CLOSE,
    AFE_COAX_PRESET1, AFE_COAX_PRESET2, AFE_COAX_PRESET3,  /* go to preset n */
    AFE_COAX_CMDS
} afe_coax_cmd_t;

/* "pelco", "acp16", "acp8", "tvi", "cvi" ("auto"); and back, -1 unknown. */
const char *afe_coax_proto_name(int p);
int afe_coax_proto_by_name(const char *name);
/* "stop", "menu", "menu_close", "up", ..., "preset3"; and back, -1. */
const char *afe_coax_cmd_name(int c);
int afe_coax_cmd_by_name(const char *name);

/* Whether the chip has coax control at all (some format and protocol). */
int afe_coax_has(const afe_dev_t *d);
/* The commands (bit per afe_coax_cmd_t) protocol `p` (AUTO: the one the
 * input's format takes) has on input `in` as it is set now; 0 when the
 * chip, the format or the protocol has no coax. */
uint32_t afe_coax_cmds(const afe_dev_t *d, int in, int p);
/* The protocol in force on `in`, AFE_COAX_AUTO when none is set up. */
int afe_coax_proto(const afe_dev_t *d, int in);
/* Set input `in`'s coax up for protocol `p` (AUTO: the format's) at its
 * format, as the vendor driver does once per format (about 0.2 s, most
 * of it waiting for the receiver to clear). AFE_EUNSUP: the chip, the
 * format or this protocol with it has none. */
int afe_coax_init(afe_dev_t *d, int in, int p);
/* Send one command to input `in`'s camera (set up first with AUTO when
 * it is not): about 0.15-0.25 s, the chip's pauses. AFE_EUNSUP when its
 * protocol lacks the command. */
int afe_coax_send(afe_dev_t *d, int in, int cmd);
/* Ask input `in`'s AHD camera over the coax for its reduced frame rate
 * (`nrt` 1: 1080P12.5 for a 1080P25 one, afe_fmt_rate_twin) or its real
 * time one (0), as the stock firmwares do to fit a camera into a Mode's
 * slot: A-CP's RT/NRT command (about 0.3 s). The input must be set to
 * the format the camera sends now. A camera that does not listen keeps
 * its rate. AFE_EUNSUP: the chip or the format has no such command. */
int afe_coax_rate(afe_dev_t *d, int in, int nrt);

/* ---- the picture: per-input adjustments in the decoder ---------------------
 * Each NVP chip has, per input, a brightness (a signed DC offset of the
 * luma), a contrast and a saturation (gains, x0..x2), a hue (360/256 deg
 * a step), a horizontal sharpness and U/V gains in bank 0 (every
 * datasheet's map: 0x0C, 0x10, 0x14, 0x3C, 0x40, 0x44, 0x48 + input,
 * +0x80 for inputs 5-8). A format's set-up writes its own values there;
 * vigil's scale is 0..100 with 50 that value, each step a fixed number of
 * register units (docs/afe.md, "Picture"), so a camera's picture keeps
 * its look through a format change. */
typedef enum {
    AFE_PIC_BRIGHTNESS, AFE_PIC_CONTRAST, AFE_PIC_SATURATION, AFE_PIC_HUE, AFE_PIC_SHARPNESS,
    AFE_PIC_U_GAIN, AFE_PIC_V_GAIN,
    AFE_PICS
} afe_pic_t;
#define AFE_PIC_DEFAULT 50
/* "brightness", "contrast", "saturation", "hue", "sharpness", "u_gain",
 * "v_gain"; and back, -1 unknown. */
const char *afe_pic_name(int which);
int afe_pic_by_name(const char *name);
/* Bit per afe_pic_t the chip has on its inputs; 0 none. */
uint32_t afe_pic_caps(const afe_dev_t *d);
/* Input `in`'s adjustment `which`, 0..100 (50: the format's own). A
 * value set before the input has a format is kept and written with its
 * set-up; afe_set_inputs writes every one again after a format's set-up
 * (which rewrites the registers). */
int afe_pic_set(afe_dev_t *d, int in, int which, int value);
int afe_pic_get(const afe_dev_t *d, int in, int which);

/* Raw access with bank selection, for tools. */
int afe_reg_read(afe_dev_t *d, uint8_t bank, uint8_t reg, uint8_t *val);
int afe_reg_write(afe_dev_t *d, uint8_t bank, uint8_t reg, uint8_t val);

#ifdef __cplusplus
}
#endif

#endif /* VIGIL_AFE_H */
