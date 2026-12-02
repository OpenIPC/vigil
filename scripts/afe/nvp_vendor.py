#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""nvp_vendor.py — register facts from the Nextchip decoders' vendor drivers.

Reads the drivers' C source as text — it never compiles or runs it — and
evaluates the register writes of their set-up functions (straight-line
code, and with Exec their loops, switches and whole-bank arrays) for each
format and channel. The writes come out as afe_nvp*_seq.c tables of
nvp_chop_t (afe_nvp.h), the per-channel ones in its channel-relative form.
Only facts (banks, registers, values, their order, pauses) are taken.

Sources, each cited again where it is read:
- NVP6134C: OpenIPC/openhisilicon kernel/nvp6134c (Nextchip's
  nvp6134_ex_170306, imported in commit 396a491), the driver that ran the
  Xiongmai Hi3520DV200 board's NVP6134 (vigil#29);
- NVP6158C: rockchip-linux/kernel develop-5.10 (95a3ad8),
  drivers/media/i2c/nvp6158_drv;
- NVP6114: HiSilicon's Hi3520DV200 MPP 1.0.5.0 SDK, mpp/extdrv/nvp6114;
- NVP1914/1918/1918C: Grain Media's GM8136 SDK (github.com/wafgo/
  gm8136_sdk 34d0399), front_end/decoder/nextchip.

usage: nvp_vendor.py <kernel/nvp6134c> c > src/platform/afe/afe_nvp6134_seq.c
       nvp_vendor.py <hi3520dv200 mpp>/mpp/extdrv/nvp6114 c6114 > src/platform/afe/afe_nvp6114_seq.c
       nvp_vendor.py <gm8136 sdk>/.../front_end/decoder/nextchip c19xx \
           > src/platform/afe/afe_nvp19xx_seq.c
       nvp_vendor.py <rockchip kernel>/drivers/media/i2c/nvp6158_drv c6158 \
           > src/platform/afe/afe_nvp6158_seq.c
       nvp_vendor.py <kernel/nvp6134c> dump MODE VFMT CH   # one channel, raw
       nvp_vendor.py <kernel/nvp6134c> board               # the board's state vs ours
"""
import os
import re
import sys

CONST = {'PAL': 1, 'NTSC': 0}


def strip(text):
    text = re.sub(r'/\*.*?\*/', ' ', text, flags=re.S)
    text = re.sub(r'//[^\n]*', '', text)
    out, stack = [], []
    for line in text.split('\n'):
        s = line.strip()
        m = re.match(r'#\s*(if|ifdef|ifndef|else|endif|elif)\b(.*)', s)
        if m:
            d, arg = m.group(1), m.group(2).strip()
            if d == 'if':
                stack.append(arg.split()[0] not in ('0',))
            elif d == 'ifdef':
                stack.append(False)          # none of their options are on
            elif d == 'ifndef':
                stack.append(True)
            elif d == 'else':
                stack[-1] = not stack[-1]
            elif d == 'endif':
                stack.pop()
            continue
        if all(stack):
            out.append(line)
    return '\n'.join(out)


class Src:
    def __init__(self, paths):
        self.text = ''
        for p in paths:
            raw = open(p, 'rb').read().decode('gbk', 'replace').replace('\r', '')
            self.text += strip(raw) + '\n'
        self.defs = {}
        for m in re.finditer(r'#define\s+(\w+)\s+(0x[0-9a-fA-F]+|\d+)\b', self.text):
            self.defs[m.group(1)] = int(m.group(2), 0)

    def body(self, name):
        m = re.search(r'\n\s*(?:static\s+)?(?:void|int|unsigned\s+\w+)\s+' + name + r'\s*\([^)]*\)\s*\{', self.text)
        if not m:
            raise KeyError(name)
        i, depth = m.end(), 1
        while depth:
            c = self.text[i]
            depth += c == '{'
            depth -= c == '}'
            i += 1
        return self.text[m.end():i - 1]


# ---- expressions: a Pratt parser over C integer expressions ----------------
TOK = re.compile(r'\s*(0x[0-9a-fA-F]+|\d+|[A-Za-z_]\w*|==|!=|<=|>=|<<|>>|&&|\|\||[-+*/%()?:<>&|^~!])')

BIN = {'||': 1, '&&': 2, '|': 3, '^': 4, '&': 5, '==': 6, '!=': 6, '<': 7, '>': 7, '<=': 7, '>=': 7,
       '<<': 8, '>>': 8, '+': 9, '-': 9, '*': 10, '/': 10, '%': 10}


def ev(expr, env):
    toks, pos = [], 0
    expr = expr.strip()
    while pos < len(expr):
        m = TOK.match(expr, pos)
        if not m:
            raise ValueError('bad expr ' + expr)
        toks.append(m.group(1))
        pos = m.end()
    toks.append(None)
    i = [0]

    def peek():
        return toks[i[0]]

    def nxt():
        t = toks[i[0]]
        i[0] += 1
        return t

    def atom():
        t = nxt()
        if t == '(':
            v = parse(0)
            assert nxt() == ')'
            return v
        if t == '-':
            return -atom()
        if t == '~':
            return ~atom()
        if t == '!':
            return int(not atom())
        if re.match(r'0x|\d', t):
            return int(t, 0)
        if t in env:
            return env[t]
        raise ValueError('unknown name %s in %s' % (t, expr))

    def parse(minp):
        left = atom()
        while True:
            t = peek()
            if t == '?' and minp == 0:
                nxt()
                a = parse(0)
                assert nxt() == ':'
                b = parse(0)
                left = a if left else b
                continue
            p = BIN.get(t)
            if p is None or p <= minp - 1 or p < minp:
                return left
            nxt()
            right = parse(p + 1)
            left = {'||': lambda a, b: int(bool(a or b)), '&&': lambda a, b: int(bool(a and b)),
                    '|': lambda a, b: a | b, '^': lambda a, b: a ^ b, '&': lambda a, b: a & b,
                    '==': lambda a, b: int(a == b), '!=': lambda a, b: int(a != b),
                    '<': lambda a, b: int(a < b), '>': lambda a, b: int(a > b),
                    '<=': lambda a, b: int(a <= b), '>=': lambda a, b: int(a >= b),
                    '<<': lambda a, b: a << b, '>>': lambda a, b: a >> b,
                    '+': lambda a, b: a + b, '-': lambda a, b: a - b, '*': lambda a, b: a * b,
                    '/': lambda a, b: a // b, '%': lambda a, b: a % b}[t](left, right)

    v = parse(0)
    assert peek() is None, expr
    return v


def split_args(s):
    out, depth, cur = [], 0, ''
    for c in s:
        if c == ',' and depth == 0:
            out.append(cur)
            cur = ''
            continue
        depth += c in '(['
        depth -= c in ')]'
        cur += c
    out.append(cur)
    return [a.strip() for a in out]


class Run:
    """Evaluate functions; `bank` is the bank the chip has selected."""

    def __init__(self, src, follow, writer='gpio_i2c_write', reader='gpio_i2c_read'):
        self.src, self.follow = src, follow
        self.writer, self.reader = writer, reader
        self.ops, self.bank = [], None

    def call(self, name, env, case=None):
        body = self.src.body(name)
        if case is not None:
            body = case_block(body, case)
        env = dict(env)
        pend = {}
        for st in statements(body):
            st = st.strip()
            if not st or st.startswith('printk') or st.startswith('return'):
                continue
            if re.match(r'(const\s+)?(unsigned\s+)?(char|int)\s+[\w,\s=]+$', st):
                continue
            m = re.match(r'(\w+)\s*=\s*' + self.reader + r'\s*\((.*)\)$', st)
            if m:
                a = split_args(m.group(2))
                pend[m.group(1)] = [self.bank, ev(a[-1], env), 0, 0]
                continue
            m = re.match(r'_?(CLE|SET)_BIT\s*\(\s*(\w+)\s*,(.*)\)$', st)
            if m:
                bit = 1 << ev(m.group(3), env)
                p = pend[m.group(2)]
                if m.group(1) == 'CLE':
                    p[2] |= bit
                    p[3] &= ~bit
                else:
                    p[3] |= bit
                continue
            m = re.match(r'(\w+)\s*&=\s*~\s*\(\s*1\s*<<\s*(.*)\)$', st)
            if m and m.group(1) in pend:
                bit = 1 << ev(m.group(2), env)
                pend[m.group(1)][2] |= bit
                continue
            m = re.match(self.writer + r'\s*\((.*)\)$', st)
            if m:
                a = split_args(m.group(1))
                reg = ev(a[1], env)
                if a[2] in pend:
                    p = pend.pop(a[2])
                    assert p[0] == self.bank and p[1] == reg, st
                    self.ops.append(('rmw', self.bank, reg, p[2], p[3]))
                    continue
                val = ev(a[2], env) & 0xFF
                if reg == 0xFF:
                    self.bank = val
                else:
                    self.ops.append(('w', self.bank, reg, val))
                continue
            m = re.match(r'msleep\s*\((.*)\)$', st)
            if m:
                self.ops.append(('sleep', ev(m.group(1), env)))
                continue
            m = re.match(r'(\w+)\s*\((.*)\)$', st)
            if m and m.group(1) in self.follow:
                args = split_args(m.group(2))
                params = self.follow[m.group(1)]
                sub = {k: ev(v, env) for k, v in zip(params, args)}
                self.call(m.group(1), dict(CONST, **sub))
                continue
            raise ValueError('statement not understood in %s: %r' % (name, st))


def statements(body):
    out, cur, depth = [], '', 0
    for c in body:
        if c == ';' and depth == 0:
            out.append(cur.strip())
            cur = ''
            continue
        if c in '{}':
            if cur.strip():
                raise ValueError('control flow: ' + cur.strip()[:80])
            continue
        depth += c == '('
        depth -= c == ')'
        cur += c
    if cur.strip():
        out.append(cur.strip())
    return out


def case_block(body, label):
    m = re.search(r'case\s+' + label + r'\s*:', body)
    if not m:
        return ''
    rest = body[m.end():]
    end = re.search(r'\bbreak\s*;', rest)
    rest = rest[:end.start()]
    return re.sub(r'case\s+\w+\s*:', '', rest)


# ---- NVP6134C -----------------------------------------------------------
FUNCS = {
    0x00: 'nvp6134_setchn_720h', 0x01: 'nvp6134_setchn_960h',
    0x10: 'nvp6134_setchn_ahd_720p', 0x18: 'nvp6134_setchn_ahd_720p5060',
    0x20: 'nvp6134_setchn_ahd_1080p2530', 0x24: 'nvp6134_setchn_ahd_1080p_novideo',
    0x30: 'nvp6134_setchn_ahd_3MNRT', 0x31: 'nvp6134_setchn_ahd_3M',
    0x40: 'nvp6134_setchn_ahd_QHD_NRT', 0x41: 'nvp6134_setchn_ahd_QHD',
    0x50: 'nvp6134_setchn_ahd_5MNRT', 0x56: 'nvp6134_setchn_ahd_5M_20p',
    0x11: 'nvp6134_setchn_exc_720p', 0x12: 'nvp6134_setchn_exta_720p', 0x13: 'nvp6134_setchn_extb_720p',
    0x19: 'nvp6134_setchn_exc_720p5060', 0x1A: 'nvp6134_setchn_ext_720p5060',
    0x21: 'nvp6134_setchn_exc_1080p2530', 0x22: 'nvp6134_setchn_ext_1080p2530',
}
EQ_LABEL = {0x00: 'NVP6134_VI_720H', 0x01: 'NVP6134_VI_960H', 0x10: 'NVP6134_VI_720P_2530',
            0x18: 'NVP6134_VI_720P_5060', 0x20: 'NVP6134_VI_1080P_2530', 0x30: 'NVP6134_VI_3M_NRT',
            0x31: 'NVP6134_VI_3M', 0x40: 'NVP6134_VI_4M_NRT', 0x41: 'NVP6134_VI_4M',
            0x50: 'NVP6134_VI_5M_NRT', 0x56: 'NVP6134_VI_5M_20P',
            0x11: 'NVP6134_VI_EXC_720P', 0x12: 'NVP6134_VI_EXT_720PA', 0x13: 'NVP6134_VI_EXT_720PB',
            0x19: 'NVP6134_VI_EXC_720PRT', 0x1A: 'NVP6134_VI_EXT_720PRT',
            0x21: 'NVP6134_VI_EXC_1080P', 0x22: 'NVP6134_VI_EXT_1080P'}
FOLLOW = {f: ('ch', 'vfmt') for f in list(FUNCS.values()) + [
    'nvp6134_setchn_common_cvbs', 'nvp6134_setchn_common_720p', 'nvp6134_setchn_common_fhd',
    'nvp6134_setchn_common_3M', 'nvp6134_setchn_ext_bsf']}
FOLLOW['nvp6134_set_common_value'] = ('ch', 'mode')


def chnmode(r, ch, vfmt, mode):
    """nvp6134_set_chnmode() (video.c), coax/A-CP set-up left out."""
    env = dict(CONST, ch=ch, vfmt=vfmt, mode=mode)
    r.call('nvp6134_set_common_value', env)
    r.call(FUNCS[mode], env)
    if mode != 0x24:
        # acp_each_setting(ch) comes first: coax only, not followed
        eq(r, env, mode)
    r.bank = 9
    r.ops.append(('w', 9, 0x40 + ch % 4, 0x61))
    r.ops.append(('sleep', 35))
    r.ops.append(('w', 9, 0x40 + ch % 4, 0x60 if mode < 0x10 else 0x00))
    r.bank = 0
    r.ops.append(('w', 0, 0x00 + ch % 4, 0x00))


def eq(r, env, mode):
    body = src.body('eq_init_each_format')
    # the part before the switch, then the case block
    head = body[:body.index('switch')]
    for st in statements(head):
        if st.startswith('gpio_i2c_write'):
            a = split_args(st[st.index('(') + 1:-1])
            reg, val = ev(a[1], env), ev(a[2], env)
            if reg == 0xFF:
                r.bank = val
            else:
                r.ops.append(('w', r.bank, reg, val))
    sw = body[body.index('switch'):]
    blk = case_block(sw, EQ_LABEL[mode])
    for st in statements(blk):
        if not st or st.startswith('printk'):
            continue
        a = split_args(st[st.index('(') + 1:-1])
        assert st.startswith('gpio_i2c_write'), st
        reg, val = ev(a[1], env), ev(a[2], env)
        if reg == 0xFF:
            r.bank = val
        else:
            r.ops.append(('w', r.bank, reg, val))


def run(ch, vfmt, mode):
    r = Run(src, FOLLOW)
    chnmode(r, ch, vfmt, mode)
    return r.ops


def fmt(op):
    if op[0] == 'w':
        return 'w  %02X %02X %02X' % op[1:]
    if op[0] == 'rmw':
        return 'rmw %02X %02X clr %02X set %02X' % op[1:]
    return 'sleep %d' % op[1]



# ---- channel-relative encoding ------------------------------------------------
STRIDES = [(0, 'R0'), (1, 'R1'), (4, 'R4'), (6, 'R6'), (7, 'R7'), (0x10, 'R10'), (0x20, 'R20')]


def encode(per_ch):
    """per_ch: four op lists (channels 0-3) -> list of (opname, bank, reg, val)."""
    n = len(per_ch[0])
    assert all(len(p) == n for p in per_ch), [len(p) for p in per_ch]
    out = []
    for i in range(n):
        ops = [p[i] for p in per_ch]
        k = ops[0][0]
        assert all(o[0] == k for o in ops)
        if k == 'sleep':
            assert all(o == ops[0] for o in ops)
            out.append(('SLEEP', 0, 0, ops[0][1]))
            continue
        banks = [o[1] for o in ops]
        regs = [o[2] for o in ops]
        if all(b == banks[0] for b in banks):
            bm = ''
        elif banks == [banks[0] + c for c in range(4)]:
            bm = 'BCH'
        elif banks == [banks[0] + c // 2 for c in range(4)]:
            bm = 'BCH2'
        else:
            raise ValueError(ops)
        rm = None
        if regs == [regs[0] + 0x80 * (c % 2) for c in range(4)]:
            rm = 'R80'
        for s, name in STRIDES:
            if regs == [regs[0] + s * c for c in range(4)]:
                rm = name
                break
        if rm is None:
            raise ValueError(ops)
        if k == 'w':
            vals = [o[3] for o in ops]
            if all(v == vals[0] for v in vals):
                out.append(('W', bm, rm, banks[0], regs[0], vals[0]))
            else:
                assert vals[0] == vals[2] and vals[1] == vals[3], ops
                out.append(('WEVEN', bm, rm, banks[0], regs[0], vals[0]))
                out.append(('WODD', bm, rm, banks[0], regs[0], vals[1]))
        else:
            clr = [o[3] for o in ops]
            st = [o[4] for o in ops]
            if clr == [1 << c for c in range(4)] and not any(st):
                out.append(('CLR', bm, rm, banks[0], regs[0], 0))
            elif st == [1 << c for c in range(4)] and clr == [0] * 4:
                out.append(('SET', bm, rm, banks[0], regs[0], 0))
            elif clr == [1 << (c + 4) for c in range(4)] and not any(st):
                out.append(('CLR4', bm, rm, banks[0], regs[0], 0))
            elif st == [1 << (c + 4) for c in range(4)] and clr == [0] * 4:
                out.append(('SET4', bm, rm, banks[0], regs[0], 0))
            else:
                raise ValueError(ops)
    return out


def c_ops(enc):
    lines = []
    for e in enc:
        if e[0] == 'SLEEP':
            lines.append('    NVP_SLEEP(%d),' % e[3])
            continue
        kind, bm, rm, bank, reg, val = e
        flags = '|'.join(x for x in ('NVP_' + kind if kind != 'W' else '', 'NVP_' + bm if bm else '',
                                     'NVP_' + rm if rm != 'R0' else '') if x) or '0'
        lines.append('    { %s, 0x%02X, 0x%02X, 0x%02X },' % (flags, bank, reg, val))
    return lines


def piece(ch, vfmt, mode, what):
    r = Run(src, FOLLOW)
    env = dict(CONST, ch=ch, vfmt=vfmt, mode=mode)
    r.bank = None
    if what == 'common':
        r.call('nvp6134_set_common_value', env)
    else:
        r.call(FUNCS[mode], env)
        if mode != 0x24:
            eq(r, env, mode)
    return r.ops


# our format -> (vendor mode, vfmt)
OURS = [
    ('cvbs_ntsc_d1', 0x00, 0, 'NVP6134_VI_720H, NTSC'), ('cvbs_pal_d1', 0x00, 1, 'NVP6134_VI_720H, PAL'),
    ('cvbs_ntsc_960h', 0x01, 0, 'NVP6134_VI_960H, NTSC'), ('cvbs_pal_960h', 0x01, 1, 'NVP6134_VI_960H, PAL'),
    ('ahd_720p30', 0x10, 0, 'NVP6134_VI_720P_2530, NTSC'), ('ahd_720p25', 0x10, 1, 'NVP6134_VI_720P_2530, PAL'),
    ('ahd_720p60', 0x18, 0, 'NVP6134_VI_720P_5060, NTSC'), ('ahd_720p50', 0x18, 1, 'NVP6134_VI_720P_5060, PAL'),
    ('ahd_1080p30', 0x20, 0, 'NVP6134_VI_1080P_2530, NTSC'), ('ahd_1080p25', 0x20, 1, 'NVP6134_VI_1080P_2530, PAL'),
    ('ahd_3m18', 0x30, 1, 'NVP6134_VI_3M_NRT, PAL'), ('ahd_4m15', 0x40, 1, 'NVP6134_VI_4M_NRT, PAL'),
    ('ahd_5m12', 0x50, 1, 'NVP6134_VI_5M_NRT, PAL'),
    ('tvi_720p30', 0x12, 0, 'NVP6134_VI_EXT_720PA, NTSC'), ('tvi_720p25', 0x12, 1, 'NVP6134_VI_EXT_720PA, PAL'),
    ('tvi_1080p30', 0x22, 0, 'NVP6134_VI_EXT_1080P, NTSC'), ('tvi_1080p25', 0x22, 1, 'NVP6134_VI_EXT_1080P, PAL'),
    ('cvi_720p30', 0x11, 0, 'NVP6134_VI_EXC_720P, NTSC'), ('cvi_720p25', 0x11, 1, 'NVP6134_VI_EXC_720P, PAL'),
    ('cvi_1080p30', 0x21, 0, 'NVP6134_VI_EXC_1080P, NTSC'), ('cvi_1080p25', 0x21, 1, 'NVP6134_VI_EXC_1080P, PAL'),
    ('novideo', 0x24, 1, 'NVP6134_VI_1080P_NOVIDEO, PAL'),
]


def gen_c():
    out = []
    enc = encode([piece(c, 1, 0x10, 'common') for c in range(4)])
    out.append('/* nvp6134_set_common_value() (video.c): the same for every mode. */')
    out.append('const nvp_chop_t nvp6134_seq_common[] = {')
    out += c_ops(enc)
    out.append('};')
    out.append('const unsigned nvp6134_seq_common_len = sizeof nvp6134_seq_common / sizeof nvp6134_seq_common[0];')
    for name, mode, vfmt, what in OURS:
        enc = encode([piece(c, vfmt, mode, 'fmt') for c in range(4)])
        out.append('')
        fn = FUNCS[mode] + '()' + (' and eq_init_each_format() (eq.c)' if mode != 0x24 else '')
        out.append('/* %s: %s. */' % (what, fn))
        out.append('const nvp_chop_t nvp6134_seq_%s[] = {' % name)
        if mode == 0x50:
            # nvp6134_setchn_ahd_5MNRT() leaves AHD_MD as it was: the
            # driver's channels come to it from 1080P no-video (PAL: 3).
            out.append('    /* AHD_MD as the driver leaves it (1080P no-video, PAL). */')
            out += c_ops([('W', '', 'R1', 0, 0x81, 0x03)])
        out += c_ops(enc)
        out.append('};')
        out.append('const unsigned nvp6134_seq_%s_len = sizeof nvp6134_seq_%s / sizeof nvp6134_seq_%s[0];'
                   % (name, name, name))
    return '\n'.join(out)


# ---- NVP6158C ------------------------------------------------------------
# Source: Rockchip's port of Nextchip's NVP6158 driver, rockchip-linux/kernel
# develop-5.10 (95a3ad8), drivers/media/i2c/nvp6158_drv. The per-format
# values are its EQ table at distance 0 (nvp6158_video_eq_table.h,
# nvp6158_equalizer_value_fmtdef); the steps around them are those of
# nvp6158_set_chnmode() (nvp6158_video.c), written out below as facts with
# their source lines.

# (field, bank, reg) in the order the __nvp6158_eq_*_set_value() functions
# write them (nvp6158_video_eq.c:244-459). Bank 'C' = 5+ch, 'P' = 0x0A+ch/2
# with reg+0x80*(ch%2); reg step per channel in the third element.
EQ_FIELDS = (
    [('eq_bypass', 'C', 0x01, 0), ('eq_band_sel', 'C', 0x58, 0), ('eq_gain_sel', 'C', 0x5C, 0),
     ('deq_a_on', 'P', 0x3D, 0), ('deq_a_sel', 'P', 0x3C, 0), ('deq_b_sel', 9, 0x80, 0x20)] +
    [('deqA_%02d' % i, 'P', 0x2F + i, 0) for i in range(1, 13)] +
    [('contrast', 0, 0x10, 1), ('h_peaking', 0, 0x18, 1), ('c_filter', 0, 0x21, 4), ('hue', 0, 0x40, 1),
     ('u_gain', 0, 0x44, 1), ('v_gain', 0, 0x48, 1), ('u_offset', 0, 0x4C, 1), ('v_offset', 0, 0x50, 1),
     ('black_level', 'C', 0x20, 0), ('acc_ref', 'C', 0x27, 0), ('cti_delay', 'C', 0x28, 0),
     ('sub_saturation', 'C', 0x2B, 0), ('burst_dec_a', 'C', 0x24, 0), ('burst_dec_b', 'C', 0x5F, 0),
     ('burst_dec_c', 'C', 0xD1, 0), ('c_option', 'C', 0xD5, 0),
     ('y_filter_b', 'P', 0x25, 0), ('y_filter_b_sel', 'P', 0x27, 0),
     ('#color_tail', None, 0, 0),
     ('h_delay_a', 0, 0x58, 1), ('h_delay_b', 0, 0x89, 1), ('h_delay_c', 0, 0x8E, 1), ('y_delay', 0, 0xA0, 1),
     ('clk_adc', 1, 0x84, 1), ('clk_dec', 1, 0x8C, 1)] +
    [('h_scaler%d' % i, 9, 0x95 + i, 0x20) for i in range(1, 10)] +
    [('pn_auto', 9, 0x40, 1), ('comb_mode', 'C', 0x90, 0), ('h_pll_op_a', 'C', 0xB9, 0),
     ('mem_path', 'C', 0x57, 0), ('fsc_lock_speed', 'C', 0x25, 0),
     ('format_set1', 0, 0x81, 1), ('format_set2', 0, 0x85, 1), ('v_delay', 0, 0x64, 1)])


def eq6158_table(path):
    """{format name: {field: value at distance 0}} from the EQ table."""
    text = strip(open(path, 'rb').read().decode('gbk', 'replace').replace('\r', ''))
    start = text.index('nvp6158_equalizer_value_fmtdef')
    body = text[start:]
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


# Our format -> the driver's format, its enum value (nvp6158_common.h,
# used by the SD rules: 2..15 is SD, even is NTSC, 2..11 no line memory).
OURS_6158 = [
    ('cvbs_ntsc_d1', 'AHD20_SD_SH720_NT', 4), ('cvbs_pal_d1', 'AHD20_SD_SH720_PAL', 5),
    ('cvbs_ntsc_960h', 'AHD20_SD_H960_NT', 2), ('cvbs_pal_960h', 'AHD20_SD_H960_PAL', 3),
    ('ahd_720p30', 'AHD20_720P_30P', 85), ('ahd_720p25', 'AHD20_720P_25P', 86),
    ('ahd_720p60', 'AHD20_720P_60P', 83), ('ahd_720p50', 'AHD20_720P_50P', 84),
    ('ahd_1080p30', 'AHD20_1080P_30P', 81), ('ahd_1080p25', 'AHD20_1080P_25P', 82),
    ('ahd_3m18', 'AHD30_3M_18P', 21), ('ahd_4m15', 'AHD30_4M_15P', 18),
    ('ahd_5m12', 'AHD30_5M_12_5P', 22), ('ahd_8m7', 'AHD30_8M_7_5P', 29),
    ('tvi_720p30', 'TVI_HD_30P', 36), ('tvi_720p25', 'TVI_HD_25P', 37),
    ('tvi_1080p30', 'TVI_FHD_30P', 32), ('tvi_1080p25', 'TVI_FHD_25P', 33),
    ('cvi_720p30', 'CVI_HD_30P', 56), ('cvi_720p25', 'CVI_HD_25P', 57),
    ('cvi_1080p30', 'CVI_FHD_30P', 52), ('cvi_1080p25', 'CVI_FHD_25P', 53),
]


def seq6158(ch, eqv, enum):
    """The writes of nvp6158_set_chnmode(ch, fmt) up to the bank 9 restart,
    coax set-up left out, for one channel."""
    ops = []

    def w(bank, reg, val):
        ops.append(('w', bank, reg, val))

    def rmw(bank, reg, clr, st):
        ops.append(('rmw', bank, reg, clr, st))

    sd = 2 <= enum <= 15
    ntsc = sd and enum % 2 == 0
    b4 = 1 << (ch + 4)
    # nvp6158_set_chn_commonvalue (nvp6158_video.c:958-997): FLD_INV of
    # 0:0x54 bit 4+ch, 5+ch 0x69 and 0xB8.
    rmw(0, 0x54, 0 if ntsc else b4, b4 if ntsc else 0)
    w(5 + ch, 0x69, 0x01 if sd else 0x00)
    w(5 + ch, 0xB8, 0xB8 if sd else 0x39)
    # set_chn_ycmerge(ch, 0) (:931-949): none of these formats is "over
    # 3M RT"; 1:0xED bit ch off (5+ch 0x69 bit 4 is already 0).
    rmw(1, 0xED, 1 << ch, 0)
    # nvp6158_video_input_onvideo_set (auto_detect.c:1071-1105): 0xC6.
    w(5 + ch, 0x50, 0xC6)
    # nvp6158_video_input_new_format_set (nvp6158_video.c:910-929).
    w(0x11, 0x00 + 0x20 * ch, 0x00)
    rmw(9, 0x44, 1 << ch, 0)
    for i, v in enumerate((0x30, 0x6F, 0x67, 0x48)):
        w(9, 0x50 + 4 * ch + i, v)
    # (coax tx/rx init: not written)
    # nvp6158_set_equalizer, distance 0 (nvp6158_video_eq.c:628-985).
    assert eqv.get('eq_bypass', 0) != 0 and eqv.get('eq_band_sel') != 0xFF
    for name, bank, reg, step in EQ_FIELDS:
        if name == '#color_tail':          # :346-358
            w(0, 0x0C + ch, 0x00)
            w(0, 0x3C + ch, 0x80)
            continue
        v = eqv[name]
        if bank == 'C':
            w(5 + ch, reg, v)
        elif bank == 'P':
            w(0x0A + ch // 2, reg + 0x80 * (ch % 2), v)
        else:
            w(bank, reg + step * ch, v)
    if sd:                                  # :697-735
        w(0, 0x34 + ch, 0x00 if enum <= 11 else 0x01)
        rmw(0, 0x54, 0 if ntsc else b4, b4 if ntsc else 0)
        w(0, 0x08 + ch, 0xA0 if ntsc else 0xDD)
        w(0, 0x5C + ch, 0xD0 if ntsc else 0xBF)
        w(5 + ch, 0x2C, 0x08)
        w(5 + ch, 0x47, 0x04)
        w(5 + ch, 0x64, 0x00 if enum <= 11 else 0x01)
    else:                                   # :736-760
        w(0, 0x34 + ch, 0x00)
        rmw(0, 0x54, b4, 0)
        w(0, 0x08 + ch, 0x00)
        w(0, 0x5C + ch, 0x80)
        w(5 + ch, 0x2C, 0x00)
        w(5 + ch, 0x47, 0xEE)
        w(5 + ch, 0x64, 0x00)
        w(5 + ch, 0x6E, 0x00)
        w(5 + ch, 0x6F, 0x00)
    # auto format off: bank 0x13 0x30/0x31 bits ch and 4+ch, 0x32 bit ch (:762-774)
    for reg in (0x30, 0x31):
        rmw(0x13, reg, 1 << ch, 0)
        rmw(0x13, reg, b4, 0)
    rmw(0x13, 0x32, 1 << ch, 0)
    w(5 + ch, 0x59, 0x00)                   # :776-780
    w(0, 0x23 + 4 * ch, 0x41)
    for i in range(0x16):                   # :782-786
        w(0x11, 0x20 * ch + i, 0x00)
    # not TVI 4M/5M/8M nor CVI 5M20 (:944-953)
    w(0x11, 0x04 + 0x20 * ch, 0x00)
    w(0x11, 0x00 + 0x20 * ch, 0x00)
    rmw(9, 0x44, 1 << ch, 0)
    # not 1080P NRT EX: 1:0x7A bit ch on (:968-983); 0x11 0x00 bit 4 is 0.
    rmw(1, 0x7A, 0, 1 << ch)
    return ops


def init6158_ch(ch):
    """Per channel, at chip init (nvp6158_video_decoder_init): common init,
    additional_for3MoverDef, auto-detect set-up, then the no-video mode."""
    ops = []

    def w(bank, reg, val):
        ops.append(('w', bank, reg, val))

    def rmw(bank, reg, clr, st):
        ops.append(('rmw', bank, reg, clr, st))

    # nvp6158_common_init (nvp6158_video.c:166-187)
    w(0, 0x22 + 4 * ch, 0x0B)
    w(0, 0x23 + 4 * ch, 0x41)
    for reg, v in ((0x00, 0xD0), (0xA9, 0x80), (0x76, 0x00), (0x78, 0x00), (0xD5, 0x80)):
        w(5 + ch, reg, v)
    # nvp6158_additional_for3MoverDef (nvp6158_video.c:1618-1658)
    add = (0x80, 0x02, 0x04, 0x80, 0x06, 0x07, 0x80, 0x07, 0x03, 0x08, 0x04, 0x10, 0x08, 0x1F, 0x2E, 0x08,
           0x38, 0x35, 0x00, 0x20, 0x0D, 0x80, 0x54, 0xB1, 0x91, 0x1C, 0x87, 0x92, 0xE2, 0x20, 0xD0, 0xCC)
    for i, v in enumerate(add):
        w(0x0A + ch // 2, i + 0x80 * (ch % 2), v)
    # nvp6158_video_input_auto_detect_set (auto_detect.c:152-206, 279-395)
    rmw(1, 0x7A, 0, 1 << ch)
    w(0, 0x00 + ch, 0x10)
    w(1, 0x84 + ch, 0x00)
    w(5 + ch, 0x00, 0xD0)                   # [7:4] = 0xD over common init's 0xD0
    for reg, v in ((0x01, 0x62), (0x58, 0x07), (0x59, 0x10), (0x5B, 0x43), (0x5C, 0x7F),
                   (0x03, 0x3F), (0x08, 0x5A), (0xB9, 0x72), (0xCA, 0x10)):
        w(5 + ch, reg, v)
    for reg in (0x30, 0x31):
        rmw(0x13, reg, 0, 1 << (ch + 4))
        rmw(0x13, reg, 0, 1 << ch)
    rmw(0x13, 0x32, 0, 1 << ch)
    w(0x13, 0x36, 0x0A)
    w(0x13, 0x37, 0x82)
    w(0, 0x81 + ch, 0x0A)
    w(0, 0x85 + ch, 0x02)
    w(0x13, 0x00, 0x04)
    w(0x13, 0x01, 0x00)
    for i, v in enumerate((0x07, 0x01, 0x3F, 0x5A, 0x30, 0xEE, 0xC6, 0x00,
                           0x80, 0x00, 0x11, 0x7F, 0x00, 0xB9, 0x78, 0x62)):
        w(0x13, 0x40 + i, v)
    w(0, 0x23 + 4 * ch, 0x41)
    w(1, 0x84 + ch, 0x00)
    w(1, 0x8C + ch, 0x55)
    ops += novideo6158(ch)
    return ops


def novideo6158(ch):
    """nvp6158_set_chnmode(ch, UNKNOWN) after hide_ch: no_video_set
    (auto_detect.c:459-535), then set_chn_ycmerge(ch, 0)."""
    ops = []

    def w(bank, reg, val):
        ops.append(('w', bank, reg, val))

    def rmw(bank, reg, clr, st):
        ops.append(('rmw', bank, reg, clr, st))

    w(0, 0x21 + 4 * ch, 0x82)
    w(0, 0x23 + 4 * ch, 0x41)
    w(9, 0x80 + 0x20 * ch, 0x00)
    w(9, 0x81 + 0x20 * ch, 0x00)
    w(0x0A + ch // 2, 0x3D + 0x80 * (ch % 2), 0x00)
    w(0x0A + ch // 2, 0x3C + 0x80 * (ch % 2), 0x00)
    for reg, v in ((0x2C, 0x00), (0x01, 0x62), (0x47, 0xEE), (0x50, 0xC6), (0x58, 0x47), (0x5C, 0x7F),
                   (0x6E, 0x00), (0x6F, 0x00), (0x59, 0x10), (0xB8, 0xB9), (0xB9, 0xB2)):
        w(5 + ch, reg, v)
    w(0x13, 0x43, 0x5A)
    for reg in (0x30, 0x31):
        rmw(0x13, reg, 0, 1 << (ch + 4))
        rmw(0x13, reg, 0, 1 << ch)
    rmw(0x13, 0x32, 0, 1 << ch)
    w(0x11, 0x00 + 0x20 * ch, 0x00)
    for i, v in enumerate((0x30, 0x6F, 0x67, 0x48)):
        w(9, 0x50 + 4 * ch + i, v)
    rmw(9, 0x44, 0, 1 << ch)
    w(0, 0x81 + ch, 0x0A)
    w(0, 0x85 + ch, 0x02)
    w(1, 0x84 + ch, 0x00)
    w(1, 0x8C + ch, 0x55)
    rmw(1, 0x7A, 0, 1 << ch)
    rmw(1, 0xED, 1 << ch, 0)                # set_chn_ycmerge(ch, 0); 5+ch 0x69 bit 4
    return ops


HEADER_6158 = """/* SPDX-License-Identifier: GPL-3.0-or-later */
/* afe_nvp6158_seq.c — GENERATED by scripts/afe/nvp_vendor.py; do not edit.
 *
 * The NVP6158C's per-channel set-up sequences, as facts (bank, register,
 * value, order) in the channel-relative form of nvp_chop_t (afe_nvp.h),
 * written for channel 0. Source: Rockchip's port of Nextchip's NVP6158
 * driver, rockchip-linux/kernel develop-5.10 (95a3ad8),
 * drivers/media/i2c/nvp6158_drv: nvp6158_set_chnmode() with its EQ
 * table at distance 0 (nvp6158_video_eq_table.h), the chip's decoder
 * init and its no-video mode; the coax set-up is left out. */
#include "afe_nvp.h"
"""


def gen_6158(rkdir):
    eq = eq6158_table(os.path.join(rkdir, 'nvp6158_video_eq_table.h'))
    out = [HEADER_6158]

    def table(name, per_ch, comment):
        out.append('/* %s */' % comment)
        out.append('const nvp_chop_t nvp6158_seq_%s[] = {' % name)
        out.extend(c_ops(encode(per_ch)))
        out.append('};')
        out.append('const unsigned nvp6158_seq_%s_len = sizeof nvp6158_seq_%s / sizeof nvp6158_seq_%s[0];'
                   % (name, name, name))
        out.append('')

    table('init', [init6158_ch(c) for c in range(4)],
          'Per channel at init: nvp6158_common_init, nvp6158_additional_for3MoverDef,\n'
          ' * nvp6158_video_input_auto_detect_set, then the no-video mode.')
    table('novideo', [novideo6158(c) for c in range(4)],
          'nvp6158_set_chnmode(ch, UNKNOWN) after hide_ch: no_video_set, ycmerge off.')
    for ours, name, enum in OURS_6158:
        table(ours, [seq6158(c, eq[name], enum) for c in range(4)],
              '%s (%d): nvp6158_set_chnmode up to the bank 9 restart.' % (name, enum))
    return '\n'.join(out).rstrip() + '\n'



# ---- a structured reader, for drivers with loops and switches ------------
# The Grain Media and HiSilicon SDK drivers set a mode through whole-bank
# arrays, small loops and switches on the mode. Exec walks such a function
# as text: if/else, for, switch/case/break, goto/return (the end), plain
# assignments, the write and array-write calls, pauses. It evaluates only
# integer expressions; anything else stops it with an error.

class Exec:
    def __init__(self, texts, writer, array_writer=None, ignore=()):
        self.text = '\n'.join(strip(t) for t in texts)
        self.writer, self.array_writer = writer, array_writer
        self.ignore = set(ignore) | {'printk', 'printf', 'udelay'}
        self.consts = dict(CONST)
        for m in re.finditer(r'#define\s+(\w+)\s+\(?\s*(0x[0-9a-fA-F]+|\d+)\s*\)?\s*$', self.text, re.M):
            self.consts[m.group(1)] = int(m.group(2), 0)
        for m in re.finditer(r'enum\s*\w*\s*\{([^}]*)\}', self.text):
            n = -1
            for item in m.group(1).split(','):
                item = item.strip()
                if not item:
                    continue
                name, _, val = item.partition('=')
                n = ev(val, self.consts) if val.strip() else n + 1
                self.consts[name.strip()] = n
        self.arrays = {}
        for m in re.finditer(r'(\w+)\s*\[\s*\w*\s*\]\s*=\s*\{([^}]*)\}', self.text):
            vals = [int(x, 0) for x in re.findall(r'0x[0-9a-fA-F]+|\b\d+\b', m.group(2))]
            self.arrays[m.group(1)] = vals
        self.ops, self.bank = [], None

    def func(self, name):
        m = re.search(r'\b(?:static\s+)?(?:int|void)\s+' + name + r'\s*\(([^)]*)\)\s*\{', self.text)
        if not m:
            raise KeyError(name)
        params = [p.split()[-1].strip('*') for p in m.group(1).split(',') if p.strip() and p.strip() != 'void']
        i, depth = m.end(), 1
        while depth:
            depth += {'{': 1, '}': -1}.get(self.text[i], 0)
            i += 1
        return params, self.text[m.end():i - 1]

    # -- parsing
    @staticmethod
    def _paren(t, i):
        assert t[i] == '(', t[i:i + 40]
        depth = 0
        for j in range(i, len(t)):
            depth += {'(': 1, ')': -1}.get(t[j], 0)
            if depth == 0:
                return t[i + 1:j], j + 1
        raise ValueError('unbalanced')

    def parse(self, t, i=0, end=None):
        end = len(t) if end is None else end
        out = []
        while True:
            node, i = self.stmt(t, i, end)
            if node is None:
                return out
            out.append(node)

    def stmt(self, t, i, end):
        while i < end and t[i] in ' \t\n;':
            i += 1
        if i >= end:
            return None, i
        if t[i] == '{':
            depth, j = 0, i
            while True:
                depth += {'{': 1, '}': -1}.get(t[j], 0)
                if depth == 0:
                    break
                j += 1
            return ('block', self.parse(t, i + 1, j)), j + 1
        m = re.match(r'(if|for|switch|while)\s*\(', t[i:])
        if m:
            kw = m.group(1)
            cond, j = self._paren(t, i + m.end() - 1)
            body, j = self.stmt(t, j, end)
            if kw == 'if':
                m2 = re.match(r'\s*else\b', t[j:])
                if m2:
                    other, j = self.stmt(t, j + m2.end(), end)
                    return ('if', cond, body, other), j
                return ('if', cond, body, None), j
            if kw == 'for':
                a, b, c = cond.split(';')
                return ('for', a, b, c, body), j
            if kw == 'switch':
                return ('switch', cond, body), j
            raise ValueError('while loop')
        m = re.match(r'(case\s+[^:]+|default)\s*:', t[i:])
        if m:
            return ('label', m.group(1)), i + m.end()
        m = re.match(r'\w+\s*:(?!:)', t[i:])
        if m and not t[i:].startswith('default'):
            return ('nop',), i + m.end()
        depth, j = 0, i
        while j < end and not (t[j] == ';' and depth == 0):
            depth += {'(': 1, ')': -1}.get(t[j], 0)
            j += 1
        return ('simple', t[i:j].strip()), j + 1

    # -- running
    class Stop(Exception):
        pass

    class Break(Exception):
        pass

    def call(self, name, args=()):
        params, body = self.func(name)
        env = dict(self.consts)
        env.update(zip(params, args))
        env.setdefault('id', 0)
        try:
            self.run(self.parse(body), env)
        except Exec.Stop:
            pass

    def run(self, nodes, env):
        for n in nodes:
            self.node(n, env)

    def node(self, n, env):
        k = n[0]
        if k == 'block':
            self.run(n[1], env)
        elif k == 'if':
            if self.val(n[1], env):
                self.node(n[2], env)
            elif n[3] is not None:
                self.node(n[3], env)
        elif k == 'for':
            self.simple(n[1], env)
            while self.val(n[2], env):
                try:
                    self.node(n[4], env)
                except Exec.Break:
                    break
                self.simple(n[3], env)
        elif k == 'switch':
            v = self.val(n[1], env)
            body = n[2][1] if n[2][0] == 'block' else [n[2]]
            start = None
            for idx, s in enumerate(body):
                if s[0] == 'label' and s[1] != 'default' and self.val(s[1][4:], env) == v:
                    start = idx
                    break
            if start is None:
                start = next((idx for idx, s in enumerate(body) if s == ('label', 'default')), len(body))
            try:
                for s in body[start:]:
                    if s[0] != 'label':
                        self.node(s, env)
            except Exec.Break:
                pass
        elif k == 'simple':
            self.simple(n[1], env)

    def val(self, e, env):
        e = re.sub(r'sizeof\s*\(\s*(\w+)\s*\)', lambda m: str(len(self.arrays[m.group(1)])), e)
        e = re.sub(r'\([A-Z_a-z]\w*_T\)', '', e)       # casts to the drivers' enum types
        return ev(e, env)

    def simple(self, st, env):
        st = st.strip()
        if not st:
            return
        if st == 'break':
            raise Exec.Break()
        if st.startswith('goto') or st.startswith('return'):
            raise Exec.Stop()
        m = re.match(r'(?:const\s+)?(?:unsigned\s+)?(?:char|int|u8|u32)\s+([\w,\s=x0-9]+)$', st)
        if m:
            for d in m.group(1).split(','):
                name, eq, v = d.partition('=')
                if eq:
                    env[name.strip()] = self.val(v, env)
            return
        m = re.match(r'(\w+)\s*(\+\+|--)$', st)
        if m:
            env[m.group(1)] += 1 if m.group(2) == '++' else -1
            return
        m = re.match(r'(?:(\w+)\s*=\s*)?(\w+)\s*\((.*)\)$', st, re.S)
        if m and m.group(2) not in env:
            fn, args = m.group(2), [a for a in split_args(m.group(3)) if a]
            if fn == self.writer:
                reg, v = self.val(args[1], env), self.val(args[2], env) & 0xFF
                if reg == 0xFF:
                    self.bank = v
                else:
                    self.ops.append(('w', self.bank, reg, v))
            elif fn == self.array_writer:
                start, arr, n = self.val(args[1], env), self.arrays[args[2].strip()], self.val(args[3], env)
                for i in range(n):
                    # A 256-byte bank array ends on 0xFF, the bank select:
                    # the drivers select the next bank right after anyway.
                    if start + i != 0xFF:
                        self.ops.append(('w', self.bank, start + i, arr[i]))
            elif fn in ('msleep', 'mdelay'):
                self.ops.append(('sleep', self.val(args[0], env)))
            elif fn in self.ignore:
                pass
            else:
                self.call(fn, [self.val(a, env) for a in args])
            if m.group(1):
                env[m.group(1)] = 0
            return
        m = re.match(r'(\w+)\s*(\+|-|\||&)?=\s*(.+)$', st)
        if m:
            v = self.val(m.group(3), env)
            op = m.group(2)
            env[m.group(1)] = {None: v, '+': env.get(m.group(1), 0) + v, '-': env.get(m.group(1), 0) - v,
                               '|': env.get(m.group(1), 0) | v, '&': env.get(m.group(1), 0) & v}[op]
            return
        raise ValueError('statement not understood: %r' % st)


def whole_chip(ops):
    """A whole-chip sequence as nvp_chop_t lines (no channel steps)."""
    lines = []
    for op in ops:
        if op[0] == 'sleep':
            lines.append('    NVP_SLEEP(%d),' % op[1])
        else:
            lines.append('    { 0, 0x%02X, 0x%02X, 0x%02X },' % op[1:])
    return lines


# ---- NVP1914 / NVP1918 / NVP1918C ------------------------------------------
# Source: Grain Media's GM8136 SDK, module_2015-01-09/front_end/decoder/
# nextchip (github.com/wafgo/gm8136_sdk 34d0399), nvp19*_lib.c: each mode
# function (common tables, the mode's writes, the R2 fix or the colour
# adjust, the PLL/system init). The HiSilicon Hi3521 SDK's nvp1918 driver
# and JUAN's DVR code agree with it register for register outside the ports.

GM_MODES = [(chip, std, w) for chip in ('nvp1914', 'nvp1918', 'nvp1918c')
            for std in ('ntsc', 'pal') for w in ('720h', '960h')]


def gen_19xx(gmdir):
    out = ["""/* SPDX-License-Identifier: GPL-3.0-or-later */
/* afe_nvp19xx_seq.c — GENERATED by scripts/afe/nvp_vendor.py; do not edit.
 *
 * NVP1914, NVP1918 and NVP1918C whole-chip mode set-ups, as facts (bank,
 * register, value, order, pauses), from Grain Media's GM8136 SDK
 * (github.com/wafgo/gm8136_sdk 34d0399, module_2015-01-09/front_end/
 * decoder/nextchip/nvp19*_lib.c, the *_{ntsc,pal}_{720h,960h}_4ch()
 * mode functions). The output ports they set (bank 1 0xC0-0xCF) are left
 * out: afe_set_port() sets those. */
#include "afe_nvp.h"
"""]
    inc = os.path.join(gmdir, '..', '..', '..', 'include', 'front_end', 'decoder', 'nextchip')

    def table(name, comment, ops):
        out.append('/* %s */' % comment)
        out.append('const nvp_chop_t %s[] = {' % name)
        out.extend(whole_chip(ops))
        out.append('};')
        out.append('const unsigned %s_len = sizeof %s / sizeof %s[0];' % (name, name, name))
        out.append('')

    def run(chip, fn):
        texts = [open(os.path.join(gmdir, chip + '_lib.c'), 'rb').read().decode('gbk', 'replace').replace('\r', '')]
        h = os.path.join(inc, chip + '.h')
        if os.path.exists(h):
            texts.insert(0, open(h, 'rb').read().decode('gbk', 'replace').replace('\r', ''))
        x = Exec(texts, chip + '_i2c_write', chip + '_i2c_array_write')
        x.call(fn)
        return [op for op in x.ops if not (op[0] == 'w' and op[1] == 1 and 0xC0 <= op[2] <= 0xCF)]

    # The common tables (the *_common_init() bank arrays) once per standard,
    # then each width's writes after them.
    for chip in ('nvp1914', 'nvp1918', 'nvp1918c'):
        for std in ('ntsc', 'pal'):
            common = run(chip, '%s_%s_common_init' % (chip, std))
            table('%s_seq_%s' % (chip, std), '%s_%s_common_init()' % (chip, std), common)
            for w in ('720h', '960h'):
                fn = '%s_%s_%s_4ch' % (chip, std, w)
                ops = run(chip, fn)
                assert ops[:len(common)] == common, fn
                table('%s_seq_%s_%s' % (chip, std, w), fn + '() after the common tables', ops[len(common):])
    return '\n'.join(out).rstrip() + '\n'


# ---- NVP6114 ---------------------------------------------------------------
# Source: HiSilicon's Hi3520DV200 MPP 1.0.5.0 SDK, mpp/extdrv/nvp6114
# (nvp6114_ex.ko; in github.com/hi35xx/hi35xx-buildroot 0f39440,
# package/himpp/himpp-hi3520dv200/hi3520dv200-mpp-1.0.5.0.tgz; byte-identical
# copies in lishaoliang/opendvr and thatking/hisilicon_mpp). Its ioctl sets a
# mode as nvp6114_720p_{30,25}fps() (the "140621 ver 0.1" bank 0-5 tables,
# then the PLL and soft resets) and nvp6114_960H_setting(std, mask): mask 0
# all four channels AHD 720P, 0x0F all 960H.

def gen_6114(sdkdir):
    texts = [open(os.path.join(sdkdir, f), 'rb').read().decode('gbk', 'replace').replace('\r', '')
             for f in ('nvp6114.h', 'video.h', 'common.h', 'video.c')]
    out = ["""/* SPDX-License-Identifier: GPL-3.0-or-later */
/* afe_nvp6114_seq.c — GENERATED by scripts/afe/nvp_vendor.py; do not edit.
 *
 * NVP6114 whole-chip mode set-ups, as facts (bank, register, value,
 * order, pauses), from HiSilicon's Hi3520DV200 SDK driver (MPP 1.0.5.0,
 * mpp/extdrv/nvp6114, video.c): nvp6114_720p_30fps()/_25fps() and
 * nvp6114_960H_setting(). The output ports they set (bank 1 0xC0-0xCF)
 * are left out: afe_set_port() sets those. */
#include "afe_nvp.h"
"""]

    def run(fn, args=()):
        x = Exec(texts, 'gpio_i2c_write', 'vdec_write_table')
        x.consts['vdec_cnt'] = 1
        x.call(fn, args)
        return [op for op in x.ops if not (op[0] == 'w' and op[1] == 1 and 0xC0 <= op[2] <= 0xCF)]

    def table(name, comment, ops):
        out.append('/* %s */' % comment)
        out.append('const nvp_chop_t %s[] = {' % name)
        out.extend(whole_chip(ops))
        out.append('};')
        out.append('const unsigned %s_len = sizeof %s / sizeof %s[0];' % (name, name, name))
        out.append('')

    table('nvp6114_seq_30p', 'nvp6114_720p_30fps(): the NTSC/30P tables, PLL, soft reset',
          run('nvp6114_720p_30fps'))
    table('nvp6114_seq_25p', 'nvp6114_720p_25fps(): the PAL/25P tables, PLL, soft reset',
          run('nvp6114_720p_25fps'))
    for name, std, mask, what in (('ahd_ntsc', 0, 0x00, 'NTSC, all AHD 720P'),
                                  ('ahd_pal', 1, 0x00, 'PAL, all AHD 720P'),
                                  ('960h_ntsc', 0, 0x0F, 'NTSC, all 960H'),
                                  ('960h_pal', 1, 0x0F, 'PAL, all 960H')):
        table('nvp6114_seq_' + name, 'nvp6114_960H_setting(%s, 0x%02X): %s' % ('PAL' if std else 'NTSC', mask, what),
              run('nvp6114_960H_setting', (std, mask)))
    return '\n'.join(out).rstrip() + '\n'


# ---- a reader with register reads: read-modify-write as facts ---------------
# The NVP6124(B) and TP2823 drivers read a register and write it back
# changed (`I2CWriteByte(a, 0xD7, I2CReadByte(a, 0xD7) | (1 << ch))`,
# `tmp = rd(0x16 + ch / 2); wr(0x16 + ch / 2, (tmp & 0xF0) | 0x05)`).
# A read is a Sym: the bits the code clears and sets on it; writing it
# back is a read-modify-write fact ('rmw', bank, reg, clear, set).

class Sym:
    def __init__(self, bank, reg, clr=0, st=0):
        self.bank, self.reg, self.clr, self.st = bank, reg, clr, st

    def __and__(self, m):
        m &= 0xFF
        return Sym(self.bank, self.reg, (self.clr | (~m & 0xFF)) & 0xFF, self.st & m)

    __rand__ = __and__

    def __or__(self, v):
        v &= 0xFF
        return Sym(self.bank, self.reg, self.clr & ~v & 0xFF, self.st | v)

    __ror__ = __or__


class Exec2(Exec):
    """Exec with register reads (Sym), array indexing, and the drivers'
    own call shapes: `writer(addr, reg, val)` or `writer(reg, val)`, a
    block writer `(addr, start, array, n)` or `(start, array, n)`, the bank
    register (0xFF on Nextchip's chips, 0x40 on Techpoint's)."""

    def __init__(self, texts, writer, reader, array_writer=None, ignore=(), bank_reg=0xFF, addr_arg=True):
        Exec.__init__(self, texts, writer, array_writer, ignore)
        self.reader, self.bank_reg, self.addr_arg = reader, bank_reg, addr_arg
        self.ignore |= {'pr_info', 'pr_err', 'dev_err', 'printk'}
        self.nsym = 0
        for m in re.finditer(r'#define\s+(\w+)\s+([A-Za-z_]\w*)\s*$', self.text, re.M):
            if m.group(2) in self.consts:                    # SAV_HEADER BT1120_HEADER_8BIT
                self.consts[m.group(1)] = self.consts[m.group(2)]
        # arrays whose items are names (CON_CENTER_VAL_NTSC, ...) too
        self.arrays = {}
        for m in re.finditer(r'(\w+)\s*\[\s*\w*\s*\]\s*=\s*\{([^}]*)\}', self.text):
            try:
                self.arrays[m.group(1)] = [ev(x, self.consts) for x in m.group(2).split(',') if x.strip()]
            except ValueError:
                pass

    def add(self, text):
        self.text += '\n' + text

    def _subst(self, e, env):
        # reads -> Sym names
        while True:
            m = re.search(r'\b' + self.reader + r'\s*\(', e)
            if not m:
                break
            inner, j = self._paren(e, m.end() - 1)
            reg = self.val(split_args(inner)[-1], env)
            name = '__rd%d' % self.nsym
            self.nsym += 1
            env[name] = Sym(self.bank, reg)
            e = e[:m.start()] + name + e[j:]
        # array[index] -> its value
        while True:
            m = None
            for mm in re.finditer(r'\b(\w+)\s*\[', e):
                if mm.group(1) in self.arrays:
                    m = mm
                    break
            if not m:
                break
            depth, j = 0, m.end() - 1
            for j in range(m.end() - 1, len(e)):
                depth += {'[': 1, ']': -1}.get(e[j], 0)
                if depth == 0:
                    break
            idx = self.val(e[m.end():j], env)
            e = e[:m.start()] + str(self.arrays[m.group(1)][idx]) + e[j + 1:]
        return e

    def val(self, e, env):
        if self.reader + '(' in e.replace(' ', '') or '[' in e:
            e = self._subst(e, env)
        return Exec.val(self, e, env)

    def simple(self, st, env):
        st = st.strip()
        if re.match(r'\w+\s*\[[^\]]*\]\s*=[^=]', st):          # a driver's own state
            return
        if re.match(r'\w+\s*=\s*\w+->\w+$', st):                  # client = nvp->client
            return
        if re.match(r'(?:unsigned\s+)?(?:char|int)\s+\w+\s*\[\s*\d*\s*\]\s*=\s*\{', st):
            return                                                  # local arrays: in self.arrays
        m = re.match(r'(?:(\w+)\s*=\s*)?(\w+)\s*\((.*)\)$', st, re.S)
        if m and m.group(2) == self.reader:
            if m.group(1):
                env[m.group(1)] = self.val(st[st.index('=') + 1:], env)
            return
        if m and m.group(2) == self.writer:
            a = [x for x in split_args(m.group(3)) if x]
            if self.addr_arg:
                a = a[1:]
            reg, v = self.val(a[0], env), self.val(a[1], env)
            if isinstance(v, Sym):
                assert v.reg == reg and v.bank == self.bank, st
                self.ops.append(('rmw', self.bank, reg, v.clr & ~v.st & 0xFF, v.st & 0xFF))
            elif reg == self.bank_reg:
                self.bank = v & 0xFF
            else:
                self.ops.append(('w', self.bank, reg, v & 0xFF))
            if m.group(1):
                env[m.group(1)] = 0
            return
        if m and m.group(2) == self.array_writer:
            a = [x for x in split_args(m.group(3)) if x]
            if self.addr_arg:
                a = a[1:]
            name = a[1].strip()
            m2 = re.match(r'(.+)\?\s*(\w+)\s*:\s*(\w+)$', name)
            if m2:                              # vformat==PAL?A_Buf:B_Buf
                name = m2.group(2) if self.val(m2.group(1), env) else m2.group(3)
            start, arr, n = self.val(a[0], env), self.arrays[name], self.val(a[2], env)
            for i in range(n):
                if start + i != self.bank_reg:
                    self.ops.append(('w', self.bank, start + i, arr[i]))
            return
        m = re.match(r'(\w+)\s*(\||&)=\s*(.+)$', st)
        if m and isinstance(env.get(m.group(1)), Sym):
            v = self.val(m.group(3), env)
            env[m.group(1)] = env[m.group(1)] | v if m.group(2) == '|' else env[m.group(1)] & v
            return
        Exec.simple(self, st, env)


def chops_or_die(per_ch, what):
    try:
        return encode(per_ch)
    except (ValueError, AssertionError) as e:
        raise SystemExit('%s: not channel-relative: %s' % (what, e))


def gen_table(out, name, comment, lines):
    out.append('/* %s */' % comment)
    out.append('const nvp_chop_t %s[] = {' % name)
    out.extend(lines)
    out.append('};')
    out.append('const unsigned %s_len = sizeof %s / sizeof %s[0];' % (name, name, name))
    out.append('')


def sleeps(ops):
    """Pauses over 255 ms (NVP_SLEEP's byte) as several."""
    out = []
    for op in ops:
        if op[0] == 'sleep' and op[1] > 250:
            ms = op[1]
            while ms > 0:
                out.append(('sleep', min(ms, 250)))
                ms -= 250
        else:
            out.append(op)
    return out


def whole_chip_rmw(ops):
    lines = []
    for op in sleeps(ops):
        if op[0] == 'rmw':
            raise SystemExit('whole-chip read-modify-write %r' % (op,))
    return whole_chip(sleeps(ops))


# ---- NVP6124 / NVP6124B ----------------------------------------------------
# NVP6124 (DEV_ID 0x84): HiSilicon's Hi3521A SDK V1.0.5.0, mpp/extdrv/nvp6124
# (Nextchip's driver 0.4.5, "NVP6124&NVP6114A Test Driver 2015.7.28"), as
# OpenIPC/openhisilicon kernel/nvp6124/hi3521a carries it (commit 30bfcf7;
# byte-identical to LyndonXu/Project mpp/extdrv/nvp6124, 10d5efd):
# nvp6124_{ntsc,pal}_common_init() and nvp6124_each_mode_setting().
# NVP6124B (DEV_ID 0x86): Rockchip's port of Nextchip's driver for it,
# rk3288-dev/android_kernel_firefly_rk3288 (9446799) drivers/media/platform/
# rk-cif/nvp6124/nvp6124b.c: nvp6124b_common_init() and
# nvp6124_each_mode_setting() with chip_id NVP6124B_R0_ID.
# The modes: the driver's NVP6124_VI_SD (960H), _720H (D1), _720P_2530,
# _720P_5060 and _1080P_2530 with its NTSC/PAL argument.

MODES_6124 = [
    ('cvbs_ntsc_d1', 'NVP6124_VI_720H', 0), ('cvbs_pal_d1', 'NVP6124_VI_720H', 1),
    ('cvbs_ntsc_960h', 'NVP6124_VI_SD', 0), ('cvbs_pal_960h', 'NVP6124_VI_SD', 1),
    ('ahd_720p30', 'NVP6124_VI_720P_2530', 0), ('ahd_720p25', 'NVP6124_VI_720P_2530', 1),
    ('ahd_720p60', 'NVP6124_VI_720P_5060', 0), ('ahd_720p50', 'NVP6124_VI_720P_5060', 1),
    ('ahd_1080p30', 'NVP6124_VI_1080P_2530', 0), ('ahd_1080p25', 'NVP6124_VI_1080P_2530', 1),
]


def port_reg(op):
    """Bank 1 0xC0-0xCF: the output ports, afe_set_port()'s."""
    return op[0] in ('w', 'rmw') and op[1] == 1 and 0xC0 <= op[2] <= 0xCF


def nibble_16(ops, ch):
    """Bank 2 0x16 + ch/2, the channel's nibble: the drivers write 0 for SD
    and 5 for HD there; the C driver writes it (its step is ch/2, which
    nvp_chop_t has not). Returns the value and the ops without it."""
    rest, nib = [], None
    for op in ops:
        if op[0] == 'rmw' and op[1] == 2 and op[2] == 0x16 + ch // 2:
            sh = 4 * (ch % 2)
            assert op[3] | op[4] == 0x0F << sh, op
            nib = op[4] >> sh
            continue
        rest.append(op)
    assert nib is not None
    return nib, rest


def gen_6124(sdkdir, rkdir):
    out = ["""/* SPDX-License-Identifier: GPL-3.0-or-later */
/* afe_nvp6124_seq.c — GENERATED by scripts/afe/nvp_vendor.py; do not edit.
 *
 * NVP6124 and NVP6124B set-ups as facts (bank, register, value, order,
 * pauses). NVP6124: HiSilicon's Hi3521A SDK V1.0.5.0 driver (mpp/extdrv/
 * nvp6124, Nextchip's 0.4.5; OpenIPC/openhisilicon kernel/nvp6124/hi3521a,
 * 30bfcf7). NVP6124B: Rockchip's port of Nextchip's driver for it
 * (rk3288-dev/android_kernel_firefly_rk3288 9446799, drivers/media/
 * platform/rk-cif/nvp6124/nvp6124b.c). The common tables are whole-chip;
 * a channel's mode is in nvp_chop_t's channel-relative form (afe_nvp.h).
 * Left out: the output ports (bank 1 0xC0-0xCF, afe_set_port()'s), the
 * coax set-up (init_acp, acp_each_setting) and bank 2 0x16+ch/2's nibble
 * (written by afe_nvp6124.c; its step is ch/2). */
#include "afe_nvp.h"
"""]
    # ---- NVP6124, the SDK ----
    texts = [open(os.path.join(sdkdir, f), 'rb').read().decode('gbk', 'replace').replace('\r', '')
             for f in ('nvp6124.h', 'video.h', 'nvp6124_reg.h', 'video.c')]
    nib = {}

    def sdk():
        x = Exec2(texts, 'I2CWriteByte', 'I2CReadByte', 'nvp6124_write_table',
                  ignore=('init_acp', 'acp_each_setting', 'audio_init'))
        x.consts['nvp6124_cnt'] = 1
        x.arrays['chip_id'] = [0x84]
        x.arrays['nvp6124_slave_addr'] = [0x60]
        x.arrays['chipon297MHz'] = [0]
        body = x.func('nvp6124_each_mode_setting')[1]
        i = body.index('switch(chmode[ch])')
        depth, j = 0, body.index('{', i)
        for j in range(body.index('{', i), len(body)):
            depth += {'{': 1, '}': -1}.get(body[j], 0)
            if depth == 0:
                break
        x.add('void nvp6124_mode_harness(unsigned char ch, unsigned char vformat, unsigned char chm)\n{\n'
              + body[i:j + 1].replace('chmode[ch]', 'chm') + '\n}\n')
        return x

    for std, fn in (('ntsc', 'nvp6124_ntsc_common_init'), ('pal', 'nvp6124_pal_common_init')):
        x = sdk()
        x.call(fn)
        gen_table(out, 'nvp6124_seq_common_' + std,
                  '%s() (video.c): banks 0-4 and 9-B, nvp6124_system_init()' % fn,
                  whole_chip_rmw([op for op in x.ops if not port_reg(op)]))
    for name, mode, vfmt in MODES_6124:
        per = []
        for ch in range(4):
            x = sdk()
            x.bank = None
            x.call('nvp6124_mode_harness', (ch, vfmt, x.consts[mode]))
            n, ops = nibble_16([op for op in x.ops if not port_reg(op)], ch)
            nib.setdefault(name, n)
            assert nib[name] == n
            per.append(ops)
        gen_table(out, 'nvp6124_seq_' + name, 'nvp6124_each_mode_setting(): %s, %s; bank 2 nibble %d'
                  % (mode, 'PAL' if vfmt else 'NTSC', nib[name]), c_ops(chops_or_die(per, name)))

    # ---- NVP6124B, Rockchip's ----
    rk = [open(os.path.join(rkdir, f), 'rb').read().decode('utf-8', 'replace').replace('\r', '')
          for f in ('video.h', 'coax_protocol.h', 'nvp6124_reg.h', 'nvp6124b.c')]

    def rkx():
        x = Exec2(rk, 'nvp_i2c_write', 'nvp_i2c_read', 'nvp6124_write_table', addr_arg=False,
                  ignore=('init_acp', 'acp_each_setting', 'mdelay_unused'))
        x.consts['chip_id'] = 0x86
        x.consts['nvp'] = 0
        return x

    x = rkx()
    x.call('nvp6124b_common_init', (0,))
    ops = [('sleep', op[1]) if op[0] == 'sleep' else op for op in x.ops if not port_reg(op)]
    gen_table(out, 'nvp6124b_seq_common', 'nvp6124b_common_init(): banks 0-4 and 9-B, the system init',
              whole_chip_rmw(ops))
    for name, mode, vfmt in MODES_6124:
        per = []
        for ch in range(4):
            x = rkx()
            x.bank = None
            x.call('nvp6124_each_mode_setting', (0, ch, vfmt, x.consts[mode]))
            n, o = nibble_16([op for op in x.ops if not port_reg(op)], ch)
            assert n == nib[name], (name, n)
            per.append(o)
        gen_table(out, 'nvp6124b_seq_' + name, 'nvp6124_each_mode_setting() for NVP6124B_R0_ID: %s, %s'
                  % (mode, 'PAL' if vfmt else 'NTSC'), c_ops(chops_or_die(per, 'B ' + name)))
    return '\n'.join(out).rstrip() + '\n'


# ---- TP2823 ------------------------------------------------------------------
# Source: HiSilicon's Hi3521A SDK V1.0.5.0, mpp/extdrv/tp2823 (Techpoint's
# "TP2802 Linux Module" 0.3.4 by Jay Guillory; OpenIPC/openhisilicon
# kernel/tp2823/hi3521a, 30bfcf7; byte-identical to LyndonXu/Project
# mpp/extdrv/tp2823, 10d5efd). Its register page is 0x40 (0-3 a channel's,
# 4 all four, 0x10 the second PTZ bank). What it does:
#  - module load: tp2802_comm_init() for the TP2823 (BT.656/1120 header,
#    common values, TP282x_output() for its `output` parameter, channel
#    IDs, the PTZ lines of both banks, TX/RX on; its audio left out here),
#    tp2802_set_video_mode(mode 720P25, all channels), then a PLL reset
#    (0x44 bit 6, 10 ms), an ADC reset (0x3B 0x33, 0x03) and a soft reset
#    (0x06 bit 7);
#  - its watchdog thread, per channel with a signal (page = the channel):
#    TVI (CVSTD < 6, "V1") tp2802_set_video_mode(), tp282x_SYSCLK_V1(),
#    TP2823_V1_DataSet(); SD TP2823_{PAL,NTSC}_DataSet() (channel 3 also
#    0x0D 1/0), tp282x_SYSCLK_V2(). "V2" 720P (CVSTD 0x0C/0x0D) is left out.
# `output`: MUX_1CH 0 (148.5 MHz, a channel a port), MUX_2CH 1 (two a port
# at 148.5 MHz), DDR_2CH 2 (two at 297 MHz on both edges of 148.5).

TP_OUTPUTS = [('1ch', 0), ('2ch', 1), ('ddr', 2)]
TP_FMTS = [('tvi_720p30', 'TP2802_720P30'), ('tvi_720p25', 'TP2802_720P25'),
           ('tvi_1080p30', 'TP2802_1080P30'), ('tvi_1080p25', 'TP2802_1080P25'),
           ('cvbs_ntsc_960h', 'TP2802_NTSC'), ('cvbs_pal_960h', 'TP2802_PAL')]


def seq_lines(ops):
    lines = []
    for op in sleeps(ops):
        if op[0] == 'sleep':
            lines.append('    AFE_SEQ_SLEEP(%d),' % op[1])
        elif op[0] == 'w':
            lines.append('    { AFE_SEQ_W, 0x%02X, 0x%02X, 0xFF, 0x%02X },' % op[1:])
        else:
            bank, reg, clr, st = op[1:]
            lines.append('    { AFE_SEQ_RMW, 0x%02X, 0x%02X, 0x%02X, 0x%02X },' % (bank, reg, clr | st, st))
    return lines


def gen_tp2823(sdkdir):
    texts = [open(os.path.join(sdkdir, f), 'rb').read().decode('gbk', 'replace').replace('\r', '')
             for f in ('tp2823.h', 'tp2823_def.h', 'tp2823.c')]
    out = ["""/* SPDX-License-Identifier: GPL-3.0-or-later */
/* afe_tp2823_seq.c — GENERATED by scripts/afe/nvp_vendor.py; do not edit.
 *
 * TP2823 set-ups as facts (page, register, value or bits, order,
 * pauses), from HiSilicon's Hi3521A SDK V1.0.5.0 driver (mpp/extdrv/
 * tp2823, Techpoint's "TP2802 Linux Module" 0.3.4; OpenIPC/openhisilicon
 * kernel/tp2823/hi3521a, 30bfcf7): the module's load (tp2802_comm_init(),
 * tp2802_set_video_mode(), the PLL, ADC and soft resets; audio left out)
 * and what its watchdog writes when a channel's format is found, for
 * each of its `output` modes (1ch: MUX_1CH, 2ch: MUX_2CH, ddr: DDR_2CH)
 * and each channel. The page register is 0x40. */
#include "afe_nvp.h"
"""]

    def tx(output):
        x = Exec2(texts, 'tp28xx_byte_write', 'tp28xx_byte_read', 'tp2802_write_table',
                  ignore=('TP2823_Audio_DataSet',), bank_reg=0x40)
        x.consts['output'] = output
        x.arrays['id'] = [x.consts['TP2823']]
        x.arrays['tp2802_i2c_addr'] = [0x88]
        return x

    def table(name, comment, ops):
        out.append('/* %s */' % comment)
        out.append('const afe_seq_t %s[] = {' % name)
        out.extend(seq_lines(ops))
        out.append('};')
        out.append('const unsigned %s_len = sizeof %s / sizeof %s[0];' % (name, name, name))
        out.append('')

    for oname, oval in TP_OUTPUTS:
        x = tx(oval)
        x.call('tp2802_comm_init', (0,))
        x.call('tp2802_set_video_mode', (0x88, x.consts['TP2802_720P25'], 4))
        # tp2802_module_init(), after the mode: PLL reset (0x44 bit 6 for
        # 10 ms, then the value read before), ADC reset on all four
        # channels, soft reset (0x06 bit 7).
        x.ops += [('rmw', x.bank, 0x44, 0, 0x40), ('sleep', 10), ('rmw', x.bank, 0x44, 0x40, 0)]
        x.bank = 4
        x.ops += [('w', 4, 0x3B, 0x33), ('w', 4, 0x3B, 0x03), ('rmw', 4, 0x06, 0, 0x80)]
        table('tp2823_seq_init_' + oname, 'module load, output %s: tp2802_comm_init(), mode 720P25 on all, resets'
              % oname, x.ops)
        for fname, mode in TP_FMTS:
            for ch in range(4):
                x = tx(oval)
                x.call('tp2802_set_reg_page', (0x88, ch))
                m = x.consts[mode]
                if mode in ('TP2802_PAL', 'TP2802_NTSC'):
                    x.call('TP2823_PAL_DataSet' if mode == 'TP2802_PAL' else 'TP2823_NTSC_DataSet', (0x88,))
                    if ch == 2:
                        x.ops.append(('w', x.bank, 0x0D, 1 if mode == 'TP2802_PAL' else 0))
                    x.call('tp282x_SYSCLK_V2', (0x88, ch))
                    what = 'TP2823_%s_DataSet(), tp282x_SYSCLK_V2()' % mode[7:]
                else:
                    x.call('tp2802_set_video_mode', (0x88, m, ch))
                    x.call('tp282x_SYSCLK_V1', (0x88, ch))
                    x.call('TP2823_V1_DataSet', (0x88,))
                    what = 'tp2802_set_video_mode(%s), tp282x_SYSCLK_V1(), TP2823_V1_DataSet()' % mode
                table('tp2823_seq_%s_%s_%d' % (fname, oname, ch), 'channel %d, output %s: %s' % (ch, oname, what),
                      x.ops)
    return '\n'.join(out).rstrip() + '\n'


HEADER = """/* SPDX-License-Identifier: GPL-3.0-or-later */
/* afe_nvp6134_seq.c — GENERATED by scripts/afe/nvp_vendor.py; do not edit.
 *
 * The NVP6134C's per-channel set-up sequences: the register writes
 * Nextchip's NVP6134(B/C) driver makes for each channel mode, as facts
 * (bank, register, value, order), in the channel-relative form of
 * nvp_chop_t (afe_nvp.h), written for channel 0. Source: OpenIPC/
 * openhisilicon kernel/nvp6134c (nvp6134_ex_170306, commit 396a491),
 * video.c nvp6134_set_chnmode() -> nvp6134_set_common_value(),
 * nvp6134_setchn_*() and eq.c eq_init_each_format(); the A-CP (coax)
 * set-up between them is left out. */
#include "afe_nvp.h"
"""


def board():
    """The Xiongmai board: module load (1080P no-video on every channel),
    then vigil's 720P25 on every channel. Registers it leaves set that a
    720P25 set-up alone does not write."""
    def apply(state, ops):
        for op in ops:
            if op[0] == 'w':
                state[(op[1], op[2])] = op[3]
    b, o = {}, {}
    for ch in range(4):
        apply(b, run(ch, 1, 0x24))
    for ch in range(4):
        apply(b, run(ch, 1, 0x10))
        apply(o, run(ch, 1, 0x10))
    for k in sorted(b):
        if k not in o:
            print('left by no-video: bank %02X reg %02X = %02X' % (k[0], k[1], b[k]))


if __name__ == '__main__':
    D = sys.argv[1]
    if sys.argv[2] == 'c6114':
        sys.stdout.write(gen_6114(D))
        sys.exit(0)
    if sys.argv[2] == 'c19xx':
        sys.stdout.write(gen_19xx(D))
        sys.exit(0)
    if sys.argv[2] == 'c6124':
        sys.stdout.write(gen_6124(D, sys.argv[3]))
        sys.exit(0)
    if sys.argv[2] == 'ctp2823':
        sys.stdout.write(gen_tp2823(D))
        sys.exit(0)
    if sys.argv[2] == 'c6158':
        sys.stdout.write(gen_6158(D))
        sys.exit(0)
    src = Src([os.path.join(D, f) for f in ('video.c', 'eq.c', 'video.h')])
    if sys.argv[2] == 'c':
        print(HEADER)
        print(gen_c())
    elif sys.argv[2] == 'dump':
        mode, vfmt, ch = (int(a, 0) for a in sys.argv[3:6])
        for op in run(ch, vfmt, mode):
            print(fmt(op))
    elif sys.argv[2] == 'board':
        board()
