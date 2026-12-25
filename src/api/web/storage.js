// SPDX-License-Identifier: GPL-3.0-or-later
// storage.js: the Storage screen's pages (docs/web.md "Settings"), as the
// screen's (ui_set_storage.c): Basic, Schedule, Record Mode, Disk Manager,
// RAID, Disk Quota, Disk Maintenance, Network Storage. Disk Groups is
// groups.js.
'use strict';
(function () {
  const { h, icon } = VG;
  // settings.js's helpers
  const { DAYS, DAY_NAMES, EVS, KINDS, OFF, S, chanPick, chanTicks, channelList, chansSet, chansText, choice, gb, kv, objForm, row, saveBar, sectionPage, sections, showErrors, title } = VG.set;

  // Storage > Disk Quota, as the screen's (ui_set_storage.c): the quotas
  // listed, Edit opening one in place (its channel buttons, the main and
  // sub-streams' size and days), Remove asked first; Done keeps it on the
  // page, Save writes the page.
  async function quotaPage(pane) {
    const s = (await sections()).quota;
    const ch = await channelList();
    let items = await VG.get('/config/quota');
    const hasSub = s.fields.some((f) => f.key === 'sub_max_gb');
    const box = h('div');
    pane.appendChild(box);
    const limit = (gb, days) => (gb && days ? T('{0} GB, {1} days', gb, days) : gb ? T('{0} GB', gb) : days ? T('{0} days', days) : T('no limit'));
    const fresh = () => { let k = items.length + 1; while (items.some((x) => x.name === 'quota' + k)) ++k;
      const o = {}; for (const f of s.fields) o[f.key] = f.default; o.name = 'quota' + k; o.cameras = ''; return o; };
    function list() {
      box.textContent = '';
      box.appendChild(h('h4', T('Quotas')));
      if (!items.length) box.appendChild(h('p.muted', T('No quotas: every channel may use the whole disk.')));
      else box.appendChild(h('div.scroll', h('table.t', h('thead', h('tr', [T('Name'), T('Channels'), T('Main streams')].concat(hasSub ? [T('Sub-streams')] : []).concat(['']).map((x) => h('th', x)))),
        h('tbody', items.map((q, i) => h('tr', h('td', q.name), h('td' + (q.cameras ? '' : '.muted'), q.cameras ? (q.cameras === 'all' ? T('all') : q.cameras) : T('none')),
          h('td', limit(q.max_gb, q.max_days)), hasSub ? h('td', limit(q.sub_max_gb, q.sub_max_days)) : null,
          h('td', h('button', { type: 'button', on: { click: () => edit(i, false) } }, icon('pencil'), T(' Edit')), ' ',
            h('button.danger', { type: 'button', on: { click: async () => {
              if (!await VG.ask({ title: T('Remove the quota {0}?', q.name), yes: T('Remove'), body: h('p', T('Its channels are then limited only by the disk (once saved).')) })) return;
              items.splice(i, 1);
              list();
            } } }, icon('trash'), T(' Remove')))))))));
      box.appendChild(h('div.acts', h('button', { type: 'button', on: { click: () => { items.push(fresh()); edit(items.length - 1, true); } } }, icon('plus'), T(' Add quota'))));
    }
    function edit(i, isNew) {
      const q = Object.assign({}, items[i]);
      box.textContent = '';
      box.appendChild(h('h4', isNew ? T('New quota') : q.name));
      const name = h('input', { value: q.name, maxlength: 23, spellcheck: 'false' });
      const on = chansSet(q.cameras, ch.n);
      const btns = h('span.chpick');
      for (let c = 0; c < ch.n; ++c) {
        const b = h('button' + (on.has(c) ? '.on' : '') + (ch.has(c) ? '' : '.nocam'), { type: 'button' }, String(c + 1));
        b.onclick = () => { if (on.has(c)) on.delete(c); else on.add(c); b.classList.toggle('on', on.has(c)); };
        btns.appendChild(b);
      }
      const num = (k, max) => { const x = h('input', { type: 'number', min: 0, max, value: q[k] || 0, style: { width: '7em' } }); return x; };
      const mg = num('max_gb', 1000000), md = num('max_days', 3650);
      const sg = hasSub ? num('sub_max_gb', 1000000) : null, sd = hasSub ? num('sub_max_days', 3650) : null;
      const panel = h('div.panel', row(T('Name'), name, T('Letters, digits, - and _.')),
        row(T('Channels'), btns, T('Lit: in this quota. A channel is in one quota at most: lit here, it leaves the one it was in. Dimmed: no camera yet.')),
        row(T('Main streams'), h('span', T('Max size (GB) '), mg, T('  Max days '), md), T('Their main streams\' recordings together; beyond it the oldest of them are deleted, whichever channel recorded them. Days: none is kept longer. 0: no limit.')),
        hasSub ? row(T('Sub-streams'), h('span', T('Max size (GB) '), sg, T('  Max days '), sd), T('The same for their recorded sub-streams (Record Mode).')) : null);
      box.appendChild(panel);
      box.appendChild(h('div.acts',
        h('button.primary', { type: 'button', on: { click: () => {
          const nm = name.value.trim();
          if (!nm) { VG.toast(T('The quota needs a name'), 'bad'); return; }
          if (!/^[A-Za-z0-9_-]+$/.test(nm)) { VG.toast(T('A name is letters, digits, - and _'), 'bad'); return; }
          if (items.some((x, k) => k !== i && x.name === nm)) { VG.toast(T('There is a quota {0} already', nm), 'bad'); return; }
          // a channel lit here leaves the quota it was in
          items.forEach((x, k) => { if (k !== i) { const o = chansSet(x.cameras, ch.n); for (const c of on) o.delete(c); x.cameras = chansText(o, ch.n); } });
          items[i] = Object.assign(q, { name: nm, cameras: chansText(on, ch.n), max_gb: Number(mg.value) || 0, max_days: Number(md.value) || 0 },
            hasSub ? { sub_max_gb: Number(sg.value) || 0, sub_max_days: Number(sd.value) || 0 } : {});
          list();
        } } }, T('Done')),
        h('button', { type: 'button', on: { click: () => { if (isNew) items.splice(i, 1); list(); } } }, T('Cancel'))));
      box.appendChild(h('p.muted', T('Done keeps it on this page; Save writes the page.')));
    }
    list();
    pane.appendChild(saveBar(async () => {
      const r = await VG.api('PUT', '/config/quota', items);
      if (!r.ok) { showErrors(pane, r); VG.toast(T('Not saved: {0}', VG.why(r)), 'bad'); return; }
      items = r.data;
      list();
      VG.toast(T('Saved'), 'ok');
    }, () => VG.route()));
  }

  async function schedule(pane) {
    let list = await VG.get('/config/schedule');
    let rec = await VG.get('/config/record');
    let snap = await VG.get('/config/snapshot');
    const ch = await channelList();
    title(pane, T('Schedule'), T('Per channel, a Record week (when its streams are recorded, by Record mode Auto) and a Snapshot week (when pictures are taken), each day a row per kind of event. A half hour records (takes pictures) when its Continuous row is drawn, or the row of an event that goes on (POS: nothing reports it yet). A channel with nothing drawn on Record records all the time. All: what is drawn is every channel\'s. Click or drag to draw.'));
    // weeks[kind][channel][day * 5 + row]: 48 letters each.
    const blank = (k) => { const w = []; for (let d = 0; d < 7; ++d) EVS.forEach(([l], r) => w.push(k === 'record' && r === 0 ? l.repeat(48) : OFF)); return w; };
    let weeks, stored;
    function load(entries) {
      weeks = {};
      for (const [k] of KINDS) weeks[k] = Array.from({ length: ch.n }, () => blank(k));
      const seen = {};
      for (const e of entries) {
        const c = e.camera - 1, k = e.kind === 'snapshot' ? 'snapshot' : 'record';
        if (c < 0 || c >= ch.n) continue;
        if (!seen[k + c]) { weeks[k][c] = weeks[k][c].map(() => OFF); seen[k + c] = 1; }
        DAYS.forEach((d, di) => {
          const v = e[d] || 'C'.repeat(48);
          for (let i = 0; i < 48; ++i) {
            if (v[i] === '-') continue;
            // An older entry (no event): C continuous; M motion, AI and alarms.
            const rows = e.event ? [EVS.findIndex((x) => x[1] === e.event)] : v[i] === 'M' ? [1, 2, 3] : [0];
            for (const r of rows) if (r >= 0) { const w = weeks[k][c]; w[di * 5 + r] = w[di * 5 + r].slice(0, i) + EVS[r][0] + w[di * 5 + r].slice(i + 1); }
          }
        });
      }
      stored = JSON.stringify(weeks);
    }
    load(list);
    let kind = 'record', cur = 0, last = 0, draw_l = true, all = null;
    const shown = () => (cur >= ch.n ? all : weeks[kind][cur]);
    const spread = () => { if (cur >= ch.n) for (let c = 0; c < ch.n; ++c) weeks[kind][c] = all.slice(); };
    const tabs = KINDS.map(([k, t]) => h('button', { type: 'button', on: { click: () => { kind = k; show(); } } }, t));
    const brushes = [[T('Draw'), true], [T('Erase'), false]].map(([t, v]) => h('button', { type: 'button', on: { click: () => { draw_l = v; brushes.forEach((b, i) => b.classList.toggle('on', (i === 0) === v)); } } }, t));
    brushes[0].classList.add('on');
    const picker = chanPick(ch, 0, (i) => { if (cur < ch.n) last = cur; cur = i; show(); });
    pane.appendChild(h('div.acts', h('label', T('Channel ')), picker));
    pane.appendChild(h('div.acts', tabs, h('span', '  '), brushes));
    const grid = h('div.scroll');
    pane.appendChild(grid);
    pane.appendChild(h('div.acts', EVS.map(([l, , t]) => h('span', h('span.dot.ev-' + l), t + '  '))));
    // As the screen's: Copy, a day picked (the day last painted, by
    // default) to the other days; Always and Clear, the rows of the kind
    // picked, or of every one.
    let lastDay = 0;
    const daySel = h('select', DAY_NAMES.map((n, i) => h('option', { value: String(i) }, n)));
    const kindSel = h('select', EVS.map(([, , name], r) => h('option', { value: String(r) }, name)).concat([h('option', { value: 'all' }, T('All events'))]));
    const act = (f) => () => { f(shown()); spread(); render(); };
    const fill = (letter) => (w) => {
      for (let d = 0; d < 7; ++d) EVS.forEach(([l], r) => { if (kindSel.value === 'all' || Number(kindSel.value) === r) w[d * 5 + r] = letter ? l.repeat(48) : OFF; });
    };
    pane.appendChild(h('div.acts', daySel,
      h('button', { type: 'button', on: { click: act((w) => {
        const day = Number(daySel.value);
        for (let d = 0; d < 7; ++d) for (let r = 0; r < 5; ++r) w[d * 5 + r] = w[day * 5 + r];
        VG.toast(T('{0} copied to every day', DAY_NAMES[day]), 'ok');
      }) } }, T('Copy the day to all days')),
      h('span', '   '), kindSel,
      h('button', { type: 'button', on: { click: act(fill(true)) } }, T('Always')),
      h('button', { type: 'button', on: { click: act(fill(false)) } }, T('Clear'))));
    const recBox = h('div.panel'), snapBox = h('div.panel');
    const pre = h('input', { type: 'number', min: 0, max: 30, value: rec.pre_s }), post = h('input', { type: 'number', min: 0, max: 3600, value: rec.post_s });
    recBox.appendChild(row(T('Before an event (s)'), pre, T('Event rows: the recording starts this long before the event.'), 'record.pre_s'));
    recBox.appendChild(row(T('After it ends (s)'), post, T('Event rows: the recording goes on this long after the event ends.'), 'record.post_s'));
    const every = h('input', { type: 'number', min: 5, max: 86400, value: snap.interval });
    snapBox.appendChild(row(T('Continuous: a picture every (s)'), every, T('Event rows take snapshot.event_count pictures as the event starts.'), 'snapshot.interval'));
    pane.appendChild(recBox);
    pane.appendChild(snapBox);
    let painting = false;
    function render() {
      const w = shown();
      const t = h('table.sched', h('tr', h('th'), h('th'), Array.from({ length: 24 }, (_, i) => h('th', { colspan: '2', style: { textAlign: 'left' } }, String(i)))));
      DAYS.forEach((d, di) => EVS.forEach(([l, , name], r) => {
        const idx = di * 5 + r;
        const tr = h('tr.ev', r === 0 ? h('th', { rowspan: '5' }, DAY_NAMES[di]) : null, h('th', { title: name }, h('span.dot.ev-' + l)),
          Array.from(w[idx]).map((c, i) => {
            const td = h('td', { class: c === '-' ? 'N' : c, title: DAY_NAMES[di] + ' ' + name + ' ' + String(i >> 1).padStart(2, '0') + ':' + (i & 1 ? '30' : '00') });
            const set = () => {
              const s2 = shown(), ch2 = draw_l ? l : '-';
              s2[idx] = s2[idx].slice(0, i) + ch2 + s2[idx].slice(i + 1);
              td.className = ch2 === '-' ? 'N' : ch2;
              lastDay = di;
              daySel.value = String(di);
              spread();
            };
            td.addEventListener('pointerdown', (e) => { painting = true; set(); e.preventDefault(); });
            td.addEventListener('pointerenter', () => { if (painting) set(); });
            return td;
          }));
        if (r === 0) tr.classList.add('first');
        t.appendChild(tr);
      }));
      grid.textContent = '';
      grid.appendChild(t);
    }
    function show() {
      if (cur >= ch.n) all = weeks[kind][last].slice();
      tabs.forEach((b, i) => b.classList.toggle('on', KINDS[i][0] === kind));
      recBox.style.display = kind === 'record' ? '' : 'none';
      snapBox.style.display = kind === 'snapshot' ? '' : 'none';
      render();
    }
    const up = () => { painting = false; };
    window.addEventListener('pointerup', up);
    show();
    // A week as it is by default is no entry; a Record week with nothing drawn is its continuous row, empty.
    function entries() {
      const out = list.filter((e) => e.camera > ch.n);
      for (const [k] of KINDS) for (let c = 0; c < ch.n; ++c) {
        const w = weeks[k][c];
        if (JSON.stringify(w) === JSON.stringify(blank(k))) continue;
        const used = EVS.map((_, r) => DAYS.some((_, d) => w[d * 5 + r] !== OFF));
        if (!used.some((x) => x)) used[0] = true;
        EVS.forEach(([, ev], r) => {
          if (!used[r]) return;
          const e = { camera: c + 1, kind: k, event: ev };
          DAYS.forEach((d, di) => { e[d] = w[di * 5 + r]; });
          out.push(e);
        });
      }
      return out;
    }
    pane.appendChild(saveBar(async () => {
      if (JSON.stringify(weeks) !== stored) {
        // What is drawn while the answer is on its way (Always, Clear, a
        // stroke) is kept for the next Save, not replaced by what was sent.
        const sent = JSON.stringify(weeks);
        const r = await VG.api('PUT', '/config/schedule', entries());
        if (!r.ok) { showErrors(pane, r); return; }
        list = r.data;
        const now = weeks, changed = JSON.stringify(weeks) !== sent;
        load(list);
        if (changed) weeks = now;
      }
      if (Number(pre.value) !== rec.pre_s || Number(post.value) !== rec.post_s) {
        const r = await VG.api('PUT', '/config/record', Object.assign({}, rec, { pre_s: Number(pre.value), post_s: Number(post.value) }));
        if (!r.ok) { showErrors(pane, r); return; }
        rec = r.data;
      }
      if (Number(every.value) !== snap.interval) {
        const r = await VG.api('PUT', '/config/snapshot', Object.assign({}, snap, { interval: Number(every.value) }));
        if (!r.ok) { showErrors(pane, r); return; }
        snap = r.data;
      }
      show();
      VG.toast(T('Saved'), 'ok');
    }, () => VG.route()));
    return () => window.removeEventListener('pointerup', up);
  }

  // Record mode: per channel, the main and the sub stream Auto (the Record week), Manual (always) or Stop,
  // and snapshots On (by the Snapshot week) or Off; kept in cameras[], an empty slot made for a channel
  // without a camera.
  const RM = [['record_main', T('Main stream'), [['auto', T('Auto')], ['manual', T('Manual')], ['stop', T('Stop')]], 'auto'],
    ['record_sub', T('Sub stream'), [['auto', T('Auto')], ['manual', T('Manual')], ['stop', T('Stop')]], 'stop'],
    ['snapshots', T('Snapshot'), [['on', T('On')], ['off', T('Off')]], 'on']];
  async function recordMode(pane) {
    const ch = await channelList();
    let cams = ch.cams;
    title(pane, T('Record mode'), T('Auto: recorded by the schedule\'s Record week; Manual: all the time; Stop: never. The sub stream is recorded beside the main one, into chunks of its own: for playback over slow links, and kept longer where a disk quota says so. Snapshot On: pictures by the schedule\'s Snapshot week. All sets every channel; a channel without a camera keeps its own for the camera added later.'));
    pane.appendChild(h('p.note', T('A recorded sub-stream lets Playback play many cameras at once (Operation > Mode, Playback). It takes about a tenth to a fifth more disk.')));
    const val = RM.map(([key, , , def]) => Array.from({ length: ch.n }, (_, i) => (cams[i] && cams[i][key]) || def));
    const t = h('table.rmode');
    const head = h('tr', h('th'), h('th', T('All')));
    for (let i = 0; i < ch.n; ++i) head.appendChild(h('th', { class: ch.has(i) ? '' : 'nocam', title: ch.has(i) ? '' : T('No camera yet') }, String(i + 1)));
    t.appendChild(head);
    const radios = [];
    RM.forEach(([key, name, opts], p) => {
      t.appendChild(h('tr', h('th.sec', { colspan: String(ch.n + 2) }, name)));
      radios[p] = [];
      opts.forEach(([v, label]) => {
        const tr = h('tr', h('td.lbl', label));
        for (let col = -1; col < ch.n; ++col) {
          const r = h('input', { type: 'radio', value: v, name: key + (col < 0 ? '-all' : '-' + col), dataset: { path: col < 0 ? '' : 'cameras[' + col + '].' + key } });
          r.onchange = () => { for (let c = 0; c < ch.n; ++c) if (col < 0 || c === col) val[p][c] = v; sync(); };
          radios[p].push([r, col, v]);
          tr.appendChild(h('td', r));
        }
        t.appendChild(tr);
      });
    });
    function sync() {
      radios.forEach((rs, p) => rs.forEach(([r, col, v]) => { r.checked = col < 0 ? val[p].every((x) => x === v) : val[p][col] === v; }));
    }
    sync();
    pane.appendChild(h('div.scroll', t));
    pane.appendChild(saveBar(async () => {
      const list = cams.slice();
      let changed = false;
      for (let c = 0; c < ch.n; ++c) RM.forEach(([key, , , def], p) => {
        const was = list[c] ? list[c][key] || def : def;
        if (val[p][c] === was) return;
        while (list.length <= c) list.push({ protocol: '' });
        list[c] = Object.assign({}, list[c], { [key]: val[p][c] });
        changed = true;
      });
      if (changed) {
        const r = await VG.api('PUT', '/config/cameras', list);
        if (!r.ok) { showErrors(pane, r); return; }
        cams = r.data;
      }
      VG.toast(T('Saved'), 'ok');
    }, () => VG.route()));
  }

  // Network storage: the shares (GET /storage/nas) with their state; Add and
  // Edit open the share's form (POST, PUT /storage/nas/<name>), Test tries
  // the form as it is, Remove asks first (DELETE).
  async function nasPage(pane) {
    const s = (await sections()).nas;
    const ch = await channelList();
    title(pane, T('Network storage'), T('SMB and NFS shares, each mounted at /mnt/nas/<name>: a recording path under it records onto the share. FTP servers are not mounted: the snapshots and recordings of the channels and events chosen are uploaded to them.'));
    const box = h('div.scroll'), editor = h('div'), add = h('button', { type: 'button' }, icon('plus'), T(' Add'));
    pane.appendChild(box);
    pane.appendChild(h('div.acts', add));
    pane.appendChild(editor);
    let data = null, timer;
    const where = (x) => (x.type === 'ftp' ? 'ftp://' + x.server + (x.port && x.port !== 21 ? ':' + x.port : '') + '/' + (x.path || '').replace(/^\/+/, '')
      : x.type === 'nfs' ? x.server + ':' + x.share : '//' + x.server + '/' + x.share.replace(/^\/+/, ''));
    const kind = (x) => (x.type === 'ftp' ? 'FTP' : x.type === 'nfs' ? T('NFSv{0}', x.nfs_version) : 'SMB');
    function state(x) {
      if (x.type === 'ftp') {
        // Not mounted: how its uploads go.
        const u = x.upload || {};
        if (u.fails && u.error) return h('span', h('span.dot.bad'), u.error);
        if (!((x.video_cameras && x.video_events) || (x.snapshot_cameras && x.snapshot_events))) return h('span', h('span.dot.none'), T('uploads off'));
        if (u.done || u.queued) return h('span', h('span.dot.ok'), T('{0} uploaded{1}', u.done || 0, u.queued ? T(', sending...') : ''));
        return h('span', h('span.dot.none'), T('nothing to upload yet'));
      }
      if (x.mounted) return h('span', h('span.dot.ok'), T('mounted') + (x.protocol ? ', ' + x.protocol : ''));
      if (x.status && x.status.last && !x.status.ok) return h('span', h('span.dot.bad'), x.status.result);
      return h('span', h('span.dot.none'), x.status && x.status.last ? T('not mounted: trying again') : T('mounting...'));
    }
    async function draw() {
      const r = await VG.api('GET', '/storage/nas');
      if (!r.ok) { box.textContent = VG.why(r); return; }
      data = r.data;
      box.textContent = '';
      // what this system cannot mount is said in the share's window, as on the screen
      if (!data.shares.length) { box.appendChild(h('p.muted', T('No network storage yet.'))); return; }
      box.appendChild(h('table.t', h('thead', h('tr', [T('Name'), T('Type'), T('Server / share'), T('State'), ''].map((x) => h('th', x)))),
        h('tbody', data.shares.map((x) => h('tr', h('td', x.name), h('td', kind(x)), h('td', { style: { wordBreak: 'break-all' } }, where(x)),
          h('td', state(x)), h('td',
            h('button', { type: 'button', on: { click: () => edit(x) } }, T('Edit')), ' ',
            h('button.danger', { type: 'button', on: { click: () => remove(x) } }, T('Remove'))))))));
    }
    function edit(x) {
      editor.textContent = '';
      const doc = {};
      for (const f of s.fields) doc[f.key] = x ? x[f.key] : f.default;
      // FTP's uploads: Video and Snapshots, each the Schedule's channel
      // picker and its kinds of event (their dots and names).
      const UPS = [[T('Upload video'), 'video_cameras', 'video_events', T('Recordings of these channels: a clip of each event ticked (record.pre_s before it to record.post_s after it); Continuous: the recording itself, a clip per record.block_min minutes (blocks by time; else an hour), uploaded as each ends.')],
      [T('Upload snapshots'), 'snapshot_cameras', 'snapshot_events', T('Snapshots of these channels: Continuous, the Snapshot week\'s pictures every interval; an event, the pictures taken for it. One taken by hand goes whatever is ticked.')]];
      const ups = UPS.map(([label, ck, ek, help]) => {
        const on = chansSet(doc[ck], ch.n), evs = new Set(String(doc[ek] || '').split(/[ ,]+/));
        const boxes = EVS.map(([l, key, name]) => {
          const cb = h('input', { type: 'checkbox' });
          cb.checked = evs.has(key);
          return [key, cb, h('label', { style: { marginRight: '12px', whiteSpace: 'nowrap' } }, cb, ' ', h('span.dot.ev-' + l), name)];
        });
        return { el: row(label, h('div', chanTicks(ch, on), h('div.acts', boxes.map((b) => b[2]))), help, ck),
          get: () => ({ [ck]: chansText(on, ch.n), [ek]: boxes.filter((b) => b[1].checked).map((b) => b[0]).join(',') }) };
      });
      const f = objForm(s, doc, null, UPS.flatMap((u) => [u[1], u[2]]));
      for (const r of f.el.querySelectorAll('.row')) r.dataset.path = r.dataset.path.replace(/^nas\[\]\./, '');
      for (const u of ups) f.el.appendChild(u.el);
      const own = () => Object.assign(f.own(), ...ups.map((u) => u.get()));
      // Each type's fields; User and Password greyed for a guest or an anonymous login.
      // mount options for NFS only, as the screen's window
      const only = { smb: ['user', 'password', 'guest', 'share'], nfs: ['share', 'nfs_version', 'options'],
        ftp: ['user', 'password', 'anonymous', 'port', 'path', ...UPS.map((u) => u[1])] };
      const typed = new Set(Object.values(only).flat());
      const show = () => {
        const v = f.own(), nfs = v.type === 'nfs', ftp = v.type === 'ftp', sup = data && data.support;
        const off = ftp ? !!v.anonymous : !nfs && !!v.guest;
        for (const r of f.el.querySelectorAll('.row')) {
          const k = r.dataset.path;
          r.classList.toggle('hidden', typed.has(k) && !only[v.type || 'smb'].includes(k));
          if (k === 'user' || k === 'password') for (const i of r.querySelectorAll('input')) i.disabled = off;
        }
        const ok = !sup || (ftp ? sup.ftp : nfs ? sup['nfs' + v.nfs_version] : sup.smb);
        warn.textContent = ok && !ok.ok ? ok.why : '';
        save.disabled = !!(ok && !ok.ok);
      };
      const warn = h('p.err'), save = h('button.primary', { type: 'button', on: { click: async () => {
        const v = own();
        if (v.type !== 'ftp') for (const u of UPS) { delete v[u[1]]; delete v[u[2]]; }
        const r = x ? await VG.api('PUT', '/storage/nas/' + encodeURIComponent(x.name), v) : await VG.api('POST', '/storage/nas', v);
        if (!r.ok) { showErrors(editor, r); return; }
        editor.textContent = '';
        VG.toast(T('Saved'), 'ok');
        draw();
      } } }, T('Save'));
      f.el.addEventListener('change', show);
      editor.appendChild(h('h4', x ? T('Edit {0}', x.name) : T('Add network storage')));
      editor.appendChild(f.el);
      editor.appendChild(warn);
      editor.appendChild(h('div.acts', save,
        h('button', { type: 'button', on: { click: async () => {
          const r = await VG.api('POST', '/storage/nas/test', Object.assign(own(), x ? { stored: x.name } : {}));
          if (!r.ok && r.status !== 202) { showErrors(editor, r); return; }
          VG.toast(T('Test: started'), 'ok');
          if (r.data && r.data.job) { const j = await VG.job(r.data.job); VG.toast(T('Test: {0}', j.message || j.state), j.state === 'done' ? 'ok' : 'bad'); }
        } } }, T('Test')),
        h('button', { type: 'button', on: { click: () => { editor.textContent = ''; } } }, T('Cancel'))));
      show();
      editor.scrollIntoView({ behavior: 'smooth', block: 'nearest' });
    }
    async function remove(x) {
      if (!confirm(T('Remove {0}? {1}; its files stay.', x.name, x.type === 'ftp' ? T('Nothing more is uploaded to it') : T('It is unmounted')))) return;
      const r = await VG.api('DELETE', '/storage/nas/' + encodeURIComponent(x.name));
      if (!r.ok) { VG.toast(VG.why(r), 'bad'); return; }
      VG.toast(T('Removed'), 'ok');
      draw();
    }
    add.onclick = () => edit(null);
    await draw();
    timer = setInterval(() => { if (pane.isConnected) draw(); else clearInterval(timer); }, 3000);
    return () => clearInterval(timer);
  }

  // Storage > RAID, as the screen's (ui_set_raid.c): the arrays' table with
  // Replace disk and Delete, the replace form, New array, the note.
  const RAID_LEVEL = { raid1: T('RAID 1 (mirror)'), raid0: T('RAID 0 (stripe)'), raid10: T('RAID 10 (mirrored pairs)'), raid5: T('RAID 5 (parity)') };
  const raidState = (a) => {
    const s = { inactive: T('not running') }[a.state] || a.state;
    if (a.progress == null) return s;
    const p = a.progress.toFixed(1) + ' %';
    return a.eta == null ? s + ' ' + p : a.eta >= 3600 ? s + ' ' + p + ', ' + T('{0} h {1} min left', Math.floor(a.eta / 3600), Math.floor(a.eta / 60) % 60)
      : s + ' ' + p + ', ' + T('{0} min left', Math.ceil(a.eta / 60));
  };
  async function raidPage(pane) {
    title(pane, 'RAID');
    const note = h('div'), table = h('div'), job = h('p.muted'), rep = h('div'), fresh = h('div');
    pane.appendChild(note);
    pane.appendChild(table);
    pane.appendChild(job);
    pane.appendChild(rep);
    pane.appendChild(fresh);
    pane.appendChild(h('p.muted', T('An array is one disk to the rest: record onto it in Disk Manager. For a second copy of chosen cameras on another disk or a network share, use a redundant group in Disk Groups instead; the two combine.')));
    let d = null, sig = '', dsig = '', busy = false, level = '';
    const ticked = new Set();
    const diskText = (k) => k.name + '  ' + gb(k.size) + '  ' + (k.model || 'disk').slice(0, 40) + (k.usb ? ' (USB)' : '');
    async function follow(r, what) {
      if (!r.ok) { VG.toast(r.status === 409 && /manage/.test(VG.whyEn(r)) ? T('vigild does not manage this system') : VG.why(r), 'bad'); return; }
      busy = true;
      job.textContent = what + '...';
      const end = r.data && r.data.job ? await VG.job(r.data.job, (j) => { if (j.message) job.textContent = what + ': ' + j.message; }) : { state: 'done' };
      busy = false;
      job.textContent = '';
      VG.toast(end.message || (end.state === 'done' ? T('Done') : T('Failed')), end.state === 'done' ? 'ok' : 'bad');
      look(true);
    }
    function repShow(a) {
      rep.textContent = '';
      if (!d.disks.length) { VG.toast(T('No free disk to put in: connect one (its contents are erased)'), 'bad'); return; }
      const bad = a.members.some((m) => m.state === 'failed' || m.state === 'missing');
      const mem = h('select', (bad ? [['', T('the failed and missing ones')]] : []).concat(
        a.members.filter((m) => m.disk && m.state !== 'failed').map((m) => [m.disk, m.disk + ' (' + m.state + ')'])).map(([v, t]) => h('option', { value: v }, t)));
      const nd = h('select', d.disks.map((k) => h('option', { value: k.name }, diskText(k))));
      rep.appendChild(h('div.panel', h('h4', T('Replace a disk of {0}', a.name)),
        h('p.muted', T('md rebuilds the array onto the new disk while recording goes on; everything on the new disk is erased. A good member chosen here is taken out first.')),
        row(T('In place of'), mem), row(T('New disk'), nd),
        h('div.acts', h('button', { type: 'button', on: { click: () => { rep.textContent = ''; } } }, T('Cancel')),
          h('button.primary', { type: 'button', on: { click: async () => {
            const body = { disk: nd.value };
            if (mem.value) body.member = mem.value;
            const r = await VG.api('POST', '/storage/raid/' + encodeURIComponent(a.name) + '/replace', body);
            if (r.ok) rep.textContent = '';
            follow(r, T('{0}: {1} going in', a.name, nd.value));
          } } }, T('Replace and rebuild')))));
      rep.scrollIntoView({ block: 'nearest' });
    }
    function drawTable() {
      table.textContent = '';
      if (!d.arrays.length) { table.appendChild(h('p.muted', T('No array yet: tick two disks or more below to make one.'))); return; }
      table.appendChild(h('div.scroll', h('table.t', h('thead', h('tr', [T('Array'), T('Level'), T('Size'), T('State'), T('Disks'), ''].map((x) => h('th', x)))),
        h('tbody', d.arrays.map((a) => {
          const failed = a.members.filter((m) => m.state === 'failed').length, missing = a.members.filter((m) => m.state === 'missing').length;
          const disks = a.members.filter((m) => m.disk).map((m) => m.disk + ' ' + T.m(m.state)).concat(missing > failed ? [T('{0} missing', missing - failed)] : []).join(', ');
          const canRep = a.level !== 'raid0' && a.state !== 'failed' && a.state !== 'inactive';
          return h('tr', h('td', a.name), h('td', 'RAID ' + a.level.replace(/^raid/, '')), h('td', a.size ? gb(a.size) : '-'),
            h('td.st-' + (a.state === 'clean' ? 'ok' : a.state === 'failed' || a.state === 'inactive' ? 'bad' : 'warn'), raidState(a)),
            h('td' + (failed || missing ? '.st-warn' : ''), disks),
            h('td', canRep ? h('button', { type: 'button', disabled: !d.managed, on: { click: () => repShow(a) } }, T('Replace disk')) : null, ' ',
              h('button.danger', { type: 'button', disabled: !d.managed, on: { click: async () => {
                const list = a.members.filter((m) => m.disk).map((m) => m.disk).join(', ');
                if (!await VG.ask({ title: T('Delete {0}?', a.name), yes: T('Delete'),
                  body: h('p', T('Everything on it is lost, its recordings too; {0} become free disks.', list || T('its disks'))) })) return;
                follow(await VG.api('POST', '/storage/raid/' + encodeURIComponent(a.name) + '/delete', { confirm: a.name }), T('Deleting {0}', a.name));
              } } }, T('Delete'))));
        })))));
    }
    function drawNew() {
      fresh.textContent = '';
      if (!d.supported || !(d.levels || []).length) return;
      const lv = h('select', d.levels.map((l) => h('option', { value: l.level }, RAID_LEVEL[l.level] || l.level)));
      const box = h('div');
      const info = h('p.muted'), create = h('button.primary', { type: 'button' }, icon('plus'), T(' Create array'));
      const upd = () => {
        const l = lv.value, min = (d.levels.find((x) => x.level === l) || {}).min_disks || 2;
        const sel = d.disks.filter((k) => ticked.has(k.name)), n = sel.length, small = Math.min(...sel.map((k) => k.size));
        let t, ok = false;
        if (n < min) t = T('{0} takes {1} disks or more: {2} ticked.', RAID_LEVEL[l] || l, min, n);
        else if (l === 'raid10' && n % 2) t = T('RAID 10 takes an even number of disks (mirrored pairs): {0} ticked.', n);
        else {
          const cap = l === 'raid1' ? small : l === 'raid5' ? small * (n - 1) : l === 'raid10' ? small * n / 2 : small * n;
          t = l === 'raid0' ? T('{0} disks: {1}, and no copy: one disk failing loses all its video.', n, gb(cap))
            : l === 'raid1' ? T.n(n - 1, '{0} disks: {1}; recording goes on while {2} of them fails.', '{0} disks: {1}; recording goes on while {2} of them fail.', n, gb(cap), n - 1)
            : l === 'raid10' ? T('{0} disks: {1}; recording goes on while one disk of each pair fails.', n, gb(cap))
            : T('{0} disks: {1}; recording goes on while one of them fails.', n, gb(cap));
          ok = true;
        }
        info.textContent = t;
        info.className = ok ? 'muted' : 'st-warn';
        create.disabled = !ok || !d.managed;
      };
      if (!d.disks.length) box.appendChild(h('p.muted', T('No free disk: an array takes whole disks that are in no other array.')));
      for (const k of d.disks) {
        const cb = h('input', { type: 'checkbox' });
        cb.checked = ticked.has(k.name);
        cb.onchange = () => { if (cb.checked) ticked.add(k.name); else ticked.delete(k.name); upd(); };
        box.appendChild(h('label.chk', cb, ' ' + diskText(k)));
      }
      if (level && d.levels.some((x) => x.level === level)) lv.value = level;
      lv.onchange = () => { level = lv.value; upd(); };
      create.onclick = async () => {
        const names = d.disks.filter((k) => ticked.has(k.name)).map((k) => k.name);
        const list = names.length > 1 ? T('{0} and {1}', names.slice(0, -1).join(', '), names[names.length - 1]) : names[0];
        if (!await VG.ask({ title: T('Create array'), yes: T('Create'), body: h('p', T('Make a {0} of {1}? Everything on these disks is erased. The array is formatted and mounted; record onto it in Disk Manager.', RAID_LEVEL[lv.value] || lv.value, list)) })) return;
        const r = await VG.api('POST', '/storage/raid', { level: lv.value, disks: names, confirm: names.join(',') });
        if (r.ok) ticked.clear();
        follow(r, T('Making a {0}', RAID_LEVEL[lv.value] || lv.value));
      };
      fresh.appendChild(h('h4', T('New array')));
      fresh.appendChild(h('div.panel', row(T('Level'), lv, T('RAID 1 keeps a copy on each disk; RAID 10 stripes over mirrored pairs; RAID 5 keeps parity, one disk\'s room; RAID 0 keeps none.')),
        row(T('Disks'), box, T('Whole disks; the smallest sets the size of each part.')), info, h('div.acts', create)));
      upd();
    }
    async function look(force) {
      const r = await VG.api('GET', '/storage/raid');
      if (!r.ok) { if (!d) table.textContent = VG.why(r); return; }
      d = r.data;
      d.arrays = d.arrays || [];
      d.disks = d.disks || [];
      // Redrawn when it changed, the new array's form only when the free
      // disks did: what is being ticked there is not lost to a refresh.
      // The form's own signature: its disks, and what may be made (levels,
      // md being there, vigild managing the system).
      const now = JSON.stringify([d.arrays, d.managed, d.supported]), dnow = JSON.stringify([d.disks, d.levels, d.supported, d.managed]);
      if (!force && now === sig && dnow === dsig) return;
      const disksChanged = dnow !== dsig;
      sig = now;
      dsig = dnow;
      note.textContent = '';
      if (!d.managed) note.appendChild(h('p.st-warn', T('⚠ vigild does not manage this system (it is not OpenIPC firmware): arrays are shown, not changed.')));
      else if (!d.supported) note.appendChild(h('p.st-warn', d.why || T('RAID is not supported here.')));
      drawTable();
      for (const n of [...ticked]) if (!d.disks.some((k) => k.name === n)) ticked.delete(n);
      if (force || disksChanged) drawNew();
    }
    await look(true);
    const t = setInterval(() => { if (!busy) look(false); }, 2000);
    return () => clearInterval(t);
  }

  // Storage > Disk Manager, as the screen's (ui_set_storage.c): every disk
  // (one partition over the whole disk is the disk), the mounted shares and
  // the targets recorded onto that are not here; each with its capacity (a
  // link to its size limit), used, Mode (Record, Read only, Not used:
  // record_targets), group, state and health (a link to its SMART); Format,
  // Mount, Unmount where they make sense; under the list the estimated depth.
  const identOf = (d) => (d.uuid ? 'uuid:' + d.uuid : d.label && !/[ \t]/.test(d.label) ? 'label:' + d.label : 'dev:' + d.name);
  async function disks(pane) {
    title(pane, T('Disk Manager'));
    const note = h('div'), scanL = h('p.st-warn'), box = h('div.scroll'), lim = h('div'), dbox = h('div');
    pane.append(note, scanL, box, lim, h('p.muted', T('Mode: Record: new video goes to the disk of its group with the most room, and when all of the group\'s disks are full its oldest video is overwritten. Read only: its recordings are played back, nothing is written. Not used: nothing is recorded onto it. A disk is known by its filesystem\'s ID wherever it is plugged in; which channels record onto which disks: Disk Groups. Capacity, of one recorded onto: the most its recordings may take there. Health: the disk\'s SMART, in Disk Maintenance.')), dbox);
    let timer, D = null, busy = false;
    async function load() {
      const [d, st, nas, rt, rec, sc] = await Promise.all([VG.api('GET', '/disks'), VG.api('GET', '/record/status'), VG.api('GET', '/storage/nas'),
        VG.api('GET', '/config/record_targets'), VG.api('GET', '/config/record'), VG.api('GET', '/storage/scan')]);
      if (!d.ok) { box.textContent = VG.why(d); return null; }
      // The targets' state is playback's (/record/status): without it they
      // are the configuration's, so none is taken for Not used.
      const targets = st.ok ? st.data.targets || [] : (rt.ok ? rt.data : []).map((x) => ({ id: x.id, disk: x.disk, path: x.path ? x.path + '/' + (x.dir || 'rec') : '',
        role: x.role, group: x.group, state: '', limit_bytes: (x.size_gb || 0) * 1e9 }));
      return { d: d.data, targets, shares: (nas.ok && nas.data.shares) || [], rt: rt.ok ? rt.data : [], rec: rec.ok ? rec.data : {},
        scan: sc.ok ? sc.data : {} };
    }
    // The rows, as the screen lists them: a target taken by one row only.
    function rows(X) {
      const all = X.d.disks, taken = new Set(), out = [];
      const target = (dev, ident, mnt) => {
        const i = X.targets.findIndex((t, k) => !taken.has(k) && ((t.disk && ident && ident.includes(t.disk.toLowerCase())) ||
          (!t.disk && mnt && t.path && (t.path === mnt || t.path.startsWith(mnt + '/')))));
        if (i >= 0) taken.add(i);
        return i >= 0 ? X.targets[i] : null;
      };
      // every name a target may know it by: its filesystem's uuid, its label, its device
      const names = (f) => [f.uuid && 'uuid:' + f.uuid, f.label && 'label:' + f.label, 'dev:' + f.name].filter(Boolean).map((x) => x.toLowerCase());
      const add = (d, f, part) => out.push({ d, f, part, t: f && !f.system ? target(f.name, names(f), f.mount) : null, name: (f || d).name, ident: f ? identOf(f) : '' });
      for (const d of all) {
        if (d.partition && d.parent) { if (!all.some((x) => !x.partition && x.name === d.parent)) add(d, d, false); continue; }
        if (d.partition) continue;
        const parts = all.filter((x) => x.parent === d.name);
        if (parts.length === 1 && !parts[0].system && parts[0].size >= d.size / 10 * 9) { add(d, parts[0], false); continue; }
        add(d, parts.length ? null : d, false);
        for (const p of parts) add(p, p, true);
      }
      for (const sh of X.shares) {
        if (sh.type === 'ftp') continue;                    // uploaded to, never recorded onto
        const t = target('', [], sh.mount);
        if (!t && !sh.mounted) continue;
        out.push({ share: sh, t, name: sh.name, ident: sh.mount + '/rec' });
      }
      X.targets.forEach((t, k) => { if (!taken.has(k)) out.push({ t, name: t.id }); });
      return out;
    }
    const health = { good: [T('Good'), 'st-ok'], warning: [T('Warning'), 'st-warn'], failing: [T('Failing'), 'st-bad'], unknown: [T('Unknown'), 'muted'] };
    function draw(X) {
      D = X;
      note.textContent = '';
      if (!X.d.managed) note.appendChild(h('p.st-warn', T('⚠ vigild does not manage this system (it is not OpenIPC firmware): the disks are shown, not changed.')));
      const sc = X.scan || {}, scanning = (sc.state === 'running' || sc.state === 'paused') ? sc.disk : '';
      scanL.textContent = scanning ? T('A surface scan of {0} is under way ({1}%): Disk Maintenance.', scanning, (sc.progress || 0).toFixed(1)) : '';
      const R = rows(X), all = X.d.disks;
      box.textContent = '';
      if (!R.length) { box.appendChild(h('p.muted', T('No disk: plug in a USB disk, or connect a SATA one.'))); return; }
      const hasParts = (n) => all.some((x) => x.parent === n);
      const tb = h('tbody');
      for (const r of R) {
        const d = r.d, f = r.f, t = r.t;
        const what = r.share ? T('network share, {0}', r.share.mounted ? r.share.protocol || T('mounted') : T('not mounted'))
          : !d ? (t.disk ? T('not connected') : t.path) : d.partition || !d.model ? d.fs || '-' : d.array ? T('{0}, in {1}', d.model, d.array)
            : d.model + (d.removable ? ' (USB)' : '') + (f && f.fs ? ', ' + f.fs : '');
        const size = d ? gb(d.size) : t && t.size_bytes ? gb(t.size_bytes) : '-';
        const rec = t && t.role !== 'read-only';
        const sizeCell = rec ? h('div', h('a', { href: '#', on: { click: (e) => { e.preventDefault(); limit(t, r.name); } } }, size), t.limit_bytes ? h('div.muted', T('limit {0}', gb(t.limit_bytes))) : null) : size;
        const used = t && t.size_bytes ? gb(t.used_bytes) : f && f.mount && f.total >= f.free ? gb(f.total - f.free) : '-';
        const member = d && (d.array || d.state === 'raid member');
        const canUse = t || (r.share && r.share.mounted) || (f && f.mount && !f.system && !f.read_only && !member);
        let mode = '-';
        if (canUse) {
          const red = t && t.role === 'redundant';
          mode = h('select', [['record', T('Record')], ['read-only', T('Read only')], ['none', T('Not used')]].concat(red ? [['redundant', T('Copy')]] : []).map(([v, l]) => h('option', { value: v }, l)));
          mode.value = !t ? 'none' : t.role === 'redundant' ? 'redundant' : t.role === 'read-only' ? 'read-only' : 'record';
          mode.disabled = !X.d.managed && !t;
          mode.onchange = () => setMode(r, mode.value);
        }
        const state = d && !d.partition && scanning === d.name ? 'scanning' : t && t.foreign ? 'playback only' : t ? (t.state === 'read-only' ? (f && f.mount || (r.share && r.share.mounted) ? 'mounted' : 'offline') : t.state)
          : r.share ? (r.share.mounted ? 'mounted' : 'not mounted') : (f && f.state) || (d && d.state) || (d && !d.partition && hasParts(d.name) ? '' : '-');
        const sd = d && !d.raid ? (d.partition && d.parent ? d.parent : d.name) : '';
        const hd = t && sd ? (all.find((x) => x.name === sd) || {}).health : null;
        const hv = health[hd] || ['-', 'muted'];
        const hcell = t && sd ? h('a', { href: '#/settings/storage/maintenance/' + encodeURIComponent(sd), class: hv[1] }, hv[0]) : h('span.muted', '-');
        const wholeParts = d && !d.partition && hasParts(d.name) && f !== d;
        const canFormat = d && !d.system && !(!d.partition && all.some((x) => x.parent === d.name && x.system)) && !d.array;
        const canMount = f && !f.system && !(wholeParts && f === d) && f.fs && !f.mount && !member;
        const canUmount = f && !f.system && f.mount;
        const acts = [canFormat ? act(d, 'format', T('Format'), X.d.formats) : null, canMount ? act(f, 'mount', T('Mount')) : null, canUmount ? act(f, 'unmount', T('Unmount')) : null]
          .filter(Boolean).map((b) => { b.disabled = !X.d.managed; return b; });
        tb.appendChild(h('tr', h('td', h('div', (r.part ? '    ' : '') + r.name), h('div.muted', what)), h('td', sizeCell), h('td', used), h('td', mode),
          h('td', rec ? t.group || 'main' : '-'), h('td', { class: /fail|error|offline|waiting/.test(state) ? 'st-bad' : state === 'recording' ? 'st-ok' : state === 'playback only' ? 'st-warn' : '' }, T.m(state)), h('td', hcell), h('td', acts)));
        // Another recorder's disk: whose, what that means, and Take over.
        if (t && t.foreign) tb.appendChild(h('tr.sub.foreign', h('td', { colSpan: 8 }, h('span.st-warn', T('⚠  Another recorder\'s disk ({0}): its recordings are played back, nothing is recorded onto it.', ownerOf(t))), ' ', h('button.takeover', { type: 'button', on: { click: () => takeover(t, r.name) } }, T('Take over')))));
        const span = t && (t.oldest || t.newest) ? T('Video {0}', [t.oldest, t.newest].filter(Boolean).map((x) => new Date(x * 1000).toLocaleString(T.loc)).join(' ... ')) : '';
        if (span) tb.appendChild(h('tr.sub', h('td.muted', { colSpan: 8 }, (r.part ? '    ' : '') + span)));
      }
      box.appendChild(h('table.t', h('thead', h('tr', [T('Disk'), T('Capacity'), T('Used'), T('Mode'), T('Group'), T('State'), T('Health'), ''].map((x) => h('th', x)))), tb));
    }
    // Take over another recorder's disk, asked first as the screen asks
    // (ui_set_storage.c, takeover_ask): POST /record/takeover?target=.
    const ownerOf = (t) => t.owner_host || t.owner || T('another recorder');
    async function takeover(t, name) {
      const ok = await VG.ask({ title: T('Take over {0} from {1}?', name || t.id, ownerOf(t)), yes: T('Take over'), body: [
        h('p', T('The recordings already on it stay and can still be played. From now on this recorder records onto it, and when the disk is full the oldest recordings, the other recorder\'s included, are overwritten.'))] });
      if (!ok) return;
      const q = await VG.api('POST', '/record/takeover?target=' + encodeURIComponent(t.id));
      if (!q.ok) { VG.toast(T('Not taken over: {0}', VG.why(q)), 'bad'); return reload(true); }
      VG.toast(T('Taking over {0}: recording onto it starts in a moment', t.id), 'ok');
      reload(true);
    }
    // Mode: record_targets changed as the screen's set_mode does.
    async function setMode(r, role) {
      let list = D.rt.map((x) => Object.assign({}, x));
      // record.path, the one entry so far: "main" on its disk, first
      if (!list.length && D.rec.path) {
        const m = D.d.disks.filter((x) => x.mount && (D.rec.path === x.mount || D.rec.path.startsWith(x.mount + '/'))).sort((a, b) => b.mount.length - a.mount.length)[0];
        list.push(m && (m.uuid || m.label) ? { id: 'main', disk: identOf(m), dir: D.rec.path.slice(m.mount.length).replace(/^\/+/, ''), role: 'record', size_gb: 0 }
          : { id: 'main', path: D.rec.path, dir: 'rec', role: 'record', size_gb: 0 });
      }
      const what = r.t && !r.d && !r.share ? r.t.id : r.name;
      let msg = '';
      if (r.t) {
        const k = list.findIndex((x) => x.id === r.t.id);
        if (k < 0) { VG.toast(T('{0} is not in the settings any more', what), 'bad'); return reload(true); }
        if (role === 'none') { list.splice(k, 1); msg = T('{0}: no longer recorded onto', what); }
        else if (role === 'redundant') return reload(true);
        else { list[k].role = role; msg = what + ': ' + (role === 'read-only' ? T('read only (playback)') : T('recorded onto')); }
      } else if (role !== 'none') {
        let id = r.name.slice(0, 20), n = 2;
        while (list.some((x) => x.id === id)) id = r.name.slice(0, 18) + '-' + (n++ % 10);
        const o = { id, dir: 'rec', role, size_gb: 0 };
        if (r.ident[0] === '/') o.path = r.ident; else o.disk = r.ident;
        list.push(o);
        msg = what + ': ' + (role === 'read-only' ? T('read only (playback)') : T('recorded onto'));
      } else return reload(true);
      const q = await VG.api('PUT', '/config/record_targets', list);
      if (!q.ok) { VG.toast(T('Not saved: {0}', VG.why(q)), 'bad'); return reload(true); }
      // the last one taken out: record.path would be it again
      if (!list.length && D.rec.path) await VG.api('PUT', '/config/record', Object.assign({}, D.rec, { path: '' }));
      VG.toast(msg, 'ok');
      reload(true);
    }
    // A target's size limit (record_targets[].size_gb), opened from its capacity.
    function limit(t, name) {
      lim.textContent = '';
      const gbIn = h('input', { type: 'number', min: 0, value: Math.round((t.limit_bytes || 0) / 1e9), style: { width: '8em' } });
      lim.appendChild(h('div.panel', h('h4', T('Size limit: {0}', name || t.id)), row(T('Size limit (GB)'), gbIn, T('The most its recordings take there; 0: the whole of it.')),
        h('div.acts', h('button', { type: 'button', on: { click: () => { lim.textContent = ''; } } }, T('Cancel')),
          h('button.primary', { type: 'button', on: { click: async () => {
            const list = D.rt.map((x) => Object.assign({}, x)), k = list.findIndex((x) => x.id === t.id);
            if (k < 0) { VG.toast(T('{0} is not in the settings: set its Mode first', t.id), 'bad'); return; }
            list[k].size_gb = Number(gbIn.value) || 0;
            const q = await VG.api('PUT', '/config/record_targets', list);
            if (!q.ok) { VG.toast(T('Not saved: {0}', VG.why(q)), 'bad'); return; }
            lim.textContent = '';
            reload();
          } } }, T('Save')))));
      gbIn.focus();
    }
    async function reload(force) {
      if (busy) return;
      busy = true;
      const X = await load();
      busy = false;
      if (!X) return;
      // not redrawn under a choice being made (the timer's), but after one
      if (!force && box.contains(document.activeElement) && document.activeElement.tagName === 'SELECT') return;
      draw(X);
      dbox.textContent = '';
      const r = await VG.api('GET', '/record/depth');
      depth(r);
    }
    // Estimated depth (record/depth): what each recorded channel brings in
    // and the days each disk group keeps at that rate. Facts, as the
    // recorder's Disk Manager shows them under its list.
    function depth(r) {
      if (!r.ok || !r.data.cameras.length) return;
      const p = r.data, n1 = (x) => x.toFixed(1);
      const mbit = (c) => ((c.main_kbps || 0) + (c.sub_kbps || 0)) / 1000;
      const days = (x) => (x === undefined ? '-' : T.n(x, '{0} day', '{0} days', x < 10 ? n1(x) : x.toFixed(0)));
      const rec = (c) => (c.main_kbps !== undefined && c.sub_kbps !== undefined ? T('main + sub') : c.sub_kbps !== undefined ? 'sub' : 'main');
      dbox.appendChild(h('h4', T('Estimated depth')));
      dbox.appendChild(h('table.t.depth', h('thead', h('tr', [T('Channel'), T('Recorded'), T('Mbit/s'), T('MB/h'), T('GB/day')].map((x) => h('th', x)))),
        h('tbody', p.cameras.map((c) => h('tr', h('td', 'CAM' + c.camera + (c.name ? ' ' + c.name : '')), h('td', rec(c)),
          mbit(c) ? [h('td', n1(mbit(c))), h('td', c.mb_per_hour.toFixed(0)), h('td', n1(c.gb_per_day))]
            : [h('td', T('no video')), h('td', '-'), h('td', '-')])),
        h('tr', h('th', T('Total')), h('th', ''), h('th', n1(p.gb_per_day * 8000 / 86400)), h('th', p.mb_per_hour.toFixed(0)), h('th', n1(p.gb_per_day))))));
      dbox.appendChild(h('table.t.depth', h('thead', h('tr', [T('Group'), T('Capacity'), T('Takes a day'), T('Depth')].map((x) => h('th', x)))),
        h('tbody', p.groups.map((g) => h('tr', h('td', (g.name || 'main') + (g.redundant ? T(' (copy)') : '')),
          h('td', g.size_bytes ? gb(g.size_bytes) : T('no disk')), h('td', g.gb_per_day ? T('{0} GB', n1(g.gb_per_day)) : '-'),
          h('td', days(g.days)))))));
      dbox.appendChild(h('p.muted', T('From what each recorded stream brings in now (over about 5 minutes), as if recorded all the time: motion-only hours keep more.')));
    }
    function act(k, what, label, formats) {
      return h('button', { type: 'button', on: { click: async () => {
        let body = {};
        if (what === 'format') {
          // A warning and a red button; the API's confirm (the disk's
          // name) is filled here, a guard against a call made by mistake.
          const fs = h('select', formats.map((f) => h('option', { value: f }, f)));
          const ok = await VG.ask({ title: T('Format {0}?', k.name), yes: T('Format the disk'), body: [
            h('p', (k.model ? k.model + ', ' : '') + gb(k.size) + '.'),
            h('p', T('Everything on it is erased: its partitions, files and recordings. Recording onto it pauses while it is formatted. It cannot be undone.')),
            h('label', T('Filesystem '), fs)] });
          if (!ok) return;
          body = { fs: fs.value, confirm: k.name };
        }
        const r = await VG.api('POST', '/disks/' + encodeURIComponent(k.name) + '/' + what, body);
        if (!r.ok && r.status !== 202) { VG.toast(VG.why(r), 'bad'); return; }
        if (r.data && r.data.job) { const j = await VG.job(r.data.job); VG.toast(label + ' ' + k.name + ': ' + (j.message || j.state), j.state === 'done' ? 'ok' : 'bad'); }
        reload();
      } } }, label);
    }
    await reload();
    timer = setInterval(reload, 4000);
    return () => clearInterval(timer);
  }
  // Storage > Disk Maintenance, as the screen's (ui_set_maint.c): a disk,
  // then SMART (the verdict and why, the drive, its self-tests, the
  // attributes, the self-test log) and the surface scan (Read, Verify,
  // Write over a range in blocks; the sector map, the counts per latency
  // class, the bad blocks). A scan runs in vigild: leaving the page leaves
  // it running, and the page opens on it again.
  const SCAN_CLS = [['lt5', T('< 5 ms')], ['lt20', T('< 20 ms')], ['lt50', T('< 50 ms')], ['lt150', T('< 150 ms')], ['lt500', T('< 500 ms')], ['ge500', T('≥ 500 ms')], ['error', T('error')]];
  const SCAN_COL = ['var(--vg-color-panel2)', '#2e9d4e', '#7cbf3a', '#d6c23a', '#e8962e', '#e5602b', '#c8322a', '#8f1fb0'];
  const pad2 = (n) => String(n).padStart(2, '0');
  const hrs = (x) => (x >= 8760 ? T('{0} h ({1} years)', x, (x / 8760).toFixed(1)) : x >= 0 ? T('{0} h ({1} days)', x, Math.floor(x / 24)) : '-');
  const camsList = (l) => (l || []).map((c) => 'CAM' + c).join(', ');
  async function maintenance(pane, args) {
    const d = await VG.get('/disks');
    const whole = d.disks.filter((k) => !k.partition);
    if (!whole.length) { pane.appendChild(h('p.muted', T('No disk: plug in a USB disk, or connect a SATA one.'))); return; }
    const sc0 = await VG.get('/storage/scan');
    const sel = h('select', whole.map((k) => h('option', { value: k.name }, k.name + '  ' + gb(k.size) + '  ' + (k.model || ''))));
    if ((sc0.state === 'running' || sc0.state === 'paused') && whole.some((k) => k.name === sc0.disk)) sel.value = sc0.disk;   // the page opens on a running scan
    else if (args && args[0] && whole.some((k) => k.name === args[0])) sel.value = args[0];             // Disk Manager's Health: that disk's SMART
    let tab = sc0.state === 'running' || sc0.state === 'paused' ? 'scan' : 'smart';
    const tabs = h('span');
    const body = h('div');
    pane.appendChild(h('div.acts', h('span.muted', T('Disk')), sel, tabs));
    pane.appendChild(body);
    const drawTabs = () => {
      tabs.textContent = '';
      for (const [t, label] of [['smart', 'SMART'], ['scan', T('Surface scan')]])
        tabs.appendChild(h('button' + (tab === t ? '.on' : ''), { type: 'button', on: { click: () => { tab = t; show(); } } }, label));
    };
    let timer = null, smartGen = 0, scanGen = 0;
    function show() { drawTabs(); clearInterval(timer); clearTimeout(timer); timer = null; ++smartGen; ++scanGen; body.textContent = ''; if (tab === 'smart') smart(); else scanPage(); }
    sel.onchange = show;

    // ---- SMART ----
    async function smart() {
      const my = ++smartGen, disk = sel.value;
      body.appendChild(h('p.muted', T('Reading...')));
      const r = await VG.api('GET', '/disks/' + encodeURIComponent(disk) + '/smart');
      if (my !== smartGen || tab !== 'smart') return;
      body.textContent = '';
      const again = h('button', { type: 'button', on: { click: () => { body.textContent = ''; smart(); } } }, icon('search'), T(' Read again'));
      if (!r.ok) { body.append(h('p.st-bad', VG.why(r)), h('div.acts', again)); return; }
      const x = r.data, v = x.verdict || 'unknown';
      body.appendChild(h('div.panel', h('h3.' + (v === 'good' ? 'st-ok' : v === 'warning' ? 'st-warn' : v === 'failing' ? 'st-bad' : 'muted'),
        { good: '✓ ' + T('Good'), warning: '⚠ ' + T('Warning'), failing: '✕ ' + T('Failing'), unknown: T('Unknown') }[v]), x.reason ? h('p', T.m(x.reason)) : null));
      if (!x.available) {
        body.append(h('p.muted', T('A USB stick or a memory card has no SMART; a USB enclosure passes it only when its bridge translates ATA commands (SAT). The surface scan works on any disk.')),
          x.why ? h('p.muted', T.m(x.why)) : null, h('div.acts', again));
        return;
      }
      const GEN = ['', '1.5 Gb/s', '3.0 Gb/s', '6.0 Gb/s'], usb = x.transport === 'USB', sata = x.sata || {};
      const hot = x.temperature != null && x.temperature > (x.rotation === 'ssd' ? 70 : 55);
      const st = x.self_test || {}, log = x.self_test_log || [];
      body.appendChild(kv([[T('Model'), x.model], [T('Serial'), x.serial || '-'], [T('Firmware'), x.firmware || '-'], [T('Capacity'), gb(x.capacity)],
        [T('Type'), x.rotation === 'ssd' ? T('Solid state (SSD)') : x.rotation ? T('Hard disk, {0} rpm', x.rotation) : T('Hard disk (speed not given)')],
        [T('Interface'), sata.max && sata.current ? T('{0}SATA {1} (the drive: up to {2})', usb ? T('USB; behind the bridge ') : '', GEN[sata.current], GEN[sata.max])
          : sata.max ? T('{0}SATA, up to {1}', usb ? 'USB; ' : '', GEN[sata.max]) : x.transport || '-'],
        [T('Temperature'), x.temperature != null ? h('span' + (hot ? '.st-warn' : ''), x.temperature + ' °C' + (hot ? T(': too hot') : '')) : '-'],
        [T('Powered on'), x.power_on_hours != null ? hrs(x.power_on_hours) : '-'],
        [T('SMART status'), !x.smart_enabled ? T('SMART is off') : x.health === 'passed' ? T('Passed') : x.health === 'failing' ? h('span.st-bad', T('Failing')) : T('Not reported')],
        [T('Self-test'), st.running ? T('Running, {0}% left', st.remaining) : log.length ? h('span' + (log[0].failed ? '.st-bad' : ''), T('Last: {0} ({1})', log[0].status, log[0].type))
          : st.supported ? T('None in the log') : T('Not supported')]]));
      const test = (type, label, on) => h('button', { type: 'button', disabled: !on, on: { click: async () => {
        const q = await VG.api('POST', '/disks/' + encodeURIComponent(disk) + '/selftest', { type });
        VG.toast(q.ok ? label : VG.why(q), q.ok ? 'ok' : 'bad');
        body.textContent = ''; smart();
      } } }, label);
      const ok = d.managed !== false && st.supported;
      body.appendChild(h('div.acts', test('short', T('Short test ({0} min)', st.short_minutes || 2), ok && !st.running),
        test('extended', T('Extended test ({0} min)', st.extended_minutes || '?'), ok && !st.running),
        st.running ? test('abort', T('Abort the test'), ok) : null, again, h('span.muted', T('Read {0}', new Date().toLocaleTimeString(T.loc)))));
      if ((x.attributes || []).length) {
        body.appendChild(h('h4', T('Attributes')));
        body.appendChild(h('div.scroll', h('table.t', h('thead', h('tr', ['ID', T('Attribute'), T('Value'), T('Worst'), T('Thresh'), T('Raw'), ''].map((t) => h('th', t)))),
          h('tbody', x.attributes.map((a) => { const c = a.level === 'failing' ? 'st-bad' : a.level === 'warning' ? 'st-warn' : '';
            return h('tr', h('td' + (a.critical ? '' : '.muted'), String(a.id)), h('td', { class: c }, a.name), h('td', { class: c }, String(a.value)),
              h('td.muted', String(a.worst)), h('td.muted', String(a.threshold)), h('td', { class: a.critical && a.level !== 'good' ? c : '' }, a.raw_text || String(a.raw)),
              h('td', { class: c }, T.m(a.note) || '')); })))));
        body.appendChild(h('p.muted', T('Value and worst are the drive\'s own scores (higher is better); at or below the threshold the drive counts as failing. Amber rows: a count that only grows on a sick disk is not zero. Interface CRC errors are usually the cable or the connection.')));
      }
      if (log.length) {
        body.appendChild(h('h4', T('Self-test log')));
        body.appendChild(h('div.scroll', h('table.t', h('thead', h('tr', [T('Type'), T('Result'), T('At hour'), T('First error at LBA')].map((t) => h('th', t)))),
          h('tbody', log.map((e) => h('tr', h('td', e.type), h('td' + (e.failed ? '.st-bad' : ''), e.status), h('td.muted', String(e.hours)),
            h('td' + (e.failed ? '.st-bad' : ''), e.failed && e.lba != null ? Number(e.lba).toLocaleString() : '-')))))));
      }
      // read again while a self-test runs, as the screen does
      if (st.running) timer = setTimeout(() => { if (tab === 'smart' && sel.value === disk && body.isConnected) { body.textContent = ''; smart(); } }, 30000);
    }

    // ---- the surface scan ----
    async function scanPage() {
      const disk = sel.value, my = ++scanGen;
      const im = (await VG.api('GET', '/storage/scan/impact?disk=' + encodeURIComponent(disk))).data || {};
      // another disk or tab chosen while asking: this one is not drawn
      if (my !== scanGen || tab !== 'scan' || sel.value !== disk || !body.isConnected) return;
      const mode = h('select', [['read', T('Read')], ['verify', T('Verify (no data transfer)')], ['write', T('Write (erases the disk)')]].map(([v, t]) => h('option', { value: v }, t)));
      const block = h('select', [64, 128, 256, 512, 1024, 2048].map((n) => h('option', { value: String(n) }, T('{0} sectors', n))));
      block.value = '256';
      const start = h('input', { value: '0', inputmode: 'numeric', size: 12 }), end = h('input', { placeholder: T('the end'), inputmode: 'numeric', size: 12 });
      const compare = h('input', { type: 'checkbox' });
      compare.checked = true;
      const help = h('p.muted');
      const go = h('button.primary', { type: 'button' }, icon('play'), T(' Start'));
      const pause = h('button', { type: 'button' }, T('Pause')), stop = h('button', { type: 'button' }, icon('stop'), T(' Stop'));
      const other = h('p.st-warn.hidden', T('A scan of another disk is under way (below): one scan at a time.'));
      const cmpRow = h('label', compare, T(' Read back and compare (a second pass, twice the time)'));
      body.append(h('div.panel', h('div.acts', h('span', T('Mode')), mode, h('span', T('  Block')), block, h('span', T('  Start LBA')), start, h('span', T('  End LBA')), end, go, pause, stop),
        cmpRow, help, other));
      const H = { read: T('Read: every block is read (no cache) and timed.'),
        verify: T('Verify: the drive reads each block itself (READ VERIFY), nothing crosses the cable, so the times are the surface\'s alone. A USB bridge may not pass it: the scan then reads, and says so.'),
        write: T('Write, as Victoria\'s: a pattern is written over every block and each write timed (the map shows the writes); with Read back and compare, a second pass reads every block back. EVERYTHING ON THE DISK IS ERASED.') };
      const modeHelp = () => {
        let t = H[mode.value];
        if (mode.value === 'write' && (im.system || im.array || im.raid_member)) t += '\n' + disk + (im.system ? T(' holds the system: it is never written.') : T(' is in a RAID array: take it out of the array first.'));
        else if (mode.value === 'write' && (im.mounted || im.recorded)) t += T('\n{0} is {1}: recording onto it stops and it is unmounted first.', disk, im.recorded ? T('recorded onto') : T('mounted'));
        else if (im.recorded) t += T('\n{0} is recorded onto: Start asks whether recording onto it pauses for the scan (the times are then the surface\'s alone) or goes on beside it (the scan yields, its times include recording\'s).', disk);
        else if (im.mounted) t += T('\n{0} is mounted: the scan reads at the idle I/O priority, so what uses the disk goes first.', disk);
        help.textContent = t;
        cmpRow.hidden = mode.value !== 'write';
      };
      mode.onchange = modeHelp;
      modeHelp();
      // what stops or moves while recording onto the disk is suspended
      const eff = () => [im.cameras_move && im.cameras_move.length ? T('Recording goes on, onto the group\'s other disks: {0}.', camsList(im.cameras_move)) : '',
        im.cameras_stop && im.cameras_stop.length ? T('NOT RECORDED meanwhile (no other disk in the group): {0}.', camsList(im.cameras_stop)) : ''].filter(Boolean).join(' ');
      // The range as typed: whole numbers, the end after the start; empty: the
      // disk's start or end. Anything else is refused, never taken for 0.
      const range = () => {
        const a = start.value.trim(), b = end.value.trim();
        if ((a && !/^\d+$/.test(a)) || (b && !/^\d+$/.test(b))) return null;
        const s0 = a ? Number(a) : 0, e0 = b ? Number(b) : 0;
        if (e0 && e0 <= s0) return null;
        return { start: s0, end: e0 };
      };
      const rangeText = (r) => T('LBA {0} to {1}', r.start.toLocaleString(), r.end ? r.end.toLocaleString() : T('the end'));
      async function begin(extra) {
        const rg = range();
        if (!rg) { VG.toast(T('Start and End LBA: whole numbers, the end after the start (empty: the disk\'s start, its end)'), 'bad'); return; }
        const body2 = Object.assign({ disk, mode: mode.value, start: rg.start, end: rg.end, block: Number(block.value) }, extra);
        if (mode.value === 'write') body2.compare = compare.checked;
        const r = await VG.api('POST', '/storage/scan', body2);
        if (!r.ok && r.status !== 202) { VG.toast(T('Not started: {0}', VG.why(r)), 'bad'); return; }
        if (r.data && r.data.job) { VG.toast(T('Stopping recording onto {0}{1}...', disk, mode.value === 'write' && im.mounted ? T(' and unmounting it') : ''), 'ok');
          const j = await VG.job(r.data.job); VG.toast(j.message || (j.state === 'done' ? T('Started') : T('Not started')), j.state === 'done' ? 'ok' : 'bad'); }
        else VG.toast(T('{0} scan of {1} started', { read: T('Read'), verify: T('Verify'), write: T('Write') }[mode.value], disk), 'ok');
        look();
      }
      go.onclick = async () => {
        if (d.managed === false) { VG.toast(T('Not started: vigild does not manage this system'), 'bad'); return; }
        if (mode.value === 'write') {
          if (im.system || im.array || im.raid_member) { VG.toast(im.system ? T('{0} holds the system: it is never written', disk) : T('{0} is in a RAID array: take it out of the array first', disk), 'bad'); return; }
          const k = whole.find((x) => x.name === disk) || {}, rg = range();
          if (!rg) { VG.toast(T('Start and End LBA: whole numbers, the end after the start (empty: the disk\'s start, its end)'), 'bad'); return; }
          if (!await VG.ask({ title: T('Erase this disk and test it?'), yes: T('Erase and test'), body: h('p', T('{0}: {1}, {2}, {3}. Everything on it is lost: its partitions, files and recordings.{4}{5} Afterwards it has no filesystem: format it (Disk Manager) to record onto it again. It cannot be undone.', disk, k.model || T('model unknown'), gb(k.size), rangeText(rg), im.recorded ? T(' Recording onto it stops now. {0}', eff()) : '', im.mounted ? T(' It is unmounted first.') : '')) })) return;
          begin({ confirm: disk });
          return;
        }
        if (im.recorded) {
          // Cancel, Keep recording, Pause recording, as the screen asks
          const choice = await new Promise((done) => {
            const veil = h('div.veil');
            const end2 = (v) => { veil.remove(); done(v); };
            veil.appendChild(h('div.ask.win', h('h3', T('{0} is recorded onto. Pause recording onto it during the {1}?', disk, mode.value === 'verify' ? T('verify') : T('read'))),
              h('p.muted', T('Pause: the scan\'s times are the surface\'s alone. {0} Recording resumes by itself when the scan ends, is stopped or fails. Keep recording: the scan yields to it, and its times include recording\'s.', eff())),
              h('div.acts', h('button', { type: 'button', on: { click: () => end2(null) } }, T('Cancel')), h('button', { type: 'button', on: { click: () => end2(false) } }, T('Keep recording')),
                h('button.primary', { type: 'button', on: { click: () => end2(true) } }, T('Pause recording')))));
            document.body.appendChild(veil);
          });
          if (choice === null) return;
          begin({ pause_recording: choice });
          return;
        }
        begin({});
      };
      pause.onclick = async () => { const s2 = (await VG.api('GET', '/storage/scan')).data || {}; await VG.api('POST', '/storage/scan/' + (s2.state === 'paused' ? 'resume' : 'pause')); look(); };
      stop.onclick = async () => { await VG.api('POST', '/storage/scan/stop'); VG.toast(T('The scan stops after the block under way'), 'ok'); look(); };
      const title2 = h('h4'), stats = h('p.muted'), recLine = h('p.st-warn'), map = h('canvas.scanmap', { width: 800, height: 200 }), legend = h('div.acts'), bad = h('pre.bad'), msg = h('p');
      body.append(title2, stats, recLine, map, legend, bad, msg);
      const MODE = { read: T('Read'), verify: T('Verify'), write: T('Write') };
      async function look() {
        if (!body.isConnected || tab !== 'scan') { clearInterval(timer); return; }
        const r = await VG.api('GET', '/storage/scan');
        if (!r.ok) return;
        const x = r.data, act = x.state === 'running' || x.state === 'paused', here = x.disk === disk;
        go.hidden = act;
        pause.hidden = stop.hidden = !act || !here;
        pause.textContent = x.state === 'paused' ? T('Resume') : T('Pause');
        other.classList.toggle('hidden', !(act && !here));
        for (const c of [mode, block, start, end, compare]) c.disabled = act;
        if (x.state === 'idle') { title2.textContent = T('No scan yet'); stats.textContent = recLine.textContent = bad.textContent = msg.textContent = ''; map.hidden = true; legend.textContent = ''; return; }
        const ST = { running: T('under way'), paused: 'paused', done: 'done', stopped: 'stopped', failed: 'failed' };
        title2.textContent = T('{0} of {1}{2}: {3}, {4}%', MODE[x.mode], x.disk, x.model ? ' (' + x.model + ')' : '', ST[x.state] || x.state, (x.progress || 0).toFixed(1));
        const tm = (t) => { t = Math.max(0, Math.round(t || 0)); return Math.floor(t / 3600) + ':' + pad2(Math.floor(t / 60) % 60) + ':' + pad2(t % 60); };
        stats.textContent = T('LBA {0} of {1}   {2} MB/s   {3} sectors a block{4}   elapsed {5}   left {6}{7}', Number(x.lba || 0).toLocaleString(), Number(x.end || 0).toLocaleString(), (x.mbps || 0).toFixed(1), x.block, x.passes > 1 ? (x.pass > 1 ? T('   pass 2 of 2 (read back and compare)') : T('   pass 1 of 2 (write)')) : x.mode === 'write' ? T('   the map: write times') : '', tm(x.elapsed), x.eta != null ? tm(x.eta) : '-', x.read_instead ? T('   (read: the bridge does not pass VERIFY)') : '');
        recLine.textContent = act && x.recording_paused ? T('Recording onto {0} is paused for the scan: it resumes by itself when the scan ends, is stopped or fails.', x.disk) : '';
        // the sector map: a cell each digit, its colour the worst block's class
        map.hidden = false;
        const g = map.getContext('2d'), m = String(x.map || ''), n = m.length || 1, cols = 80, rows = Math.ceil(n / cols), cw = map.width / cols, ch = Math.min(12, map.height / Math.max(1, rows));
        g.clearRect(0, 0, map.width, map.height);
        for (let k = 0; k < m.length; ++k) { g.fillStyle = SCAN_COL[Number(m[k]) || 0]; g.fillRect((k % cols) * cw + 0.5, Math.floor(k / cols) * ch + 0.5, cw - 1, ch - 1); }
        legend.textContent = '';
        SCAN_CLS.forEach(([k, label], i) => legend.appendChild(h('span', h('i.dot', { style: { background: SCAN_COL[i + 1] } }), ' ' + label + ': ' + ((x.counts || {})[k] || 0) + '  ')));
        const b = x.bad || [];
        bad.textContent = !b.length ? (act ? T('Bad blocks: none so far.') : T('Bad blocks: none.'))
          : T('Bad blocks (LBA ranges):\n{0}{1}', b.map((y) => '  ' + Number(y.lba).toLocaleString() + ' - ' + Number(y.lba + y.count - 1).toLocaleString() + ' (' + y.count + ')').join('\n'), x.bad_more ? T('\nand {0} more ranges', x.bad_more) : '');
        msg.textContent = '';
        if (x.message) msg.append(x.message);
        if (x.mode === 'write' && !act && here) msg.append(' ', h('a', { href: '#/settings/storage/disks' }, T('Format it in Disk Manager')));
      }
      look();
      timer = setInterval(look, 1000);
    }
    show();
    return () => { clearInterval(timer); clearTimeout(timer); };
  }

  // ---- the list (settings.js's S: the group, id, title, permission, page, order, icon) ----
  // Channels: channels.js.
  // Where recording goes is automatic (a directory on each disk set to
  // Record), the root filesystem is for the host tests, the sub-streams'
  // share is the file's and the API's: none of them here.
  S('storage', 'basic', T('Basic'), 'storage', sectionPage('record', {
    lead: T('Recording goes onto the disks, arrays and shares set to Record (on the Disk Manager), each in a directory of its own: there is no directory to set.'),
    // The screen's fields only (pre_s and post_s are the Schedule's, as
    // there); the rest are the file's and the API's, as on the screen.
    parts: [[null, ['on_full', 'block', 'block_min', 'block_mb', 'images_pct']]],
    // Block size as on the recorder: the drop-down and the number its
    // choice takes, minutes or MiB, in one row (docs/recording.md "Segments").
    tweak: (f) => {
      const b = f.ws.block, rm = f.rowOf.block_min, rs = f.rowOf.block_mb;
      if (!b || !rm || !rs) return;
      const min = h('span.unit', f.ws.block_min.el, T(' min')), mb = h('span.unit', f.ws.block_mb.el, T(' MiB'));
      b.el.after(min, mb);
      rm.remove();
      rs.remove();
      const show = () => { min.hidden = b.get() !== 'time'; mb.hidden = b.get() !== 'size'; };
      b.el.addEventListener('change', show);
      show();
    },
  }), 10, 'floppy');
  S('storage', 'schedule', T('Schedule'), 'storage', schedule, 20, 'calendar');
  S('storage', 'recmode', T('Record Mode'), 'storage', recordMode, 30, 'adjust');
  S('storage', 'disks', T('Disk Manager'), 'storage', disks, 40, 'server');
  S('storage', 'raid', 'RAID', 'storage', raidPage, 50, 'stack');
  // Disk Groups (groups.js) at 60, after where the screen has RAID.
  S('storage', 'quota', T('Disk Quota'), 'storage', quotaPage, 70, 'pie');
  S('storage', 'maintenance', T('Disk Maintenance'), 'storage', maintenance, 80, 'stethoscope');
  S('storage', 'nas', T('Network Storage'), 'storage', nasPage, 90, 'share');
})();
