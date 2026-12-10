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
    channelList: () => channelList(), saveBar };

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

  // An array section as a table (quota, ...): a row per item.
  function arrayPage(key, opt) {
    opt = opt || {};
    return async function (pane) {
      const s = (await sections())[key];
      let items = await VG.get('/config/' + key);
      title(pane, opt.title || s.label, s.help);
      const box = h('div.scroll'), add = h('button', { type: 'button' }, icon('plus'), ' Add');
      pane.appendChild(box);
      pane.appendChild(h('div.acts', add));
      let rows = [];
      function draw() {
        box.textContent = '';
        rows = [];
        const tb = h('tbody');
        items.forEach((it, i) => {
          const ws = {};
          const tr = h('tr', s.fields.filter((f) => !f.internal).map((f) => {
            const w = ws[f.key] = widget(f, it[f.key]);
            return h('td', { dataset: { path: key + '[' + i + '].' + f.key } }, w.el);
          }), h('td', h('button', { type: 'button', title: 'Remove', on: { click: () => { items = collect(); items.splice(i, 1); draw(); } } }, '✕')));
          rows.push(ws);
          tb.appendChild(tr);
        });
        box.appendChild(h('table.t', h('thead', h('tr', s.fields.filter((f) => !f.internal).map((f) => h('th', { title: f.help }, f.label)), h('th'))), tb));
        if (!items.length) box.appendChild(h('p.muted', opt.empty || 'None.'));
      }
      function collect() { return rows.map((ws, i) => { const o = Object.assign({}, items[i]); for (const k in ws) o[k] = ws[k].get(); return o; }); }
      add.onclick = () => {
        items = collect();
        if (items.length >= (s.max_items || 16)) return;
        const o = {};
        for (const f of s.fields) o[f.key] = f.default;
        if (opt.fresh) opt.fresh(o, items);
        items.push(o);
        draw();
      };
      draw();
      pane.appendChild(saveBar(async () => {
        const r = await VG.api('PUT', '/config/' + key, collect());
        if (!r.ok) { showErrors(pane, r); return; }
        items = r.data;
        draw();
        VG.toast('Saved', 'ok');
      }, () => VG.route()));
    };
  }

  function kv(pairs) {
    return h('div.panel', pairs.filter((p) => p).map(([k, v]) => h('div.row.ro', h('label', k), h('div.ctl', v == null || v === '' ? '—' : v))));
  }
  const fmtTime = (t) => (t ? new Date(t * 1000).toLocaleString() : 'never');
  const gb = (b) => (b ? (b / 1e9).toFixed(b < 1e10 ? 1 : 0) + ' GB' : '—');

  // ---- Channels --------------------------------------------------------------------
  // One screen as the recorder's (ui_channels.c): Search above, the
  // channels' table under it.
  async function channelsPage(pane) {
    const top = h('section.panel.wide'), bot = h('section.panel.wide');
    pane.appendChild(top);
    pane.appendChild(bot);
    const a = await search(top), b = await cameras(bot);
    return () => { if (a) a(); if (b) b(); };
  }

  // A pane's heading on the Channels screen: its icon and name, then
  // what it has at the right.
  const paneHead = (ic, t, ...rest) => h('div.phead', h('h3', icon(ic), t), ...rest);

  async function cameras(pane) {
    const s = (await sections()).cameras;
    let cams = await VG.get('/config/cameras');
    const box = h('div.scroll'), editor = h('div');
    pane.appendChild(paneHead('cctv', 'Channels', h('span.muted', 'One camera per channel, in tile order. Passwords are shown as *** and kept unless changed.')));
    pane.appendChild(box);
    pane.appendChild(editor);
    const live = (i) => ((VG.status && VG.status.channels) || [])[i] || {};
    // The state as the screen's column says it: green live, orange on
    // the way, red what went wrong.
    function stat(i) {
      const c = live(i), st = c.status || 'empty';
      if (st === 'empty') return h('span.muted', '-');
      const cls = st === 'live' ? 'lv-good' : st === 'disabled' ? 'muted' : st === 'connecting' ? 'lv-warning' : 'lv-failing';
      const what = st === 'live' ? 'Live' : st === 'connecting' ? 'Connecting' : st === 'disabled' ? 'Disabled' : (c.state || st);
      const more = st === 'live' ? [c.codec, c.width ? c.width + '×' + c.height : '', c.fps ? c.fps + ' fps' : ''].filter(Boolean).join(' ') : '';
      return h('span', { class: cls }, what, more ? h('span.muted', '  ' + more) : null);
    }
    // Where a camera is, for the list: never its user or password.
    function where(c) {
      if (!c.protocol) return '';
      if (c.protocol === 'capture') return 'Local input ' + ((c.channel || 0) + 1);
      const host = (c.host || '?').indexOf(':') >= 0 ? '[' + c.host + ']' : c.host || '?';
      return host + (c.port ? ':' + c.port : '') +
        (c.protocol === 'rtsp' ? (c.path && c.path !== '/' ? c.path : '') : ' ch ' + ((c.channel || 0) + 1) + (c.stream === 'sub' ? ' sub' : ''));
    }
    const PROTO = { rtsp: 'RTSP', netip: 'NETIP', dahua: 'Dahua', hikvision: 'Hikvision', onvif: 'ONVIF', capture: 'Analog' };
    function draw() {
      box.textContent = '';
      const n = Math.max(cams.length, (VG.status && VG.status.platform && VG.status.platform.max_channels) || 0);
      const tb = h('tbody');
      const rows = Math.min(n, s.max_items || 16);
      for (let i = 0; i < rows; ++i) {
        const c = cams[i] || {};
        // An analog input is the Mode's (Operation > Mode): nothing to edit here.
        const ops = c.protocol === 'capture' ? h('span.muted', { title: 'Set by the Mode (Operation > Mode)' }, 'Mode')
          : h('span.ops',
            h('button.icon-btn', { type: 'button', title: (c.protocol ? 'Edit' : 'Add') + ' CAM' + (i + 1), on: { click: () => edit(i) } }, icon(c.protocol ? 'pencil' : 'plus')),
            c.protocol ? h('button.icon-btn.bad', { type: 'button', title: 'Delete CAM' + (i + 1), on: { click: () => del(i) } }, icon('trash')) : null,
            // Order, as the screen's arrows: the camera trades places with
            // its neighbour (an empty channel too), its settings and
            // recordings going with it; an analog input stays put.
            c.protocol ? mover(i, -1, rows) : null, c.protocol ? mover(i, 1, rows) : null);
        const en = h('input.switch', { type: 'checkbox', title: 'Enable CAM' + (i + 1) });
        en.checked = c.enabled !== false;
        en.onchange = () => save(i, Object.assign({}, c, { enabled: en.checked }));
        tb.appendChild(h('tr', { dataset: { path: 'cameras[' + i + '].host' } }, h('td', String(i + 1)),
          h('td', { style: { wordBreak: 'break-all' } }, where(c) || h('span.muted', 'Empty')), h('td', ops),
          h('td', c.protocol ? PROTO[c.protocol] || c.protocol : h('span.muted', '-')), h('td', stat(i)),
          h('td', c.protocol ? c.name || 'CAM' + (i + 1) : h('span.muted', '-')),
          h('td', c.protocol && c.protocol !== 'capture' ? en : null)));
      }
      box.appendChild(h('table.t', h('thead', h('tr', ['#', 'IP address', '', 'Protocol', 'State', 'Channel name', 'Enable'].map((x) => h('th', x)))), tb));
    }
    function mover(i, d, rows) {
      const j = i + d, other = cams[j] || {};
      const b = h('button.icon-btn', { type: 'button', title: 'Move CAM' + (i + 1) + (d < 0 ? ' up' : ' down'),
        on: { click: () => move(i, j) } }, icon(d < 0 ? 'arrow-up' : 'arrow-down'));
      b.disabled = j < 0 || j >= rows || other.protocol === 'capture';
      return b;
    }
    async function move(i, j) {
      // A camera being edited and changed: its changes would go with the
      // editor; asked first.
      if (editor.childElementCount && editor.dataset.dirty &&
          !(await VG.ask({ title: 'Move CAM' + (i + 1) + '?', yes: 'Move',
            body: h('p', 'The camera being edited is not saved: its changes are dropped.') }))) return;
      const r = await VG.api('POST', '/channels/swap', { a: i + 1, b: j + 1 });
      if (!r.ok) { showErrors(pane, r); return; }
      cams = await VG.get('/config/cameras');
      editor.textContent = '';
      draw();
      VG.toast('CAM' + (i + 1) + ' moved to ' + (j + 1), 'ok');
    }
    editor.addEventListener('input', () => { editor.dataset.dirty = '1'; });
    editor.addEventListener('change', () => { editor.dataset.dirty = '1'; });
    async function del(i) {
      if (await VG.ask({ title: 'Delete CAM' + (i + 1) + '?', yes: 'Delete', body: h('p', 'The channel is left empty; its recordings stay on the disk.') })) save(i, null);
    }
    // The fields a protocol uses; the others are hidden (and kept).
    const uses = {
      host: (p) => p && p !== 'capture', port: (p) => p && p !== 'capture', user: (p) => p && p !== 'capture',
      password: (p) => p && p !== 'capture',
      channel: (p) => p === 'netip' || p === 'dahua' || p === 'hikvision' || p === 'capture',
      stream: (p) => p === 'netip' || p === 'dahua' || p === 'hikvision', transport: (p) => p === 'dahua',
      path: (p) => p === 'rtsp', sub_path: (p) => p === 'rtsp',
    };
    function edit(i) {
      editor.textContent = '';
      editor.dataset.dirty = '';
      const doc = Object.assign({}, cams[i] || {});
      if (!cams[i]) for (const f of s.fields) doc[f.key] = f.default;
      const f = objForm(s, doc);
      for (const r of f.el.querySelectorAll('.row')) r.dataset.path = r.dataset.path.replace('[]', '[' + i + ']');
      const proto = f.el.querySelector('.row[data-path="cameras[' + i + '].protocol"] select');
      const sync = () => {
        for (const r of f.el.querySelectorAll('.row')) {
          const k = r.dataset.path.replace(/^.*\./, '');
          if (uses[k]) r.classList.toggle('hidden', !uses[k](proto ? proto.value : ''));
        }
      };
      if (proto) proto.addEventListener('change', sync);
      sync();
      editor.appendChild(h('h4', (cams[i] && cams[i].protocol ? 'Edit' : 'Add') + ' CAM' + (i + 1)));
      editor.appendChild(f.el);
      editor.appendChild(h('div.acts',
        h('button', { type: 'button', on: { click: () => { editor.textContent = ''; } } }, icon('x'), 'Close'),
        h('button.primary', { type: 'button', on: { click: () => save(i, f.collect()) } }, icon('floppy'), 'Save')));
      editor.scrollIntoView({ behavior: 'smooth', block: 'nearest' });
    }
    async function save(i, item) {
      const list = cams.slice();
      while (list.length < i) list.push({ protocol: '' });
      if (item) list[i] = item;
      else if (i === list.length - 1) list.pop();
      else list[i] = { protocol: '' };
      const r = await VG.api('PUT', '/config/cameras', list);
      if (!r.ok) { showErrors(pane, r); draw(); return; }
      cams = r.data;
      editor.textContent = '';
      draw();
      VG.toast('Saved', 'ok');
    }
    draw();
    const off = VG.on('status', draw);
    return off;
  }

  async function search(pane) {
    const user = h('input', { value: 'admin', autocomplete: 'off', spellcheck: 'false', size: '10' });
    const pass = h('input', { type: 'password', autocomplete: 'new-password', size: '10' });
    const go = h('button.primary', { type: 'button' }, icon('search'), ' Search');
    const state = h('span.muted');
    const setBox = h('div.hidden');
    const setBtn = h('button', { type: 'button', 'aria-expanded': 'false', on: { click: () => {
      setBox.classList.toggle('hidden');
      setBtn.setAttribute('aria-expanded', String(!setBox.classList.contains('hidden')));
    } } }, icon('settings'), ' Search settings');
    pane.appendChild(paneHead('search', 'Search', go, state, h('span.sp'),
      h('label.inl', 'Add with user ', user), h('label.inl', 'password ', pass), setBtn));
    pane.appendChild(h('p.muted', 'Cameras on this network that answer NETIP (Xiongmai, OpenIPC), ONVIF or DHIP (Dahua) searches. ' +
      'Add puts one on the next empty channel with the user and password given here.'));
    pane.appendChild(setBox);
    const box = h('div.scroll');
    pane.appendChild(box);
    let timer = null, gen = -1;
    async function poll() {
      const r = await VG.api('GET', '/discovery');
      if (!r.ok) { state.textContent = VG.why(r); return; }
      const d = r.data;
      state.textContent = d.running ? 'Searching… ' + (d.job ? d.job.found + ' found' : '') : d.count + ' found' + (d.job && d.job.message ? ': ' + d.job.message : '');
      if (d.generation !== gen) { gen = d.generation; list(d.devices); }
      clearTimeout(timer);
      if (d.running) timer = setTimeout(poll, 500);
    }
    function free() {
      const ch = (VG.status && VG.status.channels) || [];
      const i = ch.findIndex((c) => c.status === 'empty');
      return i >= 0 ? i + 1 : ch.length + 1;
    }
    function list(devs) {
      box.textContent = '';
      const head = h('thead', h('tr', ['#', 'IP address', 'MAC', 'Vendor / model', 'Protocols', 'Status', ''].map((x) => h('th', x))));
      if (!devs.length) {
        box.appendChild(h('table.t', head));
        box.appendChild(h('p.muted', 'No devices yet: Search finds the cameras on the network.'));
        return;
      }
      box.appendChild(h('table.t', head,
        h('tbody', devs.map((d, i) => h('tr', h('td', String(i + 1)), h('td', d.ip), h('td', d.mac || ''), h('td', [d.vendor, d.model, d.name].filter(Boolean).join(' ')),
          h('td', (d.protocols || []).join(', ')), h('td', d.channel ? h('span.lv-good', 'CAM' + d.channel) : h('span.muted', 'Not added')),
          h('td', d.channel ? '' : h('button', { type: 'button', on: { click: () => assign(d) } }, icon('plus'), ' Add')))))));
    }
    async function assign(d) {
      const n = free();
      state.textContent = 'Adding ' + d.ip + ' as CAM' + n + '…';
      const r = await VG.api('POST', '/channels/' + n + '/assign', { device: d.device, user: user.value, password: pass.value });
      if (!r.ok && r.status !== 202) { VG.toast(VG.why(r), 'bad'); state.textContent = ''; return; }
      VG.toast((r.data && r.data.message) || 'Added as CAM' + n, 'ok');
      poll();
    }
    go.onclick = async () => {
      const r = await VG.api('POST', '/discovery/scan', {});
      if (!r.ok && r.status !== 202) { VG.toast(VG.why(r), 'bad'); return; }
      poll();
    };
    poll();
    await sectionPage('discovery', { inline: true })(setBox);
    return () => clearTimeout(timer);
  }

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
    let lastDay = 0;
    const act = (f) => () => { f(shown()); spread(); render(); };
    pane.appendChild(h('div.acts',
      h('button', { type: 'button', on: { click: act((w) => { for (let d = 0; d < 7; ++d) for (let r = 0; r < 5; ++r) w[d * 5 + r] = w[lastDay * 5 + r]; }) } }, 'Copy the day to all days'),
      h('button', { type: 'button', on: { click: act((w) => { for (let d = 0; d < 7; ++d) w[d * 5] = 'C'.repeat(48); }) } }, 'Always'),
      h('button', { type: 'button', on: { click: act((w) => { for (let i = 0; i < w.length; ++i) w[i] = OFF; }) } }, 'Clear')));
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
  async function ethernet(pane) {
    const d = await VG.get('/network/ethernet');
    title(pane, 'Ethernet', d.managed ? 'A change is undone after 60 s unless it is kept: a wrong address cannot lock you out.'
      : 'vigild does not manage this system\'s network: shown, not changed.');
    const st = d.status;
    pane.appendChild(kv([['Interface', st.interface + (st.present ? '' : ' (not present)')], ['Link', st.link ? (st.speed ? st.speed + ' Mbit/s ' : '') + (st.duplex || '') : 'down'],
      ['MAC', st.mac], ['Address', st.address + (st.netmask ? ' / ' + st.netmask : '')], ['Addresses in force', addrsText(st.addresses)],
      ['Gateway', st.gateway], ['DNS', (st.dns || []).join(', ')]]));
    const c = d.config, F = {};
    const dhcp = h('input', { type: 'checkbox' });
    dhcp.checked = c.dhcp;
    const panel = h('div.panel', row('DHCP', dhcp, 'Off: the address below.', 'dhcp'));
    for (const [k, l] of [['address', 'Address'], ['netmask', 'Netmask'], ['gateway', 'Gateway'], ['dns1', 'DNS 1'], ['dns2', 'DNS 2'], ['mtu', 'MTU']]) {
      F[k] = h('input', { value: c[k] || '', inputmode: k === 'mtu' ? 'numeric' : 'decimal', spellcheck: 'false' });
      panel.appendChild(row(l, F[k], null, k));
    }
    pane.appendChild(panel);
    const pend = h('div.acts');
    pane.appendChild(pend);
    async function keep(ok) {
      const r = await VG.api('POST', '/network/ethernet/' + (ok ? 'confirm' : 'revert'));
      VG.toast(r.ok ? (ok ? 'Kept' : 'Undone') : VG.why(r), r.ok ? 'ok' : 'bad');
      pend.textContent = '';
    }
    pane.appendChild(saveBar(async () => {
      const body = { dhcp: dhcp.checked };
      for (const k in F) body[k] = k === 'mtu' ? Number(F[k].value || 0) : F[k].value;
      const r = await VG.api('PUT', '/network/ethernet', body);
      if (!r.ok) { showErrors(pane, r); return; }
      pend.textContent = '';
      pend.appendChild(h('span', 'Applied. Keep these network settings? '));
      pend.appendChild(h('button.primary', { type: 'button', on: { click: () => keep(true) } }, 'Keep'));
      pend.appendChild(h('button', { type: 'button', on: { click: () => keep(false) } }, 'Undo'));
    }, () => VG.route()));
    await aliasesPanel(pane, 'eth0', true);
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
    pane.appendChild(h('div.acts', h('button.primary', { type: 'button', on: { click: async () => {
      const body = { vnic: withVnic ? vnic.checked : d.vnic,
                     aliases: list.filter((a) => !a.auto).map((a) => ({ interface: a.interface, address: a.address })) };
      const r = await VG.api('PUT', '/network/aliases', body);
      if (!r.ok) { showErrors(panel, r); return; }
      VG.toast('IP aliases saved', 'ok');
      VG.route();
    } } }, 'Save IP aliases')));
  }

  async function wifi(pane) {
    const d = await VG.get('/network/wifi');
    title(pane, 'Wi-Fi', 'A USB Wi-Fi adapter: the network to join.');
    if (!d.present && !(d.adapters || []).length) { pane.appendChild(h('p.muted', 'No Wi-Fi adapter.')); return; }
    pane.appendChild(kv((d.adapters || []).map((a) => [a.name || a.usb_id, a.driver + (a.bound ? ', in use' : '')])
      .concat([['Interface', d.interface], d.status ? ['State', d.status.up ? 'up ' + (d.status.address || '') : 'down'] : null,
              d.status && d.status.addresses ? ['Addresses in force', addrsText(d.status.addresses)] : null])));
    const ssid = h('input', { value: d.ssid || '', spellcheck: 'false' }), pw = h('input', { type: 'password', autocomplete: 'new-password', placeholder: d.password_set ? 'set (kept unless changed)' : '' });
    pane.appendChild(h('div.panel', row('Network (SSID)', ssid, null, 'ssid'), row('Password', pw, null, 'password')));
    pane.appendChild(saveBar(async () => {
      const body = { ssid: ssid.value };
      if (pw.value) body.password = pw.value;
      const r = await VG.api('PUT', '/network/wifi', body);
      if (!r.ok && r.status !== 202) { showErrors(pane, r); return; }
      VG.toast('Saved', 'ok');
    }, () => VG.route()));
    if (d.interface) await aliasesPanel(pane, d.interface, false);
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
    title(pane, 'Ports', 'Where vigild\'s servers listen. A port another one uses, or one that is taken, is refused. ' +
      'Moving this web interface\'s port reloads the page at the new one.');
    const P = [['web', 'listen', 'Web interface (this page)', 'users'], ['api', 'listen', 'HTTP API', 'users'],
      ['rtsp_server', 'port', 'RTSP server', 'users'], ['onvif_server', 'port', 'ONVIF server', 'network'],
      ['netip_server', 'port', 'NETIP server', 'network']].filter((p) => VG.can(p[3]));
    const docs = {}, ins = {};
    const panel = h('div.panel');
    for (const [sec, k, label] of P) {
      docs[sec] = await VG.get('/config/' + sec);
      const v = docs[sec][k];
      ins[sec] = h('input', { value: k === 'listen' ? String(v).replace(/^.*:/, '') : v, inputmode: 'numeric' });
      panel.appendChild(row(label, ins[sec], k === 'listen' ? 'Address kept: ' + (String(v).indexOf(':') >= 0 ? String(v).replace(/:[^:]*$/, '') : 'every one') : null, sec + '.' + k));
    }
    pane.appendChild(panel);
    pane.appendChild(saveBar(async () => {
      let moved = null;
      for (const [sec, k] of P) {
        const old = docs[sec][k], val = ins[sec].value.trim();
        const nv = k === 'listen' ? (String(old).indexOf(':') >= 0 ? String(old).replace(/:[^:]*$/, ':') + val : val) : Number(val);
        if (String(nv) === String(old)) continue;
        if (sec === 'web') { moved = val; continue; }             // last: the page goes with it
        const r = await VG.api('PUT', '/config/' + sec, Object.assign({}, docs[sec], { [k]: nv }));
        if (!r.ok) { showErrors(pane, r); return; }
        docs[sec] = r.data;
      }
      if (moved) {
        const r = await VG.api('PUT', '/config/web', Object.assign({}, docs.web, { listen: String(docs.web.listen).indexOf(':') >= 0 ? String(docs.web.listen).replace(/:[^:]*$/, ':') + moved : moved }));
        if (!r.ok) { showErrors(pane, r); return; }
        location.href = location.protocol + '//' + location.hostname + ':' + moved + '/';
        return;
      }
      VG.toast('Saved', 'ok');
    }, () => VG.route()));
  }

  function serviceAction(path, label) {
    return h('button', { type: 'button', on: { click: async () => {
      const r = await VG.api('POST', path);
      if (!r.ok && r.status !== 202) { VG.toast(VG.why(r), 'bad'); return; }
      VG.toast(label + ': started (it uses the saved settings)', 'ok');
      if (r.data && r.data.job) { const j = await VG.job(r.data.job); VG.toast(label + ': ' + (j.message || j.state), j.state === 'done' ? 'ok' : 'bad'); }
    } } }, label);
  }
  async function serviceState(pane, key) {
    const r = await VG.api('GET', '/network/services');
    const s = r.ok && r.data[key];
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
  async function lldpState(pane) {
    const r = await VG.api('GET', '/network/lldp');
    if (!r.ok) return;
    const d = r.data;
    pane.appendChild(h('h4', 'This recorder'));
    pane.appendChild(kv(!d.enabled ? [['LLDP', 'off: nothing is announced']]
      : d.interfaces.length ? d.interfaces.map((x) => [x.name, x.sending ? 'announced' : (x.error || 'starting')])
        : [['LLDP', 'no interface to announce on']]));
    pane.appendChild(h('h4', 'Neighbours'));
    if (!d.neighbors.length) { pane.appendChild(h('p.muted', d.enabled ? 'No neighbour heard yet.' : 'LLDP is off.')); return; }
    const port = (n) => n.port_id + (n.port_description && n.port_description !== n.port_id ? ' (' + n.port_description + ')' : '') + (n.vlan ? ', VLAN ' + n.vlan : '');
    pane.appendChild(h('div.scroll', h('table.t',
      h('thead', h('tr', ['Interface', 'Neighbour', 'Port', 'Address', 'Is'].map((x) => h('th', x)))),
      h('tbody', d.neighbors.map((n) => h('tr', { title: n.system_description },
        h('td', n.interface), h('td', n.system_name || n.chassis_id), h('td', port(n)),
        h('td', n.management_address || '—'), h('td', n.enabled_capabilities || n.capabilities)))))));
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
      if (st.state === 'error') return h('span', h('span.dot.bad'), (st.retry_in ? 'again in ' + st.retry_in + ' s: ' : '') + st.message);
      if (st.state === 'unavailable') return h('span', h('span.dot.bad'), st.message || 'not available');
      return h('span', h('span.dot.none'), 'connecting...' + (st.message ? ' ' + st.message : ''));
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
      const f = objForm(s, doc);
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
      const sup = data.support;
      const no = [['SMB', sup.smb], ['NFSv3', sup.nfs3], ['NFSv4', sup.nfs4]].filter(([, x]) => !x.ok);
      if (no.length) box.appendChild(h('p.muted', no.map(([k, x]) => k + ': ' + x.why).join('; ')));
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
      const only = { smb: ['user', 'password', 'guest', 'share', 'options'], nfs: ['share', 'nfs_version', 'options'],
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

  async function disks(pane) {
    title(pane, 'Disks', 'The disks and their partitions. Format erases a disk; nothing that holds the system is offered.');
    const box = h('div.scroll');
    pane.appendChild(box);
    let timer;
    async function draw() {
      const r = await VG.api('GET', '/disks');
      if (!r.ok) { box.textContent = VG.why(r); return; }
      const d = r.data;
      box.textContent = '';
      if (!d.managed) box.appendChild(h('p.muted', 'vigild does not manage this system\'s disks: shown, not changed.'));
      if (!d.disks.length) { box.appendChild(h('p.muted', 'No disks.')); return; }
      box.appendChild(h('table.t', h('thead', h('tr', ['Device', 'Model / filesystem', 'Size', 'Free', 'Mounted on', 'State', ''].map((x) => h('th', x)))),
        h('tbody', d.disks.map((k) => h('tr', h('td', (k.partition ? ' ' : '') + k.name), h('td', k.partition ? k.fs || '' : k.model || ''),
          h('td', gb(k.size)), h('td', k.total ? gb(k.free) : ''), h('td', k.mount || ''), h('td', k.state || ''),
          h('td', k.system || !d.managed ? '' : [
            k.mount ? act(k, 'unmount', 'Unmount') : (k.fs ? act(k, 'mount', 'Mount') : null),
            act(k, 'format', 'Format', d.formats)]))))));
      depth(await VG.api('GET', '/record/depth'));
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
      box.appendChild(h('h4', 'Estimated depth'));
      box.appendChild(h('table.t.depth', h('thead', h('tr', ['Channel', 'Recorded', 'Mbit/s', 'MB/h', 'GB/day'].map((x) => h('th', x)))),
        h('tbody', p.cameras.map((c) => h('tr', h('td', 'CAM' + c.camera + (c.name ? ' ' + c.name : '')), h('td', rec(c)),
          mbit(c) ? [h('td', n1(mbit(c))), h('td', c.mb_per_hour.toFixed(0)), h('td', n1(c.gb_per_day))]
            : [h('td', 'no video'), h('td', '-'), h('td', '-')])),
        h('tr', h('th', 'Total'), h('th', ''), h('th', n1(p.gb_per_day * 8000 / 86400)), h('th', p.mb_per_hour.toFixed(0)), h('th', n1(p.gb_per_day))))));
      box.appendChild(h('table.t.depth', h('thead', h('tr', ['Group', 'Capacity', 'Takes a day', 'Depth'].map((x) => h('th', x)))),
        h('tbody', p.groups.map((g) => h('tr', h('td', (g.name || 'main') + (g.redundant ? ' (copy)' : '')),
          h('td', g.size_bytes ? gb(g.size_bytes) : 'no disk'), h('td', g.gb_per_day ? n1(g.gb_per_day) + ' GB' : '-'),
          h('td', days(g.days)))))));
      box.appendChild(h('p.muted', 'From what each recorded stream brings in now (over about 5 minutes), as if recorded all the time: '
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
        draw();
      } } }, label);
    }
    await draw();
    timer = setInterval(draw, 4000);
    return () => clearInterval(timer);
  }

  async function maintenance(pane) {
    title(pane, 'Disk maintenance', 'SMART, read from the drive, and the surface scan\'s state. A scan is started on the recorder\'s screen (or the Console).');
    const d = await VG.get('/disks');
    const whole = d.disks.filter((k) => !k.partition);
    const sel = h('select', whole.map((k) => h('option', { value: k.name }, k.name + ' ' + (k.model || ''))));
    const box = h('div');
    pane.appendChild(h('div.acts', sel, h('button', { type: 'button', on: { click: () => smart() } }, 'Read SMART')));
    pane.appendChild(box);
    const scan = h('div');
    pane.appendChild(h('h4', 'Surface scan'));
    pane.appendChild(scan);
    async function smart() {
      if (!sel.value) { box.textContent = 'No disk.'; return; }
      box.textContent = 'Reading…';
      const r = await VG.api('GET', '/disks/' + encodeURIComponent(sel.value) + '/smart');
      box.textContent = '';
      if (!r.ok) { box.appendChild(h('p.muted', VG.why(r))); return; }
      const s = r.data;
      if (!s.available) { box.appendChild(h('p.muted', 'No SMART: ' + (s.why || ''))); return; }
      box.appendChild(kv([['Verdict', h('span.lv-' + (s.verdict === 'good' ? 'good' : s.verdict === 'unknown' ? '' : s.verdict), s.verdict + (s.reason ? ': ' + s.reason : ''))],
        ['Model', s.model], ['Serial', s.serial], ['Firmware', s.firmware], ['Capacity', gb(s.capacity)],
        ['Rotation', s.rotation === 'ssd' ? 'SSD' : s.rotation ? s.rotation + ' rpm' : null], ['Temperature', s.temperature != null ? s.temperature + ' °C' : null],
        ['Power-on hours', s.power_on_hours], ['Health', s.health],
        ['Self-test', s.self_test && (s.self_test.running ? 'running, ' + s.self_test.remaining + '% left' : s.self_test.status)]]));
      if (s.self_test && s.self_test.supported) {
        box.appendChild(h('div.acts', ['short', 'extended', 'abort'].map((t) => h('button', { type: 'button', on: { click: async () => {
          const q = await VG.api('POST', '/disks/' + encodeURIComponent(sel.value) + '/selftest', { type: t });
          VG.toast(q.ok ? 'Self-test: ' + t : VG.why(q), q.ok ? 'ok' : 'bad');
        } } }, t === 'abort' ? 'Abort self-test' : (t === 'short' ? 'Short' : 'Extended') + ' self-test'))));
      }
      if ((s.attributes || []).length) {
        box.appendChild(h('div.scroll', h('table.t', h('thead', h('tr', ['ID', 'Attribute', 'Value', 'Worst', 'Threshold', 'Raw'].map((x) => h('th', x)))),
          h('tbody', s.attributes.map((a) => h('tr', { class: 'lv-' + a.level }, h('td', a.id), h('td', a.name), h('td', a.value), h('td', a.worst), h('td', a.threshold), h('td', a.raw_text || a.raw)))))));
      }
    }
    async function scanState() {
      const r = await VG.api('GET', '/storage/scan');
      scan.textContent = '';
      if (!r.ok) { scan.appendChild(h('p.muted', VG.why(r))); return; }
      const s = r.data;
      if (s.state === 'idle') { scan.appendChild(h('p.muted', 'No scan has run since vigild started.')); return; }
      const live = s.state === 'running' || s.state === 'paused';
      scan.appendChild(kv([['State', s.state + (s.message ? ': ' + s.message : '')], ['Disk', s.disk + ' ' + (s.model || '')],
        ['Mode', s.mode + (s.mode === 'write' ? (s.compare ? ', read back and compared' : ', no read-back') : '')],
        live && s.recording_paused ? ['Recording', 'paused onto this disk for the scan; it resumes when the scan ends'] : null,
        ['Progress', s.progress != null ? s.progress + ' %' : null], ['Speed', s.mbps != null ? s.mbps + ' MB/s' : null],
        ['Bad blocks', s.counts ? String(s.counts.error) : null]]));
    }
    scanState();
    const t = setInterval(scanState, 3000);
    return () => clearInterval(t);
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
  S('camera', 'channels', 'Channels', 'cameras', channelsPage, 10, 'cctv');
  // Where recording goes is automatic (a directory on each disk set to
  // Record), the root filesystem is for the host tests, the sub-streams'
  // share is the file's and the API's: none of them here.
  S('storage', 'basic', 'Basic', 'storage', sectionPage('record', {
    lead: 'Recording goes onto the disks, arrays and shares set to Record (on the Disk Manager), each in a directory of its own: there is no directory to set.',
    hide: ['path', 'allow_rootfs', 'sub_share', 'pre_s', 'post_s'],
    // The screen's three first (pre_s and post_s are the Schedule's, as
    // there), then what only the file and the API set on the screen.
    parts: [[null, ['on_full', 'block', 'block_min', 'block_mb', 'images_pct']],
      ['Advanced', ['segment', 'keep', 'chunk_mb', 'pool_mb', 'fragment_s', 'flush_s', 'index_save_s']]],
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
  S('storage', 'quota', 'Disk Quota', 'storage', arrayPage('quota', {
    empty: 'No quotas: every channel may use the whole disk.',
    fresh: (o, items) => {
      // A name of its own: quotaN, the first N not taken.
      let k = items.length + 1;
      while (items.some((x) => x.name === 'quota' + k)) ++k;
      o.name = 'quota' + k;
    },
  }), 70, 'pie');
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
  S('network', 'qos', 'QoS', 'network', sectionPage('qos'), 80, 'traffic');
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
