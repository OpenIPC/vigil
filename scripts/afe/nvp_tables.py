#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Register tables out of a Nextchip datasheet converted to Markdown.

The datasheets give whole-chip register values in two shapes: the register
map, one row per register with its bit fields and a value per column
(Def./NT/PAL or Def./30P/25P), and "recommended setting" grids, sixteen
registers per row. Copying those by hand is where transcription errors
come from, so src/platform/afe/afe_nvp_tables.c is generated from them:

    nvp_tables.py dump  <chip.md>                 # every row, for reading
    nvp_tables.py c     <md dir> > afe_nvp_tables.c

The Markdown carries `<!-- page N -->` markers (PDF page numbers); every
emitted table says the section and pages it came from.
"""
import json
import os
import re
import sys

PAGE = re.compile(r'<!--\s*page\s+(\d+)\s*-->')
HEX = re.compile(r'^0x([0-9A-Fa-f]{1,2})$')
BANK = re.compile(r'^BANK\s*(\d+)$', re.I)


def cells(line):
    return [c.strip() for c in line.strip().strip('|').split('|')]


def parse(path):
    """Rows of every register table: dicts with kind, bank, addr, page,
    section, and either cols (column name -> value or None) for a
    register-map row or vals (16 values) for a grid row."""
    rows = []
    page = 0
    section = ''
    header = None
    last_bank = None
    with open(path, encoding='utf-8') as f:
        for line in f:
            m = PAGE.search(line)
            if m:
                page = int(m.group(1))
                continue
            if line.startswith('#'):
                section = line.strip('# \n')
                continue
            if not line.startswith('|'):
                continue
            c = cells(line)
            if c and c[0].startswith('ADDRESS'):
                if '[7]' in c or '[3]' in c:
                    i = c.index('Def.')
                    header = ('map', c[i:])
                elif c[0] != 'ADDRESS':
                    header = None      # a register detail table: not values
                elif c[1] == 'ADDRESS' and c[2] == 'ADDRESS':
                    header = ('grid3', None)
                elif c[2] == '0x00':
                    header = ('grid2', None)
                else:
                    header = None
                continue
            if header is None or set(line.strip()) <= set('|-'):
                continue
            b = BANK.match(c[0].replace(' ', ''))
            bank = int(b.group(1)) if b else last_bank
            # A grid row can stand for two blocks ("0x10<br>/<br>0x90": the
            # NVP1918C's channels 1-4 and 5-8).
            addrs = [a.strip() for a in c[1].split('<br>/<br>')] if len(c) >= 3 else []
            if bank is None or not addrs or not all(HEX.match(a) for a in addrs):
                continue
            last_bank = bank
            for a in addrs:
                rows.extend(row(header, bank, int(a, 16), page, section, c))

    return rows


def row(header, bank, addr, page, section, c):
    kind, names = header
    if kind == 'map':
        cols = {}
        for n, v in zip(names, c[-len(names):]):
            hm = HEX.match(v)
            cols[n.rstrip('.')] = int(hm.group(1), 16) if hm else None
        fields = [x for x in c[2:-len(names)] if x]
        yield dict(kind='map', bank=bank, addr=addr, page=page,
                   section=section, fields=fields, cols=cols)
        return
    label, v = (c[2], c[3:]) if kind == 'grid3' else (None, c[2:])
    vals = []
    for x in v[:16]:
        hm = HEX.match(x)
        vals.append(int(hm.group(1), 16) if hm else None)
    yield dict(kind='grid', bank=bank, addr=addr, page=page,
               section=section, label=label, vals=vals)


def grid(rows, section_prefix, label=None):
    """{(bank, reg): (value, page)} from the grids under a section."""
    out = {}
    for r in rows:
        if r['kind'] != 'grid' or not r['section'].startswith(section_prefix):
            continue
        if label is not None and r['label'] != label:
            continue
        for i, v in enumerate(r['vals']):
            if v is not None:
                out[(r['bank'], r['addr'] + i)] = (v, r['page'])
    return out


def regmap(rows, col, section_prefix=None):
    """{(bank, reg): (value, page)} from the register-map rows' column."""
    out = {}
    for r in rows:
        if r['kind'] != 'map' or (section_prefix and not r['section'].startswith(section_prefix)):
            continue
        v = r['cols'].get(col)
        if v is not None:
            out[(r['bank'], r['addr'])] = (v, r['page'])
    return out


def grid_map(rows, col, bank_reserved_prefix):
    """The 6114-style reserved grids carry Def/30P/25P as the row label."""
    out = {}
    for r in rows:
        if r['kind'] == 'grid' and r['label'] == col and r['section'].startswith(bank_reserved_prefix):
            for i, v in enumerate(r['vals']):
                if v is not None:
                    out[(r['bank'], r['addr'] + i)] = (v, r['page'])
    return out


def pages(t):
    p = sorted({pg for _, pg in t.values()})
    return 'p%d' % p[0] if len(p) == 1 else 'p%d-p%d' % (p[0], p[-1])


def emit(name, t, src, out):
    # 0xFF is the bank select itself: the writer sets banks, never the table.
    items = sorted((k, v) for k, v in t.items() if k[1] != 0xFF)
    out.append('/* %s, %s */' % (src, pages(t)))
    out.append('const afe_reg_t %s[] = {' % name)
    line = '   '
    for (bank, reg), (val, _) in items:
        ent = ' {%d, 0x%02X, 0x%02X},' % (bank, reg, val)
        if len(line) + len(ent) > 96:
            out.append(line)
            line = '   '
        line += ent
    out.append(line)
    out.append('};')
    out.append('const unsigned %s_len = sizeof %s / sizeof %s[0];' % (name, name, name))
    out.append('')


def generate(mddir):
    out = ['/* SPDX-License-Identifier: GPL-3.0-or-later */',
           '/* afe_nvp_tables.c — register values from the Nextchip datasheets.',
           ' *',
           ' * GENERATED by scripts/afe/nvp_tables.py from the datasheets converted',
           ' * to Markdown; do not edit by hand, regenerate. Each table names the',
           ' * section and the PDF pages it was read from. Bank-select writes',
           ' * (0xFF) are left out: the writer selects banks itself. */',
           '#include "afe_nvp.h"', '']
    r = parse(os.path.join(mddir, 'nvp1914.md'))
    emit('nvp1914_ntsc', grid(r, '9.1'), 'NVP1914 9.1 NTSC Recommended Register Setting', out)
    emit('nvp1914_pal', grid(r, '9.2'), 'NVP1914 9.2 PAL Recommended Register Setting', out)
    emit('nvp1914_ntsc_960h', grid(r, '9.4', 'H960'), 'NVP1914 9.4 H960 (NTSC)', out)
    emit('nvp1914_ntsc_720h', grid(r, '9.4', 'SH720'), 'NVP1914 9.4 SH720 (NTSC)', out)
    emit('nvp1914_pal_960h', grid(r, '9.5', 'H960'), 'NVP1914 9.5 H960 (PAL)', out)
    emit('nvp1914_pal_720h', grid(r, '9.5', 'SH720'), 'NVP1914 9.5 SH720 (PAL)', out)
    r = parse(os.path.join(mddir, 'nvp1918.md'))
    emit('nvp1918_ntsc', grid(r, '9.1'), 'NVP1918 9.1 NTSC Recommended Register Setting', out)
    emit('nvp1918_pal', grid(r, '9.2'), 'NVP1918 9.2 PAL Recommended Register Setting', out)
    emit('nvp1918_ntsc_960h', grid(r, '9.4', 'H960'), 'NVP1918 9.4 H960 (NTSC)', out)
    emit('nvp1918_ntsc_720h', grid(r, '9.4', 'SH720'), 'NVP1918 9.4 SH720 (NTSC)', out)
    emit('nvp1918_pal_960h', grid(r, '9.5', 'H960'), 'NVP1918 9.5 H960 (PAL)', out)
    emit('nvp1918_pal_720h', grid(r, '9.5', 'SH720'), 'NVP1918 9.5 SH720 (PAL)', out)
    r = parse(os.path.join(mddir, 'nvp1918c.md'))
    emit('nvp1918c_ntsc', grid(r, '8.1'), 'NVP1918C 8.1 NTSC Recommended Register Setting', out)
    emit('nvp1918c_pal', grid(r, '8.2'), 'NVP1918C 8.2 PAL Recommended Register Setting', out)
    emit('nvp1918c_960h', grid(r, '8.4', 'H960'), 'NVP1918C 8.4 H960', out)
    emit('nvp1918c_720h', grid(r, '8.4', 'SH720'), 'NVP1918C 8.4 SH720', out)
    r = parse(os.path.join(mddir, 'nvp6114.md'))
    for col, nm in (('Def', 'def'), ('30P', '30p'), ('25P', '25p')):
        t = regmap(r, col)
        t.update(grid_map(r, col, 'Reserved BANK'))
        emit('nvp6114_' + nm, t, 'NVP6114 6. Register Description, column %s' % col, out)
    return '\n'.join(out)


def main():
    if len(sys.argv) != 3 or sys.argv[1] not in ('dump', 'c'):
        sys.exit(__doc__)
    if sys.argv[1] == 'dump':
        for row in parse(sys.argv[2]):
            print(json.dumps(row))
    else:
        print(generate(sys.argv[2]))


if __name__ == '__main__':
    main()
