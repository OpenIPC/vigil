// SPDX-License-Identifier: GPL-3.0-or-later
// groups.js: Storage > Disk groups (docs/web.md "Settings"), the screen's
// Disk Groups page: the groups (added, renamed, deleted), the group of each
// disk, array and share recorded onto (record_targets[].group) and its size
// limit (record_targets[].size_gb), and per
// channel the group of its main stream, its sub-stream and its snapshots,
// and its copy (record_groups[].cameras, sub, snap), every channel the
// platform has, one without a camera dimmed. Unset in the file is shown as
// the recorder takes it: a main stream in the first group, a sub-stream
// beside its main stream, snapshots in the first group.
'use strict';
(function () {
  const { h, icon } = VG;
  const NAME = /^[A-Za-z0-9_-]{1,23}$/;
  const COLS = ['main', 'sub', 'snap'];

  function bits(s) {
    if (s === 'all') return () => true;
    const set = new Set(String(s || '').split(/[ ,]+/).filter((x) => x).map(Number));
    return (ch) => set.has(ch);
  }

  async function page(pane) {
    const [targets, groups, cams] = await Promise.all([VG.get('/config/record_targets'), VG.get('/config/record_groups'),
      VG.get('/config/cameras')]);
    pane.appendChild(h('p.lead', 'Each channel\'s main stream, sub-stream and snapshots go to a group\'s disks: the video to the disk ' +
      'with the most room, the oldest of the group making room when all are full; snapshots beside the group\'s recordings. ' +
      'A group whose disks are all redundant keeps a second copy of the channels set to it (Copy).'));
    if (!targets.length) {
      pane.appendChild(h('p.muted', 'No disk or share is set to Record yet: set one to Record in the Disk Manager on the recorder. ' +
        'With two or more, the channels can be put in groups, each recording onto its own disks.'));
      return null;
    }
    // every channel the platform has, as the screen's (a setting can be made before its camera)
    const st = VG.status || {};
    const n = Math.max((st.platform && st.platform.max_channels) || 0, (st.channels && st.channels.length) || 0, cams.length, 1);
    const hasCam = (ch) => !!(cams[ch - 1] && cams[ch - 1].protocol);

    // The groups: the record targets' first (the first is where a channel of no group records).
    const names = [];
    const index = (nm) => { nm = nm || 'main'; let i = names.indexOf(nm); if (i < 0 && names.length < 8) { names.push(nm); i = names.length - 1; } return i < 0 ? 0 : i; };
    for (const pass of [0, 1])
      for (const t of targets) if (pass === (t.role === 'redundant' || t.role === 'read-only' ? 1 : 0)) index(t.group);
    const tgroup = targets.map((t) => index(t.group));
    const tsize = targets.map((t) => t.size_gb || 0);
    const lists = groups.map((g) => ({ i: index(g.name), main: bits(g.cameras), sub: bits(g.sub), snap: bits(g.snap) }));
    if (!names.length) index('main');
    const redundant = (gi) => {
      const mine = targets.filter((t, k) => tgroup[k] === gi && t.role !== 'read-only');
      return mine.length > 0 && mine.every((t) => t.role === 'redundant');
    };
    const kind = (copy) => names.map((_, i) => i).filter((i) => redundant(i) === copy);
    const sel = { main: [], sub: [], snap: [], copy: [] };
    for (let ch = 1; ch <= n; ++ch)
      for (const l of lists) {
        const copy = redundant(l.i);
        for (const k of COLS) {
          if (!l[k](ch)) continue;
          const col = copy ? (k === 'main' ? 'copy' : null) : k;
          if (col && sel[col][ch - 1] == null) sel[col][ch - 1] = l.i;
        }
      }
    function fix() {
      const rec = kind(false);
      for (let c = 0; c < n; ++c) {
        for (const k of COLS) {
          const v = sel[k][c];
          // snapshots in no group go where they went before groups (Default): not made a group's here
          if (k === 'snap') { if (v != null && (v >= names.length || redundant(v))) sel.snap[c] = null; continue; }
          if (v == null || v >= names.length || redundant(v)) sel[k][c] = rec.length ? (k === 'sub' && sel.main[c] != null ? sel.main[c] : rec[0]) : null;
        }
        if (sel.copy[c] != null && (sel.copy[c] >= names.length || !redundant(sel.copy[c]))) sel.copy[c] = null;
      }
    }
    fix();

    const body = h('div');
    pane.appendChild(body);
    function draw() {
      body.textContent = '';
      // Groups: a name each, Delete asked first.
      const gt = h('tbody', names.map((nm, gi) => {
        const disks = targets.filter((t, k) => tgroup[k] === gi && t.role !== 'read-only').map((t) => t.id);
        const inp = h('input', { value: nm, maxlength: 23, spellcheck: 'false', autocapitalize: 'none' });
        inp.onchange = () => {
          const v = inp.value.trim();
          if (!NAME.test(v) || names.some((x, k) => k !== gi && x === v)) {
            VG.toast('A group\'s name: letters, digits, - and _, not another group\'s', 'bad');
            inp.value = names[gi];
            return;
          }
          names[gi] = v;
          draw();
        };
        const del = h('button.danger', { type: 'button', on: { click: async () => {
          if (names.length < 2) { VG.toast('The last group stays: every disk recorded onto is in one', 'bad'); return; }
          const ok = await VG.ask({ title: 'Delete the group ' + names[gi] + '?', yes: 'Delete',
            body: h('p', 'Its disks go into ' + names[gi === 0 ? 1 : 0] + ', and the channels set to it record into the first group (once saved). The video already recorded stays.') });
          if (!ok) return;
          tgroup.forEach((g, k) => { tgroup[k] = g === gi ? 0 : g > gi ? g - 1 : g; });
          for (const k of Object.keys(sel)) sel[k] = sel[k].map((v) => (v === gi ? (k === 'copy' ? null : 0) : v != null && v > gi ? v - 1 : v));
          names.splice(gi, 1);
          fix();
          draw();
        } } }, VG.icon('trash'), 'Delete');
        return h('tr', h('td', inp), h('td.muted', disks.length ? disks.join(', ') + (redundant(gi) ? ' (a copy)' : '') : 'No disk: what is set to it is not recorded'), h('td', del));
      }));
      const add = h('button', { type: 'button', on: { click: () => {
        if (names.length >= 8) { VG.toast('At most 8 groups', 'bad'); return; }
        let k = names.length + 1;
        while (names.includes('group' + k)) ++k;
        names.push('group' + k);
        draw();
      } } }, icon('plus'), ' Add group');
      body.appendChild(h('h4', 'Groups'));
      body.appendChild(h('div.scroll', h('table.t', h('thead', h('tr', h('th', 'Name'), h('th', 'Disks'), h('th'))), gt)));
      body.appendChild(h('div.acts', add));

      // Disks and shares: each record target's group and size limit
      // (record_targets[].size_gb: for a share or a disk that holds other things too).
      const opts = (list, none) => (none ? [h('option', { value: '' }, none)] : []).concat(list.map((i) => h('option', { value: String(i) }, names[i])));
      body.appendChild(h('h4', 'Disks and shares'));
      body.appendChild(h('div.scroll', h('table.t', h('thead', h('tr', h('th', 'Disk or share'), h('th', 'Group'), h('th', 'Size limit (GB)'))),
        h('tbody', targets.map((t, k) => {
          if (t.role === 'read-only') return h('tr', h('td', t.id + ' (read-only)'), h('td.muted', 'playback only: in no group'), h('td'));
          const s = h('select', opts(names.map((_, i) => i)));
          s.value = String(tgroup[k]);
          s.onchange = () => { tgroup[k] = Number(s.value); fix(); draw(); };
          const lim = h('input', { type: 'number', min: 0, max: 1000000, step: 1, value: String(tsize[k]), dataset: { target: t.id },
            title: '0: no limit (all of it but a reserve)' });
          lim.onchange = () => { const v = Math.max(0, Math.floor(Number(lim.value) || 0)); tsize[k] = v; lim.value = String(v); };
          return h('tr', h('td', t.id + ' (' + t.role + ')'), h('td', s), h('td', lim));
        })))));
      body.appendChild(h('p.muted', 'Size limit: the most its recordings take there, for a share or a disk that holds other things too; '
        + '0: no limit (all of it but a reserve). Lowered below what they take now, the space is given back at once: the video in '
        + 'the part cut off is deleted.'));

      // Channels: a group per stream and the snapshots, the copy when there is a copy group.
      const rec = kind(false), copies = kind(true);
      const cols = copies.length ? ['main', 'sub', 'snap', 'copy'] : ['main', 'sub', 'snap'];
      const heads = { main: 'Main stream', sub: 'Sub-stream', snap: 'Snapshots', copy: 'Copy' };
      const selects = {};
      body.appendChild(h('h4', 'Channels'));
      body.appendChild(h('div.scroll', h('table.t', h('thead', h('tr', h('th', 'Channel'), cols.map((k) => h('th', heads[k])))),
        h('tbody', Array.from({ length: n }, (_, c) => h('tr', { class: hasCam(c + 1) ? '' : 'muted' },
          h('td', { class: hasCam(c + 1) ? '' : 'muted' }, 'CAM' + (c + 1)),
          cols.map((k) => {
            const s = h('select', { dataset: { ch: String(c + 1), col: k } },
              opts(k === 'copy' ? copies : rec, k === 'copy' ? 'None' : k === 'snap' ? 'Default' : null));
            s.value = sel[k][c] == null ? '' : String(sel[k][c]);
            s.onchange = () => {
              const v = s.value === '' ? null : Number(s.value), old = sel[k][c];
              sel[k][c] = v;
              // the sub-stream and snapshots go along with the main stream where they were with it
              if (k === 'main')
                for (const o of ['sub', 'snap'])
                  if (old != null && sel[o][c] === old) { sel[o][c] = v; selects[o + c].value = v == null ? '' : String(v); }
            };
            selects[k + c] = s;
            return h('td', s);
          })))))));
    }
    draw();

    const list = (col, gi) => {
      const chs = [];
      for (let c = 0; c < n; ++c) if (sel[col][c] === gi) chs.push(c + 1);
      return chs.length && chs.length === n ? 'all' : chs.join(',');
    };
    pane.appendChild(VG.saveBar(async () => {
      const t = targets.map((x, k) => (x.role === 'read-only' ? x : Object.assign({}, x, { group: names[tgroup[k]], size_gb: tsize[k] })));
      let r = await VG.api('PUT', '/config/record_targets', t);
      if (r.ok) {
        const g = names.map((nm, gi) => {
          const copy = redundant(gi);
          // a copy group copies both streams of the channels set to it
          return { name: nm, cameras: list(copy ? 'copy' : 'main', gi), sub: list(copy ? 'copy' : 'sub', gi), snap: copy ? '' : list('snap', gi) };
        });
        r = await VG.api('PUT', '/config/record_groups', g);
        // the groups refused: the disks' groups back as they were, not half of the change
        if (!r.ok) await VG.api('PUT', '/config/record_targets', targets);
      }
      if (!r.ok) { VG.toast('Not saved: ' + ((r.data && r.data.errors && r.data.errors[0] && r.data.errors[0].message) || VG.why(r)), 'bad'); return; }
      VG.toast('Saved', 'ok');
      VG.route();
    }, () => VG.route()));
    return null;
  }

  VG.subpage({ group: 'storage', id: 'groups', title: 'Disk Groups', perm: 'storage', render: page, order: 60, icon: 'storage' });
})();
