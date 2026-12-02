/* SPDX-License-Identifier: GPL-3.0-or-later */
/* afe_demo — the AFE layer (src/platform/afe) from a shell on the board:
 * find the decoder chips, set their inputs and ports, watch what comes in.
 *
 *   afe_demo [-g /dev/gpioi2c | -i /dev/i2c-N | -H /dev/i2c-N] COMMAND
 *   (-H: i2c-dev on HiSilicon's i2c-hisilicon controller, Hi3521A/Hi3531A/Hi3536)
 *     formats                       the format vocabulary
 *     probe                         chips found, what each can do
 *     status                        per input: video loss, detected format
 *     watch                         video loss once a second (Ctrl-C ends)
 *     init CHIP
 *     set CHIP FMT                  every input of CHIP
 *     set CHIP IN=FMT [IN=FMT ...]  some inputs (0-based)
 *     port CHIP PORT IN[,IN...] [FMT] [half] [dual]
 *     setup FMT MUX [half]          afe_setup(): every chip, in order
 *     rd CHIP BANK REG | wr CHIP BANK REG VAL
 *     dump CHIP BANK[,BANK...]      whole banks, "bank reg value" lines
 *
 * `dump` is for comparing with a vendor module: dump the banks under the
 * vendor's set-up, then under ours, and diff (NVP6134C: 0,1,2,5-9,0xa,
 * 0xb,0x11 hold its set-up).
 *
 * Without -g/-i it opens /dev/gpioi2c, HiSilicon's bus. Each run starts
 * from nothing: a port's clock follows its inputs' formats, so `port`
 * takes them (FMT, not written to the chip) when `set` ran before. */
#define _DEFAULT_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "afe.h"

static afe_dev_t devs[AFE_MAX_CHIPS];
static int ndev;

static int usage(void)
{
    fprintf(stderr, "usage: afe_demo [-g /dev/gpioi2c | -i /dev/i2c-N | -H /dev/i2c-N] "
                    "formats|probe|status|watch|init|set|port|setup|rd|wr|dump|coax|pic ...\n");
    return 2;
}

static afe_dev_t *chip_arg(const char *s)
{
    int c = atoi(s);
    if (c < 0 || c >= ndev) {
        fprintf(stderr, "no chip %s (%d found)\n", s, ndev);
        return NULL;
    }
    return &devs[c];
}

static afe_fmt_t fmt_arg(const char *s)
{
    afe_fmt_t f = afe_fmt_by_id(s);
    if (f == AFE_FMT_NONE && strcmp(s, "none")) fprintf(stderr, "unknown format %s (see: afe_demo formats)\n", s);
    return f;
}

static void print_fmts(uint32_t mask, uint32_t partial)
{
    for (int f = 1; f < AFE_FMT_COUNT; ++f)
        if (mask & AFE_FMT_BIT(f))
            printf(" %s%s", afe_fmt_info((afe_fmt_t)f)->id, partial & AFE_FMT_BIT(f) ? "(partial)" : "");
    printf("\n");
}

static int report(const char *what, int rc)
{
    if (rc) fprintf(stderr, "%s: %s\n", what, afe_strerror(rc));
    return rc ? 1 : 0;
}

static int cmd_probe(void)
{
    for (int c = 0; c < ndev; ++c) {
        const afe_dev_t *d = &devs[c];
        const afe_caps_t *k = d->caps;
        printf("chip %d: %s at 0x%02x (ID 0x%02x rev 0x%02x): %d inputs, %d ports, mux",
               c, afe_name(d), d->addr, d->dev_id, d->rev_id, k->inputs, k->ports);
        for (int m = 1; m <= 4; m <<= 1)
            if (k->mux_mask & m) printf(" %d", m);
        printf("%s%s, clocks", k->half_width ? ", half width" : "", k->one_format ? ", one format" : "");
        for (int i = 0; i < 6 && k->clocks_khz[i]; ++i) printf(" %g", k->clocks_khz[i] / 1000.0);
        printf(" MHz, audio %d+%d in %d out\n  inputs:", k->audio_in, k->mic_in, k->audio_out);
        print_fmts(k->in_fmts, k->partial_fmts);
        printf("  detects:");
        print_fmts(k->detect_fmts, 0);
    }
    if (!ndev) printf("no decoder found\n");
    return 0;
}

static int cmd_status(void)
{
    for (int c = 0; c < ndev; ++c) {
        afe_dev_t *d = &devs[c];
        for (int i = 0; i < d->caps->inputs; ++i) {
            afe_status_t st;
            int rc = afe_detect(d, i, &st);
            if (rc) return report("detect", rc);
            printf("chip %d input %d: %s%s%s, set %s\n", c, i,
                   st.novideo ? "no video" : afe_fmt_info(st.fmt)->label,
                   st.locked ? ", locked" : "", st.guessed ? " (guessed)" : "",
                   afe_fmt_info(d->fmt[i])->label);
        }
    }
    return 0;
}

static int cmd_watch(void)
{
    for (;;) {
        for (int c = 0; c < ndev; ++c) {
            uint32_t m;
            if (afe_video_loss(&devs[c], &m)) return report("video loss", AFE_EIO);
            printf("chip %d loss 0x%02x%s", c, (unsigned)m, c + 1 < ndev ? "  " : "\n");
        }
        fflush(stdout);
        struct timespec ts = { 1, 0 };
        nanosleep(&ts, NULL);
    }
}

static int cmd_set(int argc, char **argv)
{
    afe_dev_t *d;
    if (argc < 2 || !(d = chip_arg(argv[0]))) return usage();
    afe_fmt_t fmts[AFE_MAX_INPUTS];
    memcpy(fmts, d->fmt, sizeof fmts);
    if (argc == 2 && !strchr(argv[1], '=')) {
        afe_fmt_t f = fmt_arg(argv[1]);
        for (int i = 0; i < AFE_MAX_INPUTS; ++i) fmts[i] = f;
    } else {
        for (int a = 1; a < argc; ++a) {
            char *eq = strchr(argv[a], '=');
            int in = atoi(argv[a]);
            if (!eq || in < 0 || in >= d->caps->inputs) return usage();
            fmts[in] = fmt_arg(eq + 1);
        }
    }
    return report("set", afe_set_inputs(d, fmts));
}

static int cmd_port(int argc, char **argv)
{
    afe_dev_t *d;
    if (argc < 3 || !(d = chip_arg(argv[0]))) return usage();
    afe_port_cfg_t cfg = { .delay = -1 };
    for (char *s = argv[2]; *s && cfg.mux < 4; ) {
        cfg.in[cfg.mux++] = (int8_t)strtol(s, &s, 0);
        if (*s == ',') ++s;
    }
    for (int a = 3; a < argc; ++a) {
        afe_fmt_t f;
        if (!strcmp(argv[a], "half")) cfg.half = 1;
        else if (!strcmp(argv[a], "dual")) cfg.dual_edge = 1;
        else if ((f = afe_fmt_by_id(argv[a])) != AFE_FMT_NONE) {
            for (int s = 0; s < cfg.mux; ++s)
                if (cfg.in[s] >= 0 && cfg.in[s] < d->caps->inputs) d->fmt[cfg.in[s]] = f;
        } else return usage();
    }
    int rate = afe_port_rate_khz(d, &cfg);
    if (rate > 0) printf("port %s: %d input(s), %g MHz\n", argv[1], cfg.mux, rate / 1000.0);
    return report("port", afe_set_port(d, atoi(argv[1]), &cfg));
}

/* coax CHIP IN FORMAT PROTO STEP...: the input taken as being at FORMAT
 * (as set by vigild or `set`: nothing of its video is written), its coax
 * set up for PROTO ("auto", "acp16", ...) on "init", then each STEP, a
 * command ("menu", "down", "enter"...) or a pause in ms ("500"). */
static int cmd_coax(int argc, char **argv)
{
    afe_dev_t *d;
    if (argc < 5 || !(d = chip_arg(argv[0]))) return usage();
    int in = atoi(argv[1]), p = afe_coax_proto_by_name(argv[3]);
    afe_fmt_t f = fmt_arg(argv[2]);
    if (in < 0 || in >= d->caps->inputs || f == AFE_FMT_NONE || p < 0) return usage();
    d->fmt[in] = f;
    for (int a = 4; a < argc; ++a) {
        int c = afe_coax_cmd_by_name(argv[a]), rc;
        if (!strcmp(argv[a], "init")) rc = afe_coax_init(d, in, p);
        else if (c >= 0) {
            if (!afe_coax_proto(d, in) && (rc = afe_coax_init(d, in, p))) return report("coax init", rc);
            rc = afe_coax_send(d, in, c);
        } else if (atoi(argv[a]) > 0) {
            afe_sleep_ms((unsigned)atoi(argv[a]));
            continue;
        } else return usage();
        printf("coax %s %s: %s\n", afe_coax_proto_name(afe_coax_proto(d, in)), argv[a], rc ? afe_strerror(rc) : "sent");
        if (rc) return 1;
    }
    return 0;
}

/* pic CHIP IN FORMAT WHICH VALUE: input IN (at FORMAT, as set) gets
 * adjustment WHICH ("brightness"...) at VALUE (0..100, 50 the format's). */
static int cmd_pic(int argc, char **argv)
{
    afe_dev_t *d;
    if (argc != 5 || !(d = chip_arg(argv[0]))) return usage();
    int in = atoi(argv[1]), w = afe_pic_by_name(argv[3]);
    afe_fmt_t f = fmt_arg(argv[2]);
    if (in < 0 || in >= d->caps->inputs || f == AFE_FMT_NONE || w < 0) return usage();
    d->fmt[in] = f;
    return report("pic", afe_pic_set(d, in, w, atoi(argv[4])));
}

int main(int argc, char **argv)
{
    afe_bus_t bus;
    int a = 1, rc;
    if (argc > 2 && !strcmp(argv[1], "-i")) rc = afe_i2c_open_dev(&bus, argv[2]), a = 3;
    else if (argc > 2 && !strcmp(argv[1], "-H")) rc = afe_i2c_open_hisi(&bus, argv[2]), a = 3;
    else if (argc > 2 && !strcmp(argv[1], "-g")) rc = afe_i2c_open_gpioi2c(&bus, argv[2]), a = 3;
    else if (argc > 1 && !strcmp(argv[1], "formats")) {
        for (int f = 1; f < AFE_FMT_COUNT; ++f) {
            const afe_fmt_info_t *i = afe_fmt_info((afe_fmt_t)f);
            printf("%-15s %-6s %-16s %4ux%-4u %g fps\n", i->id, i->name, i->label, i->w, i->h,
                   (double)i->fps_num / i->fps_den);
        }
        return 0;
    } else rc = afe_i2c_open_gpioi2c(&bus, NULL);
    if (rc < 0) {
        perror("afe_demo: open I2C bus");
        return 1;
    }
    if (a >= argc) return usage();
    /* Each chip's selected bank as found, put back at the end: a vigild
     * driving the chips keeps the bank it last selected in mind and reads
     * its status registers without selecting it again, so a dump taken
     * under it (paused) must leave the chips as they were. */
    uint8_t bank0[4];
    int have0[4];
    for (int i = 0; i < 4; ++i) have0[i] = bus.ops->read(bus.ctx, (uint8_t)(0x30 + i), 0xFF, &bank0[i]) == 0;
    ndev = afe_probe(&bus, devs, AFE_MAX_CHIPS);
    const char *cmd = argv[a++];
    int n = argc - a;
    char **v = argv + a;
    afe_dev_t *d;
    if (!strcmp(cmd, "probe")) rc = cmd_probe();
    else if (!strcmp(cmd, "status")) rc = cmd_status();
    else if (!strcmp(cmd, "watch")) rc = cmd_watch();
    else if (!strcmp(cmd, "init")) rc = n == 1 && (d = chip_arg(v[0])) ? report("init", afe_init(d)) : usage();
    else if (!strcmp(cmd, "set")) rc = cmd_set(n, v);
    else if (!strcmp(cmd, "port")) rc = cmd_port(n, v);
    else if (!strcmp(cmd, "coax")) rc = cmd_coax(n, v);
    else if (!strcmp(cmd, "pic")) rc = cmd_pic(n, v);
    else if (!strcmp(cmd, "setup") && n >= 2) {
        int failed = -1;
        rc = afe_setup(devs, ndev, fmt_arg(v[0]), atoi(v[1]), n > 2 && !strcmp(v[2], "half"), &failed);
        if (rc) fprintf(stderr, "setup: chip %d: %s\n", failed, afe_strerror(rc));
        rc = rc ? 1 : 0;
    } else if (!strcmp(cmd, "rd") && n == 3 && (d = chip_arg(v[0]))) {
        uint8_t val;
        rc = afe_reg_read(d, (uint8_t)strtol(v[1], NULL, 0), (uint8_t)strtol(v[2], NULL, 0), &val);
        if (!rc) printf("0x%02x\n", val);
        rc = report("rd", rc);
    } else if (!strcmp(cmd, "dump") && n == 2 && (d = chip_arg(v[0]))) {
        rc = 0;
        for (char *b = strtok(v[1], ","); b && !rc; b = strtok(NULL, ",")) {
            uint8_t bank = (uint8_t)strtol(b, NULL, 0);
            for (int r = 0; r < 0xFF && !rc; ++r) {
                uint8_t val;
                if (!(rc = afe_reg_read(d, bank, (uint8_t)r, &val))) printf("%02x %02x %02x\n", bank, r, val);
            }
        }
        rc = report("dump", rc);
    } else if (!strcmp(cmd, "wr") && n == 4 && (d = chip_arg(v[0])))
        rc = report("wr", afe_reg_write(d, (uint8_t)strtol(v[1], NULL, 0), (uint8_t)strtol(v[2], NULL, 0),
                                        (uint8_t)strtol(v[3], NULL, 0)));
    else rc = usage();
    for (int c = 0; c < ndev; ++c) {
        int i = devs[c].addr - 0x30;
        if (i >= 0 && i < 4 && have0[i]) bus.ops->write(bus.ctx, devs[c].addr, 0xFF, bank0[i]);
    }
    afe_i2c_close(&bus);
    return rc;
}
