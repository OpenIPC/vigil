/* SPDX-License-Identifier: GPL-3.0-or-later */
/* afe_plan.c — a mode's analog part on the decoder chips (afe_plan.h). */
#include <string.h>

#include "afe_plan.h"
#include "afe_nvp.h"

/* 30 or 29.97 fps (NTSC); 25 (PAL). Faster formats are not a class's. */
static int fps_family(const afe_fmt_info_t *i, int *rate30)
{
    unsigned num = i->fps_num, den = i->fps_den ? i->fps_den : 1;
    if (num == 25 * den) *rate30 = 0;
    else if (num == 30 * den || (num == 30000 && den == 1001)) *rate30 = 1;
    else return -1;
    return 0;
}

/* The input format f is of class `name`, full or half width: 1 full, 2
 * half, 0 not. */
static int of_class(afe_fmt_t f, const char *name)
{
    const afe_fmt_info_t *i = afe_fmt_info(f);
    if (!strcmp(i->name, name)) return i->full == f ? 1 : 2;
    return 0;
}

/* A reduced rate of the family (`rate30` NTSC): below 25 fps, its own
 * half where the format has both (12.5 for PAL, 15 for NTSC: AHD 1080P's
 * NRT forms), else any (3M18, 4M15, 5M12.5 are one format for both). 0
 * not; 2 the family's own half, 1 another reduced rate. */
static int reduced_rate(const afe_fmt_info_t *i, int rate30)
{
    unsigned num = i->fps_num, den = i->fps_den ? i->fps_den : 1;
    if (num >= 25 * den) return 0;
    if (rate30 ? num == 15 * den : 2 * num == 25 * den) return 2;
    return 1;
}

static afe_fmt_t fmt_for(const afe_caps_t *caps, const char *name, int rate30, int signal, int *half, int reduced)
{
    static const int order[] = { AFE_SIG_AHD, AFE_SIG_TVI, AFE_SIG_CVI, AFE_SIG_CVBS };
    if (half) *half = 0;
    if (!caps || !name || !*name) return AFE_FMT_NONE;
    for (int k = -1; k < (int)(sizeof order / sizeof order[0]); ++k) {
        int want = k < 0 ? signal : order[k];
        if (want == AFE_SIG_NONE) continue;
        afe_fmt_t best = AFE_FMT_NONE;
        int best_q = 0, best_half = 0;
        for (int f = 1; f < AFE_FMT_COUNT; ++f) {
            const afe_fmt_info_t *i = afe_fmt_info((afe_fmt_t)f);
            int c = of_class((afe_fmt_t)f, name), r30, q;
            if (!c || i->signal != want) continue;
            if (reduced) {
                if ((q = reduced_rate(i, rate30)) <= best_q) continue;
            } else if (fps_family(i, &r30) < 0 || r30 != !!rate30) {
                continue;
            }
            afe_fmt_t in = c == 1 ? (afe_fmt_t)f : i->full;
            if (!(caps->in_fmts & AFE_FMT_BIT(in)) || (c == 2 && !caps->half_width)) continue;
            if (!reduced) {
                if (half) *half = c == 2;
                return in;
            }
            best = in;
            best_q = q;
            best_half = c == 2;
        }
        if (best != AFE_FMT_NONE) {
            if (half) *half = best_half;
            return best;
        }
    }
    return AFE_FMT_NONE;
}

afe_fmt_t afe_fmt_for(const afe_caps_t *caps, const char *name, int rate30, int signal, int *half)
{
    return fmt_for(caps, name, rate30, signal, half, 0);
}

afe_fmt_t afe_fmt_for_reduced(const afe_caps_t *caps, const char *name, int rate30, int signal, int *half)
{
    return fmt_for(caps, name, rate30, signal, half, 1);
}

int afe_plan(const afe_dev_t *devs, int n, const char *name, int inputs, int rate30, int signal, unsigned max_khz,
             int max_ports, afe_plan_t *p)
{
    return afe_plan_ex(devs, n, name, inputs, rate30, signal, max_khz, 0, max_ports, p);
}

/* The chip's port that carries its group q. */
static int wired(const afe_dev_t *d, int q)
{
    return d->nwired ? d->wired[q] : q;
}

static int plan_ex(const afe_dev_t *devs, int n, const char *name, int inputs, int rate30, int signal,
                   unsigned max_khz, unsigned max_khz_dual, int max_ports, int reduced, afe_plan_t *p)
{
    memset(p, 0, sizeof *p);
    if (!devs || n < 1 || n > AFE_MAX_CHIPS || inputs < 1) return AFE_EINVAL;
    int total = 0;
    for (int c = 0; c < n; ++c) {
        /* A MIPI CSI-2 chip (NVP6188, Jaguar1) has no BT.656 port to plan. */
        if (devs[c].caps && devs[c].caps->mipi_lanes) return AFE_EUNSUP;
        total += devs[c].caps ? devs[c].caps->inputs : 0;
    }
    if (inputs > total) return AFE_EINVAL;
    /* One format on every chip: the first chip's choice, which every
     * other one must take too. */
    int half = 0;
    afe_fmt_t in = fmt_for(devs[0].caps, name, rate30, signal, &half, reduced);
    if (in == AFE_FMT_NONE) return AFE_EUNSUP;
    /* A full-width format at a reduced rate on a chip that halves slot by
     * slot (AHD 1080P12.5 in 74.25 MHz slots): a port of slots too, the
     * picture whole, so that a faster camera beside it goes halved. */
    int slots_full = reduced && !half && devs[0].caps->mixed_slots;
    for (int c = 1; slots_full && c < n; ++c) slots_full = devs[c].caps->mixed_slots && devs[c].caps->half_width;
    if (slots_full && !devs[0].caps->half_width) slots_full = 0;
    for (int c = 1; c < n; ++c)
        if (!(devs[c].caps->in_fmts & AFE_FMT_BIT(in)) || (half && !devs[c].caps->half_width)) return AFE_EUNSUP;

    static const int muxes[] = { 1, 2, 4 };
    for (int m = 0; m < 3; ++m) {
        int mux = muxes[m], nport = 0, ok = 1, left = inputs, base = 0, dual = 0;
        unsigned rate = 0, slot = 0;
        afe_plan_t t;
        memset(&t, 0, sizeof t);
        for (int c = 0; c < n && ok && left > 0; ++c) {
            const afe_dev_t *d = &devs[c];
            int use = left < d->caps->inputs ? left : d->caps->inputs;
            int ports = (use + mux - 1) / mux;
            if (!(d->caps->mux_mask & mux) || ports > (d->nwired ? d->nwired : d->caps->ports)) {
                ok = 0;
                break;
            }
            afe_dev_t copy = *d;
            for (int i = 0; i < AFE_MAX_INPUTS; ++i) copy.fmt[i] = in;
            copy.ports_set = 0;         /* the plan's ports replace whatever was set */
            for (int q = 0; q < ports && ok; ++q) {
                afe_port_cfg_t cfg = { .mux = (uint8_t)mux, .half = (uint8_t)half, .delay = -1 };
                for (int s = 0; s < 4; ++s) cfg.in[s] = (int8_t)(q * mux + s % mux);
                int r = afe_port_rate_khz(&copy, &cfg);
                /* A chip that halves slot by slot gets a port of slots: a
                 * smaller camera on an input sends its picture whole. */
                if (r > 0 && half && d->caps->mixed_slots) cfg.slot_khz = (uint32_t)r / (uint32_t)mux;
                if (r > 0 && slots_full && mux > 1) {
                    cfg.half = 1;
                    cfg.slot_khz = (uint32_t)r / (uint32_t)mux;
                }
                if (r > 0 && max_khz && (unsigned)r > max_khz && max_khz_dual && (unsigned)r <= max_khz_dual)
                    cfg.dual_edge = 1;
                int chk = r > 0 ? afe_port_check(&copy, wired(d, q), &cfg) : -1;
                if (chk && r > 0 && !max_khz && !cfg.dual_edge) {
                    cfg.dual_edge = 1;          /* no SoC limit: the chip's own both-edge mode */
                    chk = afe_port_check(&copy, wired(d, q), &cfg);
                }
                if (r <= 0 || (max_khz && (unsigned)r > max_khz && !cfg.dual_edge) || nport >= AFE_PLAN_PORTS || chk) {
                    ok = 0;
                    break;
                }
                rate = (unsigned)r;
                dual = cfg.dual_edge;
                slot = cfg.slot_khz;
                t.port[nport].chip = (uint8_t)c;
                t.port[nport].port = (uint8_t)wired(d, q);
                t.port[nport].group = (uint8_t)q;
                for (int s = 0; s < 4; ++s) {
                    int k = q * mux + s;
                    t.port[nport].in[s] = (int8_t)(s < mux && k < use ? base + k : -1);
                }
                ++nport;
            }
            base += d->caps->inputs;
            left -= use;
        }
        if (!ok || (max_ports > 0 && nport > max_ports)) continue;
        t.in = in;
        t.pic = half ? afe_fmt_half(in) : in;
        t.half = half || (slots_full && mux > 1);
        t.mux = mux;
        t.inputs = inputs;
        t.rate_khz = rate;
        t.dual_edge = dual;
        t.slot_khz = slot;
        t.nport = nport;
        *p = t;
        return 0;
    }
    return AFE_ECOMBO;
}

int afe_plan_ex(const afe_dev_t *devs, int n, const char *name, int inputs, int rate30, int signal,
                unsigned max_khz, unsigned max_khz_dual, int max_ports, afe_plan_t *p)
{
    return plan_ex(devs, n, name, inputs, rate30, signal, max_khz, max_khz_dual, max_ports, 0, p);
}

int afe_plan_reduced(const afe_dev_t *devs, int n, const char *name, int inputs, int rate30, int signal,
                     unsigned max_khz, unsigned max_khz_dual, int max_ports, afe_plan_t *p)
{
    int rc = plan_ex(devs, n, name, inputs, rate30, signal, max_khz, max_khz_dual, max_ports, 0, p);
    if (rc != AFE_EUNSUP && rc != AFE_ECOMBO) return rc;
    int r2 = plan_ex(devs, n, name, inputs, rate30, signal, max_khz, max_khz_dual, max_ports, 1, p);
    return r2 == AFE_EUNSUP ? rc : r2;
}

/* Format f on input `in` of chip `d`: every port of slots it is on
 * carries it, and its picture is within max_px. */
static int fits(const afe_dev_t *d, int in, afe_fmt_t f, unsigned max_px)
{
    if (f == AFE_FMT_NONE || !(d->caps->in_fmts & AFE_FMT_BIT(f))) return 0;
    afe_dev_t t = *d;
    t.fmt[in] = f;
    int on = 0;
    for (int p = 0; p < t.caps->ports; ++p) {
        const afe_port_cfg_t *c = &t.port[p];
        if (!(t.ports_set & (1u << p))) continue;
        int has = 0;
        for (int s = 0; s < c->mux; ++s) has |= c->in[s] == in;
        if (!has) continue;
        if (!c->slot_khz || afe_port_check(&t, p, c)) return 0;
        on = 1;
    }
    unsigned w, h;
    if (!on || afe_input_size(&t, in, &w, &h)) return 0;
    return !max_px || ((w + 15) & ~15u) * ((h + 15) & ~15u) <= max_px;
}

static unsigned area(afe_fmt_t f) { return (unsigned)afe_fmt_info(f)->w * afe_fmt_info(f)->h; }

afe_fmt_t afe_fit(const afe_dev_t *d, int in, afe_fmt_t seen, int want, const char *cls, int rate30,
                  unsigned max_px)
{
    if (!d || !d->caps || !d->caps->mixed_slots || in < 0 || in >= d->caps->inputs) return AFE_FMT_NONE;
    int kind = want ? want : seen != AFE_FMT_NONE ? afe_fmt_info(seen)->signal : afe_fmt_info(d->fmt[in])->signal;
    if (kind == AFE_SIG_NONE) return AFE_FMT_NONE;
    if (seen != AFE_FMT_NONE && afe_fmt_info(seen)->signal == kind) {
        if (fits(d, in, seen, max_px)) return seen;
        if (fits(d, in, afe_fmt_wide(seen), max_px)) return afe_fmt_wide(seen);
    }
    for (int reduced = 0; reduced < 2; ++reduced) {
        afe_fmt_t f = fmt_for(d->caps, cls, rate30, kind, NULL, reduced);
        if (f != AFE_FMT_NONE && afe_fmt_info(f)->signal == kind) {
            if (fits(d, in, f, max_px)) return f;
            if (fits(d, in, afe_fmt_wide(f), max_px)) return afe_fmt_wide(f);
        }
    }
    /* the kind's others at the plan's rate, largest picture first */
    afe_fmt_t best = AFE_FMT_NONE;
    for (int g = 1; g < AFE_FMT_COUNT; ++g) {
        const afe_fmt_info_t *i = afe_fmt_info((afe_fmt_t)g);
        int r30;
        if (i->signal != kind || i->full != (afe_fmt_t)g || i->ovs > 1 || fps_family(i, &r30) < 0 ||
            r30 != !!rate30 || (best != AFE_FMT_NONE && area((afe_fmt_t)g) <= area(best)))
            continue;
        if (fits(d, in, (afe_fmt_t)g, max_px)) best = (afe_fmt_t)g;
        else if (fits(d, in, afe_fmt_wide((afe_fmt_t)g), max_px)) best = afe_fmt_wide((afe_fmt_t)g);
    }
    return best;
}

/* The pixels input `in` makes of format f on its port, 0 where it does
 * not fit (fits). */
static unsigned fit_px(const afe_dev_t *d, int in, afe_fmt_t f, unsigned max_px)
{
    if (!fits(d, in, f, max_px)) return 0;
    afe_dev_t t = *d;
    t.fmt[in] = f;
    unsigned w, h;
    return afe_input_size(&t, in, &w, &h) ? 0 : w * h;
}

afe_fmt_t afe_fit_rate(const afe_dev_t *d, int in, afe_fmt_t seen, afe_fmt_t f, unsigned max_px, int *nrt)
{
    int r = 0;
    afe_fmt_t tw = afe_fmt_rate_twin(seen, &r);
    if (!d || !d->caps || !d->caps->mixed_slots || in < 0 || in >= d->caps->inputs || tw == AFE_FMT_NONE)
        return AFE_FMT_NONE;
    unsigned have = f == seen ? fit_px(d, in, seen, max_px) : 0, other = fit_px(d, in, tw, max_px);
    if (other <= have) return AFE_FMT_NONE;
    if (nrt) *nrt = r;
    return tw;
}

int afe_plan_apply(afe_dev_t *devs, int n, const afe_plan_t *p, int *failed)
{
    for (int c = 0; c < n; ++c) {
        afe_fmt_t fmts[AFE_MAX_INPUTS];
        for (int i = 0; i < AFE_MAX_INPUTS; ++i) fmts[i] = p->in;
        /* The plan's ports replace the ones set before (a smaller plan's
         * chip keeps none of the last one's). */
        devs[c].ports_set = 0;
        int rc = afe_set_inputs(&devs[c], fmts);
        for (int k = 0; !rc && k < p->nport; ++k) {
            if (p->port[k].chip != c) continue;
            int q = p->port[k].group;
            afe_port_cfg_t cfg = { .mux = (uint8_t)p->mux, .half = (uint8_t)p->half,
                                   .delay = (int8_t)(p->delay_set ? p->delay : -1),
                                   .dual_edge = (uint8_t)p->dual_edge, .slot_khz = p->slot_khz,
                                   .split_edges = (uint8_t)p->split_edges };
            for (int s = 0; s < 4; ++s) cfg.in[s] = (int8_t)(q * p->mux + s % p->mux);
            rc = afe_set_port(&devs[c], p->port[k].port, &cfg);
        }
        /* The ports the plan leaves unused off, as the stock firmware does. */
        if (!rc && devs[c].drv->ports_only) rc = devs[c].drv->ports_only(&devs[c]);
        if (rc) {
            if (failed) *failed = c;
            return rc;
        }
    }
    return 0;
}

int afe_plan_vote(const afe_fmt_t *seen, int n, const char *name, int *rate30, int *signal)
{
    int votes[2][5] = { { 0 } }, matched = 0;
    /* The class's inputs: a 1080P camera counts for 1080N, whose
     * half-width picture is made of it. */
    const afe_fmt_info_t *want = NULL;
    for (int f = 1; name && f < AFE_FMT_COUNT && !want; ++f)
        if (of_class((afe_fmt_t)f, name)) want = afe_fmt_info(afe_fmt_info((afe_fmt_t)f)->full);
    for (int i = 0; want && i < n; ++i) {
        if (seen[i] == AFE_FMT_NONE) continue;
        const afe_fmt_info_t *info = afe_fmt_info(seen[i]);
        int r30;
        if (strcmp(info->name, want->name) || fps_family(info, &r30) < 0 || info->signal > 4) continue;
        ++votes[r30][info->signal];
        ++matched;
    }
    if (!matched) return 0;
    int best_r = 0, best_s = 0, best = -1;
    for (int r = 0; r < 2; ++r)
        for (int s = 0; s < 5; ++s)
            if (votes[r][s] > best) {
                best = votes[r][s];
                best_r = r;
                best_s = s;
            }
    *rate30 = best_r;
    *signal = best_s;
    return matched;
}

int afe_plan_seen(afe_dev_t *devs, int n, int inputs, afe_fmt_t *seen)
{
    int ns = 0;
    for (int c = 0; c < n && ns < inputs; ++c)
        for (int i = 0; i < devs[c].caps->inputs && ns < inputs; ++i) {
            afe_status_t st;
            seen[ns++] = afe_detect(&devs[c], i, &st) == 0 && !st.novideo ? st.fmt : AFE_FMT_NONE;
        }
    return ns;
}
