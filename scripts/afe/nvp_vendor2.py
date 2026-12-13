#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""nvp_vendor2.py — register facts from Nextchip's newer decoder drivers.

The NVP6168/NVP6168C, NVP6188 and Jaguar1 (NVP6324) set-ups, read out of
their vendor drivers' C source as text with nvp_vendor.py's readers (it
never compiles or runs the code): the register writes of the set-up
functions per format and channel, as afe_nvp*_seq.c tables of nvp_chop_t
(afe_nvp.h). Only facts (banks, registers, values, their order, pauses)
are taken.

Sources, each cited again where it is read:
- NVP6168 / NVP6168C: Nextchip's NVP6158 driver as Rockchip ships it, its
  NVP6168 paths: rockchip-linux/kernel develop-5.10 (95a3ad8),
  drivers/media/i2c/nvp6158_drv (nvp6168_set_chnmode(), nvp6168_eq_table.h,
  __nvp6168_set_eq_ext_val(), the decoder init's NVP6168 branch);
- NVP6188: rockchip-linux/kernel develop-5.10 (95a3ad8),
  drivers/media/i2c/nvp6188.c (Rockchip's driver with Nextchip's values);
- Jaguar1 (NVP6324): rockchip-linux/kernel develop-5.10 (95a3ad8),
  drivers/media/i2c/jaguar1_drv (Nextchip's Jaguar1 driver).

usage: nvp_vendor2.py <rockchip kernel>/drivers/media/i2c c6168 > src/platform/afe/afe_nvp6168_seq.c
       nvp_vendor2.py <rockchip kernel>/drivers/media/i2c c6188 > src/platform/afe/afe_nvp6188_seq.c
       nvp_vendor2.py <rockchip kernel>/drivers/media/i2c cjaguar1 > src/platform/afe/afe_jaguar1_seq.c
"""
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from nvp_vendor import (EQ_FIELDS, Exec2, Sym, c_ops, chops_or_die, gen_table, sleeps,  # noqa: E402
                        split_args, strip, whole_chip)


class Exec3(Exec2):
    """Exec2 that also takes a register read OR'ed into a plain value
    (`v = 0xF0; v |= rd(0x70)`: the NVP6168's onvideo_set)."""

    def simple(self, st, env):
        m = re.match(r'(\w+)\s*(\||&)=\s*(.+)$', st.strip())
        if m and isinstance(env.get(m.group(1)), int) and self.reader + '(' in m.group(3).replace(' ', ''):
            v = self.val(m.group(3), env)
            if isinstance(v, Sym):
                env[m.group(1)] = v | env[m.group(1)] if m.group(2) == '|' else v & env[m.group(1)]
                return
        Exec2.simple(self, st, env)


def read(path):
    return open(path, 'rb').read().decode('gbk', 'replace').replace('\r', '')


def eq_table(path, anchor):
    """{format name: {field: value at distance 0}} from a Nextchip EQ table
    (the nvp6158 driver's struct initialiser layout)."""
    text = strip(read(path))
    body = text[text.index(anchor):]
    out = {}
    marks = list(re.finditer(r'\[\s*(\w+)\s*\]\s*=\s*\{', body))
    for i, m in enumerate(marks):
        end = marks[i + 1].start() if i + 1 < len(marks) else len(body)
        vals = {}
        for f in re.finditer(r'\.(\w+)\[0\]\s*=\s*(0x[0-9a-fA-F]+|\d+)', body[m.end():end]):
            assert f.group(1) not in vals, (m.group(1), f.group(1))
            vals[f.group(1)] = int(f.group(2), 0)
        out[m.group(1)] = vals
    return out


def flatten_structs(text):
    """The Nextchip drivers pass one channel's numbers in structs
    (`p->ch`, `p->devnum`, `p->FmtDef`); the readers know integers only.
    The harnesses below call with `ch` and `fmt` in scope, one chip
    (devnum 0)."""
    text = re.sub(r'\b_SET_BIT\s*\(\s*(\w+)\s*,\s*([^;]*?)\)\s*;', r'\1 |= (1 << (\2));', text)
    text = re.sub(r'\b_CLE_BIT\s*\(\s*(\w+)\s*,\s*([^;]*?)\)\s*;', r'\1 &= ~(1 << (\2));', text)
    text = re.sub(r'(?<![(\w])(?:const\s+)?(?:unsigned\s+)?(?:char|int)\s+(\w+)\s*=\s*([^;,{]+);',
                  r'\1 = \2;', text)
    text = re.sub(r'\b\w+->devnum\b', '0', text)
    text = re.sub(r'\b\w+->(?:Ch|ch)\b', 'ch', text)
    text = re.sub(r'\b\w+->(?:FmtDef|fmt_def)\b', 'fmt', text)
    return text


def fold_written(ops):
    """A read-modify-write of a register the same sequence wrote whole
    before is that write's value changed: a plain write."""
    last, out = {}, []
    for op in ops:
        if op[0] == 'w':
            last[(op[1], op[2])] = op[3]
        elif op[0] == 'rmw' and (op[1], op[2]) in last:
            v = (last[(op[1], op[2])] & ~op[3] | op[4]) & 0xFF
            last[(op[1], op[2])] = v
            op = ('w', op[1], op[2], v)
        out.append(op)
    return out


def ops_rmw_fold(ops, known):
    """A read-modify-write whose constant bits the chip already holds
    (`known`: {(bank, reg): value} written before and not changed since)
    keeps only the per-channel bit. The NVP6168's onvideo_set ORs 0xF0
    into bank 0x13 0x70, which its auto-detect set-up wrote whole."""
    out = []
    for op in ops:
        if op[0] == 'rmw' and (op[1], op[2]) in known:
            k = known[(op[1], op[2])]
            st = op[4] & ~k & 0xFF
            clr = op[3] & k & 0xFF
            assert (op[4] & k) == (op[4] & 0xF0), op
            op = ('rmw', op[1], op[2], clr, st)
        out.append(op)
    return out


# ---- NVP6168 / NVP6168C ------------------------------------------------------
# rockchip-linux/kernel develop-5.10 (95a3ad8), drivers/media/i2c/nvp6158_drv.
# The driver is the NVP6158's with NVP6168 branches (chip_id 0xC0 NVP6168C,
# 0xC1 NVP6168, nvp6158_common.h:36-37):
#  - decoder init (nvp6158_drv.c:179-319): nvp6158_common_init() (the
#    system init: EACH_REG_SET, the PLL reset, the ports' enables), then for
#    the NVP6168 its own block (channel resets, clock auto, per channel
#    analog values, bank 0x13 detection values, the EQ stage read, bank 9
#    scalers, audio defaults), then per channel
#    nvp6168_video_input_auto_detect_set() and
#    nvp6168_set_chnmode(ch, UNKNOWN): hide_ch, nvp6168_video_input_no_video_set,
#    set_chn_ycmerge(ch, 0);
#  - a format (nvp6158_video.c:1055-1103, nvp6168_set_chnmode):
#    nvp6158_set_chn_commonvalue() (0x54 FLD_INV, 5+ch 0x69/0xB8, YC merge
#    for the formats over 3M real time, nvp6168_video_input_onvideo_set), the
#    coax set-up (left out), nvp6168_set_equalizer() at distance 0 (the
#    6168 EQ table through the shared __nvp6158_eq_*_set_value field order,
#    then __nvp6168_set_eq_ext_val, bank 0x11 cleared, 9:0x44, 5+ch
#    0x6E/0x6F, 0xB8), then the bank 9 restart and show_ch (done in C).
# The formats are the ones the 6168 EQ table has values for (an entry with
# eq_bypass 0 or eq_band_sel 0xFF is "not found" there and set nothing).

C6168_DRV = 'nvp6158_drv'
# vigil format -> the driver's format.
OURS_6168 = [
    ('cvbs_ntsc_960h', 'AHD20_SD_H960_NT'), ('cvbs_pal_960h', 'AHD20_SD_H960_PAL'),
    ('ahd_720p30', 'AHD20_720P_30P'), ('ahd_720p25', 'AHD20_720P_25P'),
    ('ahd_1080p30', 'AHD20_1080P_30P'), ('ahd_1080p25', 'AHD20_1080P_25P'),
    ('ahd_1080p60', 'AHD20_1080P_60P'), ('ahd_1080p50', 'AHD20_1080P_50P'),
    # AHD 1080P at half rate ("NRT", 74.25 MHz), what an AHD camera sends
    # after the A-CP RT/NRT command (nvp6158_coax_option_rt_nrt_mode_change_set):
    # whole in a 74.25 MHz slot of a 4-mux port
    ('ahd_1080p15', 'AHD20_1080P_15P_EX'), ('ahd_1080p12', 'AHD20_1080P_12_5P_EX'),
    ('ahd_960p30', 'AHD20_960P_30P'), ('ahd_960p25', 'AHD20_960P_25P'),
    ('ahd_3m18', 'AHD30_3M_18P'), ('ahd_3m25', 'AHD30_3M_25P'), ('ahd_3m30', 'AHD30_3M_30P'),
    ('ahd_4m15', 'AHD30_4M_15P'), ('ahd_4m25', 'AHD30_4M_25P'), ('ahd_4m30', 'AHD30_4M_30P'),
    ('ahd_5m12', 'AHD30_5M_12_5P'), ('ahd_5m20', 'AHD30_5M_20P'),
    ('ahd_8m7', 'AHD30_8M_7_5P'), ('ahd_8m12', 'AHD30_8M_12_5P'), ('ahd_8m15', 'AHD30_8M_15P'),
    ('tvi_720p30', 'TVI_HD_30P'), ('tvi_720p25', 'TVI_HD_25P'),
    ('tvi_1080p30', 'TVI_FHD_30P'), ('tvi_1080p25', 'TVI_FHD_25P'),
    ('cvi_720p30', 'CVI_HD_30P'), ('cvi_720p25', 'CVI_HD_25P'),
    ('cvi_1080p30', 'CVI_FHD_30P'), ('cvi_1080p25', 'CVI_FHD_25P'),
    # CVBS sampled four times over (3840 bytes a line), the set-up the
    # driver's watchdog gives a CVBS camera on a port of mixed slots
    # (4MUX_MIX, 2MUX_MIX: AHD20_SD_H960_2EX_Btype with H_half), so that
    # it fills a 74.25 MHz slot as a halved 1080P or a whole 720P does
    ('cvbs_ntsc_960h_4x', 'AHD20_SD_H960_2EX_Btype_NT'), ('cvbs_pal_960h_4x', 'AHD20_SD_H960_2EX_Btype_PAL'),
]


def c6168_texts(i2cdir):
    d = os.path.join(i2cdir, C6168_DRV)
    return [flatten_structs(read(os.path.join(d, f))) for f in
            ('nvp6158_common.h', 'nvp6158_video.c', 'nvp6158_video_auto_detect.c', 'nvp6158_video_eq.c',
             'nvp6158_drv.c')]


def c6168_exec(texts, chip_id):
    x = Exec3(texts, 'gpio_i2c_write', 'gpio_i2c_read',
              ignore=('nvp6158_coax_tx_init', 'nvp6158_coax_tx_16bit_init', 'nvp6158_coax_rx_init',
                      'nvp6168_video_input_manual_mode_set'))
    x.arrays['nvp6158_chip_id'] = [chip_id] * 4
    x.arrays['nvp6158_iic_addr'] = [0x60] * 4
    x.consts['nvp6158_cnt'] = 1
    return x


def c6168_body_after(texts, func, marker):
    """The statements of `func` from `marker` to its end, as text."""
    x = Exec2(texts, 'w', 'r')
    body = x.func(func)[1]
    return body[body.index(marker) + len(marker):]


def c6168_init(texts, chip_id):
    """Whole-chip, once: nvp6158_common_init(0), the decoder init's NVP6168
    block (nvp6158_drv.c:194-286), nvp6168_video_input_auto_detect_set()
    (the same writes for every channel; auto_detect.c:397-440)."""
    x = c6168_exec(texts, chip_id)
    body = x.func('nvp6158_video_decoder_init')[1]
    i = body.index('nvp6158_additional_for3MoverDef(chip);')
    i = body.index('else', i)
    j, depth = body.index('{', i), 0
    for k in range(j, len(body)):
        depth += {'{': 1, '}': -1}.get(body[k], 0)
        if depth == 0:
            break
    x.add('void nvp6168_init_harness(unsigned char chip)\n' + body[j:k + 1] + '\n')
    x.call('nvp6158_common_init', (0,))
    x.call('nvp6168_init_harness', (0,))
    x.consts['ch'] = 0
    x.call('nvp6168_video_input_auto_detect_set', (0,))
    # nvp6158_system_init's 1:0xCA (0x66 on the 2-port part, 0xFF on the
    # 4-port one) is written over at once by nvp6158_common_init (0x00):
    # the only write in which the two IDs differ, dropped.
    ops = x.ops
    for i, op in enumerate(ops):
        if op[:3] == ('w', 1, 0xCA) and ops[i + 1][:3] == ('w', 1, 0xCA):
            return ops[:i] + ops[i + 1:]
    raise AssertionError('no 1:0xCA pair')


def c6168_novideo(texts, chip_id, ch):
    """nvp6168_set_chnmode(ch, UNKNOWN) (nvp6158_video.c:1092-1097) after
    hide_ch: nvp6168_video_input_no_video_set, set_chn_ycmerge(ch, 0)."""
    x = c6168_exec(texts, chip_id)
    x.consts['ch'] = ch
    # hide_ch (0:0x7A+ch/2, the channel's DATA_OUT_MODE nibble: 0xF the
    # background colour) is afe_nvp6168.c's: its step is ch/2.
    x.call('nvp6168_video_input_no_video_set', (0,))
    # set_chn_ycmerge(ch, 0) (nvp6158_video.c:931-949: 1:0xED bit ch, 5+ch
    # 0x69 bit 4) is afe_nvp6168.c's too: a fixed bit in the channel's bank.
    return x.ops


def c6168_fmt(texts, eq, chip_id, ch, name):
    """nvp6168_set_chnmode(ch, fmt) up to the bank 9 restart, coax left out."""
    x = c6168_exec(texts, chip_id)
    fmt = x.consts[name]
    x.consts['ch'] = ch
    x.consts['fmt'] = fmt
    # nvp6158_set_chn_commonvalue (nvp6158_video.c:958-997); its
    # __nvp6158_IsOver3MRTVideoFormat (auto_detect.c:1041-1068) as the
    # driver lists the formats.
    over3m = name in ('AHD30_3M_30P', 'AHD30_3M_25P', 'AHD30_4M_30P', 'AHD30_4M_25P', 'AHD30_5M_20P',
                      'AHD30_5_3M_20P', 'AHD30_6M_18P', 'AHD30_6M_20P', 'AHD30_8M_12_5P', 'AHD30_8M_15P',
                      'TVI_4M_30P', 'TVI_4M_25P', 'TVI_5M_20P', 'TVI_8M_12_5P', 'TVI_8M_15P',
                      'CVI_4M_25P', 'CVI_4M_30P', 'CVI_5M_20P', 'CVI_8M_15P', 'CVI_8M_12_5P')
    body = x.func('nvp6158_set_chn_commonvalue')[1]
    head = body[:body.index('decoder_info.ch')]
    x.add('void nvp6168_common_harness(unsigned char ch, unsigned char chnmode)\n{' +
          head.replace('decoder_dev_ch_info_s decoder_info;', '') + '\n}\n')
    x.call('nvp6168_common_harness', (ch, fmt))
    x.call('nvp6158_set_chn_ycmerge', (ch, 1 if over3m else 0))
    x.call('nvp6168_video_input_onvideo_set', (0,))
    # nvp6168_set_equalizer (nvp6158_video_eq.c:1893-1990) at distance 0:
    # the table's fields in __nvp6158_eq_{base,coeff,color,timing_a,clk,
    # timing_b}_set_value's order (EQ_FIELDS, shared with the NVP6158C).
    v = eq[name]
    assert v.get('eq_bypass', 0) != 0 and v.get('eq_band_sel') != 0xFF, name
    for field, bank, reg, step in EQ_FIELDS:
        if field == '#color_tail':
            x.ops += [('w', 0, 0x0C + ch, 0x00), ('w', 0, 0x3C + ch, 0x80)]
            continue
        if bank == 'C':
            x.ops.append(('w', 5 + ch, reg, v[field]))
        elif bank == 'P':
            x.ops.append(('w', 0x0A + ch // 2, reg + 0x80 * (ch % 2), v[field]))
        else:
            x.ops.append(('w', bank, reg + step * ch, v[field]))
    x.bank = None
    x.call('__nvp6168_set_eq_ext_val', (0,))
    # The rest of nvp6168_set_equalizer: the audio AOC branch is off
    # (nvp6158_audio_in_type_get() is not NC_AD_AOC by default), so bank
    # 0x11 cleared, its CVI 5M20 / 1080P EX special values (none here),
    # 9:0x44 bit ch cleared, 5+ch 0x6E/0x6F (TVI 4M15's VBLK, 0 otherwise),
    # 5+ch 0xB8 0x39.
    tail = c6168_body_after(texts, 'nvp6168_set_equalizer', 'nvp6158_audio_set_aoc_format(&pDecoder_info);\n\t}')
    x.add('void nvp6168_eq_tail(unsigned char ch, unsigned char fmt)\n{\n\tunsigned char val_9x44, ii;\n'
          + tail.replace('pvin_eq_set->FmtDef', 'fmt').replace('return 0;', '') + '\n}\n')
    x.call('nvp6168_eq_tail', (ch, fmt))
    return x.ops


def c6168_known(init):
    """Registers the whole-chip init leaves whole (not written per channel
    afterwards except through read-modify-writes)."""
    known, bank = {}, None
    for op in init:
        if op[0] == 'w':
            known[(op[1], op[2])] = op[3]
    return {k: known[k] for k in ((0x13, 0x70),) if k in known}


HEADER_6168 = """/* SPDX-License-Identifier: GPL-3.0-or-later */
/* afe_nvp6168_seq.c — GENERATED by scripts/afe/nvp_vendor2.py; do not edit.
 *
 * NVP6168 / NVP6168C set-ups as facts (bank, register, value, order,
 * pauses), from Nextchip's NVP6158 driver as Rockchip ships it, its NVP6168
 * paths: rockchip-linux/kernel develop-5.10 (95a3ad8),
 * drivers/media/i2c/nvp6158_drv. The decoder init is whole-chip; the
 * no-video mode and each format's nvp6168_set_chnmode() (up to the bank 9
 * restart; the coax set-up left out) are in nvp_chop_t's channel-relative
 * form (afe_nvp.h), written for channel 0. The two IDs (0xC0 NVP6168C, 0xC1
 * NVP6168) take the same writes: the driver branches on the 2- or 4-port
 * part only in its port code. The coax transmitter's values per format,
 * for the RT/NRT command, are at the end. */
#include "afe_nvp.h"
"""


def gen_6168(i2cdir):
    texts = c6168_texts(i2cdir)
    eq = eq_table(os.path.join(i2cdir, C6168_DRV, 'nvp6168_eq_table.h'), 'nvp6168_equalizer_value_fmtdef')
    out = [HEADER_6168]
    for cid in (0xC0, 0xC1):
        assert c6168_init(texts, cid) == c6168_init(texts, 0xC0)
        for ours, name in OURS_6168:
            assert [c6168_fmt(texts, eq, cid, c, name) for c in range(4)] == \
                [c6168_fmt(texts, eq, 0xC0, c, name) for c in range(4)], name
    init = c6168_init(texts, 0xC0)
    known = c6168_known(init)
    gen_table(out, 'nvp6168_seq_init',
              'Whole chip, once: nvp6158_common_init(), the decoder init\'s NVP6168 block,\n'
              ' * nvp6168_video_input_auto_detect_set().', whole_chip(sleeps(init)))
    gen_table(out, 'nvp6168_seq_novideo',
              'nvp6168_set_chnmode(ch, UNKNOWN) after hide_ch: no_video_set, ycmerge off.',
              c_ops(chops_or_die([c6168_novideo(texts, 0xC0, c) for c in range(4)], 'novideo')))
    for ours, name in OURS_6168:
        per = [fold_written(ops_rmw_fold(c6168_fmt(texts, eq, 0xC0, c, name), known)) for c in range(4)]
        gen_table(out, 'nvp6168_seq_' + ours, '%s: nvp6168_set_chnmode() up to the bank 9 restart.' % name,
                  c_ops(chops_or_die(per, name)))
    out.extend(gen_6168_coax(i2cdir))
    return '\n'.join(out).rstrip() + '\n'


# The A-CP coax transmitter's set-up per format (nvp6158_coax_tx_init,
# nvp6158_coax_protocol.c:160-205, which nvp6168_set_chnmode runs before a
# camera command): the values of the driver's coax table at distance 0
# (nvp6158_coax_table.h, nvp6158_coax_init_lists), for the AHD formats a
# camera switches between with the RT/NRT command (afe_fmt_rate_twin).
COAX_6168 = ['ahd_1080p25', 'ahd_1080p30', 'ahd_1080p12', 'ahd_1080p15',
             'ahd_3m18', 'ahd_3m25', 'ahd_3m30', 'ahd_4m15', 'ahd_4m25', 'ahd_4m30',
             'ahd_5m12', 'ahd_5m20']
# (field, bank 3/4 register) in nvp6158_coax_tx_init's order
COAX_TX = [('tx_baud', 0x00), ('tx_pel_baud', 0x02), ('tx_line_pos0', 0x03), ('tx_line_pos1', 0x04),
           ('tx_line_count', 0x05), ('tx_pel_line_pos0', 0x07), ('tx_pel_line_pos1', 0x08),
           ('tx_line_count_max', 0x0A), ('tx_mode', 0x0B), ('tx_sync_pos0', 0x0D), ('tx_sync_pos1', 0x0E),
           ('tx_even', 0x2F), ('tx_zero_length', 0x0C)]


def coax_table(path, anchor):
    """{format name: {field: value at distance 0}} from the coax table."""
    text = strip(read(path))
    body = text[text.index(anchor):]
    body = body[:body.index('};')]
    out = {}
    marks = list(re.finditer(r'\[\s*(\w+)\s*\]\s*=\s*\{', body))
    for i, m in enumerate(marks):
        blk = body[m.end():marks[i + 1].start() if i + 1 < len(marks) else len(body)]
        f = {}
        for fm in re.finditer(r'\.(\w+)\s*=\s*(\{[^}]*\}|[^,\n]+)', blk):
            v = fm.group(2).strip()
            if v.startswith('{'):
                v = v.strip('{} ').split(',')[0]
            if re.match(r'^(0[xX][0-9a-fA-F]+|\d+)$', v.strip()):
                f[fm.group(1)] = int(v.strip(), 0)
        out[m.group(1)] = f
    return out


def gen_6168_coax(i2cdir):
    tab = coax_table(os.path.join(i2cdir, C6168_DRV, 'nvp6158_coax_table.h'), 'nvp6158_coax_init_lists')
    names = dict(OURS_6168)
    out = ['/* The A-CP transmitter\'s set-up per format: nvp6158_coax_tx_init()\'s',
           ' * writes (bank 3 for channels 0, 1, 4 for 2, 3; +0x80 the odd channel)',
           ' * with nvp6158_coax_init_lists at distance 0; rx_src and rx_slice_lev',
           ' * go to bank 5+ch 0x7C and 0x7D. */',
           'const uint8_t nvp6168_coax_tx_regs[NVP_COAX_TX] = { %s };'
           % ', '.join('0x%02X' % r for _, r in COAX_TX),
           'const nvp_coax_tx_t nvp6168_coax_tx[] = {']
    for ours in COAX_6168:
        f = tab[names[ours]]
        vals = ', '.join('0x%02X' % f[k] for k, _ in COAX_TX)
        out.append('    { AFE_FMT_%s, 0x%02X, 0x%02X, { %s } },   /* %s */'
                   % (ours.upper(), f['rx_src'], f['rx_slice_lev'], vals, names[ours]))
    out.append('};')
    out.append('const unsigned nvp6168_coax_tx_len = sizeof nvp6168_coax_tx / sizeof nvp6168_coax_tx[0];')
    out.append('')
    return out


# ---- NVP6188 -------------------------------------------------------------------
# rockchip-linux/kernel develop-5.10 (95a3ad8), drivers/media/i2c/nvp6188.c:
# Rockchip's V4L2 driver for it, MIPI CSI-2 on the chip's port 0 (its
# _MIPI_PORT0_: the arbiter in bank 0x20, the MIPI transmitter in 0x23),
# with Nextchip's register values:
#  - power-on (nvp6188_video_init, :2129-2156): the common table of its
#    modes (common_setting_1458M_regs, every supported_modes[] entry's),
#    nvp6188_init_default_fmt(UNKNOWN) (every channel through
#    nvp6188_manual_mode's default: nv6188_set_chn_1080p(ch, 0), 13:0x70
#    bit ch off, 5+ch 0x58 0x77 and 0xB8 0xB8), nvp6188_auto_det_set;
#  - a format (nvp6188_manual_mode, :1844-1905): 13:0x70/0x71 bit ch on,
#    then nv6188_set_chn_960h / _720p / _1080p / _960p (ntpal 1: 25, 0: 30).
# The arbiter's per-channel scale (bank 0x20 0x01, two bits per channel)
# and line size (0x12+2ch, 0x13+2ch) step by 2 per channel, which
# nvp_chop_t has not: they are a separate per-format triple.

C6188_FMTS = [
    ('cvbs_ntsc_960h', 'nv6188_set_chn_960h', 0), ('cvbs_pal_960h', 'nv6188_set_chn_960h', 1),
    ('ahd_720p30', 'nv6188_set_chn_720p', 0), ('ahd_720p25', 'nv6188_set_chn_720p', 1),
    ('ahd_1080p30', 'nv6188_set_chn_1080p', 0), ('ahd_1080p25', 'nv6188_set_chn_1080p', 1),
    ('ahd_960p30', 'nv6188_set_chn_960p', 0), ('ahd_960p25', 'nv6188_set_chn_960p', 1),
]
C6188_BANKS = {'_MAR_BANK_': 0x20, '_MTX_BANK_': 0x23}


class Exec6188(Exec3):
    """nvp6188.c's reads put the value through a pointer:
    nvp6188_read_reg(client, reg, &val)."""

    def simple(self, st, env):
        m = re.match(r'(\w+)\s*\((.*)\)$', st.strip(), re.S)
        if m and m.group(1) == 'usleep_range':
            self.ops.append(('sleep', self.val(split_args(m.group(2))[0], env) // 1000))
            return
        if m and m.group(1) == self.reader:
            a = [x for x in split_args(m.group(2)) if x]
            env[a[-1].strip().lstrip('&').strip()] = Sym(self.bank, self.val(a[1], env))
            return
        Exec3.simple(self, st, env)


def c6188_text(i2cdir):
    t = read(os.path.join(i2cdir, 'nvp6188.c'))
    t = re.sub(r'struct\s+\w+\s*\*\s*\w+\s*=[^;]*;', '', t)
    t = re.sub(r'\bnvp6188->[\w.\[\]]+\s*=[^;]*;', '', t)       # the driver's own state
    for k, v in C6188_BANKS.items():
        t = t.replace(k, '0x%02X' % v)
    return flatten_structs(t)


def c6188_exec(text):
    return Exec6188([text], 'nvp6188_write_reg', 'nvp6188_read_reg',
                    ignore=('dev_info', 'dev_err', 'dev_dbg'))


def c6188_regvals(text, name):
    """A `struct regval` table as writes (0xFF selects the bank)."""
    body = strip(text)
    i = body.index(name + '[] = {')
    j = body.index('};', i)
    ops, bank = [], None
    for m in re.finditer(r'\{\s*(0x[0-9a-fA-F]+)\s*,\s*(0x[0-9a-fA-F]+)\s*\}', body[i:j]):
        reg, val = int(m.group(1), 16), int(m.group(2), 16)
        if reg == 0xFF:
            bank = val
        else:
            ops.append(('w', bank, reg, val))
    return ops


def split_arb(ops, ch):
    """The arbiter's per-channel writes out of a channel's sequence:
    (scale, 0x12+2ch value, 0x13+2ch value), the rest."""
    arb, rest = [None, None, None], []
    for op in ops:
        if op[1] == 0x20 and op[2] == 0x01 and op[0] == 'rmw':
            sh = 2 * ch
            assert op[3] | op[4] == 3 << sh or (op[3] == 3 << sh), op
            arb[0] = op[4] >> sh
            continue
        if op[1] == 0x20 and op[2] in (0x12 + 2 * ch, 0x13 + 2 * ch) and op[0] == 'w':
            arb[1 + op[2] - 0x12 - 2 * ch] = op[3]
            continue
        rest.append(op)
    assert None not in arb, (ch, arb)
    return tuple(arb), rest


def gen_6188(i2cdir):
    text = c6188_text(i2cdir)
    out = ["""/* SPDX-License-Identifier: GPL-3.0-or-later */
/* afe_nvp6188_seq.c — GENERATED by scripts/afe/nvp_vendor2.py; do not edit.
 *
 * NVP6188 set-ups as facts (bank, register, value, order, pauses), from
 * Rockchip's driver for it with Nextchip's values: rockchip-linux/kernel
 * develop-5.10 (95a3ad8), drivers/media/i2c/nvp6188.c, its MIPI port 0
 * (arbiter bank 0x20, transmitter 0x23). The common table and the
 * auto-detect set-up are whole-chip; the no-video mode and each format's
 * nvp6188_manual_mode() are in nvp_chop_t's channel-relative form
 * (afe_nvp.h) for channel 0, with the arbiter's per-channel scale and line
 * size (bank 0x20 0x01 [2ch+1:2ch], 0x12+2ch, 0x13+2ch) apart. */
#include "afe_nvp.h"
"""]
    common = c6188_regvals(text, 'common_setting_1458M_regs')
    gen_table(out, 'nvp6188_seq_common', 'common_setting_1458M_regs (every mode\'s global_reg_list).',
              whole_chip(common))
    x = c6188_exec(text)
    x.call('nvp6188_auto_det_set', (0,))
    gen_table(out, 'nvp6188_seq_autodet', 'nvp6188_auto_det_set().', whole_chip(sleeps(x.ops)))

    def novideo(ch):
        x = c6188_exec(text)
        x.call('nvp6188_manual_mode', (0, ch, x.consts['NVP_RESO_UNKOWN']))
        return x.ops

    arbs = []
    per = []
    for ch in range(4):
        a, rest = split_arb(novideo(ch), ch)
        arbs.append(a)
        per.append(rest)
    assert all(a == arbs[0] for a in arbs)
    gen_table(out, 'nvp6188_seq_novideo', 'nvp6188_manual_mode(ch, NVP_RESO_UNKOWN): 1080P30 and detection on.',
              c_ops(chops_or_die(per, 'novideo')))
    out.append('const uint8_t nvp6188_arb_novideo[3] = { 0x%02X, 0x%02X, 0x%02X };\n' % arbs[0])
    for ours, fn, ntpal in C6188_FMTS:
        arbs, per = [], []
        for ch in range(4):
            x = c6188_exec(text)
            x.bank = 0x13
            x.ops += [('rmw', 0x13, 0x70, 0, 1 << ch), ('rmw', 0x13, 0x71, 0, 1 << ch)]
            x.call(fn, (0, ch, ntpal))
            a, rest = split_arb(x.ops, ch)
            arbs.append(a)
            per.append(rest)
        assert all(a == arbs[0] for a in arbs), ours
        gen_table(out, 'nvp6188_seq_' + ours, 'nvp6188_manual_mode(): 13:0x70/0x71 bit ch, %s(ch, %d).' % (fn, ntpal),
                  c_ops(chops_or_die(per, ours)))
        out.append('const uint8_t nvp6188_arb_%s[3] = { 0x%02X, 0x%02X, 0x%02X };\n' % ((ours,) + arbs[0]))
    return '\n'.join(out).rstrip() + '\n'


# ---- Jaguar1 (NVP6324) -----------------------------------------------------------
# rockchip-linux/kernel develop-5.10 (95a3ad8), drivers/media/i2c/jaguar1_drv:
# Nextchip's Jaguar1 driver (its V4L2 glue registers "nvp6324"), MIPI CSI-2
# output with the parallel (BT.656) block switched off:
#  - module load (jaguar1_drv.c video_decoder_init, :334-375): pad
#    control, clock delays, MIPI_V_REG_OFF, AGC off;
#  - jaguar1_start -> vd_set_all (:181-225): mipi_datatype_set(YUV422),
#    mipi_tx_init (the lane rate: jaguar1_mclk 0 756, 1 594, 2 378, 3 1242
#    Mbit/s), per channel vd_jaguar1_init_set (jaguar1_video.c:815-927: the
#    VI table's values through vd_vi_*_seq1-9, the VO table's 1080P30 entry,
#    EQ stage 0 for a single-ended input, coax left out) and
#    mipi_video_format_set (the arbiter scale and frame option per format,
#    decoder_mipi_fmtdef), arb_init (enables: 0x11 << ch per channel sent),
#    disable_parallel, vd_pattern_enable.
# vd_register_set() keeps its own idea of the selected bank (current_bank_
# get/set) and skips the bank write when it thinks the bank is selected; a
# direct gpio_i2c_write(0xFF, ...) between does not update it, so some of
# its writes land in another bank than their names say. The tables follow
# what the code sends; the generator lists those writes (--misses).

CJ_DRV = 'jaguar1_drv'
CJ_FMTS = [
    ('cvbs_ntsc_d1', 'AHD20_SD_SH720_NT'), ('cvbs_pal_d1', 'AHD20_SD_SH720_PAL'),
    ('ahd_720p30', 'AHD20_720P_30P'), ('ahd_720p25', 'AHD20_720P_25P'),
    ('ahd_720p60', 'AHD20_720P_60P'), ('ahd_720p50', 'AHD20_720P_50P'),
    ('ahd_1080p30', 'AHD20_1080P_30P'), ('ahd_1080p25', 'AHD20_1080P_25P'),
    ('ahd_960p30', 'AHD20_720P_960P_30P'), ('ahd_960p25', 'AHD20_720P_960P_25P'),
    ('tvi_720p30', 'TVI_HD_30P'), ('tvi_720p25', 'TVI_HD_25P'),
    ('tvi_1080p30', 'TVI_FHD_30P'), ('tvi_1080p25', 'TVI_FHD_25P'),
    ('cvi_720p30', 'CVI_HD_30P'), ('cvi_720p25', 'CVI_HD_25P'),
    ('cvi_1080p30', 'CVI_FHD_30P'), ('cvi_1080p25', 'CVI_FHD_25P'),
]
CJ_VO = ('vport_oclk_sel', 'mux_yc_merge', 'port_seq_ch01', 'port_seq_ch23', 'chid_vin', 'vport_out_sel')
CJ_EQ_PTRS = ('pbase', 'pcoeff', 'pcolor', 'ptiming_a', 'pclk', 'ptiming_b')


def designated(text, anchor):
    """`[ NAME ] = { .field = value, .arr = { a, b }, ... }` entries of a
    table: {NAME: {field: int or [ints]}} (strings skipped). Repeated
    names keep the first entry (the drivers' linear searches find it)."""
    body = strip(text)
    body = body[body.index(anchor):]
    out, order = {}, []
    marks = list(re.finditer(r'\[\s*(\w+)\s*\]\s*=\s*\{', body))
    for i, m in enumerate(marks):
        end = marks[i + 1].start() if i + 1 < len(marks) else body.index('};')
        f = {}
        for g in re.finditer(r'\.(\w+)\s*=\s*(\{[^}]*\}|"[^"]*"|0x[0-9a-fA-F]+|\d+|\w+)', body[m.end():end]):
            v = g.group(2)
            if v.startswith('"'):
                f[g.group(1)] = v.strip('"')
            elif v.startswith('{'):
                f[g.group(1)] = [int(x, 0) for x in re.findall(r'0x[0-9a-fA-F]+|\b\d+\b', v)]
            elif re.match(r'0x|\d', v):
                f[g.group(1)] = int(v, 0)
            else:
                f[g.group(1)] = v
        order.append((m.group(1), f))
        out.setdefault(m.group(1), f)
    return out, order


def expand_macros(text):
    """The REG_SET_* function-like macros of jaguar1_reg_set_def.h, by
    substitution (their bodies are one vd_register_set call)."""
    macros = {}
    for m in re.finditer(r'#define\s+(REG_SET_\w+)\s*\(\s*(\w+)\s*,\s*(\w+)\s*\)\s*(.+)$', text, re.M):
        macros[m.group(1)] = ((m.group(2), m.group(3)), m.group(4).strip())
    out, i = [], 0
    pat = re.compile(r'\b(REG_SET_\w+)\s*\(')
    while True:
        m = pat.search(text, i)
        if not m:
            out.append(text[i:])
            return ''.join(out)
        if m.group(1) not in macros or text[max(0, m.start() - 8):m.start()].strip().endswith('#define'):
            out.append(text[i:m.end()])
            i = m.end()
            continue
        depth, j = 0, m.end() - 1
        for j in range(m.end() - 1, len(text)):
            depth += {'(': 1, ')': -1}.get(text[j], 0)
            if depth == 0:
                break
        args = split_args(text[m.end():j])
        (pa, pb), body = macros[m.group(1)]
        body = re.sub(r'\b%s\b' % pa, '(%s)' % args[0].strip(), body)
        body = re.sub(r'\b%s\b' % pb, '(%s)' % args[1].strip(), body)
        out.append(text[i:m.start()] + body)
        i = j + 1


class ExecJ(Exec3):
    """The Jaguar1 driver: its tables' fields by pointer, vd_register_set
    with the driver's own bank cache."""

    def __init__(self, texts, vi, vo, eq):
        Exec3.__init__(self, texts, 'gpio_i2c_write', 'gpio_i2c_read',
                       ignore=('coax_tx_init', 'coax_tx_16bit_init', 'coax_rx_init', '__NC_VD_VI_Init_Val_Get',
                               '__NC_VD_VO_Init_Val_Get', 'reg_val_print_flag_get'))
        self.vi, self.vo, self.eq = vi, vo, eq
        self.cache = 0xFF
        self.misses = []

    def val(self, e, env):
        def field(m):
            ptr, name = m.group(1), m.group(2)
            if ptr == 'video_init':
                return str({'ch': env['ch'], 'format': env['fmt'], 'input': 0, 'interface': 0}[name])
            if ptr == 'pvin_eq_set':
                return str({'Ch': env['ch'], 'stage': 0, 'FmtDef': env['fmt'], 'Input': 0, 'Cable': 0}[name])
            if ptr == 'param':
                # a field the initialiser leaves out is 0 (C's static init)
                v = (self.vo if name in CJ_VO else self.vi).get(name, 0)
            elif ptr in CJ_EQ_PTRS:
                v = self.eq.get(name, [0])[0]
            else:
                raise ValueError('pointer %s->%s' % (ptr, name))
            if isinstance(v, list):
                v = v[0]
            return str(v)
        if '->' in e:
            e = re.sub(r'\b(\w+)\s*->\s*(\w+)(?:\s*\[\s*\w+\s*\])?', field, e)
        return Exec3.val(self, e, env)

    def simple(self, st, env):
        m = re.match(r'(\w+)\s*\((.*)\)$', st.strip(), re.S)
        if m and m.group(1) == 'vd_register_set':
            a = [self.val(x, env) for x in split_args(m.group(2)) if x.strip()]
            _, bank, addr, v, pos, size = a
            if self.cache != bank:
                self.bank = bank
                self.cache = bank
            if self.bank != bank:
                self.misses.append((bank, addr, self.bank))
            mask = ((1 << size) - 1) << pos & 0xFF
            if pos == 0 and size == 8:
                self.ops.append(('w', self.bank, addr, v & 0xFF))
            else:
                self.ops.append(('rmw', self.bank, addr, mask, (v << pos) & 0xFF))
            return
        if m and m.group(1) == 'current_bank_set':
            self.cache = self.val(m.group(2), env)
            return
        m = re.match(r'(\w+)\s*=\s*([^=].*)$', st.strip(), re.S)
        if m and ('->' in m.group(2) or isinstance(env.get(m.group(1)), Sym)) and \
                not re.match(r'\w+\s*\(', m.group(2).strip()):
            # a table field (Exec2 skips `a = p->b`), or a read changed
            env[m.group(1)] = self.val(m.group(2), env)
            return
        Exec3.simple(self, st, env)


def cj_texts(i2cdir):
    d = os.path.join(i2cdir, CJ_DRV)
    defs = read(os.path.join(d, 'jaguar1_reg_set_def.h'))
    out = []
    for f in ('jaguar1_common.h', 'jaguar1_video.c', 'jaguar1_video_eq.c', 'jaguar1_mipi.c', 'jaguar1_drv.c'):
        t = expand_macros(defs + '\n' + read(os.path.join(d, f)))
        t = re.sub(r'\b_SET_BIT\s*\(\s*(\w+)\s*,\s*([^;]*?)\)\s*;', r'\1 |= (1 << (\2));', t)
        if f.endswith('.c'):
            t = re.sub(r'^(\s*)(?:NC_\w+|video_\w+|_jaguar1_\w+)[ \t]*\*?[ \t]*\w+[ \t]*(?:=[^;\n]*)?;', r'\1', t,
                       flags=re.M)                                                     # struct locals
        t = re.sub(r'\b\w+\.\w+\s*=(?!=)[^;]*;', '', t)                                       # their members
        t = re.sub(r'(?<=[(,])\s*&\s*(\w+)', ' 0', t)
        t = re.sub(r'(?<![(\w])(?:const\s+)?(?:unsigned\s+)?(?:char|int)\s+(\w+)\s*=\s*([^;,{]+);', r'\1 = \2;', t)
        # video_input_eq_val_set (jaguar1_video_eq.c:200-247) copies the
        # first EQ entry for the format and input (NC_VD_EQ_FindFormatDef)
        # and writes it through the six __eq_*_set_value(): those, with
        # the entry's fields by pointer (ExecJ).
        t = re.sub(r'video_input_eq_val_set\s*\(\s*0\s*\)\s*;', 'jaguar1_eq_harness();', t)
        out.append(t)
    out.append('void jaguar1_eq_harness(void)\n{\n' + ''.join(
        '\t__eq_%s_set_value(0, 0);\n' % n for n in ('base', 'coeff', 'color', 'timing_a', 'clk', 'timing_b'))
        + '}\n')
    return out


def cj_tables(i2cdir):
    d = os.path.join(i2cdir, CJ_DRV)
    vt = read(os.path.join(d, 'jaguar1_video_table.h'))
    vi, _ = designated(vt, 'vd_vi_init_list[]')
    vo, _ = designated(vt, 'vd_vo_init_list[]')
    _, eqs = designated(read(os.path.join(d, 'jaguar1_cableA_video_eq_table.h')), 'equalizer_value_fmtdef_cableA[')
    mipi, _ = designated(read(os.path.join(d, 'jaguar1_mipi_table.h')), 'decoder_mipi_fmtdef[')
    return vi, vo, eqs, mipi


def cj_eq(eqs, name):
    for _, f in eqs:                        # NC_VD_EQ_FindFormatDef: the first match
        if f.get('video_fmt') == name and f.get('analog_input') == 'SINGLE_ENDED':
            return f
    raise KeyError(name)


def split_ch_bits(ops, ch):
    """A read-modify-write of bits ch and ch+4 together as two (CLR/SET and
    CLR4/SET4 in nvp_chop_t)."""
    out = []
    for op in ops:
        if op[0] == 'rmw' and (op[3] | op[4]) == (0x11 << ch) and op[3] in (0, 0x11 << ch):
            for b in (1 << ch, 0x10 << ch):
                out.append(('rmw', op[1], op[2], op[3] & b, op[4] & b))
            continue
        out.append(op)
    return out


def encode_m(per_ch, what):
    """nvp_chopm_t (afe_nvp.h): nvp_chop_t's channel-relative op with a
    mask, so that a field of a register (vd_register_set's pos/size) that
    is the same on every channel is one masked write."""
    n = len(per_ch[0])
    assert all(len(p) == n for p in per_ch), what
    lines = []
    for i in range(n):
        ops = [p[i] for p in per_ch]
        mask = 0xFF
        if ops[0][0] == 'rmw' and all(o[3:] == ops[0][3:] for o in ops):
            mask = ops[0][3] | ops[0][4]
            ops = [('w', o[1], o[2], o[4]) for o in ops]
        elif ops[0][0] == 'w' and [o[3] for o in ops] == [ops[0][3] + c for c in range(4)] and ops[0][3] != ops[1][3]:
            mask = 0x00                     # REG_SET_0x14_0_8_FLD_INV_CHID: val + ch
            ops = [('w', o[1], o[2], ops[0][3]) for o in ops]
        enc = chops_or_die([[o] for o in ops], what)
        for line in c_ops(enc):
            if line.strip().startswith('NVP_SLEEP'):
                lines.append(line.replace('NVP_SLEEP(', 'NVP_SLEEPM('))
                continue
            head, tail = line.rsplit(',', 2)[0], line.rsplit(',', 2)[1:]
            lines.append('%s, 0x%02X,%s,%s' % (head, mask, tail[0], tail[1]))
    return lines


def gen_jaguar1(i2cdir, misses=False):
    texts = cj_texts(i2cdir)
    vi, vo, eqs, mipi = cj_tables(i2cdir)
    out = ["""/* SPDX-License-Identifier: GPL-3.0-or-later */
/* afe_jaguar1_seq.c — GENERATED by scripts/afe/nvp_vendor2.py; do not edit.
 *
 * Jaguar1 (NVP6324) set-ups as facts (bank, register, value, order,
 * pauses), from Nextchip's Jaguar1 driver as Rockchip ships it:
 * rockchip-linux/kernel develop-5.10 (95a3ad8), drivers/media/i2c/
 * jaguar1_drv. Whole-chip: the module load, the MIPI data type and
 * transmitter (two lane rates), the arbiter's init (its enables apart),
 * the parallel block off, the no-video pattern. Per channel, in
 * nvp_chop_t's channel-relative form (afe_nvp.h) for channel 0:
 * vd_jaguar1_init_set() for each format (single-ended input, EQ stage 0,
 * coax left out); its MIPI arbiter scale and frame option apart. */
#include "afe_nvp.h"
"""]

    def ex(fmt=0, ch=0, eqname=None):
        x = ExecJ(texts, vi.get(fmt, {}) if isinstance(fmt, str) else {}, vo['AHD20_1080P_30P'],
                  cj_eq(eqs, eqname) if eqname else {})
        x.arrays['jaguar1_i2c_addr'] = [0x60] * 4
        x.consts['jaguar1_lane'] = 4
        x.consts['mipi_dtype'] = 0x1E        # mipi_datatype_set(VD_DATA_TYPE_YUV422)
        x.consts['arb_dtype'] = 0x00
        x.consts['en_param'] = 0
        x.consts['acp_mode_enable'] = 1
        x.consts['ch'] = ch
        return x

    x = ex()
    x.call('video_decoder_init')
    gen_table(out, 'jaguar1_seq_load', 'video_decoder_init(): pads, clock delays, MIPI_V_REG_OFF, AGC off.',
              whole_chip(x.ops))
    for mclk, mbps in ((0, 756), (3, 1242)):
        x = ex()
        x.consts['jaguar1_mclk'] = mclk
        x.call('mipi_tx_init', (0,))
        gen_table(out, 'jaguar1_seq_tx_%d' % mbps, 'mipi_tx_init(), jaguar1_mclk %d: %d Mbit/s a lane, 4 lanes.'
                  % (mclk, mbps), whole_chip(x.ops))
    x = ex()
    x.call('arb_init', (0,))
    ops = x.ops
    assert ops[-1] == ('w', 0x20, 0x00, 0), ops[-1]
    x2 = ex()
    x2.call('disable_parallel', (0,))
    x3 = ex()
    x3.call('vd_pattern_enable')
    gen_table(out, 'jaguar1_seq_arb', 'arb_init() but its enables (0x20:0x00, en_param), disable_parallel(),\n'
              ' * vd_pattern_enable().', whole_chip(ops[:-1] + x2.ops + x3.ops))
    allmiss = set()
    for ours, name in CJ_FMTS:
        per = []
        assert vi[name].get('name') and vo['AHD20_1080P_30P'].get('name'), name
        for ch in range(4):
            x = ex(name, ch, name)
            x.consts['fmt'] = x.consts[name]
            x.call('vd_jaguar1_init_set', (0,))
            allmiss |= set(x.misses)
            per.append(fold_written(split_ch_bits(x.ops, ch)))
        name_ = 'jaguar1_seq_' + ours
        out.append('/* vd_jaguar1_init_set(): %s. */' % name)
        out.append('const nvp_chopm_t %s[] = {' % name_)
        out.extend(encode_m(per, ours))
        out.append('};')
        out.append('const unsigned %s_len = sizeof %s / sizeof %s[0];' % (name_, name_, name_))
        out.append('')
        m = mipi[name]
        out.append('const uint8_t jaguar1_mipi_%s[2] = { 0x%02X, 0x%02X };   /* arb_scale, mipi_frame_opt */\n'
                   % (ours, m['arb_scale'], m['mipi_frame_opt']))
    if misses:
        for b, r, real in sorted(allmiss):
            sys.stderr.write('meant bank %02X reg %02X, sent to bank %02X\n' % (b, r, real))
    return '\n'.join(out).rstrip() + '\n'


if __name__ == '__main__':
    D = sys.argv[1]
    if sys.argv[2] == 'c6168':
        sys.stdout.write(gen_6168(D))
    elif sys.argv[2] == 'c6188':
        sys.stdout.write(gen_6188(D))
    elif sys.argv[2] == 'cjaguar1':
        sys.stdout.write(gen_jaguar1(D, '--misses' in sys.argv))
    else:
        raise SystemExit(__doc__)
