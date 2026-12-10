// SPDX-License-Identifier: GPL-3.0-or-later
// settings.js: the settings (docs/web.md "Settings"), the on-screen UI's
// groups and sub-pages. A sub-page is a form built from GET /api/v1/schema
// over one section of GET /api/v1/config (the model the on-screen UI uses,
// saved with PUT, the API's errors shown at their fields), or a page of
// its own over the management endpoints. VG.subpage adds one (another
// feature's page; docs/web.md "Adding a page").
'use strict';
(function () {
  const { h, icon } = VG;

  // The on-screen UI's settings screens, as its main menu opens them:
  // MANAGEMENT's Camera (the Channels screen), Network, Storage, System
  // and Account, and the cards Operation and Display (ui_menu.c).
  const GROUPS = [
    { id: 'camera', title: 'Channels', icon: 'cctv' },
    { id: 'network', title: 'Network', icon: 'network' },
    { id: 'storage', title: 'Storage', icon: 'storage' },
    { id: 'system', title: 'System', icon: 'settings' },
    { id: 'account', title: 'Account', icon: 'user' },
    { id: 'operation', title: 'Operation', icon: 'operation' },
    { id: 'display', title: 'Display', icon: 'display' },
    { id: 'alarm', title: 'Alarm', icon: 'alarm' },
    { id: 'backup', title: 'Backup', icon: 'backup' },
    { id: 'ai', title: 'AI', icon: 'ai' },
  ];
  // Where the pages were before they followed the screen's menus: a
  // bookmark of one still opens it.
  const MOVED = {
    'channels/cameras': 'camera/channels', 'channels/search': 'camera/channels', channels: 'camera/channels',
    'recording/record': 'storage/basic', 'recording/schedule': 'storage/schedule', 'recording/recmode': 'storage/recmode',
    recording: 'storage/basic', 'system/firmware': 'operation/firmware', 'system/maintenance': 'operation/maintenance',
    'system/mode': 'operation/mode', 'system/power': 'operation/status', 'system/configuration': 'operation/export',
    'accounts/users': 'account/users', 'accounts/groups': 'account/groups', 'accounts/password': 'account/password',
    accounts: 'account/users', 'camera/search': 'camera/channels',
    // pages only the web had, gone to follow the screen's menus: where
    // what they set is on the screen (or nowhere but the API)
    'system/web': 'system/zero', 'system/ui': 'system/general', 'display/live': 'display/osd',
    'operation/power': 'operation/status', 'network/rtsp': 'network/ports', 'network/onvif': 'network/ports',
    'network/netip': 'network/ports', 'account/password': 'account/users',
  };
  VG.aliases.push((parts) => {
    if (parts[0] !== 'settings') return null;
    if (!parts[1]) return '#/menu';
    const to = MOVED[parts[1] + '/' + (parts[2] || '')] || (!parts[2] && MOVED[parts[1]]);
    return to ? '#/settings/' + to + (parts.length > 3 ? '/' + parts.slice(3).map(encodeURIComponent).join('/') : '') : null;
  });
  const SUB = [];
  // VG.subpage({group, id, title, perm, probe, order, render(pane, args) -> cleanup})
  VG.subpage = function (p) {
    const i = SUB.findIndex((x) => x.group === p.group && x.id === p.id);
    const old = i >= 0 ? SUB[i] : null;
    const n = Object.assign({ order: 50 }, old && old.placeholder ? { probe: old.probe, order: old.order } : {}, p);
    if (i >= 0) SUB[i] = n; else SUB.push(n);
    if (n.probe) probe(n);
  };
  async function probe(p) {
    if (p.perm && !VG.me) { setTimeout(() => probe(p), 300); return; }
    const r = await VG.api('GET', p.probe);
    p.avail = r.status === 404 || r.status === 0 ? false : r.status !== 403;
  }

  // ---- the schema ----------------------------------------------------------------
  let schema = null;
  async function sections() {
    if (!schema) {
      const d = await VG.get('/schema');
      schema = {};
      for (const s of d.sections) schema[s.key] = s;
    }
    return schema;
  }

  // One setting's widget: {el, get(), set(v)}.
  // A choice as the screen's drop-downs name it: Overwrite, Time; the
  // names of things in capitals (HDMI, NFS), a value with digits as it is.
  const UPPER = new Set(['hdmi', 'vga', 'cvbs', 'nfs', 'smb', 'ftp', 'rtsp', 'onvif', 'netip', 'dhcp', 'ntp', 'tcp', 'udp',
    'http', 'https', 'ahd', 'tvi', 'cvi', 'pal', 'ntsc', 'osd', 'ip', 'dns', 'ddns', 'upnp', 'smtp', 'ssl', 'tls']);
  function choice(x) {
    if (!x) return '—';
    if (UPPER.has(x)) return x.toUpperCase();
    return /^[a-z][a-z-]*$/.test(x) ? x[0].toUpperCase() + x.slice(1) : x;
  }

  // `step`: a number between - and + with its range after it, as the
  // screen's spin boxes (ui_form.c); in a table's cell, the number alone.
  function widget(f, v, step) {
    let el;
    if (f.type === 'boolean') {
      el = h('input', { type: 'checkbox' });
      el.checked = !!v;
      return { el, get: () => el.checked, set: (x) => { el.checked = !!x; } };
    }
    if (f.type === 'enum') {
      el = h('select', f.values.map((x) => h('option', { value: x }, choice(x))));
      el.value = v == null ? f.default : v;
      return { el, get: () => el.value, set: (x) => { el.value = x; } };
    }
    if (f.type === 'integer') {
      el = h('input', { type: 'number', step: '1', min: f.min, max: f.max, inputmode: 'numeric' });
      el.value = v == null ? '' : v;
      const w = { el, get: () => (el.value === '' ? null : Number(el.value)), set: (x) => { el.value = x; } };
      if (!step) return w;
      // The buttons are the mouse's: the keyboard has the arrows in the
      // field itself, so they are not in the tab order.
      const by = (d) => () => {
        try { if (d > 0) el.stepUp(); else el.stepDown(); } catch (e) { return; }
        el.dispatchEvent(new Event('input', { bubbles: true }));
        el.dispatchEvent(new Event('change', { bubbles: true }));
      };
      w.el = h('span.spin', h('button.step', { type: 'button', tabindex: '-1', title: 'Less', on: { click: by(-1) } }, icon('minus')), el,
        h('button.step', { type: 'button', tabindex: '-1', title: 'More', on: { click: by(1) } }, icon('plus')),
        f.min != null && f.max != null ? h('span.range', f.min + ' … ' + f.max) : null);
      return w;
    }
    el = h('input', { type: f.secret === 'password' ? 'password' : 'text', maxlength: f.max_length || null,
                      autocomplete: f.secret ? 'new-password' : 'off', spellcheck: 'false' });
    el.value = v == null ? '' : v;
    if (f.secret === 'password') el.placeholder = v ? 'set (kept unless changed)' : '';
    return { el, get: () => el.value, set: (x) => { el.value = x; } };
  }

  function row(label, ctl, help, path) {
    const err = h('div.err.hidden');
    const r = h('div.row', { dataset: { path: path || '' } }, h('label', label),
      h('div.ctl', ctl, help ? h('div.help', help) : null, err));
    r.err = (m) => { r.classList.toggle('bad', !!m); err.textContent = m || ''; err.classList.toggle('hidden', !m); };
    return r;
  }

  // A form over an object section (or some of its fields, or all but `hide`).
  function objForm(sec, doc, only, hide) {
    const ws = {}, rows = [], rowOf = {};
    const el = h('div.panel');
    for (const f of sec.fields) {
      if (only && only.indexOf(f.key) < 0) continue;
      if (hide && hide.indexOf(f.key) >= 0) continue;
      if (f.internal) continue;          // vigild's own (cameras[].rec_id): collect() carries it from doc
      const w = ws[f.key] = widget(f, doc[f.key], true);
      const help = (f.help || '') + (f.live === false ? ' Takes effect when vigild starts again.' : '');
      const r = rowOf[f.key] = row(f.label || f.key, w.el, help, f.path);
      rows.push(r);
      el.appendChild(r);
    }
    return {
      el, ws, rowOf,
      own() { const o = {}; for (const k in ws) o[k] = ws[k].get(); return o; },
      collect() { return Object.assign({}, doc, this.own()); },
      clear() { rows.forEach((r) => r.err('')); },
    };
  }

  // The API's validation errors at their fields; the rest in a toast.
  function showErrors(root, r) {
    for (const r2 of root.querySelectorAll('.row')) if (r2.err) r2.err('');
    for (const c of root.querySelectorAll('[data-path].bad')) c.classList.remove('bad');
    const left = [];
    for (const e of (r.data && r.data.errors) || []) {
      const p = e.path.replace(/\[\d+\]/g, '[]');
      const row = root.querySelector('.row[data-path="' + e.path + '"]') || root.querySelector('.row[data-path="' + p + '"]');
      const cell = root.querySelector('[data-path="' + e.path + '"]');
      if (row && row.err) row.err(e.message);
      else if (cell) { cell.classList.add('bad'); cell.title = e.message; left.push(e.path + ': ' + e.message); }
      else left.push(e.path + ': ' + e.message);
    }
    VG.toast(VG.why(r) + (left.length ? ': ' + left.join('; ') : ''), 'bad');
  }

  // Save and Cancel, which the frame shows in its header (VG.frame).
  function saveBar(onSave, onCancel, extra) {
    return h('div.acts.sticky', extra || null,
      onCancel ? h('button', { type: 'button', on: { click: onCancel } }, icon('x'), 'Cancel') : null,
      h('button.primary', { type: 'button', on: { click: onSave } }, icon('floppy'), 'Save'));
  }
  VG.saveBar = saveBar;
  // For the pages in their own files (alarm.js).
  VG.set = { objForm: (...a) => objForm(...a), row: (...a) => row(...a), sections: () => sections(), showErrors: (...a) => showErrors(...a),
    channelList: () => channelList(), saveBar, sectionPage: (...a) => sectionPage(...a), kv: (...a) => kv(...a) };

  // The page's name is in the frame's header ("Storage > Basic"): here
  // only what it is about, as the screen's help at the top of a page.
  function title(pane, t, lead) {
    if (lead) pane.appendChild(h('p.lead', lead));
  }

  // A sub-page that is one section (or part of one) of vigil.yaml.
  function sectionPage(key, opt) {
    opt = opt || {};
    return async function (pane) {
      const s = (await sections())[key];
      const doc = await VG.get('/config/' + key);
      title(pane, opt.title || s.label, opt.lead || s.help);
      const parts = (opt.parts || [[null, null]]).map(([head, only]) => {
        const f = objForm(s, doc, only, opt.hide);
        if (opt.tweak) opt.tweak(f);
        if (head) pane.appendChild(h('h4', head));
        pane.appendChild(f.el);
        return f;
      });
      if (opt.after) await opt.after(pane, doc);
      // An action of the page (a test, Update now) uses the saved settings:
      // it is refused while the form differs from them, as on the screen.
      pane.vgDirty = () => {
        let body = Object.assign({}, doc);
        for (const f of parts) body = Object.assign(body, f.own());
        return JSON.stringify(body) !== JSON.stringify(doc);
      };
      const bar = saveBar(async () => {
        let body = Object.assign({}, doc);
        for (const f of parts) body = Object.assign(body, f.own());     // each part its own fields
        const r = await VG.api('PUT', '/config/' + key, body);
        if (!r.ok) { showErrors(pane, r); return; }
        Object.assign(doc, r.data);
        for (const f of parts) f.clear();
        VG.toast('Saved', 'ok');
      }, () => VG.route(), opt.action);
      if (opt.inline) bar.classList.remove('sticky');
      pane.appendChild(bar);
    };
  }



  function kv(pairs) {
    return h('div.panel', pairs.filter((p) => p).map(([k, v]) => h('div.row.ro', h('label', k), h('div.ctl', v == null || v === '' ? '—' : v))));
  }
  const fmtTime = (t) => (t ? new Date(t * 1000).toLocaleString() : 'never');
  const gb = (b) => (b ? (b / 1e9).toFixed(b < 1e10 ? 1 : 0) + ' GB' : '—');

  // ---- Recording -------------------------------------------------------------------
  const DAYS = ['mon', 'tue', 'wed', 'thu', 'fri', 'sat', 'sun'];
  const DAY_NAMES = ['Mon', 'Tue', 'Wed', 'Thu', 'Fri', 'Sat', 'Sun'];
  // A day's rows, a kind of event each: its letter, the schedule's event, its name.
  const EVS = [['C', 'continuous', 'Continuous'], ['M', 'motion', 'Motion'], ['A', 'alarm', 'Alarm'], ['I', 'ai', 'AI'], ['P', 'pos', 'POS']];
  const KINDS = [['record', 'Record'], ['snapshot', 'Snapshot']];
  const OFF = '-'.repeat(48);

  // Every channel the recorder has (a setting can be made before its camera), and which have a camera.
  async function channelList() {
    const cams = await VG.get('/config/cameras');
    const st = VG.status || {};
    const n = Math.max((st.platform && st.platform.max_channels) || 0, (st.channels && st.channels.length) || 0, cams.length, 1);
    return { cams, n, has: (i) => !!(cams[i] && cams[i].protocol) };
  }

  // A row of channel buttons with All after them: pick(i) gets 0..n-1, or n for All.
  function chanPick(ch, cur, pick) {
    const row = h('span.chpick');
    const draw = () => {
      row.textContent = '';
      for (let i = 0; i <= ch.n; ++i) {
        const b = h('button', { type: 'button', title: i < ch.n && !ch.has(i) ? 'No camera yet' : '', on: { click: () => { cur = i; draw(); pick(i); } } },
          i < ch.n ? String(i + 1) : 'All');
        if (i < ch.n && !ch.has(i)) b.classList.add('nocam');
        if (i === cur) b.classList.add('on');
        row.appendChild(b);
      }
    };
    draw();
    return row;
  }

  // The same row to tick any channels: each on or off by a click; All after
  // them ticks every one, or none when every one was. `on`: a Set of 0..n-1.
  function chanTicks(ch, on, changed) {
    const row = h('span.chpick');
    const draw = () => {
      row.textContent = '';
      const every = ch.n > 0 && on.size === ch.n;
      for (let i = 0; i <= ch.n; ++i) {
        const b = h('button', { type: 'button', title: i < ch.n && !ch.has(i) ? 'No camera yet' : '', on: { click: () => {
          if (i === ch.n) { if (every) on.clear(); else for (let k = 0; k < ch.n; ++k) on.add(k); }
          else if (on.has(i)) on.delete(i); else on.add(i);
          draw();
          if (changed) changed();
        } } }, i < ch.n ? String(i + 1) : 'All');
        if (i < ch.n && !ch.has(i)) b.classList.add('nocam');
        if (i < ch.n ? on.has(i) : every) b.classList.add('on');
        row.appendChild(b);
      }
    };
    draw();
    return row;
  }
  // "all", "1,3", "" and back, for `n` channels.
  const chansSet = (v, n) => new Set(v === 'all' ? Array.from({ length: n }, (_, i) => i)
    : String(v || '').split(/[ ,]+/).map(Number).filter((x) => x >= 1 && x <= n).map((x) => x - 1));
  const chansText = (set, n) => (n && set.size === n ? 'all' : [...set].sort((a, b) => a - b).map((i) => i + 1).join(','));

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
    const limit = (gb, days) => (gb && days ? gb + ' GB, ' + days + ' days' : gb ? gb + ' GB' : days ? days + ' days' : 'no limit');
    const fresh = () => { let k = items.length + 1; while (items.some((x) => x.name === 'quota' + k)) ++k;
      const o = {}; for (const f of s.fields) o[f.key] = f.default; o.name = 'quota' + k; o.cameras = ''; return o; };
    function list() {
      box.textContent = '';
      box.appendChild(h('h4', 'Quotas'));
      if (!items.length) box.appendChild(h('p.muted', 'No quotas: every channel may use the whole disk.'));
      else box.appendChild(h('div.scroll', h('table.t', h('thead', h('tr', ['Name', 'Channels', 'Main streams'].concat(hasSub ? ['Sub-streams'] : []).concat(['']).map((x) => h('th', x)))),
        h('tbody', items.map((q, i) => h('tr', h('td', q.name), h('td' + (q.cameras ? '' : '.muted'), q.cameras ? (q.cameras === 'all' ? 'all' : q.cameras) : 'none'),
          h('td', limit(q.max_gb, q.max_days)), hasSub ? h('td', limit(q.sub_max_gb, q.sub_max_days)) : null,
          h('td', h('button', { type: 'button', on: { click: () => edit(i, false) } }, icon('pencil'), ' Edit'), ' ',
            h('button.danger', { type: 'button', on: { click: async () => {
              if (!await VG.ask({ title: 'Remove the quota ' + q.name + '?', yes: 'Remove', body: h('p', 'Its channels are then limited only by the disk (once saved).') })) return;
              items.splice(i, 1);
              list();
            } } }, icon('trash'), ' Remove'))))))));
      box.appendChild(h('div.acts', h('button', { type: 'button', on: { click: () => { items.push(fresh()); edit(items.length - 1, true); } } }, icon('plus'), ' Add quota')));
    }
    function edit(i, isNew) {
      const q = Object.assign({}, items[i]);
      box.textContent = '';
      box.appendChild(h('h4', isNew ? 'New quota' : q.name));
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
      const panel = h('div.panel', row('Name', name, 'Letters, digits, - and _.'),
        row('Channels', btns, 'Lit: in this quota. A channel is in one quota at most: lit here, it leaves the one it was in. Dimmed: no camera yet.'),
        row('Main streams', h('span', 'Max size (GB) ', mg, '  Max days ', md), 'Their main streams\' recordings together; beyond it the oldest of them are deleted, ' +
          'whichever channel recorded them. Days: none is kept longer. 0: no limit.'),
        hasSub ? row('Sub-streams', h('span', 'Max size (GB) ', sg, '  Max days ', sd), 'The same for their recorded sub-streams (Schedule: Record sub-stream too).') : null);
      box.appendChild(panel);
      box.appendChild(h('div.acts',
        h('button.primary', { type: 'button', on: { click: () => {
          const nm = name.value.trim();
          if (!nm) { VG.toast('The quota needs a name', 'bad'); return; }
          if (!/^[A-Za-z0-9_-]+$/.test(nm)) { VG.toast('A name is letters, digits, - and _', 'bad'); return; }
          if (items.some((x, k) => k !== i && x.name === nm)) { VG.toast('There is a quota ' + nm + ' already', 'bad'); return; }
          // a channel lit here leaves the quota it was in
          items.forEach((x, k) => { if (k !== i) { const o = chansSet(x.cameras, ch.n); for (const c of on) o.delete(c); x.cameras = chansText(o, ch.n); } });
          items[i] = Object.assign(q, { name: nm, cameras: chansText(on, ch.n), max_gb: Number(mg.value) || 0, max_days: Number(md.value) || 0 },
            hasSub ? { sub_max_gb: Number(sg.value) || 0, sub_max_days: Number(sd.value) || 0 } : {});
          list();
        } } }, 'Done'),
        h('button', { type: 'button', on: { click: () => { if (isNew) items.splice(i, 1); list(); } } }, 'Cancel')));
      box.appendChild(h('p.muted', 'Done keeps it on this page; Save writes the page.'));
    }
    list();
    pane.appendChild(saveBar(async () => {
      const r = await VG.api('PUT', '/config/quota', items);
      if (!r.ok) { showErrors(pane, r); VG.toast('Not saved: ' + VG.why(r), 'bad'); return; }
      items = r.data;
      list();
      VG.toast('Saved', 'ok');
    }, () => VG.route()));
  }

  async function schedule(pane) {
    let list = await VG.get('/config/schedule');
    let rec = await VG.get('/config/record');
    let snap = await VG.get('/config/snapshot');
    const ch = await channelList();
    title(pane, 'Schedule', 'Per channel, a Record week (when its streams are recorded, by Record mode Auto) and a Snapshot week ' +
      '(when pictures are taken), each day a row per kind of event. A half hour records (takes pictures) when its Continuous row ' +
      'is drawn, or the row of an event that goes on (POS: nothing reports it yet). A channel with nothing drawn on Record records ' +
      'all the time. All: what is drawn is every channel\'s. Click or drag to draw.');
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
    const brushes = [['Draw', true], ['Erase', false]].map(([t, v]) => h('button', { type: 'button', on: { click: () => { draw_l = v; brushes.forEach((b, i) => b.classList.toggle('on', (i === 0) === v)); } } }, t));
    brushes[0].classList.add('on');
    const picker = chanPick(ch, 0, (i) => { if (cur < ch.n) last = cur; cur = i; show(); });
    pane.appendChild(h('div.acts', h('label', 'Channel '), picker));
    pane.appendChild(h('div.acts', tabs, h('span', '  '), brushes));
    const grid = h('div.scroll');
    pane.appendChild(grid);
    pane.appendChild(h('div.acts', EVS.map(([l, , t]) => h('span', h('span.dot.ev-' + l), t + '  '))));
    // As the screen's: Copy, a day picked (the day last painted, by
    // default) to the other days; Always and Clear, the rows of the kind
    // picked, or of every one.
    let lastDay = 0;
    const daySel = h('select', DAY_NAMES.map((n, i) => h('option', { value: String(i) }, n)));
    const kindSel = h('select', EVS.map(([, , name], r) => h('option', { value: String(r) }, name)).concat([h('option', { value: 'all' }, 'All events')]));
    const act = (f) => () => { f(shown()); spread(); render(); };
    const fill = (letter) => (w) => {
      for (let d = 0; d < 7; ++d) EVS.forEach(([l], r) => { if (kindSel.value === 'all' || Number(kindSel.value) === r) w[d * 5 + r] = letter ? l.repeat(48) : OFF; });
    };
    pane.appendChild(h('div.acts', daySel,
      h('button', { type: 'button', on: { click: act((w) => {
        const day = Number(daySel.value);
        for (let d = 0; d < 7; ++d) for (let r = 0; r < 5; ++r) w[d * 5 + r] = w[day * 5 + r];
        VG.toast(DAY_NAMES[day] + ' copied to every day', 'ok');
      }) } }, 'Copy the day to all days'),
      h('span', '   '), kindSel,
      h('button', { type: 'button', on: { click: act(fill(true)) } }, 'Always'),
      h('button', { type: 'button', on: { click: act(fill(false)) } }, 'Clear')));
    const recBox = h('div.panel'), snapBox = h('div.panel');
    const pre = h('input', { type: 'number', min: 0, max: 30, value: rec.pre_s }), post = h('input', { type: 'number', min: 0, max: 3600, value: rec.post_s });
    recBox.appendChild(row('Before an event (s)', pre, 'Event rows: the recording starts this long before the event.', 'record.pre_s'));
    recBox.appendChild(row('After it ends (s)', post, 'Event rows: the recording goes on this long after the event ends.', 'record.post_s'));
    const every = h('input', { type: 'number', min: 5, max: 86400, value: snap.interval });
    snapBox.appendChild(row('Continuous: a picture every (s)', every, 'Event rows take snapshot.event_count pictures as the event starts.', 'snapshot.interval'));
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
        const r = await VG.api('PUT', '/config/schedule', entries());
        if (!r.ok) { showErrors(pane, r); return; }
        list = r.data;
        load(list);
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
      VG.toast('Saved', 'ok');
    }, () => VG.route()));
    return () => window.removeEventListener('pointerup', up);
  }

  // Record mode: per channel, the main and the sub stream Auto (the Record week), Manual (always) or Stop,
  // and snapshots On (by the Snapshot week) or Off; kept in cameras[], an empty slot made for a channel
  // without a camera.
  const RM = [['record_main', 'Main stream', [['auto', 'Auto'], ['manual', 'Manual'], ['stop', 'Stop']], 'auto'],
    ['record_sub', 'Sub stream', [['auto', 'Auto'], ['manual', 'Manual'], ['stop', 'Stop']], 'stop'],
    ['snapshots', 'Snapshot', [['on', 'On'], ['off', 'Off']], 'on']];
  async function recordMode(pane) {
    const ch = await channelList();
    let cams = ch.cams;
    title(pane, 'Record mode', 'Auto: recorded by the schedule\'s Record week; Manual: all the time; Stop: never. The sub stream is ' +
      'recorded beside the main one, into chunks of its own: for playback over slow links, and kept longer where a disk quota says so. ' +
      'Snapshot On: pictures by the schedule\'s Snapshot week. All sets every channel; a channel without a camera keeps its own for the ' +
      'camera added later.');
    const val = RM.map(([key, , , def]) => Array.from({ length: ch.n }, (_, i) => (cams[i] && cams[i][key]) || def));
    const t = h('table.rmode');
    const head = h('tr', h('th'), h('th', 'All'));
    for (let i = 0; i < ch.n; ++i) head.appendChild(h('th', { class: ch.has(i) ? '' : 'nocam', title: ch.has(i) ? '' : 'No camera yet' }, String(i + 1)));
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
      VG.toast('Saved', 'ok');
    }, () => VG.route()));
  }

  // ---- Network -----------------------------------------------------------------------
  // Keep these network settings? The countdown from the API (pending), on
  // whatever page is open: the change waits for it even when the user has
  // moved on, as on the screen.
  let keepOpen = false;
  function keepAsk(after) {
    if (keepOpen) return;
    keepOpen = true;
    const line = h('p.muted');
    const veil = h('div.veil');
    let t = null;
    const end = (msg, kind) => { clearInterval(t); veil.remove(); keepOpen = false; if (msg) VG.toast(msg, kind); if (after) after(); };
    const act = (ok) => async () => {
      const r = await VG.api('POST', '/network/ethernet/' + (ok ? 'confirm' : 'revert'));
      end(r.ok ? (ok ? 'Network settings kept' : 'Undoing the network change') : VG.why(r), r.ok ? (ok ? 'ok' : 'bad') : 'bad');
    };
    veil.appendChild(h('div.ask.win', h('h3', 'Keep these network settings?'), line,
      h('div.acts', h('button', { type: 'button', on: { click: act(false) } }, 'Undo'), h('button.primary', { type: 'button', on: { click: act(true) } }, 'Keep'))));
    document.body.appendChild(veil);
    const tick = async () => {
      const r = await VG.api('GET', '/network/ethernet');
      if (!r.ok) return;                    // the address moved: the countdown goes on by itself
      if (!r.data.pending) { end('No confirmation: the previous network settings are back', 'bad'); return; }
      line.textContent = 'Undone in ' + r.data.pending.seconds + ' s unless you keep them.';
    };
    tick();
    t = setInterval(tick, 500);
  }
  // Network > Ethernet, as the screen's: its state, the settings (DHCP's
  // lease shown, greyed, while it is on), a change undone after 60 s
  // unless kept, the IP aliases and VNIC.
  async function ethernet(pane) {
    const d = await VG.get('/network/ethernet');
    title(pane, 'Ethernet');
    if (!d.managed) pane.appendChild(h('p.st-warn', '⚠ vigild does not manage this system\'s network: shown, not changed.'));
    const st = d.status || {};
    pane.appendChild(h('h4', 'Status'));
    pane.appendChild(netStatus(st));
    const c = d.config, F = {};
    const dhcp = h('input', { type: 'checkbox' });
    dhcp.checked = c.dhcp;
    pane.appendChild(h('h4', 'Settings'));
    const panel = h('div.panel', row('DHCP', dhcp, 'Get the address from the network\'s DHCP server.', 'dhcp'));
    for (const [k, l] of [['address', 'IP address'], ['netmask', 'Netmask'], ['gateway', 'Gateway'], ['dns1', 'DNS 1'], ['dns2', 'DNS 2'], ['mtu', 'MTU']]) {
      F[k] = h('input', { value: c[k] || '', inputmode: k === 'mtu' ? 'numeric' : 'decimal', spellcheck: 'false' });
      panel.appendChild(row(l, F[k], null, k));
    }
    // DHCP on: the address fields greyed, showing what the lease gave.
    const lease = { address: st.address, netmask: st.netmask, gateway: st.gateway, dns1: (st.dns || [])[0], dns2: (st.dns || [])[1] };
    const typed = {};                       // the static values, as stored or as typed since
    for (const k of ['address', 'netmask', 'gateway', 'dns1', 'dns2']) { typed[k] = c[k] || ''; F[k].addEventListener('input', () => { if (!dhcp.checked) typed[k] = F[k].value; }); }
    const syncDhcp = () => {
      for (const k of ['address', 'netmask', 'gateway', 'dns1', 'dns2']) {
        F[k].disabled = dhcp.checked;
        F[k].value = dhcp.checked ? lease[k] || '' : typed[k];
      }
    };
    dhcp.onchange = syncDhcp;
    syncDhcp();
    pane.appendChild(panel);
    pane.appendChild(h('p.muted', 'A change is undone after 60 s unless you keep it: if the new settings cut the recorder off, it comes back by itself.'));
    let al = null;
    pane.appendChild(saveBar(async () => {
      const body = { dhcp: dhcp.checked };
      for (const k in F) if (!(dhcp.checked && k !== 'mtu')) body[k] = k === 'mtu' ? Number(F[k].value || 0) : F[k].value;
      const ethDirty = body.dhcp !== !!c.dhcp || Object.keys(F).some((k) => !(dhcp.checked && k !== 'mtu') && String(body[k]) !== String(k === 'mtu' ? c.mtu || 0 : c[k] || ''));
      const alDirty = !!(al && al.dirty());
      // Aliases alone: saved on their own, no countdown.
      if (!ethDirty) { if (alDirty && await al.save() && pane.isConnected) VG.route(); return; }
      // The interface first: refused or not applied, nothing is saved (the
      // aliases typed stay to be saved again); applied, the aliases after it.
      if (!d.managed) { VG.toast('Not changed: vigild does not manage this system', 'bad'); return; }
      const r = await VG.api('PUT', '/network/ethernet', body);
      if (!r.ok && r.status !== 202) { showErrors(pane, r); return; }
      // asked only once the change is applied, as on the screen
      if (r.data && r.data.job) {
        const j = await VG.job(r.data.job);
        if (j.state !== 'done') { VG.toast('Not applied: ' + (j.message || j.state), 'bad'); return; }
      }
      if (alDirty) await al.save('Ethernet changed;');
      keepAsk(() => { if (pane.isConnected) VG.route(); });
    }, () => VG.route()));
    al = await aliasesPanel(pane, 'eth0', true);
    if (d.pending) keepAsk(() => { if (pane.isConnected) VG.route(); });
  }

  // Every IPv4 address ip listed at vigild's last look, the aliases marked.
  function addrsText(list) {
    if (!list) return null;
    return list.map((a) => a.address + (a.auto ? ' (alias, auto: VNIC)' : a.alias ? ' (alias)' : '')).join(', ');
  }

  // IP aliases of `ifname` (and VNIC on Ethernet): saved on their own, at once,
  // without the interface's countdown. VNIC's aliases are shown, not removable.
  async function aliasesPanel(pane, ifname, withVnic) {
    const d = await VG.get('/network/aliases');
    let list = d.aliases.map((a) => Object.assign({}, a));
    pane.appendChild(h('h4', 'IP aliases'));
    const panel = h('div.panel');
    pane.appendChild(panel);
    const vnic = h('input', { type: 'checkbox' });
    vnic.checked = d.vnic;
    const rows = h('div'), addr = h('input', { placeholder: '192.168.1.250/24', spellcheck: 'false', inputmode: 'decimal' });
    const addRow = row('Add an address', h('span', addr, ' ', h('button', { type: 'button', on: { click: add } }, 'Add')),
      'With its prefix. Kept beside the interface\'s own address, static or DHCP.', 'add');
    if (withVnic) panel.appendChild(row('VNIC', vnic, 'A camera added at a private address that none of the recorder\'s ' +
      'addresses reaches (XM\'s 192.168.1.10) gets an address in its /24 here, the first free one from .250 down (auto). ' +
      'It goes when no camera is left in that subnet.', 'vnic'));
    panel.appendChild(rows);
    panel.appendChild(addRow);
    function draw() {
      rows.textContent = '';
      list.forEach((a, i) => {
        if (a.interface !== ifname) return;
        const state = a.applied === undefined ? 'new: added when saved' : a.applied ? 'in force' : 'not on the interface yet';
        rows.appendChild(row(a.address, h('span', (a.auto ? 'auto (VNIC), ' : '') + state + ' ',
          a.auto ? null : h('button', { type: 'button', on: { click: () => { list.splice(i, 1); draw(); } } }, 'Remove')),
          null, 'aliases[' + list.filter((x) => !x.auto).indexOf(a) + ']'));
      });
      if (!rows.childNodes.length) rows.appendChild(h('p.muted', 'No aliases: the interface has its own address only.'));
    }
    function add() {
      const v = addr.value.trim(), ip = v.split('/')[0];
      if (!/^\d+\.\d+\.\d+\.\d+\/\d+$/.test(v)) { addRow.err('An address and its prefix: 192.168.1.250/24'); return; }
      if (list.some((a) => a.address.split('/')[0] === ip)) { addRow.err('Listed already'); return; }
      addRow.err('');
      list.push({ interface: ifname, address: v, auto: false });
      addr.value = '';
      draw();
    }
    draw();
    // Saved with the page's Save, as on the screen (on their own, without
    // the interface's countdown): the page asks whether they changed.
    const body = () => ({ vnic: withVnic ? vnic.checked : d.vnic,
      aliases: list.filter((a) => !a.auto).map((a) => ({ interface: a.interface, address: a.address })) });
    let stored = JSON.stringify(body());
    return {
      dirty: () => JSON.stringify(body()) !== stored,
      // what: the page's other change saved before ('Ethernet changed;'), for the toast
      save: async (what) => {
        const sent = JSON.stringify(body());
        const r = await VG.api('PUT', '/network/aliases', JSON.parse(sent));
        if (!r.ok) { showErrors(panel, r); VG.toast((what ? what + ' ' : '') + 'IP aliases not saved: ' + VG.why(r), 'bad'); return false; }
        stored = sent;                         // saved: a change back is one again
        VG.toast((what ? what + ' ' : '') + 'IP aliases saved', 'ok');
        return true;
      },
    };
  }

  // An interface's state as the screen's Status section (ui_set_network.c).
  function netStatus(st) {
    if (!st) return null;
    const link = !st.present ? 'no such interface' : !st.up ? 'down' : st.link === false ? 'no cable'
      : st.speed ? 'up, ' + st.speed + ' Mb/s ' + (st.duplex || '') : 'up';
    return kv([['Link', link], ['MAC address', st.mac], ['Address', st.address ? st.address + (st.netmask ? ' / ' + st.netmask : '') : ''],
      st.addresses ? ['Addresses in force', addrsText(st.addresses)] : null, ['Gateway', st.gateway], ['DNS', (st.dns || []).join(', ')]]);
  }
  // Network > Wi-Fi, as the screen's: the adapter (its driver and the
  // firmware's profile), the interface's state, the network to join with
  // Scan, its IP aliases.
  async function wifi(pane) {
    const d = await VG.get('/network/wifi');
    title(pane, 'Wi-Fi', 'A USB Wi-Fi adapter: the network to join.');
    const ads = d.adapters || [];
    if (!d.interface && !ads.length) {
      pane.appendChild(h('h4', 'No Wi-Fi adapter'));
      pane.appendChild(h('p.muted', 'No wireless interface and no USB Wi-Fi adapter this firmware has a driver for. Plug one in: it shows up here.'));
      return;
    }
    const ad = ads[0];
    if (ad) {
      pane.appendChild(h('h4', 'Adapter'));
      pane.appendChild(kv([['Device', (ad.name || 'unnamed') + ' (USB ' + ad.usb_id + ')'],
        ['Driver', ad.driver ? ad.driver + (ad.bound ? ', loaded' : ', not loaded yet') : 'none in this firmware'],
        ['Firmware profile', ad.profile || 'none for it'], ['wlandev', d.profile || 'not set']]));
      if (!ad.driver || !ad.profile) {
        pane.appendChild(h('p.st-warn', '⚠ This firmware has no driver profile for this adapter (/etc/wireless/usb), so it cannot be used.'));
        return;
      }
      if (!d.interface) pane.appendChild(h('p.muted', 'No wireless interface yet: Save sets wlandev to the profile above, loads the driver the firmware\'s way and ' +
        'joins the network; the firmware starts it by itself at every boot from then on.'));
    }
    if (d.interface) { pane.appendChild(h('h4', 'Status')); pane.appendChild(netStatus(d.status)); }
    pane.appendChild(h('h4', 'Network to join'));
    const ssid = h('input', { value: d.ssid || '', spellcheck: 'false', maxlength: 32 });
    const pw = h('input', { type: 'password', autocomplete: 'new-password', maxlength: 64 });
    const list = h('div.netlist');
    const scan = h('button', { type: 'button', disabled: !d.can_scan }, icon('search'), ' Scan');
    scan.onclick = async () => {
      list.textContent = '';
      list.appendChild(h('p.muted', 'Scanning...'));
      const r = await VG.api('GET', '/network/wifi/scan');
      list.textContent = '';
      if (!r.ok) { list.appendChild(h('p.st-bad', VG.why(r))); return; }
      const nets = r.data.networks || [];
      if (!nets.length) list.appendChild(h('p.muted', 'No networks found.'));
      for (const n of nets) list.appendChild(h('button', { type: 'button', on: { click: () => { ssid.value = n.ssid; } } },
        (n.secured ? '🔒 ' : '') + n.signal + ' dBm  ', h('b', n.ssid)));
    };
    pane.appendChild(h('div.panel', row('SSID', h('div', h('div.acts', ssid, scan),
      d.can_scan ? null : h('div.help', d.interface ? 'Scanning needs iw, which this firmware does not have.' : 'Scanning works once the adapter\'s interface is up.'), list), null, 'ssid'),
      row('Password', pw, d.password_set ? 'Set. Type a new one to change it; empty: an open network.' : 'Empty: an open network.', 'password')));
    let al = null;
    pane.appendChild(saveBar(async () => {
      const alDirty = !!(al && al.dirty());
      if (ssid.value === (d.ssid || '') && !pw.value) { if (alDirty) await al.save(); return; }
      // the network first; refused, nothing is saved
      const body = { ssid: ssid.value };
      if (pw.value) body.password = pw.value;
      const r = await VG.api('PUT', '/network/wifi', body);
      if (!r.ok && r.status !== 202) { showErrors(pane, r); return; }
      if (alDirty) await al.save('Wi-Fi saved;');
      else VG.toast('Saved', 'ok');
    }, () => VG.route()));
    if (d.interface) al = await aliasesPanel(pane, d.interface, false);
  }


  // Network -> LTE, as the screen's (ui_set_network.c): each USB modem,
  // its driver and the firmware profile, Use this profile; the interface.
  async function ltePage(pane) {
    const d = await VG.get('/network/lte');
    title(pane, 'LTE', 'A USB LTE modem: the firmware starts it at boot from its profile (wlandev).');
    const mods = d.modems || [];
    if (!d.interface && !mods.length) {
      pane.appendChild(h('h4', 'No modem found'));
      pane.appendChild(h('p.muted', 'No LTE modem\'s network interface (RNDIS, ECM, NCM or QMI) and no USB modem this firmware has a driver or a profile for. ' +
        'Plug one in: it shows up here.'));
      if (d.profile) pane.appendChild(kv([['wlandev', d.profile]]));
      return;
    }
    mods.forEach((m, k) => {
      if (!k) pane.appendChild(h('h4', 'Modem'));
      pane.appendChild(kv([['Device', (m.name || 'unnamed') + ' (USB ' + m.usb_id + ')'],
        ['Driver', m.driver ? m.driver + (m.bound ? ', loaded' : ', not loaded yet') : 'none in this firmware'],
        ['Firmware profile', m.profile || 'none for it']]));
      if (!m.profile) pane.appendChild(h('p.muted', 'No profile of /etc/wireless/modem names this modem: the firmware loads its driver only if the device\'s class matches (RNDIS, ECM, NCM).'));
      else if (m.profile === d.profile) pane.appendChild(h('p.st-ok', 'wlandev names this profile: the firmware starts the modem at boot.'));
      else {
        pane.appendChild(h('div.acts', h('button', { type: 'button', on: { click: async () => {
          const r = await VG.api('PUT', '/network/lte', { profile: m.profile });
          VG.toast(r.ok ? (r.data && r.data.message) || 'Saved: the modem starts at the next boot' : r.status === 409 ? 'Not changed: vigild does not manage this system' : VG.why(r), r.ok ? 'ok' : 'bad');
          if (r.ok) VG.route();
        } } }, 'Use this profile')));
        pane.appendChild(h('p.muted', 'Sets wlandev; the modem starts at the next boot. Wi-Fi and the modem share wlandev: a Wi-Fi profile set there is replaced.'));
      }
    });
    if (d.interface) {
      pane.appendChild(h('h4', 'Interface'));
      const st = d.status || {};
      pane.appendChild(kv([['Interface', d.interface], ['Driver', d.driver || '-'], ['wlandev', d.profile || '-'],
        ['State', st.up ? 'up ' + (st.address || '') : 'down'], st.addresses ? ['Addresses in force', addrsText(st.addresses)] : null]));
    }
  }

  // Network -> Ports: each server's port, in its own section.
  async function ports(pane) {
    title(pane, 'Ports');
    const P = [['web', 'listen', 'Web server', 'users', 'web', 'The zero channel: this screen in a browser (web.listen). 80 is HTTP\'s own port.'],
      ['api', 'listen', 'HTTP API', 'users', 'api', 'The HTTP API (api.listen): apps, scripts, the API\'s event WebSocket.'],
      ['onvif_server', 'port', 'ONVIF', 'network', 'onvif', 'ONVIF for video management software and other recorders (onvif_server). 8899 is XM\'s ONVIF port; 80, ONVIF\'s usual one, is the web server\'s here.'],
      ['rtsp_server', 'port', 'RTSP', 'users', 'rtsp', 'The cameras\' streams to players, VMS and other recorders (rtsp_server). 554 is RTSP\'s own; RTP over UDP goes from a pair of ports from 6970 up.'],
      ['netip_server', 'port', 'NETIP', 'network', 'netip', 'XM\'s NETIP for CMS, VMS and XMEye (netip_server); 34567 is XM\'s. It also answers XM\'s search on UDP 34569.']];
    const portOf = (v, k) => (k === 'listen' ? Number(String(v || '').replace(/^.*:/, '')) || 0 : Number(v) || 0);
    const withPort = (old, k, port) => (k === 'listen' ? (String(old).indexOf(':') >= 0 ? String(old).replace(/:[^:]*$/, ':') + port : String(port)) : port);
    const docs = {}, ins = {}, stateL = {}, port = {};
    pane.appendChild(h('h4', 'Servers'));
    const panel = h('div.panel');
    for (const [sec, k, label, perm, , help] of P) {
      const r = await VG.api('GET', '/config/' + sec);
      docs[sec] = r.ok ? r.data : null;
      port[sec] = docs[sec] ? portOf(docs[sec][k], k) : 0;
      ins[sec] = h('input', { type: 'number', min: 1, max: 65535, value: port[sec] || '', style: { width: '7em' } });
      ins[sec].disabled = !VG.can(perm) || !docs[sec] || !port[sec];
      stateL[sec] = h('div.help');
      panel.appendChild(row(label, h('div', ins[sec], stateL[sec], docs[sec] && !port[sec] && k === 'listen'
        ? h('div.help', sec === 'web' ? 'Off: web.listen is empty (System -> Zero channel).' : 'Off: api.listen is empty (System -> HTTP API).') : null), help, sec + '.' + k));
    }
    pane.appendChild(panel);
    if (!VG.can('users')) pane.appendChild(h('p.muted', 'Changing the web server\'s, the API\'s and RTSP\'s ports needs the users permission, as their sections (api, web, rtsp_server: who gets in) do.'));
    pane.appendChild(h('p.muted', 'Saved, a server moves to its new port at once; its open connections close (a browser showing the zero channel reconnects at the ' +
      'new address; ONVIF clients find the new port by WS-Discovery, XM\'s clients by their search). A port that cannot be had is refused, and said why.'));
    let t = null;
    const look = async () => {
      if (t && !pane.isConnected) { clearInterval(t); return; }
      const r = await VG.api('GET', '/network/ports');
      if (!r.ok) return;
      for (const [sec, , , , key] of P) {
        const x = r.data[key];
        if (!x) continue;
        stateL[sec].textContent = x.listening ? 'Listening on ' + x.listen : 'Not listening' + (x.why ? ': ' + x.why : '');
        stateL[sec].className = 'help' + (x.listening ? '' : ' st-warn');
      }
    };
    look();
    t = setInterval(look, 1000);
    pane.appendChild(saveBar(async () => {
      const want = {};
      for (const [sec] of P) want[sec] = port[sec] ? Number(ins[sec].value) || 0 : 0;
      for (let a = 0; a < P.length; ++a) for (let b = 0; b < a; ++b) {
        const x = P[a][0], y = P[b][0];
        if (want[x] && want[x] === want[y]) { VG.toast(P[b][2] + ' and ' + P[a][2] + ' cannot both be on port ' + want[x], 'bad'); return; }
      }
      // The order, planned before anything is sent: a server goes once no
      // other holds its new port any more. Two that would trade ports wait
      // on each other: a free port in between, as the screen says. This
      // page's own moves last (the page goes with it), so another that
      // wants its port now is refused, not half saved.
      const plan = [], cur = Object.assign({}, port);
      let left = P.filter(([sec]) => want[sec] !== port[sec] && sec !== 'web');
      while (left.length) {
        const p = left.find(([sec]) => !P.some(([o]) => o !== sec && cur[o] === want[sec]));
        if (!p) {
          const [a] = left, holder = P.find(([o]) => o !== a[0] && cur[o] === want[a[0]]);
          VG.toast(holder && holder[0] === 'web' ? a[2] + ' wants the web server\'s port: move the web server first and save, then ' + a[2]
            : 'Not saved: swapping two ports takes a free port in between', 'bad');
          return;
        }
        plan.push(p);
        cur[p[0]] = want[p[0]];
        left = left.filter((x) => x !== p);
      }
      for (const [sec, k, label] of plan) {
        const r = await VG.api('PUT', '/config/' + sec, Object.assign({}, docs[sec], { [k]: withPort(docs[sec][k], k, want[sec]) }));
        if (!r.ok) { VG.toast(label + ' port not saved: ' + VG.why(r), 'bad'); showErrors(pane, r); return; }
        docs[sec] = r.data;
        port[sec] = want[sec];
      }
      if (want.web && want.web !== port.web) {
        const r = await VG.api('PUT', '/config/web', Object.assign({}, docs.web, { listen: withPort(docs.web.listen, 'listen', want.web) }));
        if (!r.ok) { VG.toast('Web server port not saved: ' + VG.why(r), 'bad'); return; }
        location.href = location.protocol + '//' + location.hostname + ':' + want.web + '/';
        return;
      }
      VG.toast('Ports saved', 'ok');
      look();
    }, () => VG.route()));
  }

  function serviceAction(path, label) {
    return h('button', { type: 'button', on: { click: async (e) => {
      const pane = e.target.closest('.pane');
      if (pane && pane.vgDirty && pane.vgDirty()) { VG.toast('Save the settings first: ' + label + ' uses the saved ones', 'bad'); return; }
      const r = await VG.api('POST', path);
      if (!r.ok && r.status !== 202) { VG.toast(VG.why(r), 'bad'); return; }
      VG.toast(label + ': started (it uses the saved settings)', 'ok');
      if (r.data && r.data.job) { const j = await VG.job(r.data.job); VG.toast(label + ': ' + (j.message || j.state), j.state === 'done' ? 'ok' : 'bad'); }
    } } }, label);
  }
  async function serviceState(pane, key) {
    const r = await VG.api('GET', '/network/services');
    const s = r.ok && r.data[key];
    // what sends anything (DDNS, mail, Telegram) goes through curl
    if (r.ok && r.data.curl === false && ['ddns', 'smtp', 'telegram'].includes(key)) pane.appendChild(h('p.st-warn', 'This firmware has no curl: nothing can be sent.'));
    if (s && 'last' in s) pane.appendChild(kv([['Last', fmtTime(s.last) + (s.last ? (s.ok ? ', OK' : ', failed') : '')], ['Result', s.result]]));
    else if (s && s.note) pane.appendChild(h('p.muted', s.note));
  }

  // Webhooks (hooks[]): a row each with its last request (GET
  // /network/services), Edit in a form under the list, Test, Remove asked
  // first; the alarm rules pick a hook by name (on the recorder's Alarm page).
  async function hooksPage(pane) {
    const s = (await sections()).hooks;
    let items = await VG.get('/config/hooks');
    title(pane, 'Webhooks', s.help);
    const list = h('div.scroll'), editor = h('div');
    const add = h('button', { type: 'button', on: { click: () => edit(items.length) } }, icon('plus'), ' Add webhook');
    pane.appendChild(list);
    pane.appendChild(h('div.acts', add));
    pane.appendChild(editor);
    async function draw() {
      const r = await VG.api('GET', '/network/services');
      const st = (r.ok && r.data.hooks) || [];
      list.textContent = '';
      if (r.ok && r.data.curl === false) list.appendChild(h('p.lv-warning', 'This firmware has no curl: nothing can be sent.'));
      if (!items.length) { list.appendChild(h('p.muted', 'No webhook yet: Add one, then pick it in an alarm rule (Alarm > Rules on the recorder).')); return; }
      list.appendChild(h('table.t', h('thead', h('tr', ['Name', 'URL', 'Last request', ''].map((x) => h('th', x)))),
        h('tbody', items.map((it, i) => {
          const x = st.find((y) => y.name === it.name) || {};
          const last = !it.enabled ? h('span.muted', 'off') : !x.last ? h('span.muted', 'none yet')
            : h('span', { class: x.ok ? 'lv-good' : 'lv-failing' }, fmtTime(x.last) + ', ' + (x.result || (x.ok ? 'ok' : 'failed')));
          return h('tr', { dataset: { hook: it.name } }, h('td', { class: it.enabled ? '' : 'muted' }, it.name), h('td.muted', it.url), h('td', last),
            h('td', h('button', { type: 'button', on: { click: () => edit(i) } }, 'Edit'), ' ',
              h('button', { type: 'button', on: { click: () => test(it.name) } }, 'Test'), ' ',
              h('button', { type: 'button', on: { click: () => remove(i) } }, 'Remove')));
        }))));
    }
    function edit(i) {
      editor.textContent = '';
      const fresh = i >= items.length;
      const doc = fresh ? Object.fromEntries(s.fields.map((f) => [f.key, f.default])) : items[i];
      const f = objForm(s, doc);
      editor.appendChild(h('h4', fresh ? 'New webhook' : 'Webhook ' + doc.name));
      editor.appendChild(f.el);
      editor.appendChild(saveBar(async () => {
        const next = items.slice();
        next[i] = f.collect();
        const r = await VG.api('PUT', '/config/hooks', next);
        if (!r.ok) {
          // The errors' paths name the item: hooks[i].url is the form's hooks[].url.
          showErrors(editor, r);
          return;
        }
        items = r.data;
        editor.textContent = '';
        VG.toast('Saved', 'ok');
        draw();
      }, () => { editor.textContent = ''; }));
      editor.scrollIntoView && editor.scrollIntoView({ block: 'nearest' });
    }
    async function remove(i) {
      const ok = await VG.ask({ title: 'Remove the webhook ' + items[i].name + '?', yes: 'Remove',
        body: h('p', 'An alarm rule that sends to it must be changed first.') });
      if (!ok) return;
      const next = items.slice();
      next.splice(i, 1);
      const r = await VG.api('PUT', '/config/hooks', next);
      if (!r.ok) { showErrors(pane, r); return; }
      items = r.data;
      editor.textContent = '';
      draw();
    }
    async function test(name) {
      const r = await VG.api('POST', '/network/hooks/' + encodeURIComponent(name) + '/test');
      if (!r.ok && r.status !== 202) { VG.toast(VG.why(r), 'bad'); return; }
      if (r.data && r.data.job) {
        const j = await VG.job(r.data.job);
        VG.toast(name + ': ' + (j.message || j.state), j.state === 'done' ? 'ok' : 'bad');
      }
      draw();
    }
    await draw();
    const t = setInterval(draw, 5000);
    return () => clearInterval(t);
  }

  // LLDP: where this recorder is announced and the neighbours heard (GET
  // /network/lldp), under the form.
  // This recorder's announcements and the neighbours heard, every 2 s as
  // on the screen (the timer ends with the page).
  async function lldpState(pane) {
    const box = h('div');
    pane.appendChild(box);
    const draw = async () => {
      const r = await VG.api('GET', '/network/lldp');
      if (!r.ok || !box.isConnected) return;
      const d = r.data;
      box.textContent = '';
      box.appendChild(h('h4', 'This recorder'));
      box.appendChild(kv(!d.enabled ? [['LLDP', 'off: nothing is announced']]
        : d.interfaces.length ? d.interfaces.map((x) => [x.name, x.sending ? 'announced' : (x.error || 'starting')])
          : [['LLDP', 'no interface to announce on']]));
      box.appendChild(h('h4', 'Neighbours'));
      if (!d.neighbors.length) { box.appendChild(h('p.muted', d.enabled ? 'No neighbour heard yet.' : 'LLDP is off.')); return; }
      const port = (n) => n.port_id + (n.vlan ? ', VLAN ' + n.vlan : '');
      box.appendChild(h('div.scroll', h('table.t',
        h('thead', h('tr', ['Interface', 'Neighbour', 'Port', 'Address', 'Is'].map((x) => h('th', x)))),
        h('tbody', d.neighbors.map((n) => h('tr',
          h('td', n.interface), h('td', n.system_name || n.chassis_id), h('td', port(n)),
          h('td', n.management_address || '—'), h('td', n.enabled_capabilities || n.capabilities)))))));
    };
    await draw();
    const t = setInterval(() => { if (!box.isConnected) clearInterval(t); else draw(); }, 2000);
  }


  // Network > QoS, as the screen's (ui_set_network.c): the type, then the
  // four classes' DSCP with their names, editable for Custom only.
  const dscpName = (v) => {
    if (v % 8 === 0 && v >= 0 && v <= 56) return ['CS0 (best effort)', 'CS1', 'CS2', 'CS3', 'CS4', 'CS5', 'CS6', 'CS7'][v / 8];
    if (v >= 10 && v <= 38 && v % 2 === 0 && v % 8 !== 0 && v % 8 <= 6) return ['AF11', 'AF12', 'AF13', 'AF21', 'AF22', 'AF23', 'AF31', 'AF32', 'AF33', 'AF41', 'AF42', 'AF43'][(Math.floor(v / 8) - 1) * 3 + (v % 8) / 2 - 1];
    return v === 46 ? 'EF' : v === 44 ? 'VOICE-ADMIT' : v === 1 ? 'LE (lower effort)' : '';
  };
  async function qosPage(pane) {
    const s = (await sections()).qos;
    let doc = await VG.get('/config/qos');
    const def = {};
    for (const f of s.fields) def[f.key] = f.default;
    const CLS = [['video', 'Video', 'The zero channel\'s picture (the web server\'s WebSocket), the NETIP server\'s live streams.'],
      ['management', 'Management', 'The HTTP API, the web pages and logins, the ONVIF service and WS-Discovery, the NETIP server\'s requests and search answers, DDNS, camera searches.'],
      ['camera', 'Cameras', 'vigild\'s connections to cameras: RTSP and NETIP control, and the ACKs of the video they send.'],
      ['alarm', 'Alarms and events', 'The API\'s event WebSocket, the alarm center\'s POSTs and the mails.']];
    const type = h('select', [['off', 'Off'], ['standard', 'Standard (RFC 4594)'], ['custom', 'Custom']].map(([v, t]) => h('option', { value: v }, t)));
    pane.appendChild(h('h4', 'QoS (DSCP marking)'));
    pane.appendChild(h('div.panel', row('QoS type', type, 'Marks the packets vigild sends with a DSCP class, for switches and routers that queue by it.', 'qos.type')));
    const offNote = h('p.muted', 'Nothing is marked: every packet goes with DSCP 0 (best effort).');
    const clsHead = h('h4', 'DSCP per traffic class'), clsBox = h('div.panel');
    const nums = {};
    for (const [k, label, help] of CLS) {
      const n = h('input', { type: 'number', min: 0, max: 63, style: { width: '5em' } }), nm = h('span.muted');
      n.oninput = () => { nm.textContent = ' ' + dscpName(Number(n.value)); };
      nums[k] = [n, nm];
      clsBox.appendChild(row(label, h('span', n, nm), help, 'qos.' + k));
    }
    pane.append(offNote, clsHead, clsBox, h('p.muted', 'Applied at once to new connections, to the cameras\' sessions and to open WebSockets; an open web page or API ' +
      'connection keeps its old mark until it reconnects. Only vigild\'s own packets are marked, not other programs\' (sshd, ntpd).'));
    const show = () => {
      const t = type.value;
      offNote.hidden = t !== 'off';
      clsHead.hidden = clsBox.hidden = t === 'off';
      for (const [k] of CLS) {
        const v = t === 'standard' ? def[k] : doc[k];
        nums[k][0].value = v;
        nums[k][0].disabled = t !== 'custom';
        nums[k][1].textContent = ' ' + dscpName(Number(v));
      }
    };
    type.value = doc.type;
    type.onchange = show;
    show();
    pane.appendChild(saveBar(async () => {
      // Only Custom takes the numbers: the others keep the stored ones for
      // when it is chosen again.
      const body = Object.assign({}, doc, { type: type.value });
      if (type.value === 'custom') for (const [k] of CLS) body[k] = Number(nums[k][0].value);
      const r = await VG.api('PUT', '/config/qos', body);
      if (!r.ok) { showErrors(pane, r); return; }
      doc = r.data;
      VG.toast('Saved', 'ok');
    }, () => VG.route()));
  }

  // ---- Storage -------------------------------------------------------------------------
  // P2P: the Camex networks joined (GET /network/p2p) with their clients'
  // state; Add and Edit open the network's form (POST, PUT
  // /network/p2p/<name>), Remove asks first (DELETE).
  async function p2pPage(pane) {
    const s = (await sections()).p2p;
    title(pane, 'P2P', 'Camex networks this recorder joins: its web page and cameras are then reached through the network\'s tunnel.');
    const note = h('div'), box = h('div.scroll'), editor = h('div'), add = h('button', { type: 'button' }, icon('plus'), ' Add');
    pane.appendChild(note);
    pane.appendChild(box);
    pane.appendChild(h('div.acts', add));
    pane.appendChild(editor);
    let timer;
    const where = (x) => x.server + (x.port !== 5800 ? ':' + x.port : '');
    function state(x) {
      const st = x.status || {};
      if (!x.enabled || st.state === 'off') return h('span', h('span.dot.none'), 'off');
      if (st.state === 'connected') return h('span', h('span.dot.ok'), 'connected, ' + st.interface + ' ' + st.address);
      if (st.state === 'error') return h('span', h('span.dot.bad'), (st.retry_in ? 'again in ' + st.retry_in + ' s: ' : '') + st.message + (st.restarts ? '; restarts: ' + st.restarts : ''));
      if (st.state === 'unavailable') return h('span', h('span.dot.bad'), st.message || 'not available');
      return h('span', h('span.dot.none'), 'connecting...' + (st.message ? ' ' + st.message : '') + (st.restarts ? '; restarts: ' + st.restarts : ''));
    }
    function peers(x) {
      const p = (x.status && x.status.peers) || [];
      return p.map((q) => q.id + (q.path === 'direct' ? ' (direct)' : ' (via server)')).join(', ');
    }
    async function draw() {
      const r = await VG.api('GET', '/network/p2p');
      if (!r.ok) { box.textContent = VG.why(r); return; }
      note.textContent = '';
      if (!r.data.available) note.appendChild(h('p.err', 'P2P is not available on this image: it has no camex.'));
      else if (!r.data.managed) note.appendChild(h('p.err', 'vigild does not manage this system: nothing is started.'));
      box.textContent = '';
      if (!r.data.networks.length) { box.appendChild(h('p.muted', 'No networks yet.')); return; }
      box.appendChild(h('table.t', h('thead', h('tr', ['Name', 'Server', 'State', 'Client ID', 'Peers', ''].map((x) => h('th', x)))),
        h('tbody', r.data.networks.map((x) => h('tr', h('td', x.name), h('td', where(x)), h('td', state(x)),
          h('td', (x.status && x.status.client_id) || x.client_id || ''), h('td', peers(x)), h('td',
            h('button', { type: 'button', on: { click: () => edit(x) } }, 'Edit'), ' ',
            h('button.danger', { type: 'button', on: { click: () => remove(x) } }, 'Remove')))))));
    }
    function edit(x) {
      editor.textContent = '';
      const doc = {};
      for (const f of s.fields) doc[f.key] = x ? x[f.key] : f.default;
      const f = objForm(s, doc, null, ['options']);         // as the screen's window: options are the file's and the API's
      for (const r of f.el.querySelectorAll('.row')) r.dataset.path = r.dataset.path.replace(/^p2p\[\]\./, '');
      editor.appendChild(h('h4', x ? 'Edit ' + x.name : 'Add network'));
      editor.appendChild(f.el);
      editor.appendChild(h('div.acts', h('button.primary', { type: 'button', on: { click: async () => {
        const v = f.own();
        const r = x ? await VG.api('PUT', '/network/p2p/' + encodeURIComponent(x.name), v) : await VG.api('POST', '/network/p2p', v);
        if (!r.ok) { showErrors(editor, r); return; }
        editor.textContent = '';
        VG.toast('Saved', 'ok');
        draw();
      } } }, 'Save'), h('button', { type: 'button', on: { click: () => { editor.textContent = ''; } } }, 'Cancel')));
      editor.scrollIntoView({ behavior: 'smooth', block: 'nearest' });
    }
    async function remove(x) {
      if (!confirm('Remove ' + x.name + '? Its client stops.')) return;
      const r = await VG.api('DELETE', '/network/p2p/' + encodeURIComponent(x.name));
      if (!r.ok) { VG.toast(VG.why(r), 'bad'); return; }
      VG.toast('Removed', 'ok');
      draw();
    }
    add.onclick = () => edit(null);
    await draw();
    timer = setInterval(() => { if (pane.isConnected) draw(); else clearInterval(timer); }, 3000);
    return () => clearInterval(timer);
  }

  // Network storage: the shares (GET /storage/nas) with their state; Add and
  // Edit open the share's form (POST, PUT /storage/nas/<name>), Test tries
  // the form as it is, Remove asks first (DELETE).
  async function nasPage(pane) {
    const s = (await sections()).nas;
    const ch = await channelList();
    title(pane, 'Network storage', 'SMB and NFS shares, each mounted at /mnt/nas/<name>: a recording path under it records onto the share. FTP servers are not mounted: the snapshots and recordings of the channels and events chosen are uploaded to them.');
    const box = h('div.scroll'), editor = h('div'), add = h('button', { type: 'button' }, icon('plus'), ' Add');
    pane.appendChild(box);
    pane.appendChild(h('div.acts', add));
    pane.appendChild(editor);
    let data = null, timer;
    const where = (x) => (x.type === 'ftp' ? 'ftp://' + x.server + (x.port && x.port !== 21 ? ':' + x.port : '') + '/' + (x.path || '').replace(/^\/+/, '')
      : x.type === 'nfs' ? x.server + ':' + x.share : '//' + x.server + '/' + x.share.replace(/^\/+/, ''));
    const kind = (x) => (x.type === 'ftp' ? 'FTP' : x.type === 'nfs' ? 'NFSv' + x.nfs_version : 'SMB');
    function state(x) {
      if (x.type === 'ftp') {
        // Not mounted: how its uploads go.
        const u = x.upload || {};
        if (u.fails && u.error) return h('span', h('span.dot.bad'), u.error);
        if (!((x.video_cameras && x.video_events) || (x.snapshot_cameras && x.snapshot_events))) return h('span', h('span.dot.none'), 'uploads off');
        if (u.done || u.queued) return h('span', h('span.dot.ok'), (u.done || 0) + ' uploaded' + (u.queued ? ', sending...' : ''));
        return h('span', h('span.dot.none'), 'nothing to upload yet');
      }
      if (x.mounted) return h('span', h('span.dot.ok'), 'mounted' + (x.protocol ? ', ' + x.protocol : ''));
      if (x.status && x.status.last && !x.status.ok) return h('span', h('span.dot.bad'), x.status.result);
      return h('span', h('span.dot.none'), x.status && x.status.last ? 'not mounted: trying again' : 'mounting...');
    }
    async function draw() {
      const r = await VG.api('GET', '/storage/nas');
      if (!r.ok) { box.textContent = VG.why(r); return; }
      data = r.data;
      box.textContent = '';
      // what this system cannot mount is said in the share's window, as on the screen
      if (!data.shares.length) { box.appendChild(h('p.muted', 'No network storage yet.')); return; }
      box.appendChild(h('table.t', h('thead', h('tr', ['Name', 'Type', 'Server / share', 'State', ''].map((x) => h('th', x)))),
        h('tbody', data.shares.map((x) => h('tr', h('td', x.name), h('td', kind(x)), h('td', { style: { wordBreak: 'break-all' } }, where(x)),
          h('td', state(x)), h('td',
            h('button', { type: 'button', on: { click: () => edit(x) } }, 'Edit'), ' ',
            h('button.danger', { type: 'button', on: { click: () => remove(x) } }, 'Remove')))))));
    }
    function edit(x) {
      editor.textContent = '';
      const doc = {};
      for (const f of s.fields) doc[f.key] = x ? x[f.key] : f.default;
      // FTP's uploads: Video and Snapshots, each the Schedule's channel
      // picker and its kinds of event (their dots and names).
      const UPS = [['Upload video', 'video_cameras', 'video_events', 'Recordings of these channels: a clip of each event ticked '
        + '(record.pre_s before it to record.post_s after it); Continuous: the recording itself, a clip per record.block_min '
        + 'minutes (blocks by time; else an hour), uploaded as each ends.'],
      ['Upload snapshots', 'snapshot_cameras', 'snapshot_events', 'Snapshots of these channels: Continuous, the Snapshot '
        + 'week\'s pictures every interval; an event, the pictures taken for it. One taken by hand goes whatever is ticked.']];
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
        VG.toast('Saved', 'ok');
        draw();
      } } }, 'Save');
      f.el.addEventListener('change', show);
      editor.appendChild(h('h4', x ? 'Edit ' + x.name : 'Add network storage'));
      editor.appendChild(f.el);
      editor.appendChild(warn);
      editor.appendChild(h('div.acts', save,
        h('button', { type: 'button', on: { click: async () => {
          const r = await VG.api('POST', '/storage/nas/test', Object.assign(own(), x ? { stored: x.name } : {}));
          if (!r.ok && r.status !== 202) { showErrors(editor, r); return; }
          VG.toast('Test: started', 'ok');
          if (r.data && r.data.job) { const j = await VG.job(r.data.job); VG.toast('Test: ' + (j.message || j.state), j.state === 'done' ? 'ok' : 'bad'); }
        } } }, 'Test'),
        h('button', { type: 'button', on: { click: () => { editor.textContent = ''; } } }, 'Cancel')));
      show();
      editor.scrollIntoView({ behavior: 'smooth', block: 'nearest' });
    }
    async function remove(x) {
      if (!confirm('Remove ' + x.name + '? ' + (x.type === 'ftp' ? 'Nothing more is uploaded to it' : 'It is unmounted') + '; its files stay.')) return;
      const r = await VG.api('DELETE', '/storage/nas/' + encodeURIComponent(x.name));
      if (!r.ok) { VG.toast(VG.why(r), 'bad'); return; }
      VG.toast('Removed', 'ok');
      draw();
    }
    add.onclick = () => edit(null);
    await draw();
    timer = setInterval(() => { if (pane.isConnected) draw(); else clearInterval(timer); }, 3000);
    return () => clearInterval(timer);
  }

  // Storage > RAID, as the screen's (ui_set_raid.c): the arrays' table with
  // Replace disk and Delete, the replace form, New array, the note.
  const RAID_LEVEL = { raid1: 'RAID 1 (mirror)', raid0: 'RAID 0 (stripe)', raid10: 'RAID 10 (mirrored pairs)', raid5: 'RAID 5 (parity)' };
  const raidState = (a) => {
    const s = { inactive: 'not running' }[a.state] || a.state;
    if (a.progress == null) return s;
    const p = a.progress.toFixed(1) + ' %';
    return a.eta == null ? s + ' ' + p : a.eta >= 3600 ? s + ' ' + p + ', ' + Math.floor(a.eta / 3600) + ' h ' + Math.floor(a.eta / 60) % 60 + ' min left'
      : s + ' ' + p + ', ' + Math.ceil(a.eta / 60) + ' min left';
  };
  async function raidPage(pane) {
    title(pane, 'RAID');
    const note = h('div'), table = h('div'), job = h('p.muted'), rep = h('div'), fresh = h('div');
    pane.appendChild(note);
    pane.appendChild(table);
    pane.appendChild(job);
    pane.appendChild(rep);
    pane.appendChild(fresh);
    pane.appendChild(h('p.muted', 'An array is one disk to the rest: record onto it in Disk Manager. For a second copy of chosen cameras on another disk or a ' +
      'network share, use a redundant group in Disk Groups instead; the two combine.'));
    let d = null, sig = '', dsig = '', busy = false, level = '';
    const ticked = new Set();
    const diskText = (k) => k.name + '  ' + gb(k.size) + '  ' + (k.model || 'disk').slice(0, 40) + (k.usb ? ' (USB)' : '');
    async function follow(r, what) {
      if (!r.ok) { VG.toast(r.status === 409 && /manage/.test(VG.why(r)) ? 'vigild does not manage this system' : VG.why(r), 'bad'); return; }
      busy = true;
      job.textContent = what + '...';
      const end = r.data && r.data.job ? await VG.job(r.data.job, (j) => { if (j.message) job.textContent = what + ': ' + j.message; }) : { state: 'done' };
      busy = false;
      job.textContent = '';
      VG.toast(end.message || (end.state === 'done' ? 'Done' : 'Failed'), end.state === 'done' ? 'ok' : 'bad');
      look(true);
    }
    function repShow(a) {
      rep.textContent = '';
      if (!d.disks.length) { VG.toast('No free disk to put in: connect one (its contents are erased)', 'bad'); return; }
      const bad = a.members.some((m) => m.state === 'failed' || m.state === 'missing');
      const mem = h('select', (bad ? [['', 'the failed and missing ones']] : []).concat(
        a.members.filter((m) => m.disk && m.state !== 'failed').map((m) => [m.disk, m.disk + ' (' + m.state + ')'])).map(([v, t]) => h('option', { value: v }, t)));
      const nd = h('select', d.disks.map((k) => h('option', { value: k.name }, diskText(k))));
      rep.appendChild(h('div.panel', h('h4', 'Replace a disk of ' + a.name),
        h('p.muted', 'md rebuilds the array onto the new disk while recording goes on; everything on the new disk is erased. A good member chosen here is taken out first.'),
        row('In place of', mem), row('New disk', nd),
        h('div.acts', h('button', { type: 'button', on: { click: () => { rep.textContent = ''; } } }, 'Cancel'),
          h('button.primary', { type: 'button', on: { click: async () => {
            const body = { disk: nd.value };
            if (mem.value) body.member = mem.value;
            const r = await VG.api('POST', '/storage/raid/' + encodeURIComponent(a.name) + '/replace', body);
            if (r.ok) rep.textContent = '';
            follow(r, a.name + ': ' + nd.value + ' going in');
          } } }, 'Replace and rebuild'))));
      rep.scrollIntoView({ block: 'nearest' });
    }
    function drawTable() {
      table.textContent = '';
      if (!d.arrays.length) { table.appendChild(h('p.muted', 'No array yet: tick two disks or more below to make one.')); return; }
      table.appendChild(h('div.scroll', h('table.t', h('thead', h('tr', ['Array', 'Level', 'Size', 'State', 'Disks', ''].map((x) => h('th', x)))),
        h('tbody', d.arrays.map((a) => {
          const failed = a.members.filter((m) => m.state === 'failed').length, missing = a.members.filter((m) => m.state === 'missing').length;
          const disks = a.members.filter((m) => m.disk).map((m) => m.disk + ' ' + m.state).concat(missing > failed ? [(missing - failed) + ' missing'] : []).join(', ');
          const canRep = a.level !== 'raid0' && a.state !== 'failed' && a.state !== 'inactive';
          return h('tr', h('td', a.name), h('td', 'RAID ' + a.level.replace(/^raid/, '')), h('td', a.size ? gb(a.size) : '-'),
            h('td.st-' + (a.state === 'clean' ? 'ok' : a.state === 'failed' || a.state === 'inactive' ? 'bad' : 'warn'), raidState(a)),
            h('td' + (failed || missing ? '.st-warn' : ''), disks),
            h('td', canRep ? h('button', { type: 'button', disabled: !d.managed, on: { click: () => repShow(a) } }, 'Replace disk') : null, ' ',
              h('button.danger', { type: 'button', disabled: !d.managed, on: { click: async () => {
                const list = a.members.filter((m) => m.disk).map((m) => m.disk).join(', ');
                if (!await VG.ask({ title: 'Delete ' + a.name + '?', yes: 'Delete',
                  body: h('p', 'Everything on it is lost, its recordings too; ' + (list || 'its disks') + ' become free disks.') })) return;
                follow(await VG.api('POST', '/storage/raid/' + encodeURIComponent(a.name) + '/delete', { confirm: a.name }), 'Deleting ' + a.name);
              } } }, 'Delete')));
        })))));
    }
    function drawNew() {
      fresh.textContent = '';
      if (!d.supported || !(d.levels || []).length) return;
      const lv = h('select', d.levels.map((l) => h('option', { value: l.level }, RAID_LEVEL[l.level] || l.level)));
      const box = h('div');
      const info = h('p.muted'), create = h('button.primary', { type: 'button' }, icon('plus'), ' Create array');
      const upd = () => {
        const l = lv.value, min = (d.levels.find((x) => x.level === l) || {}).min_disks || 2;
        const sel = d.disks.filter((k) => ticked.has(k.name)), n = sel.length, small = Math.min(...sel.map((k) => k.size));
        let t, ok = false;
        if (n < min) t = (RAID_LEVEL[l] || l) + ' takes ' + min + ' disks or more: ' + n + ' ticked.';
        else if (l === 'raid10' && n % 2) t = 'RAID 10 takes an even number of disks (mirrored pairs): ' + n + ' ticked.';
        else {
          const cap = l === 'raid1' ? small : l === 'raid5' ? small * (n - 1) : l === 'raid10' ? small * n / 2 : small * n;
          t = l === 'raid0' ? n + ' disks: ' + gb(cap) + ', and no copy: one disk failing loses all its video.'
            : l === 'raid1' ? n + ' disks: ' + gb(cap) + '; recording goes on while ' + (n - 1) + ' of them fail' + (n - 1 > 1 ? '' : 's') + '.'
            : l === 'raid10' ? n + ' disks: ' + gb(cap) + '; recording goes on while one disk of each pair fails.'
            : n + ' disks: ' + gb(cap) + '; recording goes on while one of them fails.';
          ok = true;
        }
        info.textContent = t;
        info.className = ok ? 'muted' : 'st-warn';
        create.disabled = !ok || !d.managed;
      };
      if (!d.disks.length) box.appendChild(h('p.muted', 'No free disk: an array takes whole disks that are in no other array.'));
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
        const list = names.length > 1 ? names.slice(0, -1).join(', ') + ' and ' + names[names.length - 1] : names[0];
        if (!await VG.ask({ title: 'Create array', yes: 'Create', body: h('p', 'Make a ' + (RAID_LEVEL[lv.value] || lv.value) + ' of ' + list + '? Everything on ' +
          (names.length > 2 ? 'them' : 'both') + ' is erased. The array is formatted and mounted; record onto it in Disk Manager.') })) return;
        const r = await VG.api('POST', '/storage/raid', { level: lv.value, disks: names, confirm: names.join(',') });
        if (r.ok) ticked.clear();
        follow(r, 'Making a ' + (RAID_LEVEL[lv.value] || lv.value));
      };
      fresh.appendChild(h('h4', 'New array'));
      fresh.appendChild(h('div.panel', row('Level', lv, 'RAID 1 keeps a copy on each disk; RAID 10 stripes over mirrored pairs; RAID 5 keeps parity, one disk\'s room; RAID 0 keeps none.'),
        row('Disks', box, 'Whole disks; the smallest sets the size of each part.'), info, h('div.acts', create)));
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
      if (!d.managed) note.appendChild(h('p.st-warn', '⚠ vigild does not manage this system (it is not OpenIPC firmware): arrays are shown, not changed.'));
      else if (!d.supported) note.appendChild(h('p.st-warn', d.why || 'RAID is not supported here.'));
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
    title(pane, 'Disk Manager');
    const note = h('div'), scanL = h('p.st-warn'), box = h('div.scroll'), lim = h('div'), dbox = h('div');
    pane.append(note, scanL, box, lim, h('p.muted', 'Mode: Record: new video goes to the disk of its group with the most room, and when all of the group\'s disks are full ' +
      'its oldest video is overwritten. Read only: its recordings are played back, nothing is written. Not used: nothing is recorded onto it. A disk is known by its ' +
      'filesystem\'s ID wherever it is plugged in; which channels record onto which disks: Disk Groups. Capacity, of one recorded onto: the most its recordings may ' +
      'take there. Health: the disk\'s SMART, in Disk Maintenance.'), dbox);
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
    const health = { good: ['Good', 'st-ok'], warning: ['Warning', 'st-warn'], failing: ['Failing', 'st-bad'], unknown: ['Unknown', 'muted'] };
    function draw(X) {
      D = X;
      note.textContent = '';
      if (!X.d.managed) note.appendChild(h('p.st-warn', '⚠ vigild does not manage this system (it is not OpenIPC firmware): the disks are shown, not changed.'));
      const sc = X.scan || {}, scanning = (sc.state === 'running' || sc.state === 'paused') ? sc.disk : '';
      scanL.textContent = scanning ? 'A surface scan of ' + scanning + ' is under way (' + (sc.progress || 0).toFixed(1) + '%): Disk Maintenance.' : '';
      const R = rows(X), all = X.d.disks;
      box.textContent = '';
      if (!R.length) { box.appendChild(h('p.muted', 'No disk: plug in a USB disk, or connect a SATA one.')); return; }
      const hasParts = (n) => all.some((x) => x.parent === n);
      const tb = h('tbody');
      for (const r of R) {
        const d = r.d, f = r.f, t = r.t;
        const what = r.share ? 'network share, ' + (r.share.mounted ? r.share.protocol || 'mounted' : 'not mounted')
          : !d ? (t.disk ? 'not connected' : t.path) : d.partition || !d.model ? d.fs || '-' : d.array ? d.model + ', in ' + d.array
            : d.model + (d.removable ? ' (USB)' : '') + (f && f.fs ? ', ' + f.fs : '');
        const size = d ? gb(d.size) : t && t.size_bytes ? gb(t.size_bytes) : '-';
        const rec = t && t.role !== 'read-only';
        const sizeCell = rec ? h('div', h('a', { href: '#', on: { click: (e) => { e.preventDefault(); limit(t, r.name); } } }, size), t.limit_bytes ? h('div.muted', 'limit ' + gb(t.limit_bytes)) : null) : size;
        const used = t && t.size_bytes ? gb(t.used_bytes) : f && f.mount && f.total >= f.free ? gb(f.total - f.free) : '-';
        const member = d && (d.array || d.state === 'raid member');
        const canUse = t || (r.share && r.share.mounted) || (f && f.mount && !f.system && !f.read_only && !member);
        let mode = '-';
        if (canUse) {
          const red = t && t.role === 'redundant';
          mode = h('select', [['record', 'Record'], ['read-only', 'Read only'], ['none', 'Not used']].concat(red ? [['redundant', 'Copy']] : []).map(([v, l]) => h('option', { value: v }, l)));
          mode.value = !t ? 'none' : t.role === 'redundant' ? 'redundant' : t.role === 'read-only' ? 'read-only' : 'record';
          mode.disabled = !X.d.managed && !t;
          mode.onchange = () => setMode(r, mode.value);
        }
        const state = d && !d.partition && scanning === d.name ? 'scanning' : t ? (t.state === 'read-only' ? (f && f.mount || (r.share && r.share.mounted) ? 'mounted' : 'offline') : t.state)
          : r.share ? (r.share.mounted ? 'mounted' : 'not mounted') : (f && f.state) || (d && d.state) || (d && !d.partition && hasParts(d.name) ? '' : '-');
        const sd = d && !d.raid ? (d.partition && d.parent ? d.parent : d.name) : '';
        const hd = t && sd ? (all.find((x) => x.name === sd) || {}).health : null;
        const hv = health[hd] || ['-', 'muted'];
        const hcell = t && sd ? h('a', { href: '#/settings/storage/maintenance/' + encodeURIComponent(sd), class: hv[1] }, hv[0]) : h('span.muted', '-');
        const wholeParts = d && !d.partition && hasParts(d.name) && f !== d;
        const canFormat = d && !d.system && !(!d.partition && all.some((x) => x.parent === d.name && x.system)) && !d.array;
        const canMount = f && !f.system && !(wholeParts && f === d) && f.fs && !f.mount && !member;
        const canUmount = f && !f.system && f.mount;
        const acts = [canFormat ? act(d, 'format', 'Format', X.d.formats) : null, canMount ? act(f, 'mount', 'Mount') : null, canUmount ? act(f, 'unmount', 'Unmount') : null]
          .filter(Boolean).map((b) => { b.disabled = !X.d.managed; return b; });
        tb.appendChild(h('tr', h('td', h('div', (r.part ? '    ' : '') + r.name), h('div.muted', what)), h('td', sizeCell), h('td', used), h('td', mode),
          h('td', rec ? t.group || 'main' : '-'), h('td', { class: /fail|error|offline|waiting/.test(state) ? 'st-bad' : state === 'recording' ? 'st-ok' : '' }, state), h('td', hcell), h('td', acts)));
        const span = t && (t.oldest || t.newest) ? 'Video ' + [t.oldest, t.newest].filter(Boolean).map((x) => new Date(x * 1000).toLocaleString()).join(' ... ') : '';
        if (span) tb.appendChild(h('tr.sub', h('td.muted', { colSpan: 8 }, (r.part ? '    ' : '') + span)));
      }
      box.appendChild(h('table.t', h('thead', h('tr', ['Disk', 'Capacity', 'Used', 'Mode', 'Group', 'State', 'Health', ''].map((x) => h('th', x)))), tb));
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
        if (k < 0) { VG.toast(what + ' is not in the settings any more', 'bad'); return reload(true); }
        if (role === 'none') { list.splice(k, 1); msg = what + ': no longer recorded onto'; }
        else if (role === 'redundant') return reload(true);
        else { list[k].role = role; msg = what + ': ' + (role === 'read-only' ? 'read only (playback)' : 'recorded onto'); }
      } else if (role !== 'none') {
        let id = r.name.slice(0, 20), n = 2;
        while (list.some((x) => x.id === id)) id = r.name.slice(0, 18) + '-' + (n++ % 10);
        const o = { id, dir: 'rec', role, size_gb: 0 };
        if (r.ident[0] === '/') o.path = r.ident; else o.disk = r.ident;
        list.push(o);
        msg = what + ': ' + (role === 'read-only' ? 'read only (playback)' : 'recorded onto');
      } else return reload(true);
      const q = await VG.api('PUT', '/config/record_targets', list);
      if (!q.ok) { VG.toast('Not saved: ' + VG.why(q), 'bad'); return reload(true); }
      // the last one taken out: record.path would be it again
      if (!list.length && D.rec.path) await VG.api('PUT', '/config/record', Object.assign({}, D.rec, { path: '' }));
      VG.toast(msg, 'ok');
      reload(true);
    }
    // A target's size limit (record_targets[].size_gb), opened from its capacity.
    function limit(t, name) {
      lim.textContent = '';
      const gbIn = h('input', { type: 'number', min: 0, value: Math.round((t.limit_bytes || 0) / 1e9), style: { width: '8em' } });
      lim.appendChild(h('div.panel', h('h4', 'Size limit: ' + (name || t.id)), row('Size limit (GB)', gbIn, 'The most its recordings take there; 0: the whole of it.'),
        h('div.acts', h('button', { type: 'button', on: { click: () => { lim.textContent = ''; } } }, 'Cancel'),
          h('button.primary', { type: 'button', on: { click: async () => {
            const list = D.rt.map((x) => Object.assign({}, x)), k = list.findIndex((x) => x.id === t.id);
            if (k < 0) { VG.toast(t.id + ' is not in the settings: set its Mode first', 'bad'); return; }
            list[k].size_gb = Number(gbIn.value) || 0;
            const q = await VG.api('PUT', '/config/record_targets', list);
            if (!q.ok) { VG.toast('Not saved: ' + VG.why(q), 'bad'); return; }
            lim.textContent = '';
            reload();
          } } }, 'Save'))));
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
      const days = (x) => (x === undefined ? '-' : (x < 10 ? n1(x) : x.toFixed(0)) + (x === 1 ? ' day' : ' days'));
      const rec = (c) => (c.main_kbps !== undefined && c.sub_kbps !== undefined ? 'main + sub' : c.sub_kbps !== undefined ? 'sub' : 'main');
      dbox.appendChild(h('h4', 'Estimated depth'));
      dbox.appendChild(h('table.t.depth', h('thead', h('tr', ['Channel', 'Recorded', 'Mbit/s', 'MB/h', 'GB/day'].map((x) => h('th', x)))),
        h('tbody', p.cameras.map((c) => h('tr', h('td', 'CAM' + c.camera + (c.name ? ' ' + c.name : '')), h('td', rec(c)),
          mbit(c) ? [h('td', n1(mbit(c))), h('td', c.mb_per_hour.toFixed(0)), h('td', n1(c.gb_per_day))]
            : [h('td', 'no video'), h('td', '-'), h('td', '-')])),
        h('tr', h('th', 'Total'), h('th', ''), h('th', n1(p.gb_per_day * 8000 / 86400)), h('th', p.mb_per_hour.toFixed(0)), h('th', n1(p.gb_per_day))))));
      dbox.appendChild(h('table.t.depth', h('thead', h('tr', ['Group', 'Capacity', 'Takes a day', 'Depth'].map((x) => h('th', x)))),
        h('tbody', p.groups.map((g) => h('tr', h('td', (g.name || 'main') + (g.redundant ? ' (copy)' : '')),
          h('td', g.size_bytes ? gb(g.size_bytes) : 'no disk'), h('td', g.gb_per_day ? n1(g.gb_per_day) + ' GB' : '-'),
          h('td', days(g.days)))))));
      dbox.appendChild(h('p.muted', 'From what each recorded stream brings in now (over about 5 minutes), as if recorded all the time: '
        + 'motion-only hours keep more.'));
    }
    function act(k, what, label, formats) {
      return h('button', { type: 'button', on: { click: async () => {
        let body = {};
        if (what === 'format') {
          // A warning and a red button; the API's confirm (the disk's
          // name) is filled here, a guard against a call made by mistake.
          const fs = h('select', formats.map((f) => h('option', { value: f }, f)));
          const ok = await VG.ask({ title: 'Format ' + k.name + '?', yes: 'Format', body: [
            h('p', (k.model ? k.model + ', ' : '') + gb(k.size) + '.'),
            h('p', 'Everything on it is erased: its partitions, files and recordings. Recording onto it pauses '
              + 'while it is formatted. It cannot be undone.'),
            h('label', 'Filesystem ', fs)] });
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
  const SCAN_CLS = [['lt5', '< 5 ms'], ['lt20', '< 20 ms'], ['lt50', '< 50 ms'], ['lt150', '< 150 ms'], ['lt500', '< 500 ms'], ['ge500', '≥ 500 ms'], ['error', 'error']];
  const SCAN_COL = ['var(--vg-color-panel2)', '#2e9d4e', '#7cbf3a', '#d6c23a', '#e8962e', '#e5602b', '#c8322a', '#8f1fb0'];
  const pad2 = (n) => String(n).padStart(2, '0');
  const hrs = (x) => (x >= 8760 ? x + ' h (' + (x / 8760).toFixed(1) + ' years)' : x >= 0 ? x + ' h (' + Math.floor(x / 24) + ' days)' : '-');
  const camsList = (l) => (l || []).map((c) => 'CAM' + c).join(', ');
  async function maintenance(pane, args) {
    const d = await VG.get('/disks');
    const whole = d.disks.filter((k) => !k.partition);
    if (!whole.length) { pane.appendChild(h('p.muted', 'No disk: plug in a USB disk, or connect a SATA one.')); return; }
    const sc0 = await VG.get('/storage/scan');
    const sel = h('select', whole.map((k) => h('option', { value: k.name }, k.name + '  ' + gb(k.size) + '  ' + (k.model || ''))));
    if ((sc0.state === 'running' || sc0.state === 'paused') && whole.some((k) => k.name === sc0.disk)) sel.value = sc0.disk;   // the page opens on a running scan
    else if (args && args[0] && whole.some((k) => k.name === args[0])) sel.value = args[0];             // Disk Manager's Health: that disk's SMART
    let tab = sc0.state === 'running' || sc0.state === 'paused' ? 'scan' : 'smart';
    const tabs = h('span');
    const body = h('div');
    pane.appendChild(h('div.acts', h('span.muted', 'Disk'), sel, tabs));
    pane.appendChild(body);
    const drawTabs = () => {
      tabs.textContent = '';
      for (const [t, label] of [['smart', 'SMART'], ['scan', 'Surface scan']])
        tabs.appendChild(h('button' + (tab === t ? '.on' : ''), { type: 'button', on: { click: () => { tab = t; show(); } } }, label));
    };
    let timer = null, smartGen = 0, scanGen = 0;
    function show() { drawTabs(); clearInterval(timer); clearTimeout(timer); timer = null; ++smartGen; ++scanGen; body.textContent = ''; if (tab === 'smart') smart(); else scanPage(); }
    sel.onchange = show;

    // ---- SMART ----
    async function smart() {
      const my = ++smartGen, disk = sel.value;
      body.appendChild(h('p.muted', 'Reading...'));
      const r = await VG.api('GET', '/disks/' + encodeURIComponent(disk) + '/smart');
      if (my !== smartGen || tab !== 'smart') return;
      body.textContent = '';
      const again = h('button', { type: 'button', on: { click: () => { body.textContent = ''; smart(); } } }, icon('search'), ' Read again');
      if (!r.ok) { body.append(h('p.st-bad', VG.why(r)), h('div.acts', again)); return; }
      const x = r.data, v = x.verdict || 'unknown';
      body.appendChild(h('div.panel', h('h3.' + (v === 'good' ? 'st-ok' : v === 'warning' ? 'st-warn' : v === 'failing' ? 'st-bad' : 'muted'),
        { good: '✓ Good', warning: '⚠ Warning', failing: '✕ Failing', unknown: 'Unknown' }[v]), x.reason ? h('p', x.reason) : null));
      if (!x.available) {
        body.append(h('p.muted', 'A USB stick or a memory card has no SMART; a USB enclosure passes it only when its bridge translates ATA commands (SAT). The surface scan works on any disk.'),
          x.why ? h('p.muted', x.why) : null, h('div.acts', again));
        return;
      }
      const GEN = ['', '1.5 Gb/s', '3.0 Gb/s', '6.0 Gb/s'], usb = x.transport === 'USB', sata = x.sata || {};
      const hot = x.temperature != null && x.temperature > (x.rotation === 'ssd' ? 70 : 55);
      const st = x.self_test || {}, log = x.self_test_log || [];
      body.appendChild(kv([['Model', x.model], ['Serial', x.serial || '-'], ['Firmware', x.firmware || '-'], ['Capacity', gb(x.capacity)],
        ['Type', x.rotation === 'ssd' ? 'Solid state (SSD)' : x.rotation ? 'Hard disk, ' + x.rotation + ' rpm' : 'Hard disk (speed not given)'],
        ['Interface', sata.max && sata.current ? (usb ? 'USB; behind the bridge ' : '') + 'SATA ' + GEN[sata.current] + ' (the drive: up to ' + GEN[sata.max] + ')'
          : sata.max ? (usb ? 'USB; ' : '') + 'SATA, up to ' + GEN[sata.max] : x.transport || '-'],
        ['Temperature', x.temperature != null ? h('span' + (hot ? '.st-warn' : ''), x.temperature + ' °C' + (hot ? ': too hot' : '')) : '-'],
        ['Powered on', x.power_on_hours != null ? hrs(x.power_on_hours) : '-'],
        ['SMART status', !x.smart_enabled ? 'SMART is off' : x.health === 'passed' ? 'Passed' : x.health === 'failing' ? h('span.st-bad', 'FAILING') : 'Not reported'],
        ['Self-test', st.running ? 'Running, ' + st.remaining + '% left' : log.length ? h('span' + (log[0].failed ? '.st-bad' : ''), 'Last: ' + log[0].status + ' (' + log[0].type + ')')
          : st.supported ? 'None in the log' : 'Not supported']]));
      const test = (type, label, on) => h('button', { type: 'button', disabled: !on, on: { click: async () => {
        const q = await VG.api('POST', '/disks/' + encodeURIComponent(disk) + '/selftest', { type });
        VG.toast(q.ok ? label : VG.why(q), q.ok ? 'ok' : 'bad');
        body.textContent = ''; smart();
      } } }, label);
      const ok = d.managed !== false && st.supported;
      body.appendChild(h('div.acts', test('short', 'Short test (' + (st.short_minutes || 2) + ' min)', ok && !st.running),
        test('extended', 'Extended test (' + (st.extended_minutes || '?') + ' min)', ok && !st.running),
        st.running ? test('abort', 'Abort the test', ok) : null, again, h('span.muted', 'Read ' + new Date().toLocaleTimeString())));
      if ((x.attributes || []).length) {
        body.appendChild(h('h4', 'Attributes'));
        body.appendChild(h('div.scroll', h('table.t', h('thead', h('tr', ['ID', 'Attribute', 'Value', 'Worst', 'Thresh', 'Raw', ''].map((t) => h('th', t)))),
          h('tbody', x.attributes.map((a) => { const c = a.level === 'failing' ? 'st-bad' : a.level === 'warning' ? 'st-warn' : '';
            return h('tr', h('td' + (a.critical ? '' : '.muted'), String(a.id)), h('td', { class: c }, a.name), h('td', { class: c }, String(a.value)),
              h('td.muted', String(a.worst)), h('td.muted', String(a.threshold)), h('td', { class: a.critical && a.level !== 'good' ? c : '' }, a.raw_text || String(a.raw)),
              h('td', { class: c }, a.note || '')); })))));
        body.appendChild(h('p.muted', 'Value and worst are the drive\'s own scores (higher is better); at or below the threshold the drive counts as failing. ' +
          'Amber rows: a count that only grows on a sick disk is not zero. Interface CRC errors are usually the cable or the connection.'));
      }
      if (log.length) {
        body.appendChild(h('h4', 'Self-test log'));
        body.appendChild(h('div.scroll', h('table.t', h('thead', h('tr', ['Type', 'Result', 'At hour', 'First error at LBA'].map((t) => h('th', t)))),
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
      const mode = h('select', [['read', 'Read'], ['verify', 'Verify (no data transfer)'], ['write', 'Write (erases the disk)']].map(([v, t]) => h('option', { value: v }, t)));
      const block = h('select', [64, 128, 256, 512, 1024, 2048].map((n) => h('option', { value: String(n) }, n + ' sectors')));
      block.value = '256';
      const start = h('input', { value: '0', inputmode: 'numeric', size: 12 }), end = h('input', { placeholder: 'the end', inputmode: 'numeric', size: 12 });
      const compare = h('input', { type: 'checkbox' });
      compare.checked = true;
      const help = h('p.muted');
      const go = h('button.primary', { type: 'button' }, icon('play'), ' Start');
      const pause = h('button', { type: 'button' }, 'Pause'), stop = h('button', { type: 'button' }, icon('stop'), ' Stop');
      const other = h('p.st-warn.hidden', 'A scan of another disk is under way (below): one scan at a time.');
      const cmpRow = h('label', compare, ' Read back and compare (a second pass, twice the time)');
      body.append(h('div.panel', h('div.acts', h('span', 'Mode'), mode, h('span', '  Block'), block, h('span', '  Start LBA'), start, h('span', '  End LBA'), end, go, pause, stop),
        cmpRow, help, other));
      const H = { read: 'Read: every block is read (no cache) and timed.',
        verify: 'Verify: the drive reads each block itself (READ VERIFY), nothing crosses the cable, so the times are the surface\'s alone. A USB bridge may not pass it: the scan then reads, and says so.',
        write: 'Write, as Victoria\'s: a pattern is written over every block and each write timed (the map shows the writes); with Read back and compare, a second pass reads every block back. EVERYTHING ON THE DISK IS ERASED.' };
      const modeHelp = () => {
        let t = H[mode.value];
        if (mode.value === 'write' && (im.system || im.array || im.raid_member)) t += '\n' + disk + (im.system ? ' holds the system: it is never written.' : ' is in a RAID array: take it out of the array first.');
        else if (mode.value === 'write' && (im.mounted || im.recorded)) t += '\n' + disk + ' is ' + (im.recorded ? 'recorded onto' : 'mounted') + ': recording onto it stops and it is unmounted first.';
        else if (im.recorded) t += '\n' + disk + ' is recorded onto: Start asks whether recording onto it pauses for the scan (the times are then the surface\'s alone) or goes on beside it (the scan yields, its times include recording\'s).';
        else if (im.mounted) t += '\n' + disk + ' is mounted: the scan reads at the idle I/O priority, so what uses the disk goes first.';
        help.textContent = t;
        cmpRow.hidden = mode.value !== 'write';
      };
      mode.onchange = modeHelp;
      modeHelp();
      // what stops or moves while recording onto the disk is suspended
      const eff = () => [im.cameras_move && im.cameras_move.length ? camsList(im.cameras_move) + ' carr' + (im.cameras_move.length > 1 ? 'y' : 'ies') + ' on onto ' + (im.cameras_move.length > 1 ? 'their' : 'its') + ' group\'s other disks.' : '',
        im.cameras_stop && im.cameras_stop.length ? camsList(im.cameras_stop) + ' STOP' + (im.cameras_stop.length > 1 ? '' : 'S') + ' RECORDING meanwhile: ' + (im.cameras_stop.length > 1 ? 'their' : 'its') + ' group has no other disk.' : ''].filter(Boolean).join(' ');
      // The range as typed: whole numbers, the end after the start; empty: the
      // disk's start or end. Anything else is refused, never taken for 0.
      const range = () => {
        const a = start.value.trim(), b = end.value.trim();
        if ((a && !/^\d+$/.test(a)) || (b && !/^\d+$/.test(b))) return null;
        const s0 = a ? Number(a) : 0, e0 = b ? Number(b) : 0;
        if (e0 && e0 <= s0) return null;
        return { start: s0, end: e0 };
      };
      const rangeText = (r) => 'LBA ' + r.start.toLocaleString() + ' to ' + (r.end ? r.end.toLocaleString() : 'the end');
      async function begin(extra) {
        const rg = range();
        if (!rg) { VG.toast('Start and End LBA: whole numbers, the end after the start (empty: the disk\'s start, its end)', 'bad'); return; }
        const body2 = Object.assign({ disk, mode: mode.value, start: rg.start, end: rg.end, block: Number(block.value) }, extra);
        if (mode.value === 'write') body2.compare = compare.checked;
        const r = await VG.api('POST', '/storage/scan', body2);
        if (!r.ok && r.status !== 202) { VG.toast('Not started: ' + VG.why(r), 'bad'); return; }
        if (r.data && r.data.job) { VG.toast('Stopping recording onto ' + disk + (mode.value === 'write' && im.mounted ? ' and unmounting it' : '') + '...', 'ok');
          const j = await VG.job(r.data.job); VG.toast(j.message || (j.state === 'done' ? 'Started' : 'Not started'), j.state === 'done' ? 'ok' : 'bad'); }
        else VG.toast(mode.options[mode.selectedIndex].text.split(' ')[0] + ' scan of ' + disk + ' started', 'ok');
        look();
      }
      go.onclick = async () => {
        if (d.managed === false) { VG.toast('Not started: vigild does not manage this system', 'bad'); return; }
        if (mode.value === 'write') {
          if (im.system || im.array || im.raid_member) { VG.toast(im.system ? disk + ' holds the system: it is never written' : disk + ' is in a RAID array: take it out of the array first', 'bad'); return; }
          const k = whole.find((x) => x.name === disk) || {}, rg = range();
          if (!rg) { VG.toast('Start and End LBA: whole numbers, the end after the start (empty: the disk\'s start, its end)', 'bad'); return; }
          if (!await VG.ask({ title: 'Erase this disk and test it?', yes: 'Erase and test', body: h('p', disk + ': ' + (k.model || 'model unknown') + ', ' + gb(k.size) + ', ' + rangeText(rg) + '.' +
            ' Everything on it is lost: its partitions, files and recordings.' + (im.recorded ? ' Recording onto it stops now. ' + eff() : '') + (im.mounted ? ' It is unmounted first.' : '') +
            ' Afterwards it has no filesystem: format it (Disk Manager) to record onto it again. It cannot be undone.') })) return;
          begin({ confirm: disk });
          return;
        }
        if (im.recorded) {
          // Cancel, Keep recording, Pause recording, as the screen asks
          const choice = await new Promise((done) => {
            const veil = h('div.veil');
            const end2 = (v) => { veil.remove(); done(v); };
            veil.appendChild(h('div.ask.win', h('h3', disk + ' is recorded onto. Pause recording onto it during the ' + (mode.value === 'verify' ? 'verify' : 'read') + '?'),
              h('p.muted', 'Pause: the scan\'s times are the surface\'s alone. ' + eff() + ' Recording resumes by itself when the scan ends, is stopped or fails. Keep recording: the scan yields to it, and its times include recording\'s.'),
              h('div.acts', h('button', { type: 'button', on: { click: () => end2(null) } }, 'Cancel'), h('button', { type: 'button', on: { click: () => end2(false) } }, 'Keep recording'),
                h('button.primary', { type: 'button', on: { click: () => end2(true) } }, 'Pause recording'))));
            document.body.appendChild(veil);
          });
          if (choice === null) return;
          begin({ pause_recording: choice });
          return;
        }
        begin({});
      };
      pause.onclick = async () => { const s2 = (await VG.api('GET', '/storage/scan')).data || {}; await VG.api('POST', '/storage/scan/' + (s2.state === 'paused' ? 'resume' : 'pause')); look(); };
      stop.onclick = async () => { await VG.api('POST', '/storage/scan/stop'); VG.toast('The scan stops after the block under way', 'ok'); look(); };
      const title2 = h('h4'), stats = h('p.muted'), recLine = h('p.st-warn'), map = h('canvas.scanmap', { width: 800, height: 200 }), legend = h('div.acts'), bad = h('pre.bad'), msg = h('p');
      body.append(title2, stats, recLine, map, legend, bad, msg);
      const MODE = { read: 'Read', verify: 'Verify', write: 'Write' };
      async function look() {
        if (!body.isConnected || tab !== 'scan') { clearInterval(timer); return; }
        const r = await VG.api('GET', '/storage/scan');
        if (!r.ok) return;
        const x = r.data, act = x.state === 'running' || x.state === 'paused', here = x.disk === disk;
        go.hidden = act;
        pause.hidden = stop.hidden = !act || !here;
        pause.textContent = x.state === 'paused' ? 'Resume' : 'Pause';
        other.classList.toggle('hidden', !(act && !here));
        for (const c of [mode, block, start, end, compare]) c.disabled = act;
        if (x.state === 'idle') { title2.textContent = 'No scan yet'; stats.textContent = recLine.textContent = bad.textContent = msg.textContent = ''; map.hidden = true; legend.textContent = ''; return; }
        const ST = { running: 'under way', paused: 'paused', done: 'done', stopped: 'stopped', failed: 'failed' };
        title2.textContent = MODE[x.mode] + ' of ' + x.disk + (x.model ? ' (' + x.model + ')' : '') + ': ' + (ST[x.state] || x.state) + ', ' + (x.progress || 0).toFixed(1) + '%';
        const tm = (t) => { t = Math.max(0, Math.round(t || 0)); return Math.floor(t / 3600) + ':' + pad2(Math.floor(t / 60) % 60) + ':' + pad2(t % 60); };
        stats.textContent = 'LBA ' + Number(x.lba || 0).toLocaleString() + ' of ' + Number(x.end || 0).toLocaleString() + '   ' + (x.mbps || 0).toFixed(1) + ' MB/s   ' + x.block +
          ' sectors a block' + (x.passes > 1 ? (x.pass > 1 ? '   pass 2 of 2 (read back and compare)' : '   pass 1 of 2 (write)') : x.mode === 'write' ? '   the map: write times' : '') +
          '   elapsed ' + tm(x.elapsed) + '   left ' + (x.eta != null ? tm(x.eta) : '-') + (x.read_instead ? '   (read: the bridge does not pass VERIFY)' : '');
        recLine.textContent = act && x.recording_paused ? 'Recording onto ' + x.disk + ' is paused for the scan: it resumes by itself when the scan ends, is stopped or fails.' : '';
        // the sector map: a cell each digit, its colour the worst block's class
        map.hidden = false;
        const g = map.getContext('2d'), m = String(x.map || ''), n = m.length || 1, cols = 80, rows = Math.ceil(n / cols), cw = map.width / cols, ch = Math.min(12, map.height / Math.max(1, rows));
        g.clearRect(0, 0, map.width, map.height);
        for (let k = 0; k < m.length; ++k) { g.fillStyle = SCAN_COL[Number(m[k]) || 0]; g.fillRect((k % cols) * cw + 0.5, Math.floor(k / cols) * ch + 0.5, cw - 1, ch - 1); }
        legend.textContent = '';
        SCAN_CLS.forEach(([k, label], i) => legend.appendChild(h('span', h('i.dot', { style: { background: SCAN_COL[i + 1] } }), ' ' + label + ': ' + ((x.counts || {})[k] || 0) + '  ')));
        const b = x.bad || [];
        bad.textContent = !b.length ? (act ? 'Bad blocks: none so far.' : 'Bad blocks: none.')
          : 'Bad blocks (LBA ranges):\n' + b.map((y) => '  ' + Number(y.lba).toLocaleString() + ' - ' + Number(y.lba + y.count - 1).toLocaleString() + ' (' + y.count + ')').join('\n') +
            (x.bad_more ? '\nand ' + x.bad_more + ' more ranges' : '');
        msg.textContent = '';
        if (x.message) msg.append(x.message);
        if (x.mode === 'write' && !act && here) msg.append(' ', h('a', { href: '#/settings/storage/disks' }, 'Format it in Disk Manager'));
      }
      look();
      timer = setInterval(look, 1000);
    }
    show();
    return () => { clearInterval(timer); clearTimeout(timer); };
  }


  // ---- System ---------------------------------------------------------------------------
  // System > General, in the screen's sections (ui_set_system.c):
  // Device, Language and formats, Date and time, Time zone, NTP, Log in.
  const LANGS = { en: 'English' };
  async function general(pane) {
    title(pane, 'General', 'The device name, the language, the clock and logging in on the screen.');
    const host = await VG.get('/system/hostname');
    const tm = await VG.get('/system/time');
    const zones = await VG.get('/system/zones').catch(() => []);
    const uis = (await sections()).ui, uidoc = await VG.get('/config/ui');
    const name = h('input', { value: host.hostname, spellcheck: 'false' });
    if (tm.zone && !zones.some((z) => z.name === tm.zone)) zones.unshift({ name: tm.zone });
    const zone = h('select', [h('option', { value: '' }, 'Custom (' + (tm.tz || 'POSIX string') + ')')].concat(zones.map((z) => h('option', { value: z.name }, z.name))));
    zone.value = zones.some((z) => z.name === tm.zone) ? tm.zone : '';
    const ntp = h('input', { type: 'checkbox' });
    ntp.checked = tm.ntp.enabled;
    const servers = h('input', { value: (tm.ntp.servers || []).join(', '), spellcheck: 'false', placeholder: 'the firmware\'s' });
    const interval = h('input', { type: 'number', value: tm.ntp.interval, min: '1' });
    const now = h('input', { type: 'datetime-local', step: '1' });
    if (!tm.managed) pane.appendChild(h('p.muted', 'vigild does not manage this system\'s time: shown, not changed.'));

    pane.appendChild(h('h4', 'Device'));
    pane.appendChild(h('div.panel', row('Device name', name, 'The host name: on the network, in the HTTP API\'s status.', 'hostname')));

    pane.appendChild(h('h4', 'Language and formats'));
    const fmt = objForm(uis, uidoc, ['language', 'date_format', 'time_format']);
    for (const o of fmt.ws.language.el.options) o.textContent = LANGS[o.value] || o.value;
    pane.appendChild(fmt.el);

    pane.appendChild(h('h4', 'Date and time'));
    pane.appendChild(h('div.panel', row('Now', h('span', tm.local + ' (' + (tm.zone || tm.tz || '') + ')')),
      row('Set the clock', h('div.acts', now, h('button', { type: 'button', on: { click: async () => {
        if (!now.value) return;
        const r = await VG.api('PUT', '/system/time', { time: Math.floor(new Date(now.value).getTime() / 1000) });
        VG.toast(r.ok ? 'Clock set' : VG.why(r), r.ok ? 'ok' : 'bad');
      } } }, 'Set')), null, 'time')));

    pane.appendChild(h('h4', 'Time zone'));
    pane.appendChild(h('div.panel', row('Time zone', zone, null, 'zone')));

    pane.appendChild(h('h4', 'NTP'));
    pane.appendChild(h('div.panel', row('Synchronise with NTP', ntp, 'Set the clock from time servers.', 'ntp.enabled'),
      row('Servers', servers, 'Up to four, separated by commas.', 'ntp.servers'),
      row('Check every (min)', interval, 'How often vigild checks the clock itself.', 'ntp.interval'),
      row('Sync now', h('div.acts', serviceAction('/system/time/sync', 'Sync now'),
        h('span.muted', 'Last: ' + fmtTime(tm.ntp.last_ok) + (tm.ntp.result ? ': ' + tm.ntp.result : ''))))));

    pane.appendChild(h('h4', 'Log in'));
    const login = objForm(uis, uidoc, ['login', 'idle_logout']);
    pane.appendChild(login.el);

    pane.appendChild(saveBar(async () => {
      if (name.value !== host.hostname) {
        const r = await VG.api('PUT', '/system/hostname', { hostname: name.value });
        if (!r.ok) { showErrors(pane, r); return; }
        host.hostname = name.value;
      }
      // The time's part only when it changed: a recorder vigild does not
      // manage refuses any, which must not keep the rest from saving.
      const nt = { enabled: ntp.checked, servers: servers.value.split(/[\s,]+/).filter(Boolean), interval: Number(interval.value) };
      const body = {};
      if (nt.enabled !== !!tm.ntp.enabled || nt.interval !== tm.ntp.interval || nt.servers.join() !== (tm.ntp.servers || []).join()) body.ntp = nt;
      if (zone.value && zone.value !== tm.zone) body.zone = zone.value;
      let r;
      if (Object.keys(body).length) {
        r = await VG.api('PUT', '/system/time', body);
        if (!r.ok) { showErrors(pane, r); return; }
        if (body.ntp) Object.assign(tm.ntp, body.ntp);
        if (body.zone) tm.zone = body.zone;
      }
      r = await VG.api('PUT', '/config/ui', Object.assign({}, uidoc, fmt.own(), login.own()));
      if (!r.ok) { showErrors(pane, r); return; }
      Object.assign(uidoc, r.data);
      fmt.clear();
      login.clear();
      VG.toast('Saved', 'ok');
    }, () => VG.route()));
  }

  // System > Zero channel, as the screen's one page (ui_set_system.c):
  // the browser's pictures (web, its port being the Ports page's) and the
  // video stream (zero_channel), the stream's state under them.
  function zeroStatus(z) {
    if (!z) return '';
    if (z.state === 'running')
      return 'Running: ' + z.width + 'x' + z.height + ', ' + z.fps + ' fps, ' + z.kbps + ' kbit/s, ' +
        String(z.codec || '').toUpperCase().replace('H26', 'H.26') + ', rtsp://<this recorder>' + (z.rtsp || '/ch0');
    if (z.state === 'off') return 'Off';
    if (z.state === 'unsupported') return 'Not available on this recorder: ' + (z.why || '');
    if (z.state === 'over budget') return 'Not running: no room beside the cameras in the mode in force (Operation -> Mode): ' + (z.why || '');
    return 'Not running: ' + (z.why || 'the encoder did not start');
  }
  async function zeroPage(pane) {
    title(pane, 'Zero channel', 'The recorder\'s own screen for the web interface\'s Console, and as a video stream.');
    const secs = await sections();
    // Each part as its section's permission has it: the web's is users',
    // the stream's system's.
    const wdoc = await VG.get('/config/web'), zdoc = VG.can('system') ? await VG.get('/config/zero_channel') : null;
    pane.appendChild(h('h4', 'Web interface'));
    const wf = objForm(secs.web, wdoc, null, ['listen']);
    pane.appendChild(wf.el);
    pane.appendChild(h('h4', 'Video stream'));
    const zf = zdoc ? objForm(secs.zero_channel, zdoc) : null;
    pane.appendChild(zf ? zf.el : h('p.muted', 'Its settings need the system permission.'));
    const st = h('p.muted');
    pane.appendChild(st);
    const look = async () => {
      const r = await VG.api('GET', '/system/zero_stream');
      st.textContent = r.ok ? zeroStatus(r.data) : '';
    };
    await look();
    const tick = setInterval(look, 2000);
    pane.appendChild(saveBar(async () => {
      // The stream first: the web's part may turn this interface off.
      if (zf) {
        const r = await VG.api('PUT', '/config/zero_channel', zf.collect());
        if (!r.ok) { showErrors(pane, r); return; }
        Object.assign(zdoc, r.data);
        zf.clear();
      }
      const r = await VG.api('PUT', '/config/web', wf.collect());
      if (!r.ok) { showErrors(pane, r); return; }
      Object.assign(wdoc, r.data);
      wf.clear();
      VG.toast('Saved', 'ok');
      look();
    }, () => VG.route()));
    return () => clearInterval(tick);
  }

  // ---- Operation > Status and Bitrate (ui_status.c, ui_system.c) ----------------
  // The screen's tiles over GET /api/v1/system/stats (its own samples,
  // every 2 s) and /status, coloured at the screen's limits.
  const LIM = { load: [850, 950], temp: [80, 95], mem: [850, 950], dtemp: [50, 60], full: [900, 970], in: [900, 1000] };
  const lvl = (v, [w, b]) => (v == null ? '' : v >= b ? 'bad' : v >= w ? 'warn' : 'ok');
  // The worse of several (the screen colours each figure on its own).
  const RANK = { '': 0, ok: 1, warn: 2, bad: 3 };
  const worst = (...l) => l.reduce((a, x) => (RANK[x || ''] > RANK[a] ? x : a), '');
  const mib = (b) => (b >= 1 << 30 ? (b / (1 << 30)).toFixed(1) + ' GiB' : Math.round(b / (1 << 20)) + ' MiB');
  const kbit = (k) => (k >= 1000 ? (k / 1000).toFixed(1) + ' Mbit/s' : Math.round(k) + ' kbit/s');
  const dur = (sec) => { const d = Math.floor(sec / 86400), hh = Math.floor(sec / 3600) % 24, mm = Math.floor(sec / 60) % 60;
    return (d ? d + ' d ' : '') + hh + ' h ' + mm + ' min'; };
  // The whole history (the screen's graph: up to 300 samples), a missed
  // sample a gap in the line, never joined across.
  function spark(vals, max) {
    const w = 300, hgt = 32, v = vals || [];
    if (v.length < 2) return h('span');
    const top = max || Math.max(1, ...v.filter((x) => x != null));
    let d = '', pen = false;
    v.forEach((x, i) => {
      if (x == null) { pen = false; return; }
      d += (pen ? 'L' : 'M') + (i * w / (v.length - 1)).toFixed(1) + ' ' + (hgt - Math.min(1, x / top) * hgt).toFixed(1);
      pen = true;
    });
    const svg = document.createElementNS('http://www.w3.org/2000/svg', 'svg');
    svg.setAttribute('viewBox', '0 0 ' + w + ' ' + hgt);
    svg.setAttribute('preserveAspectRatio', 'none');
    svg.setAttribute('class', 'spark');
    const pl = document.createElementNS('http://www.w3.org/2000/svg', 'path');
    pl.setAttribute('d', d);
    svg.appendChild(pl);
    return svg;
  }
  function tile(name, ic, main, level, lines, graph) {
    return h('div.stile' + (level ? '.' + level : ''), h('div.shead', icon(ic), name), h('div.sbig', main),
      (lines || []).filter(Boolean).map((x) => h('div.sline', x)), graph || null);
  }
  async function statusPage(pane) {
    title(pane, 'Status', 'The recorder now, sampled every 2 seconds, as the screen\'s Status page.');
    const grid = h('div.stiles');
    pane.appendChild(grid);
    const draw = async () => {
      const [r, sr] = await Promise.all([VG.api('GET', '/system/stats'), VG.api('GET', '/status')]);
      grid.textContent = '';
      if (!r.ok) { grid.appendChild(h('p.muted', r.status === 503 ? 'No samples yet.' : VG.why(r))); return; }
      const d = r.data, st = sr.ok ? sr.data : { channels: [], platform: {} };
      const c = d.cpu, m = d.memory;
      grid.appendChild(tile('CPU', 'chartline', c.load == null ? '—' : Math.round(c.load) + ' %',
        worst(lvl(c.load == null ? null : c.load * 10, LIM.load), lvl(c.temperature, LIM.temp)),
        [c.temperature == null ? 'No temperature sensor' : c.temperature + ' °C'], spark(c.load_hist, 1000)));
      const pm = m.total ? Math.round(m.used * 1000 / m.total) : null;
      const heapFree = m.heap_total ? Math.round(m.heap_free * 1000 / m.heap_total) : null;
      grid.appendChild(tile('Memory', 'server', mib(m.used) + ' / ' + mib(m.total), worst(lvl(pm, LIM.mem),
        heapFree == null ? '' : heapFree <= 30 ? 'bad' : heapFree <= 100 ? 'warn' : 'ok'),
        [m.heap_total ? 'Media heap: ' + mib(m.heap_total - m.heap_free) + ' / ' + mib(m.heap_total) + ' used' : null], spark(m.used_hist, 1000)));
      // The cameras are /status's (live): without it, not known, never "0 / 0".
      if (sr.ok) {
        const chans = (st.channels || []).filter((x) => x.enabled && (x.url || x.host));
        const live = chans.filter((x) => x.live).length;
        const inK = chans.reduce((a, x) => a + (x.main_kbps || 0) + (x.sub_kbps || 0), 0), rate = st.platform && st.platform.max_in_kbps;
        grid.appendChild(tile('Cameras', 'cctv', live + ' / ' + chans.length + ' live',
          worst(live < chans.length ? 'warn' : 'ok', rate ? lvl(Math.round(inK * 1000 / rate), LIM.in) : ''),
          [kbit(inK) + ' in' + (rate ? ' of ' + kbit(rate) : '')], spark(d.network.cameras_in_hist, rate || null)));
      } else {
        grid.appendChild(tile('Cameras', 'cctv', '—', '', [sr.status === 403 ? 'Needs the live permission' : VG.why(sr)], spark(d.network.cameras_in_hist)));
      }
      grid.appendChild(tile('Decoders', 'film', d.decoders.open + (d.decoders.max ? ' / ' + d.decoders.max : '') + ' open', '', [], spark(d.decoders.open_hist, d.decoders.max || null)));
      grid.appendChild(tile('Network', 'network', d.network.interfaces.length ? '' : '—', '',
        d.network.interfaces.map((x) => x.name + ': ' + kbit(x.rx * 8 / 1000) + ' in, ' + kbit(x.tx * 8 / 1000) + ' out')));
      grid.appendChild(tile('Disks', 'storage', d.disks.length ? d.disks.length + '' : 'None',
        worst(...d.disks.map((x) => worst(x.fault || x.health === 'failing' ? 'bad' : x.health === 'warning' ? 'warn' : '', lvl(x.temperature, LIM.dtemp),
          x.size && !x.pool ? lvl(Math.round(x.used * 1000 / x.size), LIM.full) : ''))),
        d.disks.map((x) => x.name + (x.model ? ' (' + x.model + ')' : '') + ': ' + (x.size ? mib(x.used) + ' / ' + mib(x.size) : x.state || 'not mounted') +
          (x.temperature != null ? ', ' + x.temperature + ' °C' : '') + (x.health ? ', ' + x.health : '') + (x.state && x.size ? ', ' + x.state : ''))));
      grid.appendChild(tile('Network shares', 'share', d.shares.length ? d.shares.filter((x) => x.mounted).length + ' / ' + d.shares.length + ' mounted' : 'None',
        d.shares.some((x) => !x.mounted) ? 'warn' : '', d.shares.map((x) => x.name + ': ' + (x.size ? mib(x.used) + ' / ' + mib(x.size) : x.mounted ? 'mounted' : 'not mounted'))));
      const rc = d.recording;
      grid.appendChild(tile('Recording', 'rec', kbit(rc.rate * 8 / 1000), rc.targets.some((x) => x.fault) ? 'bad' : '',
        rc.targets.map((x) => x.id + ': ' + x.state + (x.oldest ? ', since ' + new Date(x.oldest * 1000).toLocaleDateString() : '')).concat(
          rc.images.ready ? ['Event images: ' + rc.images.count + ', ' + mib(rc.images.used) + (rc.images.limit ? ' / ' + mib(rc.images.limit) : '')] : []),
        spark(rc.rate_hist)));
      grid.appendChild(tile('Alarms', 'alarm', d.alarms.active + ' active', d.alarms.active ? 'bad' : 'ok', [], spark(d.alarms.active_hist)));
      grid.appendChild(tile('System', 'info', st.version || '', '', ['Up ' + dur(d.uptime), 'vigild ' + dur(d.running),
        d.p2p.enabled ? 'P2P: ' + d.p2p.connected + ' / ' + d.p2p.enabled + ' connected' : null]));
    };
    await draw();
    const t = setInterval(draw, 2000);
    return () => clearInterval(t);
  }

  // Operation > Bitrate: the screen's table (ui_system.c), every channel,
  // the total under it; Channel info opens the screen's second table.
  const STATE_WORD = { empty: '-', disabled: 'Disabled', connecting: 'Connecting', live: 'Live', no_video: 'No video',
    offline: 'Offline', auth: 'Authentication error', codec: 'Unsupported codec' };
  const stateWord = (status, state, noDec) => (status === 'live' && noDec ? 'Live, no decoder' : STATE_WORD[status] || state || 'Error');
  const stateLvl = (s) => (s === 'live' ? 'ok' : s === 'empty' || s === 'disabled' ? '' : s === 'connecting' ? 'warn' : 'bad');
  async function bitratePage(pane) {
    title(pane, 'Bitrate', 'What each channel\'s streams bring in now.');
    const box = h('div'), info = h('div');
    pane.appendChild(box);
    let infoOn = false;
    pane.appendChild(h('div.acts', h('button', { type: 'button', on: { click: () => { infoOn = !infoOn; draw(); } } }, icon('info'), ' Channel info')));
    pane.appendChild(info);
    const res = (s) => (s && s.width ? s.width + 'x' + s.height : '-');
    const cell = (txt, lv) => h('td' + (lv ? '.st-' + lv : ''), txt);
    async function draw() {
      const r = await VG.api('GET', '/status');
      if (!r.ok) { box.textContent = VG.why(r); return; }
      const chans = r.data.channels || [];
      let sum = 0;
      box.textContent = '';
      box.appendChild(h('div.scroll', h('table.t', h('thead', h('tr', ['#', 'Main res', 'Sub res', 'State', 'Bitrate'].map((x) => h('th', x)))),
        h('tbody', chans.map((x) => {
          const on = x.running && x.status !== 'empty';
          const s = on && x.main ? x.main.status : 'empty', k = (x.main_kbps || 0) + (x.sub_kbps || 0);
          sum += k;
          const st = x.streams || [];
          return h('tr', h('td', String(x.camera)), h('td', res(st[0])), h('td', res(st[1])),
            cell(s === 'live' ? 'Connected' : stateWord(s, x.main && x.main.state), stateLvl(s)), h('td', on && k ? kbit(k) : '-'));
        })))));
      box.appendChild(h('p', 'Total: ' + kbit(sum)));
      info.textContent = '';
      if (!infoOn) return;
      info.appendChild(h('h4', 'Channel info'));
      info.appendChild(h('div.scroll', h('table.t', h('thead', h('tr', ['#', 'Name', 'State', 'Stream', 'Codec', 'Resolution', 'FPS', 'Main stream', 'Recording', 'Events'].map((x) => h('th', x)))),
        h('tbody', chans.map((x) => {
          const live = x.status === 'live', hasMain = x.running && x.status !== 'disabled' && x.main;
          return h('tr', h('td', String(x.camera)), h('td', x.status === 'empty' ? '-' : x.name || x.title || 'CAM' + x.camera),
            cell(stateWord(x.status, x.state, x.no_decoder), stateLvl(x.status)), h('td', live && x.view ? x.view : '-'),
            h('td', live && x.codec ? x.codec : '-'), h('td', live && x.width ? x.width + 'x' + x.height : '-'), h('td', live ? String(x.fps) : '-'),
            h('td', hasMain ? stateWord(x.main.status, x.main.state) : '-'), h('td', x.rec_state || 'off'),
            h('td', (x.events || []).map((e) => e.replace(/_/g, ' ')).join(', ') || '-'));
        })))));
    }
    await draw();
    const t = setInterval(draw, 2000);
    return () => clearInterval(t);
  }

  // Operation > Upgrade, as the screen's (ui_set_fwup.c): the firmware that
  // runs, Online, From a USB stick or disk, After the upgrade; the upgrade
  // stops at ready and asks, then the steps while it writes. A browser
  // also sends a file of its own (the screen's note: "an archive can also
  // be sent from a computer").
  const fwMB = (b) => (b >= 100 << 20 ? mib(b) : (b / (1 << 20)).toFixed(1) + ' MB');
  const fwDay = (t) => (t ? new Date(t * 1000).toISOString().slice(0, 10) : '-');
  const fwFrom = (c) => (c && c.version ? (c.build || '?') + ' (' + c.version + ')' : (c && c.build) || 'unknown');
  const fwTo = (u) => (u.to && u.to.text ? u.to.text : u.to && u.to.kernel ? 'not known before writing (kernel ' + u.to.kernel + ', built ' + fwDay(u.to.kernel_time) + ')'
    : 'not known before writing');
  const FW_BUSY = ['receiving', 'downloading', 'verifying'], FW_FLASH = ['stopping', 'flashing'];
  const fwWhy = (st, d) => VG.why({ status: st, data: d }) + (d && d.errors && d.errors.length ? ': ' + d.errors.map((e) => e.message || String(e)).join(', ') : '');
  async function upgradePage(pane) {
    title(pane, 'Upgrade');
    const body = h('div');
    pane.appendChild(body);
    let fw = null, wipe = false, ver = 0, asked = false, sig = '', gone = false;
    const start = async (req) => {
      req.wipe = wipe;
      req.confirm = false;
      const r = await VG.api('POST', '/system/firmware/upgrade', req);
      if (!r.ok) { VG.toast(fwWhy(r.status, r.data), 'bad'); return; }
      asked = false;
      look(true);
    };
    async function sendFile(file) {
      if (!file) return;
      const r = await VG.raw('POST', '/system/firmware/upgrade?confirm=0&wipe=' + (wipe ? 1 : 0), file, { 'Content-Type': 'application/gzip' });
      if (!r) { VG.toast('the recorder does not answer', 'bad'); return; }
      if (!r.ok) {
        let d = null;
        try { d = await r.json(); } catch (e) { /* none */ }
        VG.toast(fwWhy(r.status, d), 'bad');
      }
      asked = false;
      look(true);
    }
    async function ask() {
      const u = fw.upgrade;
      const yes = await VG.ask({ title: 'Upgrade the firmware?', yes: u.wipe ? 'Reset and upgrade' : 'Upgrade',
        body: [kv([['Running now', fwFrom(fw.current)], ['New firmware', fwTo(u)],
          ['From', u.source === 'file' ? u.what + ' (' + fwMB(u.size || (u.to && u.to.size) || 0) + ')'
            : u.source === 'online' ? 'downloaded from the build index' + (u.what === 'nightly' || u.what === 'latest' ? ', the ' + u.what + ' channel' : '')
            : 'uploaded: ' + (u.what || '')],
          ['Settings', u.wipe ? 'RESET to the factory defaults: every camera, user, password and setting is erased' : 'kept (cameras, users, recordings)']]),
        h('p.muted', 'Recording stops, the flash is written and the recorder restarts by itself in a few minutes. ' +
          'Do not power it off meanwhile. The boot loader is not touched.')] });
      // About this upgrade only (its start): another one waiting meanwhile
      // is looked at again, never confirmed or cancelled unseen.
      const r = await VG.api('POST', '/system/firmware/upgrade/' + (yes ? 'confirm' : 'cancel'), u.started ? { started: u.started } : {});
      if (!r.ok) VG.toast(VG.why(r), 'bad');
      else if (!yes) VG.toast('Upgrade cancelled: nothing was changed', 'ok');
      asked = false;
      look(true);
    }
    function steps(u) {
      const got = u.source === 'upload' ? 'Received the file' : u.source === 'online' ? 'Downloaded' : 'Read from the disk';
      const DONE = [got, 'Checked', 'Recording stopped', 'Written', ''];
      const STEP = ['Get the firmware', 'Check it', 'Stop recording', 'Write it to the flash', 'Restart on the new firmware'];
      const cur = u.state === 'stopping' ? 2 : 3, pct = Math.max(0, Math.min(100, u.percent || 0));
      return h('div.panel',
        h('h3', icon('download'), ' Firmware upgrade'), h('p.muted', fwFrom(fw.current) + '  →  ' + fwTo(u)),
        STEP.map((x, k) => h('div' + (k < cur ? '.st-ok' : k === cur ? '' : '.muted'), (k < cur ? '✓ ' : k === cur ? '→ ' : '   ') + (k < cur ? DONE[k] : x))),
        h('progress', { max: 100, value: pct, style: { width: '100%' } }), h('p', (u.stage || '') + '  ' + pct + ' %'),
        h('p.st-warn', 'Do not power off or unplug the recorder.'),
        h('p', 'The recording has stopped. While the flash is written vigil is not running: this page waits, and the recorder ' +
          'restarts by itself on the new firmware when it is done, in a few minutes.'),
        h('p' + (u.wipe ? '.st-bad' : '.muted'), u.wipe ? 'The settings are reset to the factory defaults: cameras, users and passwords are erased.' : 'The settings are kept.'));
    }
    function build() {
      body.textContent = '';
      if (!fw) return;
      const u = fw.upgrade || { state: 'idle' }, c = fw.current || {};
      if (gone) {
        body.appendChild(steps(u));
        return;
      }
      if (!fw.managed) body.appendChild(h('p.st-warn', 'vigild does not manage this system (it is not OpenIPC firmware): there is no firmware to upgrade here.'));
      body.appendChild(kv([['Firmware', c.build || 'unknown'], ['Version', c.version || '-'],
        ['Platform', (c.platform || '-') + (c.soc ? '   SoC ' + c.soc : '')], ['Built', fwDay(c.date)]]));
      if (FW_BUSY.includes(u.state) || u.state === 'ready') {
        const sec = h('div.panel');
        sec.appendChild(h('h4', u.state === 'ready' ? 'Ready to upgrade' : 'Getting the firmware'));
        if (u.state === 'ready') {
          sec.appendChild(h('p', fwFrom(c) + '  →  ' + fwTo(u)));
          sec.appendChild(h('p' + (u.wipe ? '.st-bad' : '.muted'), u.wipe ? 'The settings will be reset to the factory defaults.' : 'The settings are kept.'));
        } else {
          const v = u.state === 'verifying' ? (u.percent - 40) * 10 : u.total ? u.bytes * 100 / u.total : 0;
          sec.appendChild(h('progress', { max: 100, value: Math.max(0, Math.min(100, v)), style: { width: '100%' } }));
          sec.appendChild(h('p.muted', (u.state === 'downloading' || u.state === 'receiving') && u.total ? u.stage + ': ' + fwMB(u.bytes) + ' of ' + fwMB(u.total)
            : u.state === 'receiving' ? u.stage + ': ' + fwMB(u.bytes) : u.stage || ''));
        }
        sec.appendChild(h('div.acts', h('button', { type: 'button', on: { click: async () => {
          const r = await VG.api('POST', '/system/firmware/upgrade/cancel', u.started ? { started: u.started } : {});
          VG.toast(r.ok ? 'Upgrade cancelled: nothing was changed' : VG.why(r), r.ok ? 'ok' : 'bad');
          look(true);
        } } }, 'Cancel'),
          u.state === 'ready' ? h('button.primary', { type: 'button', on: { click: ask } }, icon('download'), ' Upgrade...') : null));
        body.appendChild(sec);
        if (u.state === 'ready' && !asked) { asked = true; ask(); }
        return;
      }
      if (FW_FLASH.includes(u.state)) { body.appendChild(steps(u)); return; }
      if (u.state === 'failed' || u.state === 'done') {
        const ok = u.state === 'done';
        body.appendChild(h('div.panel.' + (ok ? 'st-ok' : 'st-bad'), h('h3', ok ? '✓ Upgraded' : '⚠ The upgrade did not happen'), h('p', u.message || '-'),
          h('div.acts', h('button', { type: 'button', on: { click: async () => { await VG.api('POST', '/system/firmware/upgrade/dismiss'); look(true); } } }, 'OK'))));
      }
      // Online
      const on = fw.online || {};
      body.appendChild(h('h4', 'Online'));
      const chk = h('button', { type: 'button', disabled: !!on.running || !fw.managed, on: { click: async () => {
        const r = await VG.api('POST', '/system/firmware/check');
        if (!r.ok) VG.toast(VG.why(r), 'bad');
        look(true);
      } } }, on.running ? 'Checking...' : 'Check online');
      const when = on.checked ? new Date(on.checked * 1000).toLocaleString() : '';
      const builds = on.builds || [];
      if (!on.checked) body.appendChild(h('div.acts', chk, h('span.muted', ' The OpenIPC build index: which builds exist for this recorder.')));
      else if (!on.ok) body.appendChild(h('div', h('div.acts', chk), h('p.st-warn', '⚠ The check at ' + when + ' failed: ' + (on.error || ''))));
      else if (!builds.length) body.appendChild(h('div', h('div.acts', chk), h('p.muted', 'Checked ' + when + ': the build index has no builds for ' +
        (on.platform || 'this board') + ' yet. Upgrade from a file instead (below, or through the API).')));
      else {
        const n = on.nightly, newer = n && !n.current && n.date > (c.date || 0);
        body.appendChild(h('div.acts', chk));
        body.appendChild(h('p' + (newer ? '.st-ok' : '.muted'), 'Checked ' + when + ': ' + (n && n.current ? 'this is the newest nightly build.'
          : newer ? 'a newer build is out.' : builds.length + ' build(s) for ' + on.platform + '.')));
        const txt = (o) => o.build + '  (' + fwDay(o.date) + ', ' + fwMB(o.size || 0) + (o.current ? ', running now' : '') + ')';
        const opts = [];
        if (on.nightly) opts.push([{ channel: 'nightly' }, 'Nightly: ' + txt(on.nightly)]);
        if (on.latest) opts.push([{ channel: 'latest' }, 'Latest: ' + txt(on.latest)]);
        for (const b of builds) opts.push([{ build: b.build }, txt(b)]);
        const sel = h('select', opts.map(([, t], k) => h('option', { value: String(k) }, t)));
        sel.value = String(ver < opts.length ? ver : 0);
        sel.onchange = () => { ver = Number(sel.value); };
        body.appendChild(h('div.panel', row('Version', h('div.acts', sel, h('button.primary', { type: 'button', on: { click: () => start(Object.assign({}, opts[Number(sel.value)][0])) } },
          icon('download'), ' Upgrade...')))));
        if (!on.listed && c.build) body.appendChild(h('p.muted', c.build + ' is not in the index (a local build, or an old one): a build chosen here cannot take you back to it.'));
      }
      // From a USB stick or disk (and, in a browser, a file from this computer)
      body.appendChild(h('h4', 'From a USB stick or disk'));
      const files = fw.archives || [];
      if (!files.length) body.appendChild(h('p.muted', 'No firmware archive found. Copy openipc.' + (c.soc || '<soc>') + '-nor-lite-split.tgz (from the OpenIPC ' +
        'release for this board) to a USB stick, in its top folder, and plug it in.' + (fw.other_archives ? ' (Other .tgz files are there, not named like a release archive.)' : '')));
      else body.appendChild(h('div.panel', files.map((f) => {
        const name = f.path.slice(f.path.lastIndexOf('/') + 1), dir = f.path.slice(0, Math.max(1, f.path.lastIndexOf('/')));
        return row(name, h('div.acts', h('span.muted', fwMB(f.size) + '   ' + new Date(f.mtime * 1000).toLocaleString() + '   in ' + dir),
          f.ours ? h('button', { type: 'button', on: { click: () => start({ path: f.path }) } }, icon('download'), ' Upgrade...') : h('span.st-warn', 'for ' + f.soc)));
      })));
      const pick = h('input', { type: 'file', accept: '.tgz,application/gzip' });
      body.appendChild(h('div.panel', row('A file from this computer', h('div.acts', pick, h('button', { type: 'button', on: { click: () => sendFile(pick.files[0]) } },
        icon('download'), ' Upgrade...')), 'The release archive for this board, as on a USB stick.')));
      // After the upgrade
      body.appendChild(h('h4', 'After the upgrade'));
      const wd = h('select', h('option', { value: '0' }, 'Keep them'), h('option', { value: '1' }, 'Reset to the factory defaults'));
      wd.value = wipe ? '1' : '0';
      wd.onchange = () => { wipe = wd.value === '1'; build(); };
      body.appendChild(h('div.panel', row('Settings', wd)));
      body.appendChild(h('p' + (wipe ? '.st-bad' : '.muted'), wipe ? '⚠ Every camera, user, password and setting is erased: the recorder starts as from the factory. Recordings on the disks stay.'
        : 'Cameras, users, passwords and every setting carry over to the new firmware.'));
      body.appendChild(h('p.muted', 'The upgrade writes the kernel and the system (OpenIPC\'s sysupgrade); the boot loader is never touched.'));
    }
    // Rebuilt when what it shows changes (the screen's tick), not every
    // second: a choice being made is not lost under the mouse.
    async function look(force) {
      const r = await VG.api('GET', '/system/firmware');
      if (!r.ok) {
        // While sysupgrade writes the flash vigild is not running: the
        // page waits for it to answer again.
        if (fw && fw.upgrade && FW_FLASH.includes(fw.upgrade.state)) { if (!gone) { gone = true; build(); } return; }
        if (!fw) body.textContent = VG.why(r);
        return;
      }
      gone = false;
      fw = r.data;
      const u = fw.upgrade || {}, on = fw.online || {};
      const now = [u.state, on.running, on.checked, (fw.archives || []).map((a) => a.path + a.mtime).join()].join('|');
      if (u.state === 'cancelled') { await VG.api('POST', '/system/firmware/upgrade/dismiss'); return look(true); }
      if (force || now !== sig || FW_BUSY.includes(u.state) || FW_FLASH.includes(u.state)) { sig = now; if (u.state !== 'ready') asked = false; build(); }
    }
    await look(true);
    const t = setInterval(() => look(false), 1000);
    return () => clearInterval(t);
  }

  async function maintenancePage(pane) {
    title(pane, 'Maintenance', 'A reboot by the clock, and the board\'s hardware watchdog: vigild feeds it while the screen, the cameras and the recording keep turning, so a board that hangs resets itself.');
    const sec = await sections();
    const parts = [];
    for (const key of ['reboot', 'watchdog']) {
      const doc = await VG.get('/config/' + key);
      pane.appendChild(h('h4', sec[key].label));
      const f = objForm(sec[key], doc);
      pane.appendChild(f.el);
      parts.push({ key, doc, f });
    }
    pane.appendChild(saveBar(async () => {
      for (const p of parts) {
        const r = await VG.api('PUT', '/config/' + p.key, Object.assign({}, p.doc, p.f.own()));
        if (!r.ok) { showErrors(pane, r); return; }
        Object.assign(p.doc, r.data);
        p.f.clear();
      }
      VG.toast('Saved', 'ok');
    }, () => VG.route()));
  }


  // ---- Accounts ---------------------------------------------------------------------------
  const PERMS = [['live', 'Live'], ['playback', 'Playback'], ['ptz', 'PTZ'], ['cameras', 'Cameras'], ['storage', 'Storage'],
    ['network', 'Network'], ['system', 'System'], ['users', 'Users'], ['remote', 'Remote (Console)']];

  async function users(pane) {
    title(pane, 'Users', 'vigil\'s own users, each in a group that says what it may do. The system account (root) always logs in, as an administrator.');
    const box = h('div'), ed = h('div');
    // as the screen's (ui_set_account.c): Add user and the system
    // account's password above the list, each opening its editor here
    pane.appendChild(h('div.acts', h('button', { type: 'button', on: { click: () => edit(null) } }, icon('plus'), ' Add user'),
      h('button', { type: 'button', on: { click: () => rootPw() } }, 'System account password')));
    pane.appendChild(ed);
    pane.appendChild(h('h4', 'Users'));
    pane.appendChild(box);
    function rootPw() {
      ed.textContent = '';
      const a = h('input', { type: 'password', autocomplete: 'new-password' }), b = h('input', { type: 'password', autocomplete: 'new-password' });
      ed.appendChild(h('h4', 'The system account\'s password (root)'));
      ed.appendChild(h('p.muted', 'The board\'s console and SSH login too, and what RTSP, ONVIF and NETIP clients log in with as root. ' +
        'Only the system account itself may change it.'));
      ed.appendChild(h('div.panel', row('New password', a, null, 'user.password'), row('Again', b)));
      ed.appendChild(h('div.acts', h('button.primary', { type: 'button', on: { click: async () => {
        if (a.value !== b.value) { VG.toast('The two passwords differ', 'bad'); return; }
        const r = await VG.api('PUT', '/users/root', { password: a.value });
        if (!r.ok) { showErrors(ed, r); return; }
        ed.textContent = '';
        VG.toast('Password changed: log in again', 'ok');
      } } }, 'Change password'), h('button', { type: 'button', on: { click: () => { ed.textContent = ''; } } }, 'Cancel')));
    }
    let groups = [];
    async function draw() {
      const list = await VG.get('/users');
      groups = await VG.get('/groups');
      box.textContent = '';
      box.appendChild(h('div.scroll', h('table.t', h('thead', h('tr', ['Name', 'Group', 'Enabled', 'Password', ''].map((x) => h('th', x)))),
        h('tbody', list.map((u) => h('tr', h('td', u.name), h('td', u.group), h('td', u.enabled ? 'yes' : 'no'), h('td', u.password_set ? 'set' : 'none'),
          h('td', h('button', { type: 'button', on: { click: () => edit(u) } }, 'Edit'), ' ',
            h('button.danger', { type: 'button', on: { click: async () => {
              if (!confirm('Remove ' + u.name + '?')) return;
              const r = await VG.api('DELETE', '/users/' + encodeURIComponent(u.name));
              VG.toast(r.ok ? 'Removed' : VG.why(r), r.ok ? 'ok' : 'bad');
              draw();
            } } }, 'Remove'))))))));
      if (!list.length) box.appendChild(h('p.muted', 'No users yet: only the system account logs in.'));
    }
    function edit(u) {
      ed.textContent = '';
      const name = h('input', { value: u ? u.name : '', disabled: !!u, autocapitalize: 'none', spellcheck: 'false' });
      const grp = h('select', groups.map((g) => h('option', { value: g.name }, g.name)));
      grp.value = u ? u.group : 'user';
      const en = h('input', { type: 'checkbox' });
      en.checked = u ? u.enabled : true;
      const pw = h('input', { type: 'password', autocomplete: 'new-password', placeholder: u ? 'unchanged' : '' });
      ed.appendChild(h('h4', u ? 'Change the user' : 'A new user'));
      const f = h('div.panel', row('Name', name, '1 to 31 of a-z 0-9 _ . -', 'user.name'), row('Group', grp, null, 'user.group'),
        row('Enabled', en, null, 'user.enabled'), row('Password', pw, u ? 'Empty: kept.' : 'At least 4 characters.', 'user.password'));
      ed.appendChild(f);
      ed.appendChild(h('div.acts', h('button.primary', { type: 'button', on: { click: async () => {
        const body = { group: grp.value, enabled: en.checked };
        if (pw.value) body.password = pw.value;
        if (!u) body.name = name.value;
        const r = u ? await VG.api('PUT', '/users/' + encodeURIComponent(u.name), body) : await VG.api('POST', '/users', body);
        if (!r.ok) { showErrors(ed, r); return; }
        VG.toast('Saved', 'ok');
        ed.textContent = '';
        draw();
      } } }, u ? 'Save user' : 'Add user'), h('button', { type: 'button', on: { click: () => { ed.textContent = ''; } } }, 'Cancel')));
    }
    await draw();
  }

  async function groupsPage(pane) {
    title(pane, 'Groups', 'What each group\'s users may do. admin has every permission; user cannot be removed.');
    const box = h('div.scroll');
    pane.appendChild(box);
    let list = [], boxes = {};
    async function draw() {
      list = await VG.get('/groups');
      boxes = {};
      box.textContent = '';
      box.appendChild(h('table.t', h('thead', h('tr', h('th', 'Group'), PERMS.map(([, l]) => h('th', l)), h('th'))),
        h('tbody', list.map((g) => h('tr', h('td', g.name + (g.members ? ' (' + g.members + ')' : '')), PERMS.map(([k]) => {
          const c = h('input', { type: 'checkbox', disabled: !g.editable });
          c.checked = !!g.permissions[k];
          (boxes[g.name] = boxes[g.name] || {})[k] = c;
          return h('td', c);
        }), h('td', g.builtin ? '' : h('button.danger', { type: 'button', on: { click: async () => {
          if (!confirm('Remove the group ' + g.name + '?')) return;
          const r = await VG.api('DELETE', '/groups/' + encodeURIComponent(g.name));
          VG.toast(r.ok ? 'Removed' : VG.why(r), r.ok ? 'ok' : 'bad');
          draw();
        } } }, 'Remove')))))));
    }
    const nn = h('input', { placeholder: 'new group', autocapitalize: 'none', spellcheck: 'false' });
    pane.appendChild(h('div.acts', nn, h('button', { type: 'button', on: { click: async () => {
      const r = await VG.api('POST', '/groups', { name: nn.value, permissions: { live: true } });
      if (!r.ok) { VG.toast(VG.why(r) + ((r.data && r.data.errors) || []).map((e) => ': ' + e.message).join(''), 'bad'); return; }
      nn.value = '';
      draw();
    } } }, icon('plus'), ' Add group')));
    await draw();
    pane.appendChild(saveBar(async () => {
      for (const g of list) {
        if (!g.editable) continue;
        const p = {};
        let diff = false;
        for (const [k] of PERMS) { p[k] = boxes[g.name][k].checked; diff = diff || p[k] !== !!g.permissions[k]; }
        if (!diff) continue;
        const r = await VG.api('PUT', '/groups/' + encodeURIComponent(g.name), { permissions: p });
        if (!r.ok) { VG.toast(g.name + ': ' + VG.why(r), 'bad'); return; }
      }
      VG.toast('Saved', 'ok');
      draw();
    }, () => draw()));
  }


  // ---- System -> Configuration: export, import, reset --------------------------------------
  // Operation's Export, Import and Factory reset, as on the screen
  // (ui_set_backup.c): `part` the one shown.
  const configPart = (part) => (pane) => configuration(pane, part);
  async function configuration(pane, part) {
    title(pane, 'Configuration', part === 'reset' ? 'vigil\'s settings, or the whole firmware overlay, back to the image\'s. Recordings stay.'
      : 'Every setting, the users and the passwords in one file, to keep or to set up another recorder ' +
      '(docs/management.md). Recordings are not in it.');
    const files = await VG.api('GET', '/system/config/files');
    const dests = files.ok ? files.data.destinations || [] : [];
    const disk = files.ok ? files.data.files || [] : [];
    const fname = (r, def) => { const m = /filename="?([^";]+)/.exec(r.headers.get('Content-Disposition') || ''); return m ? m[1] : def; };
    const why = async (r) => { if (!r) return 'no answer'; try { const d = await r.json(); return d.error || 'HTTP ' + r.status; } catch (e) { return 'HTTP ' + r.status; } };

    // export
    const secrets = h('select', h('option', { value: 'password' }, 'Sealed with a password'), h('option', { value: 'none' }, 'Left out'));
    const epw = h('input', { type: 'password', autocomplete: 'new-password' });
    const dest = h('select', h('option', { value: '' }, 'Download to this computer'), dests.map((d) => h('option', { value: d.path }, d.label || d.path)));
    secrets.onchange = () => { epw.disabled = secrets.value !== 'password'; };
    if (part === 'export') {
    pane.appendChild(h('div.panel', row('Passwords', secrets, 'Left out: the cameras\' and users\' passwords must be typed again after an import.'),
      row('Password of the file', epw, 'At least 4 characters; asked at the import.', 'password'), row('Where', dest)));
    pane.appendChild(h('div.acts', h('button.primary', { type: 'button', on: { click: async () => {
      const body = { secrets: secrets.value };
      if (secrets.value === 'password') body.password = epw.value;
      if (dest.value) body.destination = dest.value;
      VG.toast('Exporting…');
      const r = await VG.raw('POST', '/system/config/export', JSON.stringify(body), { 'Content-Type': 'application/json' });
      if (!r || !r.ok) { VG.toast('Export: ' + await why(r), 'bad'); return; }
      if (dest.value) { const d = await r.json(); VG.toast('Written to ' + d.path, 'ok'); return; }
      VG.save(await r.blob(), fname(r, 'vigil-config.tar'));
    } } }, icon('download'), ' Export')));
    }

    // import
    const file = h('input', { type: 'file', accept: '.tar,application/x-tar' });
    const from = h('select', h('option', { value: '' }, 'A file from this computer'), disk.map((f) => h('option', { value: f.path }, f.name)));
    const ipw = h('input', { type: 'password', autocomplete: 'off' });
    const keepHost = h('input', { type: 'checkbox' });
    const sum = h('div');
    if (part === 'import') pane.appendChild(h('div.panel', row('From', from), row('File', file), row('Password of the file', ipw),
      row('Keep this recorder\'s host name', keepHost)));
    async function imp(dry) {
      let r;
      if (from.value) {
        r = await VG.raw('POST', '/system/config/import', JSON.stringify({ path: from.value, password: ipw.value || undefined, dry_run: dry, hostname: !keepHost.checked }),
          { 'Content-Type': 'application/json' });
      } else {
        if (!file.files[0]) { VG.toast('Choose a file', 'bad'); return; }
        const hd = { 'Content-Type': 'application/x-tar' };
        if (ipw.value) hd['X-Config-Password'] = ipw.value;
        r = await VG.raw('POST', '/system/config/import?dry_run=' + (dry ? 1 : 0) + '&hostname=' + (keepHost.checked ? 0 : 1), file.files[0], hd);
      }
      sum.textContent = '';
      let d = null;
      try { d = await r.json(); } catch (e) { /* none */ }
      if (!r || !r.ok) { VG.toast('Import: ' + ((d && d.error) || (r ? 'HTTP ' + r.status : 'no answer')), 'bad'); }
      const s2 = d && (d.summary || (d.lines ? d : null));
      if (s2) {
        sum.appendChild(h('div.panel', (s2.lines || []).map((l) => h('div.row.ro', h('label', l.kind), h('div.ctl', { class: l.kind === 'warning' ? 'lv-warning' : '' }, l.text)))));
        if (s2.from) sum.appendChild(h('p.muted', 'Made on ' + (s2.from.hostname || '?') + ', ' + (s2.from.created || '') + ', vigil ' + (s2.from.vigil_version || '')));
      }
      if (r && r.ok && dry) sum.appendChild(h('div.acts', h('button.danger', { type: 'button', on: { click: () => { if (confirm('Replace this recorder\'s settings and users with the file\'s?')) imp(false); } } }, 'Import it')));
      if (r && r.ok && !dry) {
        VG.toast('Imported', 'ok');
        if (d.reboot_required) sum.appendChild(h('div.acts', h('span', 'The network settings come in with a reboot. '),
          h('button.danger', { type: 'button', on: { click: () => VG.api('POST', '/system/reboot') } }, 'Reboot now')));
      }
    }
    if (part === 'import') {
      pane.appendChild(h('div.acts', h('button', { type: 'button', on: { click: () => imp(true) } }, 'Check the file')));
      pane.appendChild(sum);
    }
    if (part !== 'reset') return;

    // reset
    const net = h('input', { type: 'checkbox' });
    pane.appendChild(h('div.panel', row('Also the network', net, 'The interfaces and the Wi-Fi network, then a reboot: the recorder may come back at another address.')));
    const reset = async (body, ask) => {
      if (!confirm(ask) || !confirm('Sure? This cannot be undone.')) return;
      const r = await VG.api('POST', '/system/reset', body);
      VG.toast(r.ok ? 'Reset' + (r.data.rebooting ? ': rebooting' : '') : VG.why(r), r.ok ? 'ok' : 'bad');
    };
    pane.appendChild(h('div.acts',
      h('button.danger', { type: 'button', on: { click: () => reset({ level: 'vigil', network: net.checked }, 'Reset vigil\'s settings: the cameras, the users (all but root) and every setting go back to the image\'s?') } }, 'Reset vigil\'s settings'),
      h('button.danger', { type: 'button', on: { click: () => reset({ level: 'factory' }, 'Factory reset: the whole firmware overlay is erased and the recorder reboots. Recordings stay.') } }, 'Factory reset')));
  }


  // ---- System -> Mode: the recorder's channel mode (docs/web.md, docs/api.md) -------------
  // As on the screen (Operation > Mode): an NVR's channel counts, or a
  // DVR's table, a row a mode, a column a kind of input; a row chosen says
  // what applying it does (dry_run) above a red Apply; the recorder saves
  // it and reboots.
  async function modePage(pane) {
    const r = await VG.api('GET', '/system/mode');
    if (!r.ok) { pane.appendChild(h('p.note', VG.why(r))); return; }
    const d = r.data, dvr = d.platform.analog_inputs > 0;
    title(pane, 'Mode', dvr
      ? 'Each row is a mode: how many channels of each kind it runs. Analog inputs are always the first channels (CAM1 on), the IP cameras after them. Only the modes this recorder can run are listed.'
      : 'How many channels the recorder runs, as many as it can decode.');
    pane.appendChild(h('p', 'In force: ' + d.current.name + (d.current.chosen ? '' : ' (the platform\'s own: none chosen yet)')));
    const fmtName = (k) => k.toUpperCase();
    const cols = [];
    if (dvr) {
      for (const m of d.modes) if (m.analog && cols.indexOf('a:' + m.analog_format) < 0) cols.push('a:' + m.analog_format);
      for (const m of d.modes) if (m.ip && cols.indexOf('i:' + m.ip_format) < 0) cols.push('i:' + m.ip_format);
    }
    const head = h('tr', h('th', ''), dvr ? cols.map((c) => h('th', (c[0] === 'i' ? 'IP ' : '') + fmtName(c.slice(2)))) : h('th', 'Channels'), h('th', ''));
    const body = h('tbody');
    const what = h('div.panel.hidden'), act = h('div.acts.hidden');
    let sel = null;
    const pick = async (m) => {
      sel = m;
      what.textContent = '';
      if (m.current) { what.classList.add('hidden'); act.classList.add('hidden'); return; }
      const p = await VG.api('PUT', '/system/mode', { id: m.id, dry_run: true });
      if (sel !== m) return;
      what.classList.remove('hidden');
      if (!p.ok) { what.appendChild(h('p.bad', m.name + ' cannot run here: ' + VG.why(p))); act.classList.add('hidden'); return; }
      what.appendChild(h('p.warn', 'Applying ' + m.name + (d.platform.reboots
        ? ' restarts the recorder: the mode is saved' + (p.data.linux_mb ? ', Linux gets ' + p.data.linux_mb + ' MB and the video ' + p.data.media_mb + ' MB of the memory,' : '') + ' and the recorder reboots. Nothing is recorded until it is back, about a minute.'
        : ' saves it; vigild does not reboot this system, so restart vigild for the new channels.')));
      if (p.data.moved.length) what.appendChild(h('p', 'Analog inputs come first: ' + p.data.moved.map((x) => 'CAM' + x.from + ' becomes CAM' + x.to).join(', ') + '.'));
      if (p.data.dropped.length) what.appendChild(h('p.bad', 'No room for ' + (p.data.dropped.length === 1 ? 'this IP camera' : 'these IP cameras') + ', taken off the channels (their recordings stay on the disk): ' +
        p.data.dropped.map((x) => 'CAM' + x.camera + (x.name ? ' ' + x.name : '')).join(', ')));
      if (!m.verified) what.appendChild(h('p.note', 'Not verified: this mode fits what the recorder\'s chips are rated for, but has not been run on such a board yet.'));
      act.classList.remove('hidden');
    };
    for (const m of d.modes) {
      const radio = h('input', { type: 'radio', name: 'mode', value: m.id, on: { change: () => pick(m) } });
      if (m.current) radio.checked = true;
      const cells = dvr ? cols.map((c) => h('td', String(c === 'a:' + m.analog_format ? m.analog : c === 'i:' + m.ip_format ? m.ip : '') || ''))
        : h('td', m.name);
      body.appendChild(h('tr', { dataset: { mode: m.id } }, h('td', radio), cells, h('td', m.current ? 'In force' : m.verified ? '' : 'Not verified')));
    }
    pane.appendChild(h('table.t.modes', h('thead', head), body));
    pane.appendChild(what);
    act.appendChild(h('button.danger', { type: 'button', on: { click: async () => {
      if (!sel || !confirm('Apply ' + sel.name + '? ' + (d.platform.reboots ? 'The recorder reboots; recording stops until it is back.' : 'The channels change.'))) return;
      const a = await VG.api('PUT', '/system/mode', { id: sel.id });
      VG.toast(a.ok ? (a.data.rebooting ? 'Saved: the recorder reboots' : (a.data.message || 'Saved')) : VG.why(a), a.ok ? 'ok' : 'bad');
    } } }, d.platform.reboots ? 'Apply and reboot' : 'Apply'));
    pane.appendChild(act);
  }

  // ---- the list ---------------------------------------------------------------------------
  // Each screen's sub-pages in the screen's order, with its names and
  // icons (ui_set_*.c, ui_system.c): the same pages as the screen, no
  // others (docs/web.md "Settings").
  const S = (group, id, t, perm, render, order, ic) => VG.subpage({ group, id, title: t, perm, render, order, icon: ic });
  // Channels: channels.js.
  // Where recording goes is automatic (a directory on each disk set to
  // Record), the root filesystem is for the host tests, the sub-streams'
  // share is the file's and the API's: none of them here.
  S('storage', 'basic', 'Basic', 'storage', sectionPage('record', {
    lead: 'Recording goes onto the disks, arrays and shares set to Record (on the Disk Manager), each in a directory of its own: there is no directory to set.',
    // The screen's fields only (pre_s and post_s are the Schedule's, as
    // there); the rest are the file's and the API's, as on the screen.
    parts: [[null, ['on_full', 'block', 'block_min', 'block_mb', 'images_pct']]],
    // Block size as on the recorder: the drop-down and the number its
    // choice takes, minutes or MiB, in one row (docs/recording.md "Segments").
    tweak: (f) => {
      const b = f.ws.block, rm = f.rowOf.block_min, rs = f.rowOf.block_mb;
      if (!b || !rm || !rs) return;
      const min = h('span.unit', f.ws.block_min.el, ' min'), mb = h('span.unit', f.ws.block_mb.el, ' MiB');
      b.el.after(min, mb);
      rm.remove();
      rs.remove();
      const show = () => { min.hidden = b.get() !== 'time'; mb.hidden = b.get() !== 'size'; };
      b.el.addEventListener('change', show);
      show();
    },
  }), 10, 'floppy');
  S('storage', 'schedule', 'Schedule', 'storage', schedule, 20, 'calendar');
  S('storage', 'recmode', 'Record Mode', 'storage', recordMode, 30, 'adjust');
  S('storage', 'disks', 'Disk Manager', 'storage', disks, 40, 'server');
  S('storage', 'raid', 'RAID', 'storage', raidPage, 50, 'stack');
  // Disk Groups (groups.js) at 60, after where the screen has RAID.
  S('storage', 'quota', 'Disk Quota', 'storage', quotaPage, 70, 'pie');
  S('storage', 'maintenance', 'Disk Maintenance', 'storage', maintenance, 80, 'stethoscope');
  S('storage', 'nas', 'Network Storage', 'storage', nasPage, 90, 'share');
  // The screen's sections (ui_set_display.c): Output (and its volume),
  // Menus, Picture, Margins (overscan) with No margins.
  S('display', 'output', 'Output', 'system', sectionPage('display', {
    title: 'Output', lead: 'The recorder\'s HDMI/VGA output: these change the monitor, not this page.',
    parts: [['Output', ['output', 'hdmi_volume', 'hdmi_mute']], ['Menus', ['ui_scale']], ['Picture', ['picture']],
      ['Margins (overscan)', ['margin_top', 'margin_bottom', 'margin_left', 'margin_right']]],
    tweak: (f) => {
      if (!f.ws.margin_top) return;
      const keys = ['margin_top', 'margin_bottom', 'margin_left', 'margin_right'];
      f.el.appendChild(h('div.acts', h('button', { type: 'button', on: { click: () => {
        for (const k of keys) f.ws[k].set(0);
      } } }, 'No margins')));
    },
  }), 10, 'display');
  S('display', 'osd', 'OSD', 'system', sectionPage('display', {
    title: 'OSD', lead: 'What the monitor draws over the video.',
    parts: [['Clock', ['clock_position', 'clock_size', 'clock_background']], ['Camera names', ['name_position', 'name_size', 'name_background']],
      ['Status icons', ['rec_icon', 'alarm_icons', 'icons_position', 'icons_background']], ['Video', ['video_aspect']],
      ['Tiles', ['tile_dividers', 'alert_frame']]],
  }), 20, 'clock');
  S('network', 'ethernet', 'Ethernet', 'network', ethernet, 10, 'network');
  S('network', 'wifi', 'Wi-Fi', 'network', wifi, 20, 'wifi');
  S('network', 'lte', 'LTE', 'network', ltePage, 25, 'antenna');
  S('network', 'ports', 'Ports', 'network', ports, 30, 'plug');
  S('network', 'ddns', 'DDNS', 'network', sectionPage('ddns', { after: (p) => serviceState(p, 'ddns'), action: serviceAction('/network/ddns/update', 'Update now') }), 40, 'www');
  S('network', 'upnp', 'UPnP', 'network', sectionPage('upnp', { after: (p) => serviceState(p, 'upnp') }), 50, 'router');
  S('network', 'smtp', 'SMTP', 'network', sectionPage('smtp', { after: (p) => serviceState(p, 'smtp'), action: serviceAction('/network/smtp/test', 'Send test mail') }), 60, 'mail');
  // Where the alarms' pictures go: the network's and the system's both (the API asks the same).
  VG.subpage({ group: 'network', id: 'telegram', title: 'Telegram', perm: 'network', perms: ['network', 'system'], order: 65, icon: 'telegram',
               render: sectionPage('telegram', { after: (p) => serviceState(p, 'telegram'), action: serviceAction('/network/telegram/test', 'Send test message') }) });
  VG.subpage({ group: 'network', id: 'hooks', title: 'Webhooks', perm: 'network', perms: ['network', 'system'], order: 67, icon: 'webhook', render: hooksPage });
  S('network', 'alarm', 'Alarm center', 'network', sectionPage('alarm', { after: (p) => serviceState(p, 'alarm') }), 70, 'bellring');
  S('network', 'qos', 'QoS', 'network', qosPage, 80, 'traffic');
  S('network', 'lldp', 'LLDP', 'network', sectionPage('lldp', { after: lldpState }), 82, 'sitemap');
  S('network', 'p2p', 'P2P', 'network', p2pPage, 85, 'cloudnet');
  S('system', 'general', 'General', 'system', general, 10, 'settings');
  S('system', 'api', 'HTTP API', 'users', sectionPage('api'), 20, 'network');
  VG.subpage({ group: 'system', id: 'zero', title: 'Zero channel', perm: 'users', order: 30, icon: 'desktop', render: zeroPage });
  S('operation', 'status', 'Status', 'system', statusPage, 10, 'chartline');
  // its figures are /status's (live)
  VG.subpage({ group: 'operation', id: 'bitrate', title: 'Bitrate', perm: 'system', perms: ['system', 'live'], order: 20, icon: 'traffic', render: bitratePage });
  VG.subpage({ group: 'operation', id: 'firmware', title: 'Upgrade', perm: 'system', order: 30, icon: 'download', render: upgradePage });
  S('operation', 'maintenance', 'Maintenance', 'system', maintenancePage, 50, 'calendar');
  S('operation', 'mode', 'Mode', 'system', modePage, 60, 'operation');
  for (const [id, t, ord, ic] of [['export', 'Export', 70, 'floppy'], ['import', 'Import', 80, 'server'], ['reset', 'Factory reset', 90, 'stethoscope']]) {
    VG.subpage({ group: 'operation', id, title: t, perm: 'system', perms: ['system', 'users'], order: ord, icon: ic, render: configPart(id) });
  }
  // Logs at 100 (logs.js).
  S('account', 'users', 'Users', 'users', users, 10, 'users');
  S('account', 'groups', 'Groups', 'users', groupsPage, 20, 'usersgroup');

  // ---- the page -------------------------------------------------------------------------------
  // #/settings/<screen>/<sub-page>/...: the screen's frame (VG.frame) with
  // its sub-pages this user may open on the left.
  VG.page({
    id: 'settings', title: 'Settings', icon: 'settings', order: 80, nav: false, navAs: 'menu',
    render(el, args) {
      const g = GROUPS.find((x) => x.id === args[0]);
      if (!g) { el.appendChild(h('div.na-page', h('h2', 'Nothing here'), h('p', h('a', { href: '#/menu' }, 'Menu')))); return null; }
      const mine = SUB.filter((p) => p.group === g.id && (p.perms || (p.perm ? [p.perm] : [])).every((x) => VG.can(x)))
        .sort((a, b) => a.order - b.order);
      if (!mine.length) {
        const f = VG.frame(el, { crumbs: [g.title], back: '#/menu' });
        f.pane.appendChild(h('p.lead', 'Your group may change none of these settings.'));
        return null;
      }
      const cur = mine.find((p) => p.id === args[1]) || mine[0];
      document.title = g.title + ' - ' + cur.title + ' - vigil';
      const f = VG.frame(el, {
        crumbs: mine.length > 1 ? [g.title, cur.title] : [cur.title], back: '#/menu',
        side: mine.map((p) => ({ href: '#/settings/' + g.id + '/' + p.id, title: p.title, icon: p.icon, cur: p === cur, dim: p.avail === false })),
      });
      const pane = f.pane;
      let stop = null, gone = false;
      Promise.resolve(cur.render(pane, args.slice(2))).then((r) => { if (gone && typeof r === 'function') r(); else stop = r; })
        .catch((e) => { pane.appendChild(h('p.err', 'Cannot show this page: ' + e.message)); });
      return () => { gone = true; if (typeof stop === 'function') stop(); };
    },
  });
})();
