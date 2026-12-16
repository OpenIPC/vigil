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
    { id: 'alarm', title: 'Events', icon: 'alarm' },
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
      el, ws, rowOf, doc,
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
  // Save: one at a time. A Save clicked while the one before is still
  // being sent runs after it, so it compares against what that one saved
  // (two quick Saves on Record Mode, Auto then Stop, sent only the first:
  // the second still saw the old value as Stop, nothing changed).
  // A Save that never ends (a request the recorder never answers) holds
  // the next one SAVE_WAIT_MS at most; the button says one is being sent.
  const SAVE_WAIT_MS = 30000;
  function saveBar(onSave, onCancel, extra) {
    let busy = Promise.resolve(), pending = 0;
    const btn = h('button.primary', { type: 'button' }, icon('floppy'), 'Save');
    const mark = (d) => { pending += d; btn.classList.toggle('busy', pending > 0); btn.setAttribute('aria-busy', String(pending > 0)); };
    btn.onclick = () => {
      mark(1);
      const before = Promise.race([busy, new Promise((res) => setTimeout(res, SAVE_WAIT_MS))]);
      const mine = before.then(() => onSave()).catch((e) => { VG.toast('Not saved: ' + e.message, 'bad'); }).finally(() => mark(-1));
      busy = mine;
      return mine;
    };
    return h('div.acts.sticky', extra || null,
      onCancel ? h('button', { type: 'button', on: { click: onCancel } }, icon('x'), 'Cancel') : null, btn);
  }
  VG.saveBar = saveBar;
  // For the pages in their own files (alarm.js).
  // VG.set, the helpers the pages in their own files use, is set below
  // the helpers (before the list).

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
        for (const f of parts) { f.clear(); if (f.saved) f.saved(); }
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
  // A sub-page: its screen, id, title, permission, page, order, icon.
  const S = (group, id, t, perm, render, order, ic) => VG.subpage({ group, id, title: t, perm, render, order, icon: ic });
  // For the pages in their own files (alarm.js, storage.js, network.js, ...).
  VG.set = { DAYS, DAY_NAMES, EVS, KINDS, OFF, S, chanPick, chanTicks, channelList, chansSet, chansText, choice, fmtTime, gb, kv, objForm, row, saveBar, sectionPage, sections, serviceAction, showErrors, title };

  // ---- the list ---------------------------------------------------------------------------
  // Each screen's sub-pages in the screen's order, with its names and
  // icons (ui_set_*.c, ui_system.c): the same pages as the screen, no
  // others (docs/web.md "Settings").
  // The screen's sections (ui_set_display.c): Output (and its volume),
  // Menus (UI size; UI colours where the board has the choice), Picture,
  // Margins (overscan) with No margins, TV out (CVBS).
  S('display', 'output', 'Output', 'system', sectionPage('display', {
    title: 'Output', lead: 'The recorder\'s HDMI/VGA output: these change the monitor, not this page.',
    parts: [['Output', ['output', 'hdmi_volume', 'hdmi_mute']], ['Menus', ['ui_scale', 'ui_format']], ['Picture', ['picture']],
      ['Margins (overscan)', ['margin_top', 'margin_bottom', 'margin_left', 'margin_right']],
      ['TV out (CVBS)', ['tv_standard', 'tv_margin']]],
    tweak: (f) => {
      // The resolution: the screen's list, Auto and the board's modes
      // (platform.display_modes), and the one saved whatever it is.
      // The status can come after the form (a reload on this page): the
      // list is cut when it does, once.
      const out = f.ws.output;
      const cut = (st) => {
        const pm = (st && st.platform) || {};
        if (!out || !Array.isArray(pm.display_modes)) return false;
        const keep = new Set(['auto', out.get()].concat(pm.display_modes));
        for (const o of Array.from(out.el.options)) if (!keep.has(o.value)) o.remove();
        return true;
      };
      if (out && !cut(VG.status) && VG.can('live')) { const off = VG.on('status', (st) => { if (cut(st)) off(); }); }
      // UI colours: only where the board has the choice (platform.ui_depth,
      // the bits in force), named as the screen names them, with the
      // screen's note while the saved one waits for a reboot. A user who
      // may not read the status (no `live`) gets the row as the file has
      // it, as with the resolutions: elsewhere it is ignored.
      const uf = f.ws.ui_format, ufRow = f.rowOf.ui_format;
      if (uf && ufRow) {
        for (const o of Array.from(uf.el.options)) o.textContent = o.value === 'argb1555' ? 'ARGB1555 (16 bits)' : 'ARGB8888 (32 bits)';
        const note = h('div.help.warn.hidden', 'In force after a reboot.');
        ufRow.querySelector('.ctl').appendChild(note);
        let inForce = 0;
        const shown = () => note.classList.toggle('hidden', !inForce || (f.doc.ui_format === 'argb1555' ? 16 : 32) === inForce);
        const depth = (st) => {
          const pm = st && st.platform;
          if (!pm) return false;
          inForce = pm.ui_depth || 0;
          ufRow.classList.toggle('hidden', !inForce);
          shown();
          return true;
        };
        f.saved = shown;                    // the note follows what is saved, not the unsaved choice
        if (!depth(VG.status) && VG.can('live')) {
          ufRow.classList.add('hidden');
          const off = VG.on('status', (st) => { if (depth(st)) off(); });
        }
      }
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
      // pane.dataset.rendered: done or failed, for a look and the tests
      Promise.resolve(cur.render(pane, args.slice(2))).then((r) => { pane.dataset.rendered = 'ok'; if (gone && typeof r === 'function') r(); else stop = r; })
        .catch((e) => { pane.dataset.rendered = 'err'; pane.appendChild(h('p.err', 'Cannot show this page: ' + e.message)); });
      return () => { gone = true; if (typeof stop === 'function') stop(); };
    },
  });
})();
