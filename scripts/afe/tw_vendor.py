#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""tw_vendor.py — register facts from the Techwell (Intersil, now Renesas)
decoders' drivers in the SoC vendors' SDKs.

Reads the drivers' C source as text — it never compiles or runs it — and
evaluates the register writes of their set-up functions (straight-line
code, `for` loops, `if`/`else` on the video standard, table writes, calls
into the driver's own functions) for each standard and picture width. The
writes come out as afe_tw286x_seq.c tables of afe_seq_t (afe_nvp.h), with
the page (register 0x40 on the 8-channel chips) as the bank. Only facts
(pages, registers, values, their order, pauses) are taken; audio set-up
(audio functions are not followed; audio registers written from the video
functions are dropped, AUDIO below) is left out.

Sources, each cited again in the generated file:
- TW2864: HiSilicon's Hi3515 SDK, extdrv/tw2864 (github.com/bluhbluh/
  Hi3515-SDK 60532d3): tw2864_device_video_init();
- TW2865, TW2868, TW2960: HiSilicon's Hi3520DV200 MPP, extdrv/tw2865,
  tw2868, tw2960 (github.com/OpenIPC/openhisilicon kernel/tw2865,
  kernel/tw2868, kernel/tw2960, hi3520dv200, f8b6d46): the module load,
  tw2865_comm_init() then tw2865_video_init(norm);
- TW2964, TW2968: Grain Media's GM8136 SDK (github.com/wafgo/gm8136_sdk
  34d0399), module_2015-01-09/front_end/decoder/intersil/tw2964_lib.c,
  tw2968_lib.c: tw29xx_{ntsc,pal}_{720h,960h}_4ch().

usage: tw_vendor.py HI3515_TW2864 HI3520DV200_KERNEL GM8136_INTERSIL > src/platform/afe/afe_tw286x_seq.c
         HI3515_TW2864       .../Hi3515-SDK/extdrv/tw2864
         HI3520DV200_KERNEL  .../openhisilicon/kernel (tw2865/ tw2868/ tw2960/)
         GM8136_INTERSIL     .../module_2015-01-09/front_end/decoder/intersil
       tw_vendor.py ... dump NAME      # one table, raw
"""
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from nvp_vendor import ev, split_args, strip  # noqa: E402

PAGE_REG = 0x40
# Audio: record/playback/mixing, the audio clock (ACKI/ACKN), audio
# detection and the audio ADC (every datasheet's map: 0x70-0x7F, 0x89,
# 0xB3-0xC1, 0xCF-0xE3, 0xF0-0xF8).
AUDIO = set(range(0x70, 0x80)) | {0x89} | set(range(0xB3, 0xC2)) | set(range(0xCF, 0xE4)) | \
    set(range(0xF0, 0xF9))


class Src:
    def __init__(self, paths):
        self.text = ''
        for p in paths:
            raw = open(p, 'rb').read().decode('gbk', 'replace').replace('\r', '')
            self.text += strip(raw) + '\n'
        self.consts = {}
        for m in re.finditer(r'#define\s+(\w+)\s+(0x[0-9a-fA-F]+|\d+)\b', self.text):
            self.consts[m.group(1)] = int(m.group(2), 0)
        for m in re.finditer(r'typedef\s+enum\s*\w*\s*\{(.*?)\}', self.text, re.S):
            n = 0
            for item in m.group(1).split(','):
                item = item.strip()
                if not item:
                    continue
                name, _, val = item.partition('=')
                if val.strip():
                    n = int(val.strip(), 0)
                self.consts[name.strip()] = n
                n += 1
        self.tables = {}
        for m in re.finditer(r'unsigned\s+char\s+(\w+)\s*(\[[^\]]*\])+\s*=\s*\{(.*?)\};', self.text, re.S):
            vals = [int(v, 0) for v in re.findall(r'0x[0-9a-fA-F]+|\b\d+\b', m.group(3))]
            self.tables[m.group(1)] = vals

    def func(self, name):
        m = re.search(r'\n\s*(?:static\s+)?(?:void|int|unsigned\s+\w+|\w+)\s+' + name +
                      r'\s*\(([^)]*)\)\s*\{', self.text)
        if not m:
            raise KeyError(name)
        params = []
        for p in m.group(1).split(','):
            p = p.strip()
            if p and p != 'void':
                params.append(re.findall(r'\w+', p)[-1])
        i, depth = m.end(), 1
        while depth:
            depth += self.text[i] == '{'
            depth -= self.text[i] == '}'
            i += 1
        return params, self.text[m.end():i - 1]


def parse(body):
    """Statements of a C body: ('st', text), ('for', var, lo, hi, body),
    ('if', [(cond, body), ...], else_body)."""
    out, i, n = [], 0, len(body)

    def skip_ws(j):
        while j < n and body[j].isspace():
            j += 1
        return j

    def paren(j):
        assert body[j] == '(', body[j:j + 40]
        depth, k = 0, j
        while True:
            depth += body[k] == '('
            depth -= body[k] == ')'
            k += 1
            if depth == 0:
                return body[j + 1:k - 1], k

    def block(j):
        j = skip_ws(j)
        if body[j] == '{':
            depth, k = 0, j
            while True:
                depth += body[k] == '{'
                depth -= body[k] == '}'
                k += 1
                if depth == 0:
                    return body[j + 1:k - 1], k
        k = body.index(';', j)
        return body[j:k + 1], k + 1

    while True:
        i = skip_ws(i)
        if i >= n:
            return out
        if body[i] == '{':
            inner, i = block(i)
            out.extend(parse(inner))
            continue
        m = re.match(r'(for|if|while|switch)\b', body[i:])
        if m and m.group(1) == 'for':
            head, j = paren(skip_ws(i + 3))
            init, cond, _ = [s.strip() for s in head.split(';')]
            var, lo = [s.strip() for s in init.split('=')]
            mm = re.match(r'(\w+)\s*<\s*(.+)$', cond)
            assert mm and mm.group(1) == var, head
            inner, i = block(j)
            out.append(('for', var, lo, mm.group(2), parse(inner)))
            continue
        if m and m.group(1) == 'if':
            arms, els = [], None
            j = i
            while True:
                cond, j = paren(skip_ws(j + 2))
                inner, j = block(j)
                arms.append((cond, parse(inner)))
                k = skip_ws(j)
                if body.startswith('else', k):
                    k = skip_ws(k + 4)
                    if body.startswith('if', k) and not body[k + 2].isalnum():
                        j = k
                        continue
                    inner, j = block(k)
                    els = parse(inner)
                break
            out.append(('if', arms, els))
            i = j
            continue
        if m:
            raise ValueError('not understood: ' + body[i:i + 60])
        k = body.index(';', i)
        out.append(('st', body[i:k].strip()))
        i = k + 1


class Run:
    def __init__(self, src, write, table, paged):
        self.src, self.write, self.table, self.paged = src, write, table, paged
        self.ops, self.page = [], 0

    def w(self, reg, val):
        if self.paged and reg == PAGE_REG:
            self.page = val
            return
        if reg in AUDIO:
            return
        self.ops.append(('w', self.page, reg, val & 0xFF))

    def cond(self, c, env):
        try:
            return ev(c, env)
        except ValueError:
            return 0            # a read-back check (an I2C error test): not taken

    def call(self, name, args, env):
        params, body = self.src.func(name)
        sub = dict(self.src.consts)
        sub.update({p: a for p, a in zip(params, args)})
        self.run(parse(body), sub)

    def run(self, stmts, env):
        for s in stmts:
            if s[0] == 'for':
                for v in range(ev(s[2], env), ev(s[3], env)):
                    self.run(s[4], dict(env, **{s[1]: v}))
                continue
            if s[0] == 'if':
                for c, b in s[1]:
                    if self.cond(c, env):
                        self.run(b, env)
                        break
                else:
                    if s[2]:
                        self.run(s[2], env)
                continue
            st = re.sub(r'^(\w+\s*:(?!:)\s*)', '', s[1])     # a goto label
            st = re.sub(r'^ret\s*=\s*', '', st)
            if not st or re.match(r'(printk|return|goto|break)\b', st):
                continue
            st = re.sub(r'^(const\s+)?(unsigned\s+)?(char|int|u8)\s+', '', st)
            if re.match(r'[\w,\s]+$', st):
                continue        # a declaration
            if re.match(r'(\w+)\s*=\s*\w+_(byte_read|i2c_read)\s*\(', st):
                continue        # a read: its value only feeds an error check
            m = re.match(r'(\w+)\s*=([^=].*)$', st)
            if m:
                try:
                    env[m.group(1)] = ev(m.group(2), env)
                except ValueError:
                    env.pop(m.group(1), None)
                continue
            m = re.match(r'(\w+)\s*\((.*)\)$', st, re.S)
            if not m:
                raise ValueError('statement not understood: %r' % st)
            fn, a = m.group(1), split_args(m.group(2))
            if fn == self.write:
                self.w(ev(a[1], env), ev(a[2], env))
            elif fn == self.table:
                base, tbl = ev(a[1], env), self.src.tables[a[2]]
                for k in range(ev(a[3], env)):
                    self.w(base + k, tbl[k])
            elif fn in ('udelay', 'msleep', 'mdelay'):
                us = ev(a[0], env) * (1 if fn == 'udelay' else 1000)
                self.ops.append(('sleep', (us + 999) // 1000))
            else:
                try:
                    self.src.func(fn)
                except KeyError:
                    raise ValueError('call not understood: %r' % st)
                self.call(fn, [self.cond(x, env) for x in a], env)
        return self.ops


# ---- the chips -------------------------------------------------------------
def hisi(kdir, chip, norm, pal):
    d = os.path.join(kdir, chip, 'hi3520dv200')
    src = Src([os.path.join(d, chip + '.h'), os.path.join(d, chip + '_def.h'), os.path.join(d, chip + '.c')])
    pre = 'tw2865' if chip == 'tw2868' else chip      # tw2868.c keeps tw2865's names
    r = Run(src, pre + '_byte_write', pre + '_write_table', chip == 'tw2868')
    mode = src.consts[pre.upper() + ('_PAL' if pal else '_NTSC')]
    r.call(pre + '_comm_init', [0], {})
    r.call(pre + '_video_init', [0, mode], {})
    return r.ops


def hi3515_2864(d, pal):
    src = Src([os.path.join(d, 'tw2864.h'), os.path.join(d, 'tw2864_def.h'), os.path.join(d, 'tw2864.c')])
    r = Run(src, 'tw2864_byte_write', 'tw2864_write_table', False)
    r.call('tw2864_device_video_init', [0, src.consts['PAL' if pal else 'NTSC']], {})
    return r.ops


def gm(d, chip, pal, w960):
    src = Src([os.path.join(d, chip + '_lib.c')])
    r = Run(src, chip + '_i2c_write', chip + '_write_table', chip == 'tw2968')
    r.call('%s_%s_%s_4ch' % (chip, 'pal' if pal else 'ntsc', '960h' if w960 else '720h'), [0], {})
    return r.ops


def tables(a2864, kdir, gmdir):
    t = []
    for pal in (0, 1):
        std = 'pal' if pal else 'ntsc'
        t.append(('tw2864_seq_%s_d1' % std, 'TW2864, %s D1: Hi3515 SDK tw2864_device_video_init(%s)'
                  % (std.upper(), std.upper()), hi3515_2864(a2864, pal)))
        for chip, w in (('tw2865', 'd1'), ('tw2868', 'd1'), ('tw2960', '960h')):
            t.append(('%s_seq_%s_%s' % (chip, std, w), '%s, %s %s: Hi3520DV200 %s_comm_init(), %s_video_init(%s)'
                      % (chip.upper(), std.upper(), w.upper(), chip, chip, std.upper()),
                      hisi(kdir, chip, chip, pal)))
        for chip in ('tw2964', 'tw2968'):
            for w960 in (0, 1):
                w = '960h' if w960 else 'd1'
                fn = '%s_%s_%s_4ch' % (chip, std, '960h' if w960 else '720h')
                t.append(('%s_seq_%s_%s' % (chip, std, w), '%s, %s %s: GM8136 SDK %s()'
                          % (chip.upper(), std.upper(), w.upper(), fn), gm(gmdir, chip, pal, w960)))
    return t


HEAD = '''/* SPDX-License-Identifier: GPL-3.0-or-later */
/* afe_tw286x_seq.c — GENERATED by scripts/afe/tw_vendor.py; do not edit.
 *
 * Techwell (Intersil, now Renesas) decoder set-ups as facts (page,
 * register, value, order, pauses), one whole-chip table per standard and
 * picture width, from the SoC vendors' drivers:
 * - TW2864: HiSilicon's Hi3515 SDK extdrv/tw2864 (github.com/bluhbluh/
 *   Hi3515-SDK 60532d3), tw2864_device_video_init();
 * - TW2865, TW2868, TW2960: HiSilicon's Hi3520DV200 MPP extdrv
 *   (github.com/OpenIPC/openhisilicon kernel/tw2865, tw2868, tw2960,
 *   f8b6d46), the module load: *_comm_init(), *_video_init(norm);
 * - TW2964, TW2968: Grain Media's GM8136 SDK (github.com/wafgo/gm8136_sdk
 *   34d0399) front_end/decoder/intersil/tw29*_lib.c, the 4-channel modes.
 * Audio left out. The page register is 0x40 on the TW2868 and TW2968
 * (bank = page); the other chips have one page. */
#include "afe_nvp.h"
'''


def render(t):
    out = [HEAD]
    for name, what, ops in t:
        out.append('/* %s */' % what)
        out.append('const afe_seq_t %s[] = {' % name)
        for o in ops:
            if o[0] == 'sleep':
                out.append('    AFE_SEQ_SLEEP(%d),' % o[1])
            else:
                out.append('    { AFE_SEQ_W, 0x%02X, 0x%02X, 0xFF, 0x%02X },' % o[1:])
        out.append('};')
        out.append('const unsigned %s_len = sizeof %s / sizeof %s[0];' % (name, name, name))
        out.append('')
    return '\n'.join(out)


if __name__ == '__main__':
    if len(sys.argv) < 4:
        sys.exit(__doc__)
    t = tables(*sys.argv[1:4])
    if len(sys.argv) > 5 and sys.argv[4] == 'dump':
        for name, what, ops in t:
            if name == sys.argv[5]:
                print(what)
                for o in ops:
                    print(o)
        sys.exit(0)
    sys.stdout.write(render(t))
