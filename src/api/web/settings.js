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
    { id: 'camera', title: T('Channels'), icon: 'cctv' },
    { id: 'network', title: T('Network'), icon: 'network' },
    { id: 'storage', title: T('Storage'), icon: 'storage' },
    { id: 'system', title: T('System'), icon: 'settings' },
    { id: 'account', title: T('Account'), icon: 'user' },
    { id: 'operation', title: T('Operation'), icon: 'operation' },
    { id: 'display', title: T('Display'), icon: 'display' },
    { id: 'alarm', title: T('Events'), icon: 'alarm' },
    { id: 'backup', title: T('Backup'), icon: 'backup' },
    { id: 'ai', title: T('AI'), icon: 'ai' },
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
  // `there`: async, whether it is to be listed; asked as its group opens,
  // which it joins then.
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
      for (const s of d.sections) {
        s.label = T(s.label || '');
        s.help = T(s.help || '');
        for (const f of s.fields || []) { f.label = T(f.label || ''); f.help = T(f.help || ''); }
        schema[s.key] = s;
      }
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
    return /^[a-z][a-z-]*$/.test(x) ? T(x[0].toUpperCase() + x.slice(1)) : x;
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
      w.el = h('span.spin', h('button.step', { type: 'button', tabindex: '-1', title: T('Decrease'), on: { click: by(-1) } }, icon('minus')), el,
        h('button.step', { type: 'button', tabindex: '-1', title: T('Increase'), on: { click: by(1) } }, icon('plus')),
        f.min != null && f.max != null ? h('span.range', f.min + ' … ' + f.max) : null);
      return w;
    }
    if (f.path === 'reboot.time') {       // HH:MM in the file, here as the times are chosen
      el = VG.fmt.timeField(VG.fmt.readTime(v || ''));
      return { el, get: () => (el.seconds == null ? el.value : new Date(el.seconds * 1000).toISOString().slice(11, 16)), set: (x) => { el.seconds = VG.fmt.readTime(x || ''); } };
    }
    el = h('input', { type: f.secret === 'password' ? 'password' : 'text', maxlength: f.max_length || null,
                      autocomplete: f.secret ? 'new-password' : 'off', spellcheck: 'false' });
    el.value = v == null ? '' : v;
    if (f.secret === 'password') el.placeholder = v ? T('set (kept unless changed)') : '';
    return { el, get: () => el.value, set: (x) => { el.value = x; } };
  }

  // A password's field with an eye in it that shows what is typed; not over
  // *** (one kept on the recorder, which does not tell it).
  function secret(el, onshow) {
    const eye = h('button.eye', { type: 'button' });
    const draw = () => {
      const on = el.type === 'text';
      eye.textContent = '';
      eye.appendChild(icon(on ? 'eye-off' : 'eye'));
      eye.title = on ? T('Hide') : T('Show');
      eye.classList.toggle('hidden', el.value === '***');
    };
    eye.onclick = () => { el.type = el.type === 'text' ? 'password' : 'text'; draw(); if (onshow) onshow(el.type === 'text'); };
    el.addEventListener('input', draw);
    draw();
    return h('span.pw', el, eye);
  }

  function row(label, ctl, help, path) {
    if (ctl && ctl.type === 'password') ctl = secret(ctl);
    const err = h('div.err.hidden');
    const r = h('div.row', { dataset: { path: path || '' } }, h('label', label),
      h('div.ctl', ctl, help ? h('div.help', help) : null, err));
    r.err = (m) => { r.classList.toggle('bad', !!m); err.textContent = m || ''; err.classList.toggle('hidden', !m); };
    return r;
  }

  // A form over an object section (or some of its fields, or all but `hide`).
  // `over`: a field's row as a screen draws it, {key: {label, help (null:
  // none), names: {value: text}, widget(f, doc) -> {el, get, set}}}.
  function objForm(sec, doc, only, hide, over) {
    const ws = {}, rows = [], rowOf = {};
    const el = h('div.panel');
    for (const f of sec.fields) {
      if (only && only.indexOf(f.key) < 0) continue;
      if (hide && hide.indexOf(f.key) >= 0) continue;
      if (f.internal) continue;          // vigild's own (cameras[].rec_id): collect() carries it from doc
      const o = (over && over[f.key]) || {};
      const w = ws[f.key] = o.widget ? o.widget(f, doc) : widget(f, doc[f.key], true);
      if (o.names) for (const x of w.el.querySelectorAll('option')) if (o.names[x.value]) x.textContent = o.names[x.value];
      const help = 'help' in o ? o.help : (f.help || '') + (f.live === false ? T(' Takes effect when vigild starts again.') : '');
      const r = rowOf[f.key] = row(o.label || f.label || f.key, w.el, help, f.path);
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
    const btn = h('button.primary', { type: 'button' }, icon('floppy'), T('Save'));
    const mark = (d) => { pending += d; btn.classList.toggle('busy', pending > 0); btn.setAttribute('aria-busy', String(pending > 0)); };
    btn.onclick = () => {
      mark(1);
      const before = Promise.race([busy, new Promise((res) => setTimeout(res, SAVE_WAIT_MS))]);
      const mine = before.then(() => onSave()).catch((e) => { VG.toast(T('Not saved: {0}', e.message), 'bad'); }).finally(() => mark(-1));
      busy = mine;
      return mine;
    };
    return h('div.acts.sticky', extra || null,
      onCancel ? h('button', { type: 'button', on: { click: onCancel } }, icon('x'), T('Cancel')) : null, btn);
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
      title(pane, opt.title || s.label, 'lead' in opt ? opt.lead : s.help);
      const parts = (opt.parts || [[null, null]]).map(([head, only]) => {
        const f = objForm(s, doc, only, opt.hide, opt.over);
        if (opt.tweak) opt.tweak(f);
        if (head) pane.appendChild(h('h4', head));
        pane.appendChild(f.el);
        if (f.after) pane.appendChild(f.after);          // a note under the part, as the screen's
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
        const before = Object.assign({}, doc), chosen = Object.assign({}, body);
        // a setting that has its own way in (the resolution: tried, then kept) goes as it is saved
        for (const k of opt.held || []) body[k] = doc[k];
        const r = await VG.api('PUT', '/config/' + key, body);
        if (!r.ok) { showErrors(pane, r); return; }
        Object.assign(doc, r.data);
        for (const f of parts) { f.clear(); if (f.saved) f.saved(); }
        if (!opt.afterSave || !await opt.afterSave(before, doc, pane, chosen)) VG.toast(T('Saved'), 'ok');
      }, () => VG.route(), opt.action);
      if (opt.inline) bar.classList.remove('sticky');
      pane.appendChild(bar);
    };
  }



  function kv(pairs) {
    return h('div.panel', pairs.filter((p) => p).map(([k, v]) => h('div.row.ro', h('label', k), h('div.ctl', v == null || v === '' ? '—' : v))));
  }
  const fmtTime = (t) => (t ? VG.fmt.dt(t, false) : T('never'));
  const gb = (b) => (b ? T('{0} GB', (b / 1e9).toFixed(b < 1e10 ? 1 : 0)) : '—');

  // ---- Recording -------------------------------------------------------------------
  const DAYS = ['mon', 'tue', 'wed', 'thu', 'fri', 'sat', 'sun'];
  const DAY_NAMES = [T('Mon'), T('Tue'), T('Wed'), T('Thu'), T('Fri'), T('Sat'), T('Sun')];
  // A day's rows, a kind of event each: its letter, the schedule's event, its name.
  const EVS = [['C', 'continuous', T('Continuous')], ['M', 'motion', T('Motion')], ['A', 'alarm', T('Alarm')], ['I', 'ai', T('AI')], ['P', 'pos', 'POS']];
  const KINDS = [['record', T('Record')], ['snapshot', T('Snapshot')]];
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
        const b = h('button', { type: 'button', title: i < ch.n && !ch.has(i) ? T('No camera yet') : '', on: { click: () => { cur = i; draw(); pick(i); } } },
          i < ch.n ? String(i + 1) : T('All'));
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
        const b = h('button', { type: 'button', title: i < ch.n && !ch.has(i) ? T('No camera yet') : '', on: { click: () => {
          if (i === ch.n) { if (every) on.clear(); else for (let k = 0; k < ch.n; ++k) on.add(k); }
          else if (on.has(i)) on.delete(i); else on.add(i);
          draw();
          if (changed) changed();
        } } }, i < ch.n ? String(i + 1) : T('All'));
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
      if (pane && pane.vgDirty && pane.vgDirty()) { VG.toast(T('Save the settings first: {0} uses the saved ones', label), 'bad'); return; }
      const r = await VG.api('POST', path);
      if (!r.ok && r.status !== 202) { VG.toast(VG.why(r), 'bad'); return; }
      VG.toast(T('{0}: started (it uses the saved settings)', label), 'ok');
      if (r.data && r.data.job) { const j = await VG.job(r.data.job); VG.toast(label + ': ' + (j.message || j.state), j.state === 'done' ? 'ok' : 'bad'); }
    } } }, label);
  }
  // A sub-page: its screen, id, title, permission, page, order, icon.
  const S = (group, id, t, perm, render, order, ic) => VG.subpage({ group, id, title: t, perm, render, order, icon: ic });
  // For the pages in their own files (alarm.js, storage.js, network.js, ...).
  VG.set = { DAYS, DAY_NAMES, EVS, KINDS, OFF, S, chanPick, chanTicks, channelList, chansSet, chansText, choice, fmtTime, gb, kv, objForm, row, saveBar, secret, sectionPage, sections, serviceAction, showErrors, title };

  // ---- the list ---------------------------------------------------------------------------
  // Each screen's sub-pages in the screen's order, with its names and
  // icons (ui_set_*.c, ui_system.c): the same pages as the screen, no
  // others (docs/web.md "Settings").
  // ---- Display (ui_set_display.c) --------------------------------------------------
  // Its rows, helps and option names as the screen's, not the schema's.
  // A mode as the screen writes it: "1920 x 1080, 60 Hz".
  const modeText = (v) => { const m = /^(\d+)x(\d+)@(\d+)$/.exec(v || ''); return m ? m[1] + ' x ' + m[2] + ', ' + m[3] + ' Hz' : v === 'auto' ? T('Auto') : v; };
  const KEEP_SECS = 15;
  // The UI's size, one of the screen's (ui_scales); a size saved between
  // them shows as the nearest and is kept while the choice is not changed.
  const UI_SCALES = [100, 90, 80, 70];
  const scaleNear = (x) => UI_SCALES.reduce((b, s) => (Math.abs(s - x) < Math.abs(b - x) ? s : b), UI_SCALES[0]);
  function scaleWidget(f, doc) {
    const el = h('select', UI_SCALES.map((s) => h('option', { value: String(s) }, s + ' %')));
    const shown = () => scaleNear(doc[f.key] == null ? f.default : doc[f.key]);
    el.value = String(shown());
    return { el, get: () => (Number(el.value) === shown() && doc[f.key] != null ? doc[f.key] : Number(el.value)), set: (x) => { el.value = String(scaleNear(x)); } };
  }

  // "Keep this resolution?", as the screen's (keep_ask): the new mode is
  // tried, not saved (POST /system/display/try); Keep saves it, Undo, Esc,
  // a click outside it or KEEP_SECS without an answer put the old one
  // back. vigild goes back by itself when its time is up, so a page closed
  // or a network lost cannot leave it saved. Resolves true when kept.
  function keepAsk(now) {
    return new Promise((done) => {
      const left = h('p.lead');
      const undo = h('button', { type: 'button' }, icon('refresh'), T('Undo'));
      const keep = h('button.primary', { type: 'button' }, icon('check'), T('Keep'));
      const box = h('div.ask.win', { role: 'dialog', 'aria-modal': 'true' },
        h('h3', T('Keep this resolution ({0})?', modeText(now))), left, h('div.acts', undo, keep));
      const veil = h('div.veil', box);
      const t0 = Date.now();
      let timer = null;
      // the page closed: go back now rather than at vigild's time
      const gone = () => { try { fetch('/api/v1/system/display/undo', { method: 'POST', keepalive: true, credentials: 'same-origin',
        headers: { 'X-Vigil-Request': '1' } }); } catch (e) { /* gone */ } };
      const end = async (k) => {
        if (!timer) return;
        clearInterval(timer);
        timer = null;
        veil.remove();
        document.removeEventListener('keydown', key);
        window.removeEventListener('pagehide', gone);
        const r = await VG.api('POST', '/system/display/' + (k ? 'keep' : 'undo'));
        if (k && r.ok) VG.toast(T('Resolution {0} kept', modeText(now)), 'ok');
        else if (k) VG.toast(T('Not kept: {0}', VG.why(r)), 'bad');
        else if (r.ok || r.status === 409) VG.toast(T('Back to {0}', r.ok && r.data.in_use ? modeText(r.data.in_use) : T('the old resolution')));
        else VG.toast(T('Could not go back: {0}', VG.why(r)), 'bad');
        done(k && r.ok);
      };
      const tick = () => {
        const s = KEEP_SECS - Math.floor((Date.now() - t0) / 1000);
        if (s <= 0) end(false);
        else left.textContent = T('Going back to the old resolution in {0} s.', s);
      };
      const key = (e) => { if (e.key === 'Escape') end(false); };
      undo.onclick = () => end(false);
      keep.onclick = () => end(true);
      veil.addEventListener('click', (e) => { if (e.target === veil) end(false); });
      document.addEventListener('keydown', key);
      window.addEventListener('pagehide', gone);
      document.body.appendChild(veil);
      // Enter at once keeps nothing: the user has to see the picture to keep it.
      undo.focus();
      timer = setInterval(tick, 250);
      tick();
    });
  }

  const MARGIN_KEYS = ['margin_top', 'margin_bottom', 'margin_left', 'margin_right'];
  // the screen's three (out_open): no Auto, Auto the monitor's, Auto the board's default
  const RES_TAIL = T('After Save the new one has to be kept within 15 s, or the old one comes back by itself.');
  const resHelp = (autos, mon) => T('HDMI and VGA. {0}{1}', !autos ? '' : mon ? T('Auto: the monitor\'s own. ')
    : T('Auto: the monitor did not say its own, so the board\'s default. '), RES_TAIL);
  const FMT_HELP = T('ARGB8888: smooth edges and see-through shades over the video. ARGB1555: half the display\'s memory reads for the UI (about 200 MB/s less at 1080p60) and 4 MB less video memory, for a picture that tears or drops out under load; the UI is opaque or a hole over the video, text edges are harder and colours dithered. In force after a reboot.');
  // The screen's sections (out_open, size_open, adj_open): Output (In use
  // where the API says it, Resolution, Volume), the note, Menus (UI size;
  // UI colours where the board has the choice), Picture, Margins (overscan)
  // with No margins, TV out (CVBS). display.hdmi_mute is not shown: as on
  // the screen, the volume shows 0 while it is set, and a changed volume
  // clears it.
  // What the board has beside the resolution (platform.display_features,
  // the screen's caps) and the output now (GET /system/display: the mode
  // in use, what Auto stands for) decide the rows, as on the screen; a
  // user who may not read them gets every row.
  S('display', 'output', T('Output'), 'system', async function (pane) {
    let st = VG.status;
    if (!st || !st.platform) { const r = await VG.api('GET', '/status'); st = r.ok ? r.data : {}; }
    const feat = (st.platform && st.platform.display_features) || { picture: true, margins: true, tv_out: true, volume: true };
    const modes = st.platform && Array.isArray(st.platform.display_modes) ? st.platform.display_modes : null;
    const di = await VG.api('GET', '/system/display');
    const info = di.ok ? di.data : null;
    const autos = !modes || modes.length > 1;
    const parts = [[T('Output'), ['output'].concat(feat.volume ? ['hdmi_volume'] : [])], [T('Menus'), ['ui_scale', 'ui_format']]];
    if (feat.picture) parts.push([T('Picture'), ['picture']]);
    if (feat.margins) parts.push([T('Margins (overscan)'), MARGIN_KEYS]);
    if (feat.tv_out) parts.push([T('TV out (CVBS)'), ['tv_standard', 'tv_margin']]);
    return outputPage(parts, info, autos, modes)(pane);
  }, 10, 'display');

  function outputPage(parts, info, autos, modes) {
    return sectionPage('display', {
    title: T('Output'), lead: null, parts, held: ['output'],
    over: {
      output: { label: T('Resolution'), help: resHelp(autos, !info || info.monitor) },
      hdmi_volume: { label: T('Volume'), help: null },
      ui_scale: { label: T('UI size'), widget: scaleWidget,
        help: T('The menus, panels, buttons and text on this screen; smaller leaves more of it to the video. In force at once. The web interface keeps its own size.') },
      ui_format: { label: T('UI colours'), help: FMT_HELP, names: { argb8888: T('ARGB8888 (32 bits)'), argb1555: T('ARGB1555 (16 bits)') } },
      picture: { label: T('Picture mode'), help: T('HDMI and VGA, at once. Standard: as the display starts. Bright: brighter, more contrast. Soft: less contrast, colour and sharpening. Vivid: stronger colour and contrast.') },
      margin_top: { label: T('Top'), help: null }, margin_bottom: { label: T('Bottom'), help: null },
      margin_left: { label: T('Left'), help: null }, margin_right: { label: T('Right'), help: null },
      tv_standard: { label: T('Standard'), help: T('The composite output: the same picture as HDMI and VGA, menus and all, scaled to the TV. PAL: 720x576, 50 Hz; NTSC: 720x480, 60 Hz.') },
      tv_margin: { label: T('Margin'), help: T('For a TV that cuts off the edges: the picture shrinks by this much from every edge, black around it. HDMI and VGA keep theirs. Saved as you let go.') },
    },
    tweak: (f) => {
      // The resolution: the screen's list, Auto and the board's modes
      // (platform.display_modes), and the one saved whatever it is; one
      // mode or none: no list, the screen's note instead. The status can
      // come after the form (a reload on this page): the list is cut when
      // it does, once.
      const out = f.ws.output;
      if (out) {
        // In use, above Resolution, as the screen's; Auto with what it stands for
        f.rowOf.output.before(row(T('In use'), h('span.inuse', info && info.in_use ? modeText(info.in_use) : '-')));
        for (const o of Array.from(out.el.options))
          o.textContent = o.value === 'auto' && info && info.auto ? T('Auto ({0})', modeText(info.auto)) : modeText(o.value);
        if (!autos) for (const o of Array.from(out.el.options)) if (o.value === 'auto' && out.get() !== 'auto') o.remove();
        const note = f.after = h('p.lead.note', T('The menus keep their layout and are scaled to the output, stretched on a 4:3 or 5:4 monitor; the video is shown at the output\'s own resolution.'));
        const cut = (st) => {
          const pm = (st && st.platform) || {};
          if (!Array.isArray(pm.display_modes)) return false;
          const keep = new Set(['auto', out.get()].concat(pm.display_modes));
          const cur = out.get();
          for (const o of Array.from(out.el.options)) if (!keep.has(o.value)) o.remove();
          // in the board's order (out_modes), as the screen lists them
          const at = (v) => (v === 'auto' ? -1 : pm.display_modes.indexOf(v) < 0 ? 1e6 : pm.display_modes.indexOf(v));
          for (const o of Array.from(out.el.options).sort((a, b) => at(a.value) - at(b.value))) out.el.appendChild(o);
          out.set(cur);
          const one = pm.display_modes.length <= 1;
          f.rowOf.output.classList.toggle('hidden', one);
          if (one) note.textContent = pm.display_modes.length ? T('This board\'s output has one resolution.') : T('This board has no display output.');
          return true;
        };
        if (modes) cut({ platform: { display_modes: modes } });
        else if (!cut(VG.status) && VG.can('live')) { const off = VG.on('status', (st) => { if (cut(st)) off(); }); }
      }
      // The volume: 0 while display.hdmi_mute is set (what is heard); a
      // volume changed is saved with the mute cleared, as the screen's.
      const vol = f.ws.hdmi_volume;
      if (vol) {
        const heard = () => (f.doc.hdmi_mute ? 0 : f.doc.hdmi_volume);
        vol.set(heard());
        const own = f.own;
        f.own = function () {
          const o = own.call(this);
          if (o.hdmi_volume === heard()) o.hdmi_volume = f.doc.hdmi_volume;
          else o.hdmi_mute = false;
          return o;
        };
        f.saved = () => vol.set(heard());
      }
      // UI colours: only where the board has the choice (platform.ui_depth,
      // the bits in force), with the screen's note while the saved one
      // waits for a reboot. A user who may not read the status (no `live`)
      // gets the row as the file has it, as with the resolutions:
      // elsewhere it is ignored.
      const ufRow = f.rowOf.ui_format;
      if (ufRow) {
        const note = h('div.help.warn.hidden', T('In force after a reboot.'));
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
      f.el.appendChild(row('', h('button', { type: 'button', on: { click: () => {
        for (const k of MARGIN_KEYS) f.ws[k].set(0);
      } } }, icon('refresh'), T('No margins')), T('For a TV that cuts off the edges of the picture: move each edge in until it shows whole. The video, the menus and the pointer all shrink into what is left, black around it; % of the output, so it holds at every resolution. Saved as you let go.')));
    },
    // A new resolution: tried (POST /system/display/try), then "Keep this
    // resolution?" (keepAsk); only a kept one is saved. One with nothing
    // to look at (the mode in use, or one the board takes when it starts
    // again) vigild saves at once, as the screen does.
    afterSave: async (before, doc, pane, chosen) => {
      if (chosen.output === doc.output) return false;
      const sel = pane.querySelector('.row[data-path="display.output"] select');
      const inUse = pane.querySelector('.inuse');
      const shown = (d) => { if (inUse && d && d.in_use) inUse.textContent = modeText(d.in_use); };
      const r = await VG.api('POST', '/system/display/try', { output: chosen.output });
      if (!r.ok) {
        VG.toast(T('The output did not take {0}: {1}', modeText(chosen.output), VG.why(r)), 'bad');
        if (sel && sel.isConnected) sel.value = doc.output;
        return true;
      }
      shown(r.data);
      if (r.data.state === 'saved') {
        doc.output = chosen.output;
        VG.toast(T('Resolution {0}', modeText(chosen.output)), 'ok');
        return true;
      }
      const kept = await keepAsk(chosen.output);
      if (kept) doc.output = chosen.output;
      if (sel && sel.isConnected) sel.value = doc.output;
      const d = await VG.api('GET', '/system/display');
      if (d.ok) shown(d.data);
      return true;
    },
  });
  }


  // OSD (k_osd): a section each, its rows from display and ui (the clock's
  // format, which System > General also sets); one Save, one write per
  // section changed (display, then ui).
  const OSD_POS = { off: T('Off'), 'top-left': T('Top left'), 'top-center': T('Top centre'), 'top-right': T('Top right'),
    'bottom-left': T('Bottom left'), 'bottom-center': T('Bottom centre'), 'bottom-right': T('Bottom right') };
  const OSD_SIZES = { small: T('Small'), medium: T('Medium'), large: T('Large'), xlarge: T('Extra large') };
  const OSD_BGS = { outline: T('Outline'), none: T('None'), box: T('Box') };
  const BG_HELP = T('Outline: a thin dark edge around the text, readable on any picture. None: the text alone. Box: on a dark box.');
  const SIZE_HELP = T('In the UI\'s font, Montserrat (the only one built in).');
  const CORNERS = ['off', 'top-left', 'top-right', 'bottom-left', 'bottom-right'];
  const SIZES = ['small', 'medium', 'large', 'xlarge'], BGS = ['outline', 'none', 'box'];
  // [section, key, label, help, values (shown in this order), names]; no values: a switch
  const OSD = [
    [T('Clock'), [
      ['display', 'clock_position', T('Position'), T('Off hides it. The navigation bar has its own.'), Object.keys(OSD_POS), OSD_POS],
      ['display', 'clock_size', T('Size'), SIZE_HELP, SIZES, OSD_SIZES],
      ['display', 'clock_background', T('Background'), BG_HELP, BGS, OSD_BGS],
      ['ui', 'date_format', T('Date'), T('Also in System, General: the UI\'s dates everywhere.'), ['YYYY-MM-DD', 'DD.MM.YYYY', 'MM/DD/YYYY'], {}],
      ['ui', 'time_format', T('Time'), null, ['24h', '12h'], { '24h': T('24-hour'), '12h': T('12-hour (AM/PM)') }]]],
    [T('Camera names'), [
      ['display', 'name_position', T('Position'), T('Auto: not where the camera draws its own name.'), ['auto'].concat(CORNERS), Object.assign({ auto: T('Auto') }, OSD_POS)],
      ['display', 'name_size', T('Size'), T('{0} A size smaller in small tiles.', SIZE_HELP), SIZES, OSD_SIZES],
      ['display', 'name_background', T('Background'), BG_HELP, BGS, OSD_BGS]]],
    [T('Status icons'), [
      ['display', 'rec_icon', 'REC', T('While the channel records.')],
      ['display', 'alarm_icons', T('Alarms'), T('The events the camera reports (motion, people, vehicles, line crossing, video loss, tamper, alarm input, ...), while they last.')],
      ['display', 'icons_position', T('Position'), T('The corner of each tile with REC and the camera\'s events; in the names\' corner they go just above the name (below it at the top).'), CORNERS.slice(1), OSD_POS],
      ['display', 'icons_background', T('Background'), BG_HELP, BGS, OSD_BGS]]],
    [T('Video'), [
      ['display', 'video_aspect', T('Video aspect'), T('Stretch (the default, as recorders show it): the whole picture fills its tile, whatever its shape. Fit: each camera\'s picture keeps its shape in its tile and full screen, with black bars where the shapes differ; a sub-stream is shown at its main stream\'s shape. Fill: the picture keeps its shape and covers the whole tile, the part that overflows cut off (top and bottom of a 4:3 camera in a 16:9 tile).'),
        ['fit', 'stretch', 'fill'], { fit: T('Fit (keep its shape)'), stretch: T('Stretch to the tile'), fill: T('Fill (crop to the tile)') }]]],
    [T('Tiles'), [
      ['display', 'tile_dividers', T('Lines between tiles'), T('A thin line around each tile. Off: the pictures touch.')],
      ['display', 'alert_frame', T('Alarm frame'), T('A red frame, blinking, inside the edge of a tile while its camera reports an event; none otherwise.')]]],
  ];
  S('display', 'osd', 'OSD', 'system', async function (pane) {
    const secs = await sections();
    const docs = { display: await VG.get('/config/display'), ui: await VG.get('/config/ui') };
    const ws = { display: {}, ui: {} };
    for (const [head, rows] of OSD) {
      pane.appendChild(h('h4', head));
      const panel = h('div.panel');
      for (const [sec, key, label, help, values, names] of rows) {
        const f = secs[sec].fields.find((x) => x.key === key);
        if (!f) continue;
        let w;
        if (values) {
          const vals = values.filter((x) => f.values.indexOf(x) >= 0);
          const el = h('select', vals.map((x) => h('option', { value: x }, names[x] || x)));
          el.value = docs[sec][key] == null ? f.default : docs[sec][key];
          w = { el, get: () => el.value, set: (x) => { el.value = x; } };
        } else {
          w = widget(f, docs[sec][key]);
        }
        ws[sec][key] = w;
        panel.appendChild(row(label, w.el, help, f.path));
      }
      pane.appendChild(panel);
    }
    const own = (sec) => { const o = {}; for (const k in ws[sec]) o[k] = ws[sec][k].get(); return o; };
    const changed = (sec) => Object.keys(ws[sec]).some((k) => ws[sec][k].get() !== docs[sec][k]);
    pane.vgDirty = () => changed('display') || changed('ui');
    pane.appendChild(saveBar(async () => {
      let failed = false;
      for (const sec of ['display', 'ui']) {
        if (!changed(sec)) continue;
        const r = await VG.api('PUT', '/config/' + sec, Object.assign({}, docs[sec], own(sec)));
        if (!r.ok) { showErrors(pane, r); failed = true; continue; }
        Object.assign(docs[sec], r.data);
      }
      if (failed) return;
      for (const r of pane.querySelectorAll('.row')) if (r.err) r.err('');
      VG.fmt.set({ date: docs.ui.date_format, time: docs.ui.time_format });
      VG.toast(T('Saved'), 'ok');
    }, () => VG.route()));
  }, 20, 'clock');

  // AI Events (ui_set_display.c): the bar beside the live view, here and on
  // the screen; Show is the screen's (this page's own is in Live's menu).
  S('display', 'ai', T('AI Events'), 'system', async function (pane) {
    const REP = [[0, T('Off')], [10, T('10 s')], [30, T('30 s')], [60, T('1 min')], [300, T('5 min')], [900, T('15 min')]];
    title(pane, T('AI Events'));
    // what this login may not read (its cameras, the live view) is not offered
    const ch = VG.can('cameras') ? await channelList() : null, live = VG.can('live') ? await VG.get('/config/live') : null;
    const feed = await VG.get('/config/ai_feed');
    const names = VG.feedTypes.map((x) => x[0]);
    const on = h('input', { type: 'checkbox', checked: !!(live && live.ai_events) });
    const cams = ch && chansSet(feed.cameras, ch.n);
    const kinds = new Set(feed.kinds === 'all' ? names : names.filter((x) => feed.kinds.split(',').includes(x)));
    const kbox = h('span.chpick');
    const draw = () => kbox.replaceChildren(...VG.feedTypes.map(([k, t]) => h('button' + (kinds.has(k) ? '.on' : ''), { type: 'button', on: { click: () => { if (!kinds.delete(k)) kinds.add(k); draw(); } } }, t)),
      h('button' + (kinds.size === names.length ? '.on' : ''), { type: 'button', on: { click: () => { const all = kinds.size === names.length; names.forEach((k) => (all ? kinds.delete(k) : kinds.add(k))); draw(); } } }, T('All')));
    draw();
    if (!REP.some((x) => x[0] === feed.repeat_s)) REP.push([feed.repeat_s, T('30 s').replace('30', feed.repeat_s)]);     // one set elsewhere
    const rep = h('select', REP.map(([v, t]) => h('option', { value: v }, t)));
    rep.value = feed.repeat_s;
    pane.appendChild(h('div.panel', live ? row(T('Show'), on, T('In a bar beside the live view, on the recorder\'s screen.'), 'live.ai_events') : null,
      ch ? row(T('Cameras'), chanTicks(ch, cams), null, 'ai_feed.cameras') : null, row(T('Events'), kbox, null, 'ai_feed.kinds'),
      row(T('Group repeats'), rep, T('The same from the same camera again within this time is one entry with a count.'), 'ai_feed.repeat_s')));
    const mine = () => ({ live: live ? { ai_events: on.checked } : {}, ai_feed: Object.assign(ch ? { cameras: chansText(cams, ch.n) } : {},
      { kinds: kinds.size === names.length ? 'all' : names.filter((k) => kinds.has(k)).join(), repeat_s: +rep.value }) });
    const at0 = mine();
    // only what was changed here is written: the rest may have been changed elsewhere meanwhile
    const changed = (sec) => { const m = mine()[sec], o = {}; for (const k in m) if (m[k] !== at0[sec][k]) o[k] = m[k]; return Object.keys(o).length ? o : null; };
    pane.vgDirty = () => !!(changed('live') || changed('ai_feed'));
    pane.appendChild(saveBar(async () => {
      for (const sec of ['ai_feed', 'live']) {
        const put = changed(sec);
        if (!put) continue;
        const r = await VG.api('PUT', '/config/' + sec, Object.assign({}, await VG.get('/config/' + sec), put));
        if (!r.ok) { showErrors(pane, r); return; }
        Object.assign(at0[sec], put);
      }
      VG.toast(T('Saved'), 'ok');
    }, () => VG.route()));
  }, 25, 'ai');

  // ---- the page -------------------------------------------------------------------------------
  // #/settings/<screen>/<sub-page>/...: the screen's frame (VG.frame) with
  // its sub-pages this user may open on the left.
  VG.page({
    id: 'settings', title: T('Settings'), icon: 'settings', order: 80, nav: false, navAs: 'menu',
    render(el, args) {
      const g = GROUPS.find((x) => x.id === args[0]);
      if (!g) { el.appendChild(h('div.na-page', h('h2', T('Nothing here')), h('p', h('a', { href: '#/menu' }, T('Menu'))))); return null; }
      const mine = SUB.filter((p) => p.group === g.id && !p.gone && (p.perms || (p.perm ? [p.perm] : [])).every((x) => VG.can(x)))
        .sort((a, b) => a.order - b.order);
      if (!mine.length) {
        const f = VG.frame(el, { crumbs: [g.title], back: '#/menu' });
        f.pane.appendChild(h('p.lead', T('Your group may change none of these settings.')));
        return null;
      }
      for (const p of SUB.filter((x) => x.group === g.id && x.there && x.perms.every((y) => VG.can(y))))
        p.there().then((y) => { if (y !== !p.gone) { p.gone = !y; if (el.isConnected) VG.route(); } });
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
        .catch((e) => { pane.dataset.rendered = 'err'; pane.appendChild(h('p.err', T('Cannot show this page: {0}', e.message))); });
      return () => { gone = true; if (typeof stop === 'function') stop(); };
    },
  });
})();
