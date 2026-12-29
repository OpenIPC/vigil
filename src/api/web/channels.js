// SPDX-License-Identifier: GPL-3.0-or-later
// channels.js: Channels (docs/web.md "Settings"), the screen's Channels page
// (ui_channels.c) and its windows, and a camera's own settings (ui_camset.c):
//
//   Search    the protocols asked, Search (Stop while it runs), Add (the
//             devices checked, each on the next empty channel), Change IP...
//             (one device checked) or Mass change of addresses (several),
//             Auto add all, Set password; Select all, Show (All, Not added,
//             Added), the user and password Add uses; the devices found, a
//             column a click sorts by, each with Preview and Add to...
//   Channels  the bandwidth the cameras bring in against the chip's rating;
//             Clear, Delete (the channels checked), Title (every channel's
//             name, the cameras' own titles), Reorder; each channel with its
//             edit (the Manual add window, filled: Test, Save, More
//             settings... for the whole camera form), delete or +, its state,
//             Diag (its link probed), Camera (its own settings), Order, Enable
//
// A device's picture, a link's probe and the jobs are the API's
// (docs/api.md, Discovery); camera passwords never come back from it.
'use strict';
(function () {
  const { h, icon } = VG;
  const F = VG.set;
  const PROTOS = [['netip', 'NETIP'], ['onvif', 'ONVIF'], ['dhip', T('DHIP (Dahua)')], ['sadp', T('SADP (Hikvision)')]];
  const PROTO_WORD = { netip: 'NETIP', onvif: 'ONVIF', dhip: 'DHIP', sadp: 'SADP', rtsp: 'RTSP', dahua: T('Dahua'), hikvision: T('Hikvision'), rtmp: 'RTMP', rtmps: 'RTMPS', hls: 'HLS', hlss: 'HLS', capture: T('Local') };
  const MANUAL = [['netip', 'XM (NETIP)', 34567], ['dahua_tcp', 'Dahua (DVRIP, DHIP)', 37777], ['hikvision', 'Hikvision', 554],
    ['onvif', 'ONVIF', 80], ['rtsp', 'RTSP', 554],
    ['rtmp', 'RTMP', 1935], ['rtmps', 'RTMPS', 443], ['hls', 'HLS (M3U)', 443]];
  // The makers' RTSP paths, main and sub, as the screen's (ui_cam_url.c, k_tpl):
  // {n} the device's channel from 1, {nn} the same in two digits.
  const TEMPLATES = [
    ['Axis', '/axis-media/media.amp', '/axis-media/media.amp?resolution=640x360'],
    ['Dahua', '/cam/realmonitor?channel={n}&subtype=0', '/cam/realmonitor?channel={n}&subtype=1'],
    ['Foscam', '/videoMain', '/videoSub'],
    ['Hikvision', '/Streaming/Channels/{n}01', '/Streaming/Channels/{n}02'],
    ['Milesight', '/main', '/sub'],
    ['OpenIPC', '/stream=0', '/stream=1'],
    ['Reolink', '/Preview_{nn}_main', '/Preview_{nn}_sub'],
    ['TP-Link', '/stream1', '/stream2'],
    ['Uniview', '/media/video1', '/media/video2'],
    ['Uniview NVR', '/unicast/c{n}/s0/live', '/unicast/c{n}/s1/live'],
  ];
  const tplPath = (t, n) => t.replace('{nn}', String(n).padStart(2, '0')).replace('{n}', n);
  const tplChannels = (t) => !!t && t[1].includes('{');
  // Whose paths these are: [template, channel], or null.
  function tplFind(main, sub) {
    for (const t of TEMPLATES)
      for (let n = 1; n <= (tplChannels(t) ? 256 : 1); ++n)
        if (tplPath(t[1], n) === main && tplPath(t[2], n) === sub) return [t, n];
    return null;
  }
  // RTSP and the RTMP servers: paths, no device channel; an RTMP server no login.
  // HLS: its address alone, pasted whole (the camera: hls over http, hlss over https).
  const HLS = (k) => k === 'hls' || k === 'hlss';
  const PATHS = (k) => ['rtsp', 'rtmp', 'rtmps', 'hls', 'hlss'].includes(k), RTMP = (k) => k === 'rtmp' || k === 'rtmps' || HLS(k);
  const STATE_WORD = { empty: '-', disabled: T('Disabled'), connecting: T('Connecting'), live: T('Live'), no_video: T('No video'),
    offline: T('Offline'), auth: T('Authentication error'), codec: T('Unsupported codec') };
  const kbit = (k) => (k >= 1000 ? T('{0} Mbit/s', (k / 1000).toFixed(1)) : T('{0} kbit/s', Math.round(k)));
  const errText = (r) => VG.why(r) + (r.data && Array.isArray(r.data.errors) && r.data.errors.length
    ? ': ' + r.data.errors.map((e) => (e.path ? e.path + ': ' : '') + (e.message || '')).join('; ') : '');

  // A number's unit, as the camera's settings name it (camset.c).
  const unit = (u) => ({ 'kbit/s': T('kbit/s'), s: T('s'), frames: T('frames') }[u] || u);

  // A window over the page, as the screen's popups and sub-pages: its title,
  // what it holds, Close; Escape closes it. onclose runs once. opt.form: a
  // form, a field per line beside a narrow column of labels ('wide': with a table);
  // opt.cls: a class of its own; opt.onescape: Escape does that instead.
  function win(title, opt) {
    opt = opt || {};
    const body = h('div.wbody');
    const box = h('div.ask.win' + (opt.form ? '.wform' : '') + (opt.form === 'wide' ? '.wide' : '') + (opt.cls ? '.' + opt.cls : ''), { role: 'dialog', 'aria-modal': 'true' }, h('h3', title), body);
    const veil = h('div.veil', box);
    let done = false;
    const close = () => {
      if (done) return;
      done = true;
      veil.remove();
      document.removeEventListener('keydown', key);
      if (opt.onclose) opt.onclose();
    };
    // not while a question is open over it: that one's Escape
    const key = (e) => { if (e.key === 'Escape' && [...document.querySelectorAll('.veil')].pop() === veil) (opt.onescape || close)(); };
    document.addEventListener('keydown', key);
    if (!opt.modal) veil.addEventListener('mousedown', (e) => { if (e.target === veil) close(); });
    document.body.appendChild(veil);
    return { body, box, close, title: box.firstChild };
  }
  // A job (202 {"job"}, or 200 with its result) followed to its end; its
  // results as they come.
  async function follow(r, onStep) {
    if (!r.ok && r.status !== 202) return { failed: true, message: errText(r), results: [] };
    let j = r.data && r.data.job ? r.data.job : r.data;
    if (onStep) onStep(j);
    while (j && j.running) {
      await new Promise((res) => setTimeout(res, 400));
      const q = await VG.api('GET', '/discovery/job');
      if (!q.ok) break;
      if (q.data.id !== j.id) break;
      j = q.data;
      if (onStep) onStep(j);
    }
    return j || {};
  }
  function resultsTable(j, kind) {
    const rs = (j && j.results) || [];
    if (!rs.length) return h('span');
    return h('div.scroll', h('table.t', h('thead', h('tr', [T('Device'), T('Address'), kind === 'auto' ? T('Channel') : T('New address'), T('Protocol'), T('Result')].map((x) => h('th', x)))),
      h('tbody', rs.map((x) => h('tr', h('td', x.device || ''), h('td', x.ip || ''), h('td', kind === 'auto' ? (x.channel ? String(x.channel) : '-') : x.new_ip || ''),
        h('td', PROTO_WORD[x.protocol] || x.protocol || ''),
        h('td' + (!x.done ? '.muted' : x.ok ? (j.dry_run ? '' : '.st-ok') : '.st-bad'), !x.done ? T('waiting') : x.message || ''))))));
  }

  // #/settings/camera/channels/add/<n>: opened for that channel (an empty
  // tile's Add camera), its Manual add window on top.
  async function channelsPage(pane, args) {
    const secs = await F.sections();
    const S = { devs: [], checked: new Set(), cams: [], chk: new Set(), sort: 'ip', desc: false, show: 'all', protos: new Set(PROTOS.map((p) => p[0])), gen: -1, running: false };
    const st = () => VG.status || {};
    const nCh = () => Math.max((st().platform && st().platform.max_channels) || 0, (st().channels || []).length, S.cams.length, 1);
    const live = (i) => (st().channels || [])[i] || {};
    const empty = (i) => !(S.cams[i] && S.cams[i].protocol);

    // ---- Search ----
    const top = h('section.panel.wide'), bot = h('section.panel.wide');
    pane.appendChild(top);
    pane.appendChild(bot);
    const protoBtn = h('button', { type: 'button' });
    const protoBox = h('div.dropmenu.hidden');
    const syncProto = () => {
      protoBtn.textContent = S.protos.size === PROTOS.length ? T('All protocols ▾') : !S.protos.size ? T('No protocol ▾')
        : PROTOS.filter(([k]) => S.protos.has(k)).map(([, t]) => t.split(' ')[0]).join(', ') + ' ▾';
    };
    const allCb = h('input', { type: 'checkbox' });
    allCb.checked = true;
    allCb.onchange = () => { S.protos = new Set(allCb.checked ? PROTOS.map((p) => p[0]) : []); for (const c of protoBox.querySelectorAll('input[data-k]')) c.checked = allCb.checked; syncProto(); };
    protoBox.appendChild(h('label.chk', allCb, T(' All protocols')));
    for (const [k, t] of PROTOS) {
      const c = h('input', { type: 'checkbox', dataset: { k } });
      c.checked = true;
      c.onchange = () => { if (c.checked) S.protos.add(k); else S.protos.delete(k); allCb.checked = S.protos.size === PROTOS.length; syncProto(); };
      protoBox.appendChild(h('label.chk', c, ' ' + t));
    }
    protoBtn.onclick = () => protoBox.classList.toggle('hidden');
    syncProto();
    const searchBtn = h('button.primary', { type: 'button' }, icon('search'), T(' Search'));
    const addBtn = h('button', { type: 'button' }, icon('plus'), T(' Add'));
    const ipBtn = h('button', { type: 'button' }, icon('pencil'), T(' Change IP...'));
    const autoBtn = h('button', { type: 'button' }, T('Auto add all'));
    const pwBtn = h('button', { type: 'button' }, T('Set password'));
    const allBtn = h('button', { type: 'button' }, T('Select all'));
    const showSel = h('select', [['all', T('All')], ['new', T('Not added')], ['added', T('Added')]].map(([v, t]) => h('option', { value: v }, t)));
    const hint = h('span.muted'), status = h('span.muted.grow');
    const user = h('input', { value: 'admin', autocomplete: 'off', spellcheck: 'false', size: '10' });
    const pass = h('input', { type: 'password', autocomplete: 'new-password', size: '10' });
    const setBox = h('div.hidden');
    const setBtn = h('button', { type: 'button', on: { click: () => setBox.classList.toggle('hidden') } }, icon('settings'), T(' Search settings'));
    top.appendChild(h('div.phead', h('h3', icon('search'), T('Search')), h('span.rel', protoBtn, protoBox), searchBtn, h('span.sp'),
      addBtn, ipBtn, autoBtn, pwBtn, setBtn));
    top.appendChild(h('div.phead', allBtn, h('label.inl', T('Show '), showSel), hint, status,
      h('label.inl', T('Add with user '), user), h('label.inl', T('password '), F.secret(pass))));
    top.appendChild(setBox);
    const devBox = h('div.scroll');
    top.appendChild(devBox);

    const COLS = [['#', null], ['', null], [T('IP address'), 'ip'], [T('Port'), 'port'], ['MAC', 'mac'], [T('Vendor'), 'vendor'],
      [T('Model'), 'model'], [T('Hostname'), 'name'], [T('Protocols'), 'protocols'], [T('Status'), 'status'], [T('Play'), null], ['', null]];
    const portOf = (d) => { const p = d.ports || {}; return p.netip || p.onvif || p.dhip || p.http || ''; };
    const ipNum = (ip) => String(ip || '').split('.').reduce((a, x) => a * 256 + (Number(x) || 0), 0);
    const key = {
      ip: (d) => ipNum(d.ip), port: (d) => Number(portOf(d)) || 0, mac: (d) => d.mac || '',
      vendor: (d) => (d.vendor || '').toLowerCase(), model: (d) => (d.model || '').toLowerCase(), name: (d) => (d.name || '').toLowerCase(),
      protocols: (d) => (d.protocols || []).join(','), status: (d) => (d.channel ? 'a' + String(d.channel).padStart(3, '0') : 'b'),
    };
    const shown = () => S.devs.filter((d) => S.show === 'all' || (S.show === 'new' ? !d.channel : !!d.channel))
      .sort((a, b) => { const x = key[S.sort](a), y = key[S.sort](b); return (x < y ? -1 : x > y ? 1 : 0) * (S.desc ? -1 : 1); });
    const emptyChannels = () => { const l = []; for (let i = 0; i < nCh(); ++i) if (empty(i) && live(i).kind !== 'analog') l.push(i + 1); return l; };
    function drawDevs() {
      const list = shown();
      for (const k of [...S.checked]) if (!list.some((d) => d.device === k)) S.checked.delete(k);
      devBox.textContent = '';
      if (!list.length) {
        devBox.appendChild(h('p.muted', !S.devs.length ? T('No devices yet: Search finds the cameras on the network.')
          : S.show === 'new' ? T('Every device found is on a channel.') : T('None of the devices found is on a channel.')));
      } else {
        const free = emptyChannels();
        devBox.appendChild(h('table.t.devs', h('thead', h('tr', COLS.map(([t, k]) => h('th' + (k ? '.sort' : ''), k ? {
          on: { click: () => { if (S.sort === k) S.desc = !S.desc; else { S.sort = k; S.desc = false; } drawDevs(); } } } : {},
        t + (k && S.sort === k ? (S.desc ? ' ▼' : ' ▲') : ''))))),
        h('tbody', list.map((d, i) => {
          const cb = h('input', { type: 'checkbox', title: T('Check {0}', d.ip) });
          cb.checked = S.checked.has(d.device);
          cb.onchange = () => { if (cb.checked) S.checked.add(d.device); else S.checked.delete(d.device); sync(); };
          const to = h('select', { title: T('Add to...') }, h('option', { value: '' }, T('Add to...')), free.map((n) => h('option', { value: String(n) }, T('Add to channel {0}', n))));
          to.disabled = !!d.channel || !free.length;
          to.onchange = () => { if (to.value) assign([d], [Number(to.value)]); };
          return h('tr' + (d.answered === false ? '.dim' : ''), h('td', String(i + 1)), h('td', cb), h('td', d.ip), h('td', String(portOf(d))),
            h('td', d.mac || ''), h('td', d.vendor || '-'), h('td.cut', { title: d.model || '' }, d.model || '-'), h('td.cut', { title: d.name || '' }, d.name || '-'),
            h('td', (d.protocols || []).map((p) => PROTO_WORD[p] || p).join(', ')),
            h('td', d.channel ? h('span.st-ok', 'CH' + String(d.channel).padStart(2, '0')) : d.answered === false ? h('span.muted', T('No answer')) : T('New')),
            h('td', h('button.icon-btn', { type: 'button', title: T('Preview {0}', d.ip), on: { click: () => preview(d) } }, icon('play'))), h('td', to));
        }))));
      }
      sync();
    }
    function sync() {
      const n = S.checked.size;
      addBtn.disabled = !n;
      ipBtn.disabled = !n;
      pwBtn.disabled = !n;
      autoBtn.disabled = !S.devs.some((d) => !d.channel);
      hint.textContent = n ? T('{0} checked', n) : '';
      delBtn.disabled = !S.chk.size;
    }
    let timer = null;
    async function poll() {
      const r = await VG.api('GET', '/discovery');
      if (!r.ok) { status.textContent = VG.why(r); return; }
      const d = r.data;
      S.running = d.running;
      searchBtn.textContent = '';
      searchBtn.append(icon(d.running ? 'stop' : 'search'), d.running ? T(' Stop') : T(' Search'));
      status.textContent = d.running ? T('Searching... {0}', d.job ? T('{0} found', d.job.found) : '') : T('{0} found{1}', d.count, d.job && d.job.kind === 'scan' && d.job.message ? ': ' + d.job.message : '');
      if (d.generation !== S.gen) { S.gen = d.generation; S.devs = d.devices || []; drawDevs(); }
      clearTimeout(timer);
      timer = setTimeout(poll, d.running ? 500 : 3000);
    }
    searchBtn.onclick = async () => {
      if (S.running) { await VG.api('POST', '/discovery/stop'); poll(); return; }
      if (!S.protos.size) { VG.toast(T('No protocol to ask: tick one'), 'bad'); return; }
      protoBox.classList.add('hidden');
      const r = await VG.api('POST', '/discovery/scan', S.protos.size === PROTOS.length ? {} : { protocols: [...S.protos] });
      if (!r.ok && r.status !== 202) { VG.toast(VG.why(r), 'bad'); return; }
      poll();
    };
    showSel.onchange = () => { S.show = showSel.value; drawDevs(); };
    allBtn.onclick = () => { const l = shown(); const all = l.every((d) => S.checked.has(d.device)); for (const d of l) { if (all) S.checked.delete(d.device); else S.checked.add(d.device); } drawDevs(); };
    // The devices checked, each on the next empty channel (or those given).
    async function assign(devs, at) {
      const fresh = devs.filter((d) => !d.channel);
      if (!fresh.length) { VG.toast(devs.length ? T('The devices checked are on channels already') : T('Check the devices to add first'), 'bad'); return; }
      if (!(at || emptyChannels()).length) { VG.toast(T('No empty channel'), 'bad'); return; }
      let ok = 0, left = 0;
      for (let k = 0; k < fresh.length; ++k) {
        // A device may take several channels (an NVR's, a multi-sensor
        // camera's), so the empty ones are read again for each.
        const free = at || emptyChannels();
        if (!free.length) { left = fresh.length - k; break; }
        const to = at ? at[k] : free[0];
        if (!to) { left = fresh.length - k; break; }
        status.textContent = T('Adding {0} as CAM{1}...', fresh[k].ip, to);
        const r = await VG.api('POST', '/channels/' + to + '/assign', { device: fresh[k].device, user: user.value, password: pass.value });
        const j = await follow(r);
        const res = (j.results || [])[0] || {};
        if (j.failed || res.ok === false || (!r.ok && r.status !== 202)) VG.toast(fresh[k].ip + ': ' + (res.message || j.message || errText(r)), 'bad');
        else ++ok;
        if (!at) await reload();
      }
      if (left) VG.toast(T('{0} left out: no empty channel', left), 'bad');
      if (ok) VG.toast(T('{0} added', ok), 'ok');
      S.checked.clear();
      await reload();
      poll();
    }
    addBtn.onclick = () => assign(S.devs.filter((d) => S.checked.has(d.device)));
    ipBtn.onclick = () => { const l = S.devs.filter((d) => S.checked.has(d.device)); if (l.length === 1) changeIp(l[0]); else if (l.length) mass(l); };
    autoBtn.onclick = () => autoAdd();
    pwBtn.onclick = () => setPassword(S.devs.filter((d) => S.checked.has(d.device)));
    function jobWin(title, about, kind, fields, run, runText) {
      const w = win(title, { form: kind === 'ip' ? true : 'wide', onclose: () => { reload(); poll(); } });
      const u = h('input', { value: user.value, autocomplete: 'off', spellcheck: 'false' });
      const p = h('input', { type: 'password', autocomplete: 'new-password', value: pass.value });
      w.body.appendChild(h('p.muted', about));
      w.body.appendChild(h('div.panel', fields, F.row(T('User'), u), F.row(T('Password'), p)));
      const state = h('p.wres.muted', { role: 'status' }), out = h('div');
      const go = h('button.primary', { type: 'button' }, runText);
      const pre = kind === 'mass' ? h('button', { type: 'button' }, T('Preview')) : null;
      let plan = null;
      if (pre) go.disabled = true;
      const step = (j) => {
        // one device: what came of it
        const x = kind === 'ip' && !j.running && (j.results || [])[0];
        state.textContent = x ? x.message || j.message || '' : (j.running ? '⟳ ' : '') + (j.message || '');
        state.className = 'wres ' + (!x ? 'muted' : x.ok ? 'st-ok' : 'st-bad');
        if (kind !== 'ip') { out.textContent = ''; out.appendChild(resultsTable(j, kind)); }
      };
      const start = async (dry) => {
        go.disabled = true;
        if (pre) pre.disabled = true;
        state.className = 'wres muted';
        state.textContent = T('⟳ Starting...');
        const j = await follow(await run(u.value, p.value, dry, plan), step);
        if (j.failed && !(j.results || []).length) state.textContent = j.message || T('Cannot start');
        if (pre) {
          pre.disabled = false;
          plan = dry ? (j.results || []).filter((x) => x.ok && x.new_ip).map((x) => ({ device: x.device, ip: x.new_ip })) : null;
          go.disabled = !plan || !plan.length;
        } else go.disabled = false;
      };
      go.onclick = () => start(false);
      if (pre) pre.onclick = () => start(true);
      w.body.appendChild(out);
      w.body.appendChild(state);
      w.body.appendChild(h('div.acts', pre, h('span.grow'), h('button', { type: 'button', on: { click: w.close } }, T('Close')), go));
      return w;
    }
    const ipIn = (v) => h('input', { value: v || '', spellcheck: 'false', size: '15', inputmode: 'decimal' });
    const addresses = (label, d) => {
      const ip = ipIn(d.ip), mask = ipIn(d.mask || '255.255.255.0'), gw = ipIn(d.gateway);
      return [ip, mask, gw, [F.row(label, ip), F.row(T('Subnet mask'), mask), F.row(T('Gateway'), gw)]];
    };
    function changeIp(d) {
      const [ip, mask, gw, rows] = addresses(T('New IP address'), d);
      jobWin(T('Change IP: {0}', d.ip), [d.vendor, d.model].filter(Boolean).join(' ') + '  MAC ' + (d.mac || '-'), 'ip', rows,
        (u, p) => VG.api('POST', '/discovery/ip', { device: d.device, ip: ip.value, mask: mask.value, gateway: gw.value, user: u, password: p }), T('Change'));
    }
    function mass(l) {
      const [start, mask, gw, rows] = addresses(T('Start address'), l[0]);
      jobWin(T('Mass change of addresses'), T.n(l.length, '{0} device, one address after another; addresses in use are skipped', '{0} devices, one address after another; addresses in use are skipped', l.length), 'mass', rows,
        (u, p, dry, plan) => VG.api('POST', '/discovery/ip', dry
          ? { devices: l.map((d) => d.device), start: start.value, mask: mask.value, gateway: gw.value, dry_run: true }
          : { devices: plan, mask: mask.value, gateway: gw.value, user: u, password: p }), T('Apply'));
    }
    function autoAdd() {
      const fresh = S.devs.filter((d) => !d.channel).length, free = emptyChannels().length;
      jobWin(T('Auto add all'), T.n(fresh, '{0} new device, {1} empty channels', '{0} new devices, {1} empty channels', fresh, free), 'auto', null,
        (u, p) => VG.api('POST', '/discovery/autoadd', { user: u, password: p }), T('Add all'));
    }
    function setPassword(l) {
      const w = win(T.n(l.length, 'Set password: {0} device', 'Set password: {0} devices', l.length), { modal: true, form: 'wide' });
      w.body.appendChild(h('p.muted', T('The user\'s password on the devices checked, signed in to with the password they have now. A channel using one of them with that user takes the new password too.')));
      const np = h('input', { type: 'password', autocomplete: 'new-password' }), cf = h('input', { type: 'password', autocomplete: 'new-password' });
      const pr = h('select', [['auto', T('Auto (by preference)')], ['netip', 'NETIP'], ['dhip', T('DHIP (Dahua)')], ['onvif', 'ONVIF']].map(([v, t]) => h('option', { value: v }, t)));
      const u = h('input', { value: user.value, autocomplete: 'off', spellcheck: 'false' }), p = h('input', { type: 'password', autocomplete: 'new-password', value: pass.value });
      w.body.appendChild(h('div.panel', F.row(T('New password'), F.secret(np, (on) => { cf.disabled = on; })), F.row(T('Confirm'), cf), F.row(T('Protocol'), pr), F.row(T('User'), u), F.row(T('Password now'), p)));
      const out = h('div'), state = h('p.wres.muted', { role: 'status' });
      const go = h('button.primary', { type: 'button' }, T('Set password'));
      go.onclick = async () => {
        if (!np.value) { VG.toast(T('Type the new password'), 'bad'); return; }
        if (!cf.disabled && np.value !== cf.value) { VG.toast(T('The new password and its confirmation differ'), 'bad'); return; }
        go.disabled = true;
        const j = await follow(await VG.api('POST', '/discovery/password', { devices: l.map((d) => d.device), protocol: pr.value, user: u.value, password: p.value, new_password: np.value }),
          (x) => { state.textContent = (x.running ? '⟳ ' : '') + (x.message || ''); out.textContent = ''; out.appendChild(resultsTable(x, 'pw')); });
        if (j.failed && !(j.results || []).length) state.textContent = j.message || T('Cannot start');
        go.disabled = false;
      };
      w.body.appendChild(out);
      w.body.appendChild(state);
      w.body.appendChild(h('div.acts', h('span.grow'), h('button', { type: 'button', on: { click: () => { np.value = cf.value = p.value = ''; w.close(); } } }, T('Close')), go));
    }
    // Preview: the device's own picture with the login Add would use.
    function preview(d) {
      let t = null, url = null, closed = false;
      const img = h('img.pv', { alt: '' }), line = h('p.muted');
      const w = win(T('Preview: {0}', d.ip), { onclose: () => { closed = true; clearTimeout(t); if (url) URL.revokeObjectURL(url); VG.api('DELETE', '/discovery/preview'); } });
      w.body.appendChild(img);
      w.body.appendChild(line);
      w.body.appendChild(h('div.acts', h('button', { type: 'button', on: { click: w.close } }, T('Close'))));
      let gen = -1;
      const tick = async () => {
        if (closed) return;
        const r = await VG.api('GET', '/discovery/preview');
        if (closed) return;
        if (r.ok) {
          const s = r.data;
          line.textContent = s.state === 'live' ? s.how + (s.message ? ': ' + s.message : '') : s.message || s.state;
          line.className = s.state === 'failed' ? 'st-bad' : 'muted';
          if (s.state === 'live' && s.generation !== gen) {
            const q = await VG.raw('GET', '/discovery/preview.jpg');
            if (q && q.ok) {
              gen = s.generation;
              if (url) URL.revokeObjectURL(url);
              url = URL.createObjectURL(await q.blob());
              img.src = url;
            }
          }
          if (s.state === 'failed' || s.state === 'off') return;
        }
        if (!closed) t = setTimeout(tick, 500);
      };
      (async () => {
        const r = await VG.api('POST', '/discovery/preview', { device: d.device, user: user.value, password: pass.value });
        if (closed) { if (r.ok) VG.api('DELETE', '/discovery/preview'); return; }
        if (!r.ok) { line.textContent = errText(r); line.className = 'st-bad'; return; }
        tick();
      })();
    }

    // ---- Channels ----
    const bw = h('b'), chint = h('span.muted.grow');
    const clrBtn = h('button', { type: 'button' }, icon('trash'), T(' Clear'));
    const delBtn = h('button', { type: 'button' }, icon('x'), T(' Delete'));
    const ttlBtn = h('button', { type: 'button' }, icon('keyboard'), T(' Title'));
    const roBtn = h('button', { type: 'button' }, T('Reorder'));
    // the camera checked first, else the first there is
    const ipcBtn = h('button', { type: 'button', on: { click: () => VG.camset(([...S.chk].filter((i) => { const c = S.cams[i] || {}; return c.protocol && c.protocol !== 'capture'; }).sort((a, b) => a - b)[0] + 1) || 0) } }, icon('settings'), ' ', T('IPC Settings'));
    bot.appendChild(h('div.phead', h('h3', icon('cctv'), T('Channels')), h('span.muted', T('Bandwidth')), bw, chint, clrBtn, delBtn, ttlBtn, roBtn, ipcBtn));
    const chBox = h('div.scroll');
    bot.appendChild(chBox);
    function where(c, i) {
      if (!c.protocol) return '';
      if (c.protocol === 'capture') {
        // its signal as the decoder chip reports it, as the screen's list says it
        const x = live(i), s = VG.sigStatus(x, x.status);
        if (s === 'live' && x.signal === true && x.signal_label) return x.signal_label;
        if (s === 'live' && x.live && x.streams && x.streams[0]) return x.streams[0].width + 'x' + x.streams[0].height;
        return s === 'no_video' ? T('No signal') : T('Analog input');
      }
      const host = (c.host || '?').indexOf(':') >= 0 ? '[' + c.host + ']' : c.host || '?';
      return host + (c.port ? ':' + c.port : '');
    }
    function stateCell(i) {
      const c = live(i), s = VG.sigStatus(c, c.status || 'empty');
      if (s === 'empty') return h('span.muted', '-');
      const cls = s === 'live' ? 'st-ok' : s === 'disabled' ? 'muted' : s === 'connecting' ? 'st-warn' : 'st-bad';
      const word = s === 'live' && c.no_decoder ? T('Live, no decoder') : STATE_WORD[s] || T.m(c.state) || T('Error');
      const more = s === 'live' ? [c.codec, c.width ? c.width + 'x' + c.height : '', c.fps ? T('{0} fps', c.fps) : ''].filter(Boolean).join(' ') : '';
      return h('span', { class: cls, title: more }, word);
    }
    function bandwidth() {
      const chans = st().channels || [];
      const k = chans.reduce((a, x) => a + (x.main_kbps || 0) + (x.sub_kbps || 0), 0), max = st().platform && st().platform.max_in_kbps;
      bw.textContent = kbit(k) + (max ? T(' of {0}', kbit(max)) : '');
      bw.className = max && k > max ? 'st-bad' : max && k >= max * 0.8 ? 'st-warn' : '';
    }
    function drawChans() {
      const n = Math.min(nCh(), (secs.cameras && secs.cameras.max_items) || 64);
      for (const i of [...S.chk]) if (i >= n) S.chk.delete(i);
      const all = h('input', { type: 'checkbox', title: T('Every channel') });
      all.checked = n > 0 && S.chk.size === n;
      all.onchange = () => { S.chk = new Set(all.checked ? [...Array(n).keys()] : []); drawChans(); };
      const tb = h('tbody');
      for (let i = 0; i < n; ++i) {
        const c = S.cams[i] || {}, ana = c.protocol === 'capture';
        const cb = h('input', { type: 'checkbox', title: T('Check CAM{0}', i + 1) });
        cb.checked = S.chk.has(i);
        cb.onchange = () => { if (cb.checked) S.chk.add(i); else S.chk.delete(i); sync(); all.checked = S.chk.size === n; };
        const ops = h('span.ops',
          h('button.icon-btn', { type: 'button', title: (c.protocol ? T('Edit') : T('Add')) + ' CAM' + (i + 1), on: { click: () => editCam(i) } }, icon(c.protocol ? 'pencil' : 'plus')),
          ana ? h('span.muted', { title: T('An analog input stays where the Mode puts it') }, T('Mode')) :
          c.protocol ? h('button.icon-btn.bad', { type: 'button', title: T('Delete CAM{0}', i + 1), on: { click: () => remove([i]) } }, icon('trash')) : null);
        const en = h('input.switch', { type: 'checkbox', title: T('Enable CAM{0}', i + 1) });
        en.checked = c.enabled !== false;
        en.onchange = () => saveList((l) => { l[i] = Object.assign({}, c, { enabled: en.checked }); });
        const mv = (d) => {
          const j = i + d, b = h('button.icon-btn', { type: 'button', title: T('Move CAM{0}{1}', i + 1, d < 0 ? T(' up') : T(' down')), on: { click: () => swap(i, j) } }, icon(d < 0 ? 'arrow-up' : 'arrow-down'));
          b.disabled = j < 0 || j >= n || (S.cams[j] || {}).protocol === 'capture';
          return b;
        };
        const net = c.protocol && !ana;
        tb.appendChild(h('tr', { dataset: { path: 'cameras[' + i + '].host' } }, h('td', String(i + 1)), h('td', cb),
          h('td', { style: { wordBreak: 'break-all' } }, where(c, i) || h('span.muted', T('Empty'))), h('td', ops),
          h('td', c.protocol ? PROTO_WORD[c.protocol] || c.protocol : h('span.muted', '-')), h('td', stateCell(i)),
          h('td', c.protocol ? c.name || live(i).title || 'CAM' + (i + 1) : h('span.muted', '-')),
          h('td', net ? h('button.icon-btn', { type: 'button', title: T('Diag CAM{0}', i + 1), on: { click: () => diag(i) } }, icon('heartbeat')) : null),
          h('td', net ? h('button.icon-btn', { type: 'button', title: T('IPC Settings of CAM{0}', i + 1), class: VG.lacks(i + 1, 'camset') ? 'dim' : '', on: { click: () => VG.camset(i + 1) } }, icon('adjust')) : null),
          h('td', c.protocol && !ana ? h('span.ops', mv(-1), mv(1)) : null),
          h('td', c.protocol && !ana ? en : null)));
      }
      chBox.textContent = '';
      chBox.appendChild(h('table.t', h('thead', h('tr', ['#', all, T('IP address'), '', T('Protocol'), T('State'), T('Channel name'), T('Diag'), T('Camera'), T('Order'), T('Enable')].map((x) => h('th', x)))), tb));
      chint.textContent = S.chk.size ? T('{0} checked', S.chk.size) : '';
      bandwidth();
      sync();
    }
    async function reload() { S.cams = await VG.get('/config/cameras'); drawChans(); }
    // cameras[] changed as `fn` does to a copy, saved whole (passwords *** kept).
    async function saveList(fn) {
      const l = S.cams.map((c) => Object.assign({}, c));
      fn(l);
      while (l.length && !(l[l.length - 1] && l[l.length - 1].protocol)) l.pop();
      for (let k = 0; k < l.length; ++k) if (!l[k]) l[k] = { protocol: '' };
      const r = await VG.api('PUT', '/config/cameras', l);
      if (!r.ok) { VG.toast(T('Not saved: {0}', errText(r)), 'bad'); await reload(); return false; }
      S.cams = r.data;
      drawChans();
      return true;
    }
    // The screen's question (ui_channels.c, rm_ask) and its toast.
    async function remove(list, all) {
      const cams = list.filter((i) => S.cams[i] && S.cams[i].protocol && S.cams[i].protocol !== 'capture');
      if (!cams.length) { VG.toast(T('No camera on the channels checked'), 'bad'); return; }
      const n = cams.length;
      const q = all ? T.n(n, 'Clear every channel? The {0} camera is removed at once.', 'Clear every channel? The {0} cameras are removed at once.', n)
        : n === 1 ? T('Delete the camera of channel {0}? It is removed at once.', cams[0] + 1)
          : T('Delete the cameras of channels {0}? They are removed at once.', cams.map((i) => i + 1).join(', '));
      if (!await VG.ask({ title: q, yes: all ? T('Clear') : T('Delete') })) return;
      if (await saveList((l) => { for (const i of cams) l[i] = { protocol: '' }; })) {
        S.chk.clear();
        VG.toast(n === 1 ? T('Channel {0} cleared', cams[0] + 1) : T('{0} channels cleared', n), 'ok');
        drawChans();
      }
    }
    clrBtn.onclick = () => remove([...Array(nCh()).keys()], true);
    delBtn.onclick = () => remove([...S.chk].sort((a, b) => a - b));
    async function swap(i, j) {
      const r = await VG.api('POST', '/channels/swap', { a: i + 1, b: j + 1 });
      if (!r.ok) { VG.toast(errText(r), 'bad'); return; }
      await reload();
      VG.toast(T('CAM{0} moved to {1}', i + 1, j + 1), 'ok');
    }

    // Manual add, and Edit: the screen's window (Test, Save).
    function editCam(i) {
      const c = S.cams[i] || {};
      if (!c.protocol) return manual(i, null);
      manual(i, fromFields(c) || { protocol: 'keep' });
    }
    // A camera's settings back into the window's fields (ui_cam_url.c); null:
    // the window has no fields for its connection (a local input): the rest alone.
    function fromFields(c) {
      const m = { host: c.host || '', user: c.user || '', password: c.password || '', channel: 1 };
      if (['netip', 'dahua', 'hikvision'].includes(c.protocol)) {
        m.protocol = c.protocol === 'netip' ? 'netip' : c.protocol === 'hikvision' ? 'hikvision' : 'dahua_tcp';
        m.port = c.port || (m.protocol === 'netip' ? 34567 : m.protocol === 'hikvision' ? 554 : 37777);
        m.channel = (c.channel || 0) + 1;
        if (m.protocol !== 'netip') m.transport = c.transport || 'auto';
        return m;
      }
      if (HLS(c.protocol)) {
        const tls = c.protocol === 'hlss', dflt = tls ? 443 : 80;
        m.protocol = 'hls';
        m.host = m.user = m.password = '';
        m.main = (tls ? 'https://' : 'http://') + c.host + (c.port && c.port !== dflt ? ':' + c.port : '') + (c.path || '/');
        m.sub = '';
        return m;
      }
      if (RTMP(c.protocol)) {
        m.protocol = c.protocol;
        m.port = c.port || (c.protocol === 'rtmp' ? 1935 : 443);
        m.main = c.path || '/';
        m.sub = c.sub_path || '';
        return m;
      }
      if (c.protocol !== 'rtsp') return null;
      m.port = c.port || 554;
      m.main = c.path || '/';
      m.sub = c.sub_path || '';
      const dahua = (tplFind(m.main, m.sub) || [[]])[0][0] === 'Dahua';     // by its paths, whatever its ONVIF
      if (!dahua && (c.onvif_path || c.onvif_port)) { m.protocol = 'onvif'; m.port = c.onvif_port || 80; m.channel = (c.channel || 0) + 1; } else m.protocol = 'rtsp';
      return m;
    }
    function manual(at, ed) {
      const w = win(ed ? T('Edit CAM{0}', at + 1) : T('Add a camera'), { modal: true, form: true, onclose: () => { reload(); poll(); } });
      const proto = h('select', MANUAL.map(([v, t]) => h('option', { value: v }, t)));
      const host = h('input', { placeholder: '192.168.1.10', spellcheck: 'false' });
      const port = h('input', { type: 'number', min: 1, max: 65535 });
      const u = h('input', { value: ed ? ed.user : user.value, autocomplete: 'off', spellcheck: 'false' });
      const p = h('input', { type: 'password', autocomplete: 'new-password', value: ed ? ed.password : pass.value });
      // the stored one, as ***: what is typed takes its place
      p.onfocus = () => { if (p.value === '***') p.select(); };
      const devch = h('input', { type: 'number', min: 1, max: 256, placeholder: T('All') });
      const tr = h('select', [['auto', T('Auto')], ['dhip', 'DHIP'], ['dvrip', 'DVRIP']].map(([v, t]) => h('option', { value: v }, t)));
      const mainp = h('input', { placeholder: '/stream1', spellcheck: 'false' }), subp = h('input', { placeholder: T('optional'), spellcheck: 'false' });
      const tpl = h('select', h('option', { value: '' }, T('Custom')), TEMPLATES.map((t) => h('option', { value: t[0] }, t[0])));
      const tplNow = () => TEMPLATES.find((t) => t[0] === tpl.value);
      const target = h('select');
      let first = -1;
      // an analog input is not a place for a camera: the Mode puts it on its channel
      for (let i = 0; i < nCh(); ++i) {
        const c = S.cams[i] || {};
        if (live(i).kind === 'analog' || c.protocol === 'capture') continue;
        if (first < 0 && !c.protocol) first = i + 1;
        target.appendChild(h('option', { value: String(i + 1) }, c.protocol ? VG.chanName(i + 1, c.name) + T(' (replace)') : VG.chanNum(i + 1) + '  ' + T('empty')));
      }
      const name = h('input', { placeholder: T('optional'), maxlength: 31, value: ed ? (S.cams[at] || {}).name || '' : '' });
      const en = h('input.switch', { type: 'checkbox' }), clk = h('input.switch', { type: 'checkbox' });
      const was = ed ? S.cams[at] || {} : {};
      en.checked = was.enabled !== false;
      clk.checked = !ed || was.time_sync === 'on';
      // Where its events and snapshots come from; Hikvision's HTTP port (ISAPI).
      const pick = (opts) => h('select', opts.map(([v, t]) => h('option', { value: v }, t)));
      const evs = pick([['auto', T('Auto')], ['netip', 'NETIP'], ['onvif', 'ONVIF'], ['majestic', 'Majestic'], ['off', T('Off')]]);
      const snap = pick([['auto', T('Auto')], ['camera', T('Camera')], ['nvr', T('Recorder')]]);
      const http = h('input', { type: 'number', min: 1, max: 65535, placeholder: '80', value: was.snapshot_port || '' });
      let snapSet = false;
      evs.value = was.events || 'auto';
      snap.value = was.snapshot_source || 'auto';
      snap.onchange = () => { snapSet = true; };
      const rows = {
        proto: F.row(T('Protocol'), proto), http: F.row(T('HTTP port'), http, null, 'cameras.snapshot_port'),
        ev: F.row(T('Events from'), evs, null, 'cameras.events'), snap: F.row(T('Snapshot source'), snap, null, 'cameras.snapshot_source'),
        tpl: F.row(T('Template'), tpl), devch: F.row(T('Device channel'), devch), tr: F.row(T('Transport'), tr), host: F.row(T('Address'), host), port: F.row(T('Port'), port),
        main: F.row(T('Main stream'), mainp), sub: F.row(T('Sub-stream'), subp), user: F.row(T('User'), u), pass: F.row(T('Password'), p),
        clk: F.row(T('Time sync'), clk, null, 'cameras.time_sync'),
      };
      const keep = !!ed && ed.protocol === 'keep', kind = () => (keep ? 'keep' : proto.value);
      let old = 'netip', wantClk = false;
      const syncRows = () => {
        const k = kind();
        // The port a protocol starts with: the camera's own where it is known
        // (its RTSP one too when it was added over ONVIF), else the usual.
        const usual = (x) => (ed && ed.protocol === x && ed.port) || (ed && ed.protocol === 'onvif' && x === 'rtsp' && was.port) || (MANUAL.find((y) => y[0] === x) || [])[2];
        if (!keep && (!port.value || Number(port.value) === usual(old))) port.value = usual(k);
        old = k;
        // a camera added: XM's give their sub-stream's size as a snapshot, the recorder's own picture
        if (!ed && !snapSet) snap.value = k === 'netip' ? 'nvr' : 'auto';
        rows.proto.classList.toggle('hidden', keep);
        rows.http.classList.toggle('hidden', k !== 'hikvision');
        rows.ev.classList.toggle('hidden', keep || RTMP(k));
        rows.snap.classList.toggle('hidden', keep || RTMP(k));
        rows.tpl.classList.toggle('hidden', k !== 'rtsp');
        rows.devch.classList.toggle('hidden', keep || (PATHS(k) && !(k === 'rtsp' && tplChannels(tplNow()))));
        rows.tr.classList.toggle('hidden', k !== 'dahua_tcp');
        rows.main.classList.toggle('hidden', !PATHS(k));
        rows.sub.classList.toggle('hidden', !PATHS(k) || HLS(k));
        rows.host.classList.toggle('hidden', keep || HLS(k));
        rows.port.classList.toggle('hidden', keep || HLS(k));
        mainp.placeholder = HLS(k) ? 'https://.../stream.m3u8' : '/stream1';
        rows.user.classList.toggle('hidden', keep || RTMP(k));
        rows.pass.classList.toggle('hidden', keep || RTMP(k));
        // a server's stream has no camera behind it whose clock to set
        rows.clk.classList.toggle('hidden', keep || RTMP(k));
        // RTSP has no way to set a clock (unless the camera's ONVIF is known): off and grey
        const no = k === 'rtsp' && !(ed && ed.protocol === 'rtsp' && (was.onvif_port || was.onvif_path));
        if (no !== clk.disabled) {
          if (no) wantClk = clk.checked;
          clk.checked = !no && wantClk;
          clk.disabled = no;
        }
      };
      if (keep) old = 'keep';
      else if (ed) {
        proto.value = ed.protocol;
        old = ed.protocol;
        host.value = ed.host;
        port.value = ed.port;
        devch.value = ed.channel || 1;
        if (ed.transport) tr.value = ed.transport;
        mainp.value = ed.main || '';
        subp.value = ed.sub || '';
      } else {
        port.value = 34567;
        if (at >= 0) target.value = String(at + 1); else if (first > 0) target.value = String(first);
      }
      // The maker chosen (or its device's channel changed) fills the paths; a
      // path typed says whose it is, else Custom.
      const tplFill = () => {
        const t = kind() === 'rtsp' && tplNow(), n = Number(devch.value) || 1;
        if (t) { mainp.value = tplPath(t[1], n); subp.value = tplPath(t[2], n); show('', ''); }
        syncRows();
      };
      const pathSeen = () => {
        if (kind() !== 'rtsp') return;
        const f = tplFind(mainp.value, subp.value);
        tpl.value = f ? f[0][0] : '';
        if (f && tplChannels(f[0])) devch.value = f[1];
      };
      tpl.onchange = tplFill;
      devch.addEventListener('input', tplFill);
      for (const x of [mainp, subp]) x.addEventListener('input', () => { pathSeen(); syncRows(); });
      proto.onchange = () => { pathSeen(); syncRows(); };
      pathSeen();
      syncRows();
      const ttl = () => { w.title.textContent = ed ? T('Edit CAM{0}', at + 1) : T('Add channel {0}', target.value); };
      target.onchange = ttl;
      ttl();
      w.body.appendChild(h('div.panel', rows.proto, rows.host, rows.port, rows.user, rows.pass, rows.http, rows.tpl, rows.devch, rows.tr,
        rows.main, rows.sub, ed ? null : F.row(T('Channel'), target), F.row(T('Name'), name), rows.clk, rows.ev, rows.snap, ed ? F.row(T('Enable'), en) : null));
      const result = h('span'), detail = h('div.help'), clock = () => clk.checked && !RTMP(kind());
      const read = () => {
        const m = { protocol: kind(), address: host.value.trim(), port: Number(port.value) || undefined, user: u.value, password: p.value };
        // empty: all its channels (NETIP, ONVIF), or 1 (the others, and an edit)
        if (!PATHS(kind()) && (Number(devch.value) || ed)) m.channel = Number(devch.value) || 1;
        if (PATHS(kind())) { m.main = mainp.value; m.sub = subp.value; }
        if (HLS(kind())) { m.address = m.user = m.password = m.sub = ''; m.port = undefined; }
        if (kind() === 'dahua_tcp') m.transport = tr.value;
        if (ed) m.stored = at + 1;
        else {
          m.time_sync = clock();
          if (!RTMP(kind())) { m.events = evs.value; m.snapshot_source = snap.value; }
          if (kind() === 'hikvision') m.snapshot_port = Number(http.value) || 0;
        }
        return m;
      };
      const show = (word, det, cls) => { result.textContent = word; result.className = cls || ''; detail.textContent = det || ''; };
      for (const x of [proto, host, port, u, p, devch, tr, mainp, subp]) x.addEventListener('input', () => show('', ''));
      const test = h('button', { type: 'button' }, T('Test'));
      test.onclick = async () => {
        if (!(HLS(kind()) ? mainp : host).value.trim()) { show(T('Check the values'), T('an address'), 'st-bad'); return; }
        show(T('Testing...'), '', 'muted');
        const j = await follow(await VG.api('POST', '/devices/test', read()));
        const x = (j.results || [])[0] || {};
        if (x.ok) show(x.message || 'OK', x.url || '', 'st-ok');
        else show(T('Error'), x.message || j.message || '', 'st-bad');
      };
      const save = h('button.primary', { type: 'button' }, T('Save'));
      // Editing: the settings that are not the connection's, those changed.
      const changed = () => {
        const o = {}, set = (row, k, v, w0) => { if (!rows[row].classList.contains('hidden') && !rows[row].querySelector(':disabled') && v !== w0) o[k] = v; };
        if (en.checked !== (was.enabled !== false)) o.enabled = en.checked;
        set('clk', 'time_sync', clk.checked ? 'on' : 'off', was.time_sync || 'off');
        set('ev', 'events', evs.value, was.events || 'auto');
        set('snap', 'snapshot_source', snap.value, was.snapshot_source || 'auto');
        set('http', 'snapshot_port', Number(http.value) || 0, was.snapshot_port || 0);
        // RTSP chosen for one added over ONVIF: it is asked nothing over ONVIF's address any more
        if (ed && ed.protocol === 'onvif' && kind() === 'rtsp') { o.onvif_port = 0; o.onvif_path = ''; }
        return o;
      };
      save.onclick = async () => {
        if (!keep && !(HLS(kind()) ? mainp : host).value.trim()) { show(T('Check the values'), T('an address'), 'st-bad'); return; }
        const ch = ed ? at + 1 : Number(target.value);
        show(T('Saving...'), '', 'muted');
        let r;
        if (ed) {
          const m = read(), o = Object.assign({}, ed, { stored: at + 1 });
          const same = keep || m.protocol === o.protocol && m.address === o.host && (m.port || 0) === (o.port || 0) && m.user === o.user && m.password === o.password &&
            (m.channel || 1) === (o.channel || 1) && (m.main || '') === (o.main || '') && (m.sub || '') === (o.sub || '') && (m.transport || '') === (o.transport || '');
          r = await VG.api('POST', '/channels/' + ch + '/edit', { manual: same ? null : m, name: name.value });
        } else {
          const c = S.cams[ch - 1] || {};
          if (c.protocol) {
            if (!await VG.ask({ title: T('Channel {0} has a camera. Replace it?', ch), yes: T('Replace') })) { show('', ''); return; }
          }
          r = await VG.api('POST', '/channels/' + ch + '/assign', { manual: read(), name: name.value, replace: !!c.protocol });
        }
        const j = await follow(r);
        const x = (j.results || [])[0] || {};
        if (j.failed || x.ok === false || (!r.ok && r.status !== 202)) { show(T('Not saved'), x.message || j.message || errText(r), 'st-bad'); return; }
        const o = ed ? changed() : {};
        if (Object.keys(o).length) {
          await reload();
          // saveList has said why and reloaded: the window stays open to try again
          if (!await saveList((l) => { l[at] = Object.assign({}, l[at], o); })) return;
        }
        VG.toast(T('Saved'), 'ok');
        w.close();
      };
      w.body.appendChild(h('p.wres', { role: 'status' }, result, detail));
      w.body.appendChild(h('div.acts', keep ? null : test, h('span.grow'), h('button', { type: 'button', on: { click: w.close } }, T('Cancel')), save));
      (keep ? name : host).focus();
    }
    // Title: every channel's name, the cameras' own titles where they can
    // be set (read from each camera first; the others greyed).
    async function titles() {
      const w = win(T('Channel titles'), { modal: true });
      w.body.appendChild(h('p.muted', T('The name each camera draws on its picture and the screen shows. Only online cameras that let it be changed can be edited.')));
      const grid = h('div.ttl');
      w.body.appendChild(grid);
      const ins = [];
      for (let i = 0; i < nCh(); ++i) {
        const c = S.cams[i] || {};
        const t = h('input', { value: c.protocol ? c.name || '' : '', maxlength: 31, disabled: true, placeholder: c.protocol ? T('Reading the camera...') : T('Empty') });
        ins.push({ i, t, cam: null, orig: t.value });
        grid.appendChild(h('label', h('span', String(i + 1)), t));
      }
      const read = async (x) => {
        const c = S.cams[x.i] || {};
        if (!c.protocol || c.protocol === 'capture' || c.enabled === false || live(x.i).status !== 'live') {
          x.t.placeholder = !c.protocol ? T('Empty') : c.enabled === false ? T('Off') : c.protocol === 'capture' ? T('Local input') : T('Offline');
          return;
        }
        const r = await VG.api('GET', '/channels/' + (x.i + 1) + '/camera');
        const nm = r.ok && r.data.state === 'ready' && r.data.osd && r.data.osd.name;
        if (!nm) { x.t.placeholder = T('No title to set'); return; }
        x.cam = nm.value || '';
        if (!x.t.value) x.t.value = x.cam;
        x.orig = x.t.value;
        x.t.maxLength = Math.min(31, nm.max_length || 31);
        x.t.disabled = false;
      };
      ins.forEach((x) => read(x));
      const go = h('button.primary', { type: 'button' }, T('Save'));
      go.onclick = async () => {
        const ch = ins.filter((x) => !x.t.disabled && x.t.value !== x.orig);
        if (!ch.length) { w.close(); return; }
        if (!await saveList((l) => { for (const x of ch) l[x.i] = Object.assign({}, l[x.i], { name: x.t.value }); })) return;
        w.close();
        for (const x of ch) {
          const r = await VG.api('PUT', '/channels/' + (x.i + 1) + '/camera', { osd: { name: x.t.value } });
          VG.toast('CAM' + (x.i + 1) + ': ' + (r.ok ? (r.data.refused && r.data.refused.length ? T('the camera refused: {0}', r.data.refused.join(', ')) : T('title set')) : errText(r)), r.ok && !(r.data.refused || []).length ? 'ok' : 'bad');
        }
      };
      w.body.appendChild(h('div.acts', h('button', { type: 'button', on: { click: w.close } }, T('Cancel')), go));
    }
    ttlBtn.onclick = titles;

    // Diag: the link to a channel's camera, probed once a second.
    function diag(i) {
      let t = null, closed = false;
      const w = win(T('CAM{0}: link diagnostics', i + 1), { onclose: () => { closed = true; clearTimeout(t); VG.api('DELETE', '/channels/' + (i + 1) + '/diag'); } });
      const how = h('p.muted'), note = h('p.st-warn'), err = h('p.st-bad');
      const vals = [T('RTT min'), 'avg', 'max', T('Jitter'), T('Loss')].map((n) => { const v = h('b', '-'); return [h('span.stat', h('span.muted', n + ' '), v), v]; });
      const graph = h('div.dgraph'), rate = h('span'), ms = h('span'), ss = h('span');
      w.body.append(how, note, h('div.acts', vals.map((x) => x[0])), graph, h('p.muted', T('The last 2 minutes, a probe a second; red: no answer')), err,
        F.kv([[T('Bitrate'), rate], [T('Main stream'), ms], [T('Sub stream'), ss]]), h('div.acts', h('button', { type: 'button', on: { click: w.close } }, T('Close'))));
      const fmt = (v) => (v == null ? '-' : v < 10 ? T('{0} ms', v.toFixed(2)) : v < 100 ? T('{0} ms', v.toFixed(1)) : T('{0} ms', Math.round(v)));
      const draw = (d) => {
        how.textContent = d.method ? d.method + (d.target ? T(' to {0}', d.target) : '') : T('Not probing');
        note.textContent = d.note || '';
        err.textContent = d.error || '';
        [d.min_ms, d.avg_ms, d.max_ms, d.jitter_ms].forEach((v, k) => { vals[k][1].textContent = fmt(v); });
        vals[4][1].textContent = d.sent ? d.loss_percent.toFixed(1) + ' %' : '-';
        const l = d.rtt_ms || [], top = Math.max(1, ...l.filter((x) => x != null)) * 1.125;
        graph.textContent = '';
        for (const x of l) graph.appendChild(h('i' + (x == null ? '.lost' : ''), { style: { height: (x == null ? 100 : Math.max(2, x * 100 / top)) + '%' } }));
        const c = live(i);
        rate.textContent = kbit((c.main_kbps || 0) + (c.sub_kbps || 0));
        ms.textContent = c.main ? STATE_WORD[VG.sigStatus(c, c.main.status)] || T.m(c.main.state) || '-' : '-';
        ss.textContent = c.sub ? STATE_WORD[VG.sigStatus(c, c.sub.status)] || T.m(c.sub.state) || '-' : '-';
      };
      (async () => {
        const r = await VG.api('POST', '/channels/' + (i + 1) + '/diag');
        // closed before the probe started: it is stopped, not left running
        if (closed) { if (r.ok) VG.api('DELETE', '/channels/' + (i + 1) + '/diag'); return; }
        if (!r.ok) { err.textContent = T('Diag: {0}', errText(r)); return; }
        const tick = async () => {
          if (closed) return;
          const q = await VG.api('GET', '/channels/' + (i + 1) + '/diag');
          if (closed) return;
          if (q.ok) draw(q.data);
          t = setTimeout(tick, 1000);
        };
        draw(r.data);
        t = setTimeout(tick, 1000);
      })();
    }

    // Reorder, as the screen's window (ui_channels.c): a channel dragged
    // onto another, or clicked and then the other, trades places with it;
    // an analog input stays where the Mode puts it. Apply saves the whole
    // order at once.
    function reorder() {
      const n = nCh();
      let order = [...Array(n).keys()].map((i) => i + 1);
      const w = win(T('Reorder channels'), { modal: true });
      const hint = h('p'), list = h('ol.reo');
      w.body.appendChild(hint);
      w.body.appendChild(list);
      const fixedAt = (k) => (S.cams[order[k] - 1] || {}).protocol === 'capture';
      let drag = -1, sel = -1;
      const trade = (a, b) => {
        if (a === b || a < 0 || b < 0) return;
        if (fixedAt(a) || fixedAt(b)) { VG.toast(T('An analog input stays where the Mode puts it'), 'warn'); return; }
        const x = order.slice();
        [x[a], x[b]] = [x[b], x[a]];
        order = x;
      };
      const draw = () => {
        list.textContent = '';
        const moved = order.filter((from, k) => from !== k + 1).length;
        const local = S.cams.some((c) => c && c.protocol === 'capture');
        // outside the recorder a camera is its channel's number (RTSP /chN, ONVIF profiles, a CMS's channels)
        hint.textContent = moved ? T.n(moved, '{0} channel in a new place: Apply saves the order. Clients that ask for a channel by number (RTSP, ONVIF, CMS) then get its new camera.', '{0} channels in a new place: Apply saves the order. Clients that ask for a channel by number (RTSP, ONVIF, CMS) then get its new camera.', moved)
          : T('Drag a channel onto another to trade places, or click one and then the other.{0}', local ? T(' Analog inputs (greyed) stay where the Mode puts them.') : '');
        hint.className = moved ? 'st-ok' : 'muted';
        order.forEach((from, k) => {
          const c = S.cams[from - 1] || {}, fixed = c.protocol === 'capture';
          const li = h('li' + (fixed ? '.fixed' : ''), { draggable: !fixed, style: k === sel ? { outline: '2px solid var(--vg-color-accent)' } : {} },
            h('b', String(k + 1)), h('span', c.protocol ? c.name || live(from - 1).title || 'CAM' + from : h('span.muted', T('Empty'))),
            from !== k + 1 && c.protocol ? h('span.muted', T('was {0}', from)) : null);
          li.ondragstart = () => { drag = k; };
          li.ondragover = (e) => { e.preventDefault(); };
          li.ondrop = (e) => {
            e.preventDefault();
            if (drag >= 0 && drag !== k) { trade(drag, k); sel = -1; }
            drag = -1;
            draw();
          };
          // a click picks a channel, the next trades with it; the same one again lets go
          li.onclick = () => {
            if (sel < 0) sel = k;
            else { trade(sel, k); sel = -1; }
            draw();
          };
          list.appendChild(li);
        });
      };
      draw();
      w.body.appendChild(h('div.acts', h('button', { type: 'button', on: { click: () => { order = [...Array(n).keys()].map((i) => i + 1); sel = -1; draw(); } } }, T('Reset')),
        h('button', { type: 'button', on: { click: w.close } }, T('Cancel')),
        h('button.primary', { type: 'button', on: { click: async () => {
          const r = await VG.api('POST', '/channels/order', { order });
          if (!r.ok) { VG.toast(T('Not changed: {0}', errText(r)), 'bad'); return; }
          w.close();
          await reload();
          VG.toast(T('Channels reordered: recordings and settings went with their cameras'), 'ok');
        } } }, T('Apply'))));
    }
    roBtn.onclick = reorder;

    S.cams = await VG.get('/config/cameras');
    drawChans();
    poll();
    const at = args && args[0] === 'add' ? Number(args[1]) : 0;
    if (at >= 1 && at <= nCh()) {
      const row = chBox.querySelectorAll('tbody tr')[at - 1];
      if (row) row.classList.add('target');
      manual(at - 1, null);
    }
    // #/camset/<n>/<tab> lands here: the window over this page
    if (args && args[0] === 'ipc') VG.camset(Number(args[1]) || 0, args[2], () => { if (/\/ipc\//.test(location.hash)) history.replaceState(null, '', '#/settings/camera/channels'); });
    await F.sectionPage('discovery', { inline: true })(setBox);
    const off = VG.on('status', () => { drawChans(); drawDevs(); });
    return () => { clearTimeout(timer); off(); };
  }

  // ---- IPC Settings (ui_camset.c): a camera's own settings, in a window over the page -------------------
  const DN = { auto: T('Auto'), day: T('Color'), night: T('B/W'), smart: T('Smart Alert'), white: T('Warm Light'), ir: T('Infrared'), plate: T('Licence plates') };
  const CODEC = { h264: 'H.264', 'h264+': 'H.264+', h265: 'H.265', 'h265+': 'H.265+', 'h265++': 'H.265++' };
  const BRM = { cbr: T('Constant (CBR)'), vbr: T('Variable (VBR)') };
  const PROF = { baseline: T('Baseline'), main: T('Main'), high: T('High') };
  const POS = { top_left: T('Top left'), top_right: T('Top right'), bottom_left: T('Bottom left'), bottom_right: T('Bottom right'), custom: T('Where the camera has it') };
  const AUTO = T('Auto'), OFF = T('Off'), ON = T('On');
  // The light's and the parameters' names and, a choice's, its words.
  const X = {
    white_light: [T('Warm Light'), { auto: AUTO, on: ON, timer: T('By time'), off: OFF, smart: T('Smart light'), mood: T('Mood light'), music: T('Music light') }], white_light_hours: [T('By time')],
    white_light_from: [T('On from')], white_light_to: [T('On until')], white_light_brightness: [T('Brightness')],
    white_light_seconds: [T('Stays on, s')], white_light_sensitivity: [T('Sensitivity')],
    backlight: [T('Backlight mode'), { off: OFF, on: ON, auto: AUTO, highlight: T('Highlights'), wdr: 'WDR' }], over_exposure_guard: [T('Overexposure guard')],
    highlight: [T('Highlight suppression')], ir_cut: [T('IR-cut filter'), { with_light: T('With the infrared light'), auto: AUTO }],
    ir_cut_swap: [T('IR-cut reversed')], day_night_threshold: [T('Switching threshold')], day_night_sensitivity: [T('Switching sensitivity')],
    day_night_switch: [T('Switching'), { auto: AUTO, day: T('Day'), night: T('Night'), timer: T('By time') }], day_from: [T('Day from')], day_to: [T('Day until')],
    special_night: [T('Special night mode')],
    exposure: [T('Shutter')], exposure_min: [T('Shortest')], exposure_max: [T('Longest')], exposure_level: [T('Exposure level')],
    exposure_sensitivity: [T('Exposure sensitivity')], metering: [T('Metering'), { average: T('Whole picture'), center: T('Center') }],
    auto_gain: [T('Auto gain (AGC)')], gain: [T('Gain')], slow_shutter: [T('Slow shutter'), { off: OFF, low: T('Low'), medium: T('Medium'), high: T('High') }],
    auto_iris: [T('Auto iris')], white_balance: [T('White balance'), { auto: AUTO, indoor: T('Indoor'), outdoor: T('Outdoor'), natural: T('Natural'), street: T('Street lamps') }],
    anti_flicker: [T('Anti-flicker')], noise_day: [T('By day')], noise_night: [T('By night')], defog: [T('Defog')], defog_level: [T('Defog level')],
    stabilise: [T('Stabilization')], lens_correction: [T('Lens correction')], low_light: [T('Low light mode')], corridor: [T('Corridor mode'), { off: OFF, corridor1: T('Corridor 1'), mirrored: T('Mirrored'), corridor2: T('Corridor 2') }],
    speaker_volume: [T('Speaker volume')],
    style: [T('Style'), { default: T('Default'), style1: T('Style 1'), style2: T('Style 2'), soft: T('Soft'), vivid: T('Vivid') }],
    lights: [T('Light'), { infrared: T('Infrared'), white: T('Warm Light'), smart: T('Smart Alert'), off: T('Off') }], wdr_strength: [T('WDR level')],
    mains: [T('Anti-flicker'), { off: OFF, '50hz': T('50 Hz'), '60hz': T('60 Hz') }], noise: [T('Level')],
  };
  const shutter = (us) => (!us ? AUTO : us >= 1e6 ? T('{0} s', Math.floor(us / 1e6)) : T('1/{0} s', Math.round(1e6 / us)));
  const QUAL = ['', T('Lowest'), T('Low'), T('Medium'), T('Good'), T('High'), T('Best')];
  const fpsList = (min, max) => max - min < 60 ? Array.from({ length: max - min + 1 }, (_, i) => min + i)
    : [1, 2, 3, 5, 6, 8, 10, 12, 15, 18, 20, 25, 30, 40, 50, 60, 90, 100, 120].filter((f) => f >= min && f <= max);
  const resNames = (r) => { const m = {}; if (r) r.options.forEach((o, i) => { const n = (r.names || [])[i]; m[o] = n && n !== o ? o + ' (' + n + ')' : o; }); return m; };
  // Encode: what a choice leaves of the others, by the rules the camera's
  // answer came with (the core's camset_enc.c, which checks them again):
  // C() its answer, W() what is changed of it, by part.
  function rules(C, W) {
    const src = (part) => { const c = C(); return (c && (/^(main|sub)$/.test(part) ? c.encoding : c)[part]) || {}; };
    const now = (part, k) => { const s = src(part)[k], w = W()[part]; return k in w ? w[k] : s && s.value; };
    const px = (p, o) => { const r = src(p).resolution, m = /^(\d+)x(\d+)$/.exec(o); return r && (r.names || [])[r.options.indexOf(o)] === 'D1' ? 720 * 576 : m ? m[1] * m[2] : 0; };
    const fpsMax = (p) => {
      const o = p === 'main' ? 'sub' : 'main', r = src(p).fps, w = C().encoding.power, one = px(p, now(p, 'resolution'));
      if (!w || !one) return r.max;
      const other = src(o).fps && now(o, 'enabled') !== false ? px(o, now(o, 'resolution')) * now(o, 'fps') : 0;
      return Math.min(r.max, Math.max(r.min, Math.floor((w - other) / one)));
    };
    const rate = (p) => {
      const v = C().encoding.vbr, t = v && v.rates[now(p, 'resolution')], f = now(p, 'fps'), g = now(p, 'gop'), r = src(p).bitrate;
      if (!t || !r || !(f > 0) || !(g > 0) || now(p, 'bitrate_mode') !== 'vbr') return null;
      let b = t[now(p, 'quality') - 1];
      if (!b) return null;
      if (/^h265/.test(now(p, 'codec'))) b = Math.floor(b * v.h265_pct / 100);
      return Math.min(r.max, Math.max(r.min, Math.floor(b * (g * f + v.i_frame) / (g * v.fps + v.i_frame))));
    };
    // The sub-stream's resolutions the main one leaves; null: any.
    const subRes = () => { const r = src('sub').resolution, w = r && r.with_main; return w ? w[now('main', 'resolution')] || r.options : null; };
    // `part` was changed: put(part, k, v) what that moves. subRes's answer.
    const fit = (part, put) => {
      const e = C().encoding, ok = subRes();
      if (ok) {
        const r = now('sub', 'resolution'), d = (o) => Math.abs(px('sub', o) - px('sub', r));
        if (!ok.includes(r)) put('sub', 'resolution', ok.slice().sort((a, b) => d(a) - d(b))[0]);
      }
      const both = [part, part === 'main' ? 'sub' : 'main'].filter((p) => e[p] && e[p].fps);
      both.forEach((p) => { if (now(p, 'enabled') === false) return; const m = fpsMax(p), f = now(p, 'fps'); if (f > m || !(f > 0)) put(p, 'fps', f > 0 ? m : Math.min(m, 25)); });
      both.forEach((p) => { const b = rate(p), w = W()[p]; if (b != null) put(p, 'bitrate', ['codec', 'resolution', 'fps', 'gop', 'quality', 'bitrate_mode'].some((k) => k in w && !(k === 'codec' && w[k].replace(/\++$/, '') === src(p)[k].value.replace(/\++$/, ''))) ? b : src(p).bitrate.value); });
      return ok;
    };
    return { src, now, fpsMax, rate, fit, subRes };
  }

  // IPC Settings > All channels: every camera's Encode, or its Light, a
  // camera a row (the screen's ui_camset_all.c). What is chosen in the first
  // row goes to every camera that offers it; Save writes those that changed.
  const LIGHT_COLS = [['image', 'day_night', T('Mode')], ...['day_night_switch', 'day_night_sensitivity', 'white_light', 'white_light_brightness', 'white_light_seconds', 'white_light_sensitivity', 'backlight'].map((k) => ['light', k, X[k][0]])];
  const ENC_COLS = [['codec', T('Codec')], ['resolution', T('Resolution')], ['fps', T('Frame rate')], ['bitrate_mode', T('Bitrate mode')], ['quality', T('Quality')], ['bitrate', T('Bitrate, kbit/s')], ['gop', T('GOP, s')], ['audio', T('Sound')]];
  const AT_ONCE = 4;                                    // cameras asked side by side
  function allChannels(light, cams, name, onclose) {
    let gone = false, st = 'main', saving = false, wrote = false;
    const left = () => w.close();
    window.addEventListener('hashchange', left);
    const w = win((light ? T('Light') : T('Encode')) + ': ' + T('All channels'), { cls: 'ipcall', modal: true, onclose: () => { gone = true; window.removeEventListener('hashchange', left); onclose(wrote); } });
    const cols = () => (light ? LIGHT_COLS : ENC_COLS.map(([k, t]) => [st, k, t]));
    const none = () => ({ image: {}, light: {}, main: {}, sub: {} });
    const rows = cams.map((x) => { const r = { n: x.n, name: name(x), cam: null, err: '', busy: '', bad: '', ok: false, pick: none(), want: none(), tr: h('tr') }; r.R = rules(() => r.cam, () => r.want); return r; });
    const sixQ = (s) => s.min === 1 && s.max === 6;
    const WORDS = { codec: CODEC, bitrate_mode: { cbr: 'CBR', vbr: 'VBR' }, day_night: DN };
    // a GOP in frames is told in seconds
    const secs = (r, p) => { const g = r.R.src(p).gop; return g && g.unit === 's' ? 1 : Number(r.R.now(p, 'fps')) || 25; };
    const val = (r, p, k) => { const v = r.R.now(p, k); return k === 'gop' && v != null ? Math.round(v * 10 / secs(r, p)) / 10 : v; };
    const word = (r, p, k, v) => { const s = r && r.R.src(p)[k];
      if (typeof v === 'boolean') return v ? T('On') : OFF;
      if (k === 'quality' && (!s || sixQ(s))) return QUAL[v] || String(v);
      const m = WORDS[k] || (X[k] && X[k][1]);
      return (m && m[v]) || (v == null ? '-' : String(v)); };
    const dead = (r, p, k) => {
      if (light) { if (k !== 'day_night_sensitivity') return false; const sw = r.R.now('light', 'day_night_switch');
        return (sw != null && sw !== 'auto') || (r.R.now('light', 'day_night_threshold') != null && !['smart', 'white', 'ir', 'plate'].includes(r.R.now('image', 'day_night'))); }
      if (r.R.now(p, 'enabled') === false) return true;
      return k === 'bitrate' ? r.R.rate(p) != null : k === 'quality' && !!r.cam.encoding.vbr && r.R.now(p, 'bitrate_mode') === 'cbr';
    };
    const choices = (r, p, k) => {
      const s = r.R.src(p)[k];
      if (!s) return [];
      if (k === 'resolution') return (p === 'sub' && r.R.subRes()) || s.options;
      if (s.options) return s.options;
      if (typeof s.value === 'boolean') return [false, true];
      const within = (l) => l.filter((v) => v >= s.min && v <= s.max);
      if (k === 'fps') return fpsList(s.min, r.R.fpsMax(p));
      if (k === 'bitrate') return within([128, 256, 384, 512, 768, 1024, 1536, 2048, 2560, 3072, 4096, 5120, 6144, 8192, 10240, 12288, 16384]);
      if (k === 'white_light_seconds') return within([5, 10, 15, 20, 30, 45, 60, 90, 120, 180, 300, 600]);
      if (k === 'gop') { const n = secs(r, p); return [1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12].filter((v) => v * n >= s.min && v * n <= s.max); }
      if (s.max - s.min <= 30) return fpsList(s.min, s.max);
      const l = [], step = Math.ceil((s.max - s.min) / 10);
      for (let v = s.min; v < s.max; v += step) l.push(v);
      return [...l, s.max];
    };
    // What was chosen, over what the camera has: what it does not offer
    // left as it is, a number as near as it can.
    const put = (r) => (p, k, v) => { if (v === r.R.src(p)[k].value) delete r.want[p][k]; else r.want[p][k] = v; };
    function workOut(r) {
      r.want = none();
      if (!r.cam) return;
      const all = light ? LIGHT_COLS : ['main', 'sub'].flatMap((p) => ENC_COLS.map(([k]) => [p, k]));
      all.forEach(([p, k]) => {
        const s = r.R.src(p)[k];
        let v = r.pick[p][k];
        if (v === undefined || !s || (!light && r.R.now(p, 'enabled') === false)) return;
        if (k === 'resolution' || s.options) { if (!(k === 'resolution' ? choices(r, p, k) : s.options).includes(v)) return; }
        else if (typeof v === 'number') {
          if (k === 'quality' && sixQ(s) && v > 6) return;
          v = Math.min(s.max, Math.max(s.min, k === 'gop' ? Math.round(v * secs(r, p)) : v));
        }
        put(r)(p, k, v);
        if (!light) r.R.fit(p, put(r));
      });
    }
    const some = (w) => Object.values(w).some((o) => Object.keys(o).length);
    const changed = (r) => some(r.want), waits = (r) => !r.cam && r.busy === 'read' && some(r.pick);
    const line = h('span.muted.grow'), note = h('p.st-warn.hidden'), head = h('tr'), all = h('tr.all'), body = h('tbody');
    const tabs = light ? [] : [['main', T('Main stream')], ['sub', T('Sub-stream')]].map(([k, t]) => h('button', { type: 'button', on: { click: () => { st = k; draw(); } } }, t));
    const save = h('button.primary', { type: 'button', on: { click: write } }, icon('floppy'), T(' Save'));
    function cell(r, p, k) {
      const s = r.R.src(p)[k];
      if (!s) return h('span.muted', '-');
      const v = val(r, p, k), l = choices(r, p, k), names = k === 'resolution' ? resNames(s) : {};
      const c = h('select', { title: 'CAM' + r.n, disabled: !!saving || dead(r, p, k) }, (v == null || !l.includes(v) ? [v, ...l] : l).map((o) => h('option', { value: String(o) }, names[o] || word(r, p, k, o))));
      c.value = String(v);
      c.className = k in r.want[p] ? 'chg' : '';
      c.onchange = () => { const o = l.find((x) => String(x) === c.value); if (o === undefined) return; r.pick[p][k] = o; r.bad = ''; r.ok = false; workOut(r); drawRow(r); drawAll(); state(); };
      return c;
    }
    function drawRow(r) {
      r.tr.textContent = '';
      r.tr.appendChild(h('th', { title: r.err ? r.name + ': ' + r.err : r.name }, r.name));
      if (!r.cam && !r.err) r.tr.appendChild(h('td.muted', { colspan: cols().length }, T('Reading...')));
      else if (!r.cam) cols().forEach(() => r.tr.appendChild(h('td', h('span.muted', '-'))));
      else cols().forEach(([p, k]) => r.tr.appendChild(h('td', cell(r, p, k))));
      r.tr.appendChild(h('td.mark' + (r.bad ? '.st-warn' : r.ok ? '.st-ok' : ''), { title: r.bad }, r.busy === 'write' ? icon('refresh') : r.bad ? '⚠' : r.ok ? '✓' : ''));
    }
    function drawAll() {
      all.textContent = '';
      all.appendChild(h('th', T('To all')));
      cols().forEach(([p, k]) => {
        const m = new Map();
        rows.forEach((r) => { if (!r.cam || !r.R.src(p)[k] || dead(r, p, k)) return; const names = k === 'resolution' ? resNames(r.R.src(p)[k]) : {}; choices(r, p, k).forEach((v) => { if (!m.has(v)) m.set(v, names[v] || word(r, p, k, v)); }); });
        const area = (v) => { const x = /^(\d+)x(\d+)/.exec(v); return x ? x[1] * x[2] : 0; }, order = Object.keys(WORDS[k] || (X[k] && X[k][1]) || {});
        const l = [...m.keys()].sort((a, b) => (typeof a === 'number' ? a - b : k === 'resolution' ? area(b) - area(a) : order.indexOf(a) - order.indexOf(b)));
        const c = h('select', { title: T('To all'), disabled: saving || !l.length }, h('option', { value: '' }, '-'), l.map((v) => h('option', { value: String(v) }, m.get(v))));
        c.onchange = () => { const v = l.find((x) => String(x) === c.value); if (v === undefined) return; rows.forEach((r) => { r.pick[p][k] = v; r.bad = ''; r.ok = false; workOut(r); }); draw(); };
        all.appendChild(h('td', c));
      });
      all.appendChild(h('td.mark'));
    }
    function state() {
      const wr = rows.some((r) => r.busy === 'write'), rd = rows.some((r) => r.busy === 'read');
      line.textContent = wr ? T('Writing to the cameras...') : rd ? T('Reading the cameras...') : '';
      save.disabled = saving || !rows.some((r) => changed(r) || waits(r));
      const bad = rows.filter((r) => r.bad || r.note);
      note.textContent = bad.map((r) => 'CAM' + r.n + ': ' + (r.bad || r.note)).join('\n');
      note.classList.toggle('hidden', !bad.length);
    }
    function draw() {
      tabs.forEach((b, i) => b.classList.toggle('on', (i ? 'sub' : 'main') === st));
      head.textContent = '';
      head.append(h('th'), ...cols().map((c) => h('th', c[2])), h('th'));
      rows.forEach(drawRow);
      drawAll();
      state();
    }
    const each = async (list, fn) => { let i = 0; await Promise.all(Array.from({ length: AT_ONCE }, async () => { while (i < list.length && !gone) await fn(list[i++]); })); };
    const took = (r, d) => { const was = JSON.stringify(r.cam && [r.cam.encoding, r.cam.light, r.cam.image]); r.cam = d; r.err = ''; workOut(r); return JSON.stringify([d.encoding, d.light, d.image]) !== was; };
    async function read(r, cached) {
      const q = await VG.api('GET', '/channels/' + r.n + '/camera' + (cached ? '?cached=1' : ''));
      if (gone || r.busy === 'write' || r.wrote) return;
      const good = q.ok && q.data.state === 'ready';
      if (cached && !good) return;
      if (!cached) r.busy = '';
      if (good) { if (took(r, q.data)) { drawRow(r); drawAll(); } }
      else if (!r.cam) { r.err = q.ok ? (q.data.state === 'none' ? T('The camera has no settings vigil can set: {0}', q.data.error) : T('The camera cannot be read: {0}', q.data.error || q.data.state)) : errText(q); drawRow(r); }
      state();
    }
    async function write() {
      if (saving) return;
      const list = rows.filter(changed);
      // what it can do is not known yet: said, not left out in silence
      const unread = rows.filter(waits);
      unread.forEach((r) => { r.bad = T('Not written: its settings are not read yet'); });
      if (!list.length && !unread.length) return;
      saving = wrote = true;
      list.forEach((r) => { r.busy = 'write'; r.wrote = true; r.bad = r.note = ''; r.ok = false; });
      draw();
      // what was chosen goes out even when the window is closed meanwhile
      let i = 0;
      await Promise.all(Array.from({ length: AT_ONCE }, async () => { while (i < list.length) {
        const r = list[i++], b = {};
        ['image', 'light'].forEach((p) => { if (Object.keys(r.want[p]).length) b[p] = r.want[p]; });
        ['main', 'sub'].forEach((p) => { if (Object.keys(r.want[p]).length) (b.encoding = b.encoding || {})[p] = r.want[p]; });
        const q = await VG.api('PUT', '/channels/' + r.n + '/camera?cached=1', b), d = q.data || {};
        r.busy = '';
        if (!q.ok) r.bad = errText(q);
        else if (d.state !== 'ready') r.bad = T('Not written: {0}', d.error || T('the camera refused'));
        else {
          r.bad = (d.refused || []).length ? T('The camera refused: {0}', d.refused.join('; ')) : d.verified === false && d.mismatch ? T('{0}It reads back otherwise: {1}', '', d.mismatch) : '';
          r.note = d.restarting ? T('The camera restarts now') : '';
          r.pick = none();
          took(r, d);
        }
        r.ok = !r.bad;
        if (!gone) { drawRow(r); state(); }
      } }));
      saving = false;
      const bad = [...list, ...unread].filter((r) => r.bad).length;
      if (!bad) { VG.toast(T.n(list.length, 'Written to {0} camera and read back', 'Written to {0} cameras and read back', list.length), 'ok'); w.close(); return; }
      VG.toast(T.n(bad, '{0} camera did not take all of it', '{0} cameras did not take all of it', bad), 'warn');
      if (!gone) draw();
    }
    w.body.append(light ? '' : h('div.bar', tabs), h('div.scroll', h('table', h('thead', head, all), body)), note,
      h('div.acts', line, h('button', { type: 'button', on: { click: w.close } }, T('Cancel')), save));
    rows.forEach((r) => { r.busy = 'read'; body.appendChild(r.tr); });
    draw();
    each(rows, (r) => read(r, true)).then(() => each(rows, (r) => read(r, false)));
  }

  const TABS = [['encode', T('Encode'), 'gauge'], ['light', T('Light'), 'bulb'], ['image', T('Image'), 'aperture'],
    ['osd', 'OSD', 'clock'], ['masks', T('Privacy masks'), 'eye-off'], ['roi', T('ROI'), 'focus'], ['detection', T('Detection'), 'cctv'], ['maintenance', T('Maintenance'), 'stethoscope'], ['info', T('Info'), 'info']];
  const LOG_PAGE = 50;

  // Channel `ch`'s (0: the first camera's) at `tab`; onclose once it is closed.
  VG.camset = async function (ch, tab, onclose) {
    if (!VG.can('cameras')) { VG.toast(T('Changing a camera\'s settings needs the cameras permission'), 'warn'); if (onclose) onclose(); return; }
    const at = location.hash, cfg = await VG.get('/config/cameras');
    if (location.hash !== at) return;                   // another page meanwhile
    const titles = {};
    ((VG.status && VG.status.channels) || []).forEach((c) => { titles[c.camera] = c.title; });
    const cams = cfg.map((c, i) => ({ n: i + 1, c })).filter((x) => x.c.protocol && x.c.protocol !== 'capture' && !VG.lacks(x.n, 'camset'));
    if (!cams.length) { VG.toast(T('No cameras yet'), 'warn'); if (onclose) onclose(); return; }
    if (!cams.some((x) => x.n === ch)) ch = cams[0].n;
    if (tab === 'params') tab = 'image';                // its name before
    if (!TABS.some((t) => t[0] === tab)) tab = 'encode';

    let gone = false, stop = null, unlive = null;
    const left = () => w.close();                       // the browser's Back: another page
    const w = win(T('IPC Settings'), { cls: 'ipc', modal: true, onescape: async () => { if (await leave()) w.close(); }, onclose: () => {
      gone = true;
      if (stop) stop();
      if (unlive) unlive();
      window.removeEventListener('hashchange', left);
      if (onclose) onclose();
    } });
    window.addEventListener('hashchange', left);
    const pick = h('select', { title: T('Camera') }, cams.map((x) => h('option', { value: x.n }, VG.chanName(x.n, x.c.name || titles[x.n]))));
    const again = h('button.icon-btn', { type: 'button', title: T('Read again') }, icon('refresh'));
    const on = cams.filter((x) => x.c.enabled !== false);   // one switched off is not in the table
    const every = h('button', { type: 'button', on: { click: async () => {
      if (!await leave() || gone) return;
      allChannels(tab === 'light', on, (x) => VG.chanName(x.n, x.c.name || titles[x.n]),
        (wrote) => { if (wrote && !gone) { ++writes; seen = {}; show(tab); } });
    } } }, T('All channels'));
    const line = h('span.muted.grow');
    const aside = h('aside'), pane = h('div.pane');
    // Its sub-stream, live, whichever tab is shown.
    const pic = h('div.pic'), eye = VG.can('live') ? h('div.live1', pic) : null;
    let picCh = 0;
    w.box.textContent = '';
    w.box.appendChild(h('div.set', h('div.shead', h('h3', T('IPC Settings')), pick, again, every, line,
      h('button.icon-btn.x', { type: 'button', title: T('Close'), on: { click: async () => { if (await leave()) w.close(); } } }, icon('x'))), aside, eye, pane));

    // The tab shown: what it changed (asked about before it is left) and
    // its reading again. A newer one makes an older's answers late: `my`.
    let gen = 0, dirty = null, reread = null;
    // What was read of the camera, for every tab: shown at once, and read
    // again under it when it is older than FRESH.
    const FRESH = 60000;
    let seen = {}, writes = 0;
    const keepSeen = (k, d) => { if (seen.ch !== ch) seen = { ch }; seen[k] = { d, t: Date.now() }; };
    const lastSeen = (k) => (seen.ch === ch && seen[k]) || null;
    const leave = async () => !(dirty && dirty()) || VG.ask({ title: T('Discard the changes?'), yes: T('Discard') });
    const busy = (t, under) => { line.textContent = t || ''; again.disabled = !!t; pick.disabled = !!t && !under; };   // `under`: what is shown can be used meanwhile
    function show(t) {
      tab = t;
      ++gen;
      if (stop) stop();
      stop = dirty = reread = null;
      busy('');
      line.className = 'muted grow';
      pick.value = ch;
      every.classList.toggle('hidden', (tab !== 'encode' && tab !== 'light') || !on.length);
      if (eye && picCh !== ch) {
        if (unlive) unlive();
        picCh = ch;
        unlive = VG.liveOne(pic, ch);
      }
      aside.textContent = pane.textContent = '';
      TABS.forEach(([id, name, ic]) => {
        const b = h('a', { href: '#', on: { click: async (e) => { e.preventDefault(); if (id !== tab && await leave() && !gone) show(id); } } }, icon(ic), h('span', name));
        aside.appendChild(b);
        if (id === tab) { b.classList.add('cur'); b.setAttribute('aria-current', 'page'); if (window.innerWidth <= 720) b.scrollIntoView({ inline: 'center', block: 'nearest' }); }
      });
      if (tab === 'detection') {
        const my = gen;
        VG.aiDetPage(pane, ch, (t) => { if (my === gen && !gone) busy(t); }).then((r) => {
          if (!r) return;
          if (my === gen && !gone) { stop = r.stop; dirty = r.dirty; reread = r.reread; } else r.stop();
        });
      } else if (tab === 'maintenance') maintTab(gen);
      else if (tab === 'info') infoTab(gen);
      else setTab(gen);
    }
    again.onclick = async () => { if (reread && await leave()) reread(); };
    pick.onchange = async () => {
      const to = Number(pick.value);
      pick.value = ch;
      if (await leave()) { ch = to; show(tab); }
    };
    const get = async (my, what) => {
      busy(T('Asking the camera...'));
      const r = await VG.api('GET', '/channels/' + ch + '/camera/' + what);
      if (my !== gen || gone) return null;
      busy('');
      return r;
    };
    const cols = (...c) => h('div.cols', c.map((secs) => h('div', secs)));
    const sec = (title, rows) => { const r = rows.filter(Boolean); return r.length ? [h('h4', title), h('div.panel', r)] : []; };

    function setTab(my) {
      const result = h('p.hidden'), body = h('div');
      pane.appendChild(result);
      pane.appendChild(body);
      const showResult = (t, bad) => { result.textContent = t; result.className = !t ? 'hidden' : bad ? 'st-warn' : 'muted'; };
      // What changed, by part; the encoding's by stream.
      let cam = null, want, els, sent = null, more = false;
      const none = () => ({ image: {}, light: {}, params: {}, osd: {}, texts: {}, masks: {}, roi: {}, main: {}, sub: {} });
      const reset = () => { want = none(); els = {}; };
      reset();
      // what a write under way asked for is the camera's already
      const taken = (p, k) => sent && k in sent[p] && Object.is(sent[p][k], want[p][k]);
      const changed = dirty = () => Object.keys(want).some((p) => Object.keys(want[p]).some((k) => !taken(p, k)));
      // Its main stream over the Mode's largest picture (the screen's note):
      // shown from the sub-stream; the sizes that fit.
      let capped = null;
      if (tab === 'encode') {
        Promise.all([VG.api('GET', '/status'), VG.api('GET', '/system/mode')]).then(([st, md]) => {
          const c = st.ok && (st.data.channels || []).find((x) => x.camera === ch);
          const n = md.ok && md.data.nvr;
          const r = n && n.resolutions.find((x) => x.key === n.max_res);
          // drawn again only while nothing was changed on the page: a redraw drops the edits
          if (my === gen && c && c.main_capped && r && c.streams && c.streams[0]) { capped = { r, w: c.streams[0].width, h: c.streams[0].height }; if (!changed()) draw(); }
        });
      }
      const { src, now, fpsMax, rate, fit } = rules(() => cam, () => want);
      // What has no effect as the others stand cannot be changed.
      const sync = () => {
        const dead = (part, k, on) => { if (els[part + '.' + k]) els[part + '.' + k].disabled = on; };
        const wl = now('light', 'white_light'), sh = now('params', 'exposure');
        ['white_light_from', 'white_light_to'].forEach((k) => dead('light', k, wl !== 'timer' && !now('light', 'white_light_hours')));
        // when it switches is the camera's: the sensitivity in the modes with
        // lights, the threshold in the others
        const sw = now('light', 'day_night_switch'), fixed = sw != null && sw !== 'auto', lights = ['smart', 'white', 'ir', 'plate'].includes(now('image', 'day_night'));
        ['day_from', 'day_to'].forEach((k) => dead('light', k, sw !== 'timer'));
        dead('light', 'day_night_sensitivity', fixed || (now('light', 'day_night_threshold') != null && !lights));
        dead('light', 'day_night_threshold', fixed || (now('light', 'day_night_sensitivity') != null && lights));
        ['exposure_min', 'exposure_max'].forEach((k) => dead('params', k, sh > 0));
        // a level that is one of the backlight modes'
        const bl = now('light', 'backlight'), blm = (src('light').backlight || {}).options || [];
        dead('light', 'highlight', blm.includes('highlight') && bl !== 'highlight');
        dead('light', 'wdr_strength', bl !== 'wdr');
        dead('params', 'defog_level', now('params', 'defog') === false);
        dead('image', 'wdr_level', now('image', 'wdr') === false);
        if (tab === 'encode' && cam && cam.encoding) ['main', 'sub'].forEach((p) => {
          const e = cam.encoding[p]; if (!e) return;
          const on = now(p, 'enabled') !== false, vbr = now(p, 'bitrate_mode');
          Object.keys(e).forEach((k) => dead(p, k, !on));
          dead(p, 'enabled', !!(e.enabled && e.enabled.fixed));
          dead(p, 'bitrate', !on || rate(p) != null);
          dead(p, 'quality', !on || !!(cam.encoding.vbr && vbr === 'cbr'));
        });
      };
      function encFit(part) {
        const e = cam.encoding, put = (p, k, v) => { if (v === src(p)[k].value) delete want[p][k]; else want[p][k] = v; const el = els[p + '.' + k]; if (el) el.value = v; };
        const fill = (p, k, list, words) => { const el = els[p + '.' + k], v = now(p, k); el.textContent = '';
          list.forEach((o) => el.appendChild(h('option', { value: o }, (words && words[o]) || o))); el.value = v; };
        const ok = fit(part, put);
        if (ok) fill('sub', 'resolution', ok, resNames(e.sub.resolution));
        ['main', 'sub'].filter((p) => e[p] && e[p].fps).forEach((p) => { const l = fpsList(e[p].fps.min, fpsMax(p)), f = now(p, 'fps'); fill(p, 'fps', l.includes(f) ? l : [f, ...l]); });
      }
      // Setting `k` of `s0` (its part's JSON), kept in want[part].
      const ctl = (s0, part, k, label, words) => {
        const s = (s0 || {})[k];
        if (!s) return null;
        const val = now(part, k), set = (v) => { if (v === src(part)[k].value && !(sent && k in sent[part])) delete want[part][k]; else want[part][k] = v; if (tab === 'encode') encFit(part); sync(); };
        let c;
        if (s.options) {
          const num = typeof s.options[0] === 'number';
          c = h('select', s.options.map((o) => h('option', { value: o, disabled: o === 'custom' }, s.unit === 'us' ? shutter(o) : (words && words[o]) || o)));
          if (val == null || !s.options.includes(val)) c.insertBefore(h('option', { value: '', disabled: true }, '-'), c.firstChild);
          c.value = val == null ? '' : val;
          c.onchange = () => set(num ? Number(c.value) : c.value);
        } else if (typeof s.value === 'boolean') {
          c = h('input.switch', { type: 'checkbox' });
          c.checked = val;
          c.onchange = () => set(c.checked);
        } else if (/^(white_light|day)_(from|to)$/.test(k)) {
          c = VG.fmt.timeField(F0(val));
          c.oninput = () => { const t = c.seconds; set(t == null ? NaN : String(Math.floor(t / 3600)).padStart(2, '0') + ':' + String(Math.floor(t / 60) % 60).padStart(2, '0')); };
        } else if (typeof s.value === 'string') {
          c = h('input', { value: val, maxlength: s.max_length || 31 });
          c.oninput = () => set(c.value);
        } else if (['brightness', 'contrast', 'saturation', 'sharpness', 'hue', 'gain', 'speaker_volume'].includes(k)) {
          const v = h('span.num', String(val));
          c = h('input', { type: 'range', min: s.min, max: s.max, value: val, title: label });
          c.oninput = () => { v.textContent = c.value; set(Number(c.value)); };
          els[part + '.' + k] = c;
          return F.row(label, h('span.inl.slide', c, v));
        } else {
          c = h('input', { type: 'number', min: s.min, max: s.max, value: val });
          c.oninput = () => set(Number(c.value));
        }
        els[part + '.' + k] = c;
        return F.row(label, h('span.inl', c, typeof s.value === 'number' && s.min != null ? h('span.muted', s.min + '..' + s.max) : null));
      };
      // A list (the texts, the areas) is one setting, always the whole of it.
      const same = (a, b) => JSON.stringify(a) === JSON.stringify(b);
      const listOf = (p, k) => want[p][k] || src(p)[k] || [];
      const setList = (p, k, v) => { if (same(v, src(p)[k]) && !(sent && k in sent[p])) delete want[p][k]; else want[p][k] = v; };
      function textRows() {
        const t = cam.texts;
        if (!t) return [];
        const have = listOf('texts', 'lines'), rows = [];
        const take = () => setList('texts', 'lines', rows.map(([i, s]) => ({ text: i.value, position: s.value })).filter((l) => l.text));
        return Array.from({ length: t.max }, (_, i) => {
          const l = have[i] || { text: '', position: t.positions[0] };
          const inp = h('input', { value: l.text, maxlength: t.max_length, on: { input: () => take() } });
          const pos = h('select', { title: T('Position'), on: { change: () => take() } }, [...new Set([...t.positions, l.position])].map((o) => h('option', { value: o }, POS[o] || o)));
          pos.value = l.position;
          rows.push([inp, pos]);
          return F.row(T('Line {0}', i + 1), h('span.inl.two', inp, pos));
        });
      }
      // The camera's picture, asked for once, for what is drawn on it.
      let shot = null, paintShot = null;
      async function getShot() {
        shot = false;
        const q = await VG.raw('GET', '/channels/' + ch + '/snapshot.jpg');
        if (my !== gen || gone) return;
        const im = new Image(), u = q && q.ok ? URL.createObjectURL(await q.blob()) : null;
        im.onload = () => { shot = im; URL.revokeObjectURL(u); if (paintShot) paintShot(); };
        if (u) im.src = u; else { shot = 'none'; if (paintShot) paintShot(); }
      }
      // Rectangles on it (the screen's ui_areas.c): a drag over the free
      // picture makes one, of one moves it, of its corner sizes it.
      function areaEditor(part) {
        const o = cam[part], cv = h('canvas.ai-cv', { width: 1280, height: 720 }), W = cv.width, H = cv.height, U = 2, lv = o.level, LEAST = 0.01;
        let sel = -1, drag = null;
        const all = () => listOf(part, 'areas'), put = (l) => setList(part, 'areas', l);
        const css = (n) => getComputedStyle(document.documentElement).getPropertyValue(n).trim();
        const count = h('span.pos'), del = h('button', { type: 'button', on: { click: () => { put(all().filter((_, i) => i !== sel)); sel = -1; paint(); } } }, icon('trash'), ' ', T('Delete'));
        const clear = h('button', { type: 'button', on: { click: () => { put([]); sel = -1; paint(); } } }, T('Delete all'));
        const level = lv && h('input', { type: 'number', min: lv.min, max: lv.max, on: { input: () => {
          const v = Math.round(Number(level.value));
          if (sel >= 0 && level.value !== '' && v >= lv.min && v <= lv.max) { put(all().map((a, i) => (i === sel ? Object.assign({}, a, { level: v }) : a))); paint(true); } } } });
        const corners = (a) => [[a.x, a.y], [a.x + a.width, a.y], [a.x, a.y + a.height], [a.x + a.width, a.y + a.height]];
        function paint(typing) {
          const x = cv.getContext('2d'), l = all();
          x.fillStyle = '#111';
          x.fillRect(0, 0, W, H);
          if (shot && shot !== 'none') x.drawImage(shot, 0, 0, W, H);
          else { x.fillStyle = '#888'; x.font = 14 * U + 'px sans-serif';
            x.fillText(shot ? T('No picture from this camera: the areas are drawn on the whole frame.') : T('Getting the camera\'s picture...'), 12 * U, 22 * U); }
          x.font = 'bold ' + 14 * U + 'px sans-serif';
          l.forEach((a, i) => {
            const c = i === sel ? css('--vg-color-accent') : part === 'masks' ? '#fff' : css('--vg-color-ok'), r = [a.x * W, a.y * H, a.width * W, a.height * H];
            x.globalAlpha = part === 'masks' ? 0.8 : 0.2;
            x.fillStyle = part === 'masks' ? '#000' : c;
            x.fillRect(...r);
            x.globalAlpha = 1;
            x.lineWidth = (i === sel ? 3 : 2) * U;
            x.strokeStyle = c;
            x.strokeRect(...r);
            x.fillStyle = '#fff';
            x.fillText(lv ? i + 1 + ': ' + a.level : i + 1, r[0] + 8 * U, r[1] + 20 * U);
            x.fillStyle = c;
            if (i === sel) corners(a).forEach((p) => { x.beginPath(); x.arc(p[0] * W, p[1] * H, 6 * U, 0, 7); x.fill(); });
          });
          count.textContent = T('{0} of {1}', l.length, o.max);
          del.disabled = sel < 0;
          clear.disabled = !l.length;
          if (level) { level.disabled = sel < 0; if (!typing) level.value = sel < 0 ? '' : l[sel].level; }
        }
        const lim = (v, a, b) => Math.max(a, Math.min(b, v));
        const at = (e) => { const b = cv.getBoundingClientRect(); return [lim((e.clientX - b.left) / b.width, 0, 1), lim((e.clientY - b.top) / b.height, 0, 1)]; };
        const corner = (a, p) => corners(a).findIndex((q) => Math.hypot((p[0] - q[0]) * W, (p[1] - q[1]) * H) < 14 * U);
        cv.onpointerdown = (e) => {
          if (e.button) return;
          try { cv.setPointerCapture(e.pointerId); } catch (err) { /* an old browser */ }
          const p = at(e), l = all();
          let hit = sel >= 0 && corner(l[sel], p) >= 0 ? sel : -1;        // the picked one's corners first
          for (let i = l.length - 1; i >= 0 && hit < 0; --i) { const a = l[i]; if (corner(a, p) >= 0 || (p[0] >= a.x && p[0] <= a.x + a.width && p[1] >= a.y && p[1] <= a.y + a.height)) hit = i; }
          sel = hit;
          drag = null;
          if (hit >= 0) {
            const a = l[hit], c = corner(a, p);
            drag = c < 0 ? { from: p, was: a } : { fix: [c & 1 ? a.x : a.x + a.width, c & 2 ? a.y : a.y + a.height] };
          } else if (l.length < o.max) {
            sel = l.length;
            put([...l, Object.assign({ x: p[0], y: p[1], width: 0, height: 0 }, lv ? { level: Math.floor((lv.min + lv.max + 1) / 2) } : {})]);
            drag = { fix: p, made: true };
          }
          paint();
        };
        cv.onpointermove = (e) => {
          if (!drag) return;
          const p = at(e), a = Object.assign({}, all()[sel]);
          if (drag.was) { a.x = lim(drag.was.x + p[0] - drag.from[0], 0, 1 - a.width); a.y = lim(drag.was.y + p[1] - drag.from[1], 0, 1 - a.height); }
          else {
            a.width = Math.max(LEAST, Math.abs(p[0] - drag.fix[0]));
            a.height = Math.max(LEAST, Math.abs(p[1] - drag.fix[1]));
            a.x = Math.min(p[0], drag.fix[0], 1 - a.width);
            a.y = Math.min(p[1], drag.fix[1], 1 - a.height);
          }
          put(all().map((b, i) => (i === sel ? a : b)));
          paint();
        };
        cv.onpointerup = cv.onpointercancel = () => {
          const a = all()[sel];
          if (drag && drag.made && a && (a.width < 0.02 || a.height < 0.02)) { put(all().slice(0, -1)); sel = -1; }     // a slip
          drag = null;
          paint();
        };
        paintShot = () => paint(true);
        if (shot === null) getShot();
        paint();
        return h('div.ai-det.areas', h('div.ai-draw', h('div.bar', h('div.tools', count, del, clear, lv ? h('span.inl', T('Level'), level, h('span.muted', lv.min + '..' + lv.max)) : null)),
          cv, h('p.muted', T('Drag over the picture to add an area; drag one to move it, its corner to size it.'))));
      }
      const F0 = (hm) => { const m = /^(\d+):(\d+)$/.exec(hm); return m ? m[1] * 3600 + m[2] * 60 : 0; };
      const xs = (part, ...ks) => ks.map((k) => ctl(cam[part], part, k, X[k][0], X[k][1]));
      function draw(keep) {
        const y = pane.scrollTop;
        body.textContent = '';
        if (keep) els = {}; else reset();
        make();
        pane.scrollTop = y;
      }
      function make() {
        if (!cam) return;
        if (cam.state !== 'ready') {
          body.appendChild(h('p.st-warn', cam.state === 'off' ? T('No camera on this channel, or it is switched off.') : cam.state === 'none'
            ? T('The camera has no settings vigil can set: {0}', cam.error) : T('The camera cannot be read: {0}', cam.error || cam.state)));
          return;
        }
        const im = cam.image || {}, one = (k, label, words) => ctl(im, 'image', k, label, words);
        let c = null;
        paintShot = null;
        if (tab === 'masks' || tab === 'roi') {
          body.appendChild(cam[tab] ? areaEditor(tab) : h('p.muted', T('This camera has none of these settings.')));
          return;
        }
        if (tab === 'encode') {
          const en = cam.encoding || {};
          if (capped && en.main) {
            const fit = ((en.main.resolution || {}).options || []).filter((o) => { const m = /^(\d+)x(\d+)/.exec(o); return m && m[1] * m[2] <= capped.r.width * capped.r.height; }).slice(0, 4);
            body.appendChild(h('p.warn', T('⚠ {0} mode (Operation > Mode): this camera\'s {1}x{2} main stream is over it, so full screen and playback show its sub-stream. {3}', capped.r.name, capped.w, capped.h, fit.length ? T('Lower its resolution below to show the main stream: {0}.', fit.join(', ')) : T('Its resolutions are all over it.'))));
          }
          // the frame rate, and XM's qualities, are chosen; the resolution told with its name
          const stream = (k, title) => { const e = en[k]; if (!e) return [];
            const pick = (s, a) => s && { value: s.value, options: a };
            const q = e.quality, e2 = Object.assign({}, e, { fps: pick(e.fps, e.fps && fpsList(e.fps.min, e.fps.max)), quality: q && q.min === 1 && q.max === 6 ? pick(q, [1, 2, 3, 4, 5, 6]) : q });
            const v = (kk, label, words) => ctl(e2, k, kk, label, words);
            return sec(title, [v('enabled', T('Enabled')), v('audio', T('Sound')), v('codec', T('Codec'), CODEC), v('resolution', T('Resolution'), resNames(e.resolution)), v('fps', T('Frame rate')),
              v('bitrate_mode', T('Bitrate mode'), BRM), v('quality', T('Quality'), QUAL), v('bitrate', T('Bitrate, kbit/s')), v('gop', e.gop && e.gop.unit === 's' ? T('GOP, s') : T('GOP, frames')), v('profile', T('Profile'), PROF)]); };
          c = [stream('main', T('Main stream')), stream('sub', T('Sub-stream'))];
        } else if (tab === 'light') {
          c = [[sec(T('Day and night'), [one('day_night', T('Mode'), DN), ...xs('light', 'lights', 'day_night_switch', 'day_from', 'day_to', 'day_night_sensitivity', 'day_night_threshold', 'special_night', 'ir_cut', 'ir_cut_swap')]),
            sec(T('Backlight'), xs('light', 'backlight', 'over_exposure_guard', 'highlight', 'wdr_strength'))].flat(),
          sec(T('Warm Light'), xs('light', 'white_light', 'white_light_hours', 'white_light_from', 'white_light_to', 'white_light_brightness', 'white_light_seconds', 'white_light_sensitivity'))];
        } else if (tab === 'image') {
          // A camera that only turns its picture takes mirror and flip
          // together: one switch, as the screen's; the core refuses the two apart.
          let orient = [one('mirror', T('Mirror')), one('flip', T('Flip'))];
          if (im.mirror_and_flip_together && im.mirror && im.flip) {
            const sw = h('input.switch', { type: 'checkbox' });
            sw.checked = !!(now('image', 'mirror') && now('image', 'flip'));
            sw.onchange = () => { const m = src('image'); if (!sent && sw.checked === !!(m.mirror.value && m.flip.value)) { delete want.image.mirror; delete want.image.flip; } else want.image.mirror = want.image.flip = sw.checked; };
            orient = [F.row(T('Turned 180 degrees'), sw)];
          }
          // what XM's cameras call WDR is done in software: DWDR
          const wdr = (cam.backend || {}).image === 'netip' ? 'DWDR' : 'WDR';
          c = [[sec(T('Picture'), [one('brightness', T('Brightness')), one('contrast', T('Contrast')), one('saturation', T('Saturation')), one('sharpness', T('Sharpness')), one('hue', T('Hue')), ...xs('params', 'style')]),
            sec(T('Exposure'), xs('params', 'exposure', 'exposure_min', 'exposure_max', 'exposure_level', 'exposure_sensitivity', 'metering', 'slow_shutter', 'auto_iris', 'anti_flicker', 'mains')),
            sec(T('Gain'), xs('params', 'auto_gain', 'gain'))].flat(),
          [sec(T('Orientation'), [...orient, ...xs('params', 'corridor')]), sec(wdr, [one('wdr', T('Enabled')), one('wdr_level', T('Level'))]),
            sec(T('Noise reduction'), xs('params', 'noise_day', 'noise_night', 'noise')),
            sec(T('Enhancement'), xs('params', 'white_balance', 'defog', 'defog_level', 'stabilise', 'lens_correction', 'low_light')), sec(T('Sound'), xs('params', 'speaker_volume'))].flat()];
        } else {
          const o = (k, label, words) => ctl(cam.osd, 'osd', k, label, words);
          c = [[sec(T('Channel name'), [o('name', T('Name')), o('name_shown', T('Shown')), o('name_position', T('Position'), POS)]), sec(T('Text'), textRows())].flat(),
            sec(T('Date and time'), [o('time_shown', T('Shown')), o('time_position', T('Position'), POS)])];
        }
        if (c.some((x) => x.length)) body.appendChild(cols(...c));
        else body.appendChild(h('p.muted', T('This camera has none of these settings.')));
        if (tab === 'encode' && cam.encoding) encFit('main');
        sync();
      }
      // The camera's settings read: `shown0`, under those shown already,
      // which are drawn anew only when it has something else.
      async function load(shown0) {
        const w0 = writes, ch0 = ch;
        busy(T('Reading the camera...'), shown0);
        const r = await VG.api('GET', '/channels/' + ch + '/camera');
        if (r.ok && r.data.state === 'ready' && ch0 === ch && w0 === writes) keepSeen('cam', r.data);
        if (my !== gen || gone) return;
        if (!sent) busy('');
        if (w0 !== writes) return;                      // a save meanwhile read it back
        const before = shown0 && shown();
        cam = r.ok ? r.data : { state: 'error', error: errText(r) };
        if (!shown0 || cam.state !== 'ready') { draw(); return; }
        settle(null);
        if (shown() !== before) draw(true); else sync();
      }
      async function open() {
        let l = lastSeen('cam');
        if (!l) {
          busy(T('Reading the camera...'));
          const r = await VG.api('GET', '/channels/' + ch + '/camera?cached=1');
          if (my !== gen || gone) return;
          if (r.ok && r.data.state === 'ready') l = { d: r.data, t: 0 };
        }
        if (!l) { load(false); return; }
        cam = l.d;
        draw();
        if (Date.now() - l.t > FRESH) load(true); else busy('');
      }
      // What is the camera's already is no change: what it was asked for (`was`), or has.
      const settle = (was) => Object.keys(want).forEach((p) => Object.keys(want[p]).forEach((k) => {
        if ((was && k in was[p] && Object.is(was[p][k], want[p][k])) || (src(p)[k] && src(p)[k].value === want[p][k])) delete want[p][k]; }));
      // What a write came to, as the screen says it (ui_camset.c, result_of_write).
      function written(got) {
        const who = 'CAM' + ch;
        if (got.state !== 'ready') {
          showResult(T('Not written: {0}', got.error || T('the camera refused')), true);
          VG.toast(who + ': ' + (got.error || T('the camera refused the settings')), 'bad');
          return;
        }
        if (!(got.written || []).length) { showResult(''); VG.toast(T('{0} already has these settings', who), 'ok'); return; }
        const ref = got.refused || [];
        const t = (ref.length ? T('The camera refused: {0}', ref.join('; ')) : '') +
          (got.verified === false && got.mismatch ? T('{0}It reads back otherwise: {1}', ref.length ? '. ' : '', got.mismatch) : '');
        showResult(t, !!t);
        if (!t && got.restarting) VG.toast(T('Written to {0}: it restarts now', who), 'ok');
        else if (!t) VG.toast(T('Written to {0} and read back', who), 'ok');
        else if (ref.length) VG.toast(T('{0} refused part of it: {1}', who, ref[0]), 'warn');
        else VG.toast(T('{0} answered, but reads back otherwise: {1}', who, got.mismatch), 'warn');
      }
      // What the page shows, and offers.
      // an area as the camera's own steps leave it is the same one
      const near = (l) => l.map((o) => Object.entries(o).map(([k, v]) => [k, typeof v === 'number' ? Math.round(v * 200) : v]));
      const shown = () => JSON.stringify([Object.keys(want).map((p) => Object.entries(src(p)).map(([k, v]) => [k, Array.isArray(v) ? near(want[p][k] || v) : v && typeof v === 'object' ? Object.assign({}, v, { value: now(p, k) }) : v])),
        cam.encoding && [cam.encoding.power, cam.encoding.vbr]]);
      async function save() {
        if (sent) { more = true; return; }          // after the one under way
        if (!cam || cam.state !== 'ready' || pick.disabled) return;
        if (Object.values(want.light).some((v) => v !== v)) { VG.toast(T('Enter the time as {0}', VG.fmt.hint()), 'warn'); return; }
        const b = {}, has = (o) => Object.keys(o).length;
        ['image', 'light', 'params', 'osd', 'texts', 'masks', 'roi'].forEach((k) => { if (has(want[k])) b[k] = Object.assign({}, want[k]); });
        ['main', 'sub'].forEach((k) => { if (has(want[k])) (b.encoding = b.encoding || {})[k] = Object.assign({}, want[k]); });
        if (!has(b)) { VG.toast(T('Nothing changed'), 'ok'); return; }
        const r0 = ch;
        busy(T('Writing to the camera...'));
        sent = none();
        ++writes;
        Object.keys(want).forEach((k) => Object.assign(sent[k], want[k]));
        // over what was read for this page: the camera is not read whole again first
        const r = await VG.api('PUT', '/channels/' + ch + '/camera?cached=1', b);
        const was = sent, again1 = more, before = shown();
        sent = null;
        more = false;
        if (my !== gen || gone) { if (!r.ok) VG.toast('CAM' + r0 + ': ' + errText(r), 'bad'); return; }
        busy('');
        if (!r.ok) { VG.toast(r.status === 409 && /busy/.test(VG.whyEn(r)) ? T('The camera is busy: try again') : errText(r), 'bad'); return; }
        written(r.data);
        if (r.data.state !== 'ready') return;
        // What the camera has now, under what was changed meanwhile; the page
        // is drawn anew only when that is not what it shows.
        cam = r.data;
        keepSeen('cam', cam);
        settle(was);
        if (shown() !== before) draw(true); else sync();
        if (again1 && changed()) save();
      }
      pane.appendChild(h('div.acts.sticky', h('button', { type: 'button', on: { click: () => draw() } }, T('Cancel')),
        h('button.primary', { type: 'button', on: { click: save } }, icon('floppy'), T(' Save'))));
      reread = () => { showResult(''); draw(); load(cam && cam.state === 'ready'); };
      open();
    }

    // Its log, the newest first, a page at a time; a newer firmware looked for; a reboot.
    function maintTab(my) {
      const says = (el, t, bad) => { el.textContent = t; el.className = 'grow ' + (bad ? 'st-warn' : ''); };
      const upMsg = h('span.grow'), rbMsg = h('span.grow'), box = h('div.scroll'), pos = h('span.muted.pos');
      let lines = [], from = 0;
      const upBtn = h('button', { type: 'button', on: { click: async () => {
        upBtn.disabled = true;
        says(upMsg, T('Checking...'));
        const r = await VG.api('GET', '/channels/' + ch + '/camera/update');
        upBtn.disabled = false;
        const u = r.data || {};
        says(upMsg, !r.ok ? errText(r) : !u.newer ? T('No update found')
          : [T('Newer firmware: {0}', u.version), u.date, u.size ? T('{0} MB', (u.size / 1e6).toFixed(1)) : ''].filter(Boolean).join(', ') + (u.notes ? '\n' + u.notes : ''), !r.ok);
      } } }, icon('download'), ' ', T('Check updates'));
      const rbBtn = h('button', { type: 'button', on: { click: async () => {
        if (!await VG.ask({ title: T('Reboot the camera {0}?', 'CAM' + ch), yes: T('Reboot') })) return;
        rbBtn.disabled = true;
        const r = await VG.api('POST', '/channels/' + ch + '/camera/reboot');
        rbBtn.disabled = false;
        says(rbMsg, r.ok ? T('The camera restarts') : errText(r), !r.ok);
      } } }, icon('power'), ' ', T('Reboot'));
      const dfMsg = h('span.grow'), dfBtn = h('button', { type: 'button', on: { click: async () => {
        if (!await VG.ask({ title: T('Restore the default settings of {0}? Its address and password stay.', 'CAM' + ch), yes: T('Restore') })) return;
        dfBtn.disabled = true;
        says(dfMsg, T('Writing to the camera...'));
        const r = await VG.api('POST', '/channels/' + ch + '/camera/defaults');
        dfBtn.disabled = false;
        if (r.ok) { ++writes; seen = {}; }              // what the other tabs show is no more
        says(dfMsg, r.ok ? T('Defaults restored') : errText(r), !r.ok);
      } } }, icon('refresh'), ' ', T('Restore defaults'));
      const range = h('select', [1, 3, 7, 30].map((d) => h('option', { value: d }, d === 1 ? T('Today') : T('{0} days', d))));
      const newer = h('button', { type: 'button', on: { click: () => { from -= LOG_PAGE; page(); } } }, T('Newer'));
      const older = h('button', { type: 'button', on: { click: () => { from += LOG_PAGE; page(); } } }, T('Older'));
      function page(err) {
        const end = Math.min(from + LOG_PAGE, lines.length);
        newer.disabled = from <= 0;
        older.disabled = end >= lines.length;
        pos.textContent = lines.length ? T('{0}-{1} of {2}', from + 1, end, lines.length) : '';
        box.textContent = '';
        if (err) { box.appendChild(h('p.st-warn', err)); return; }
        box.appendChild(h('table.t', h('thead', h('tr', [T('Time'), T('Type'), T('User'), T('Details')].map((x) => h('th', x)))),
          h('tbody', lines.slice(from, end).map((l) => h('tr', h('td', VG.fmt.local(l.time)), h('td', l.type), h('td', l.user), h('td', l.text))))));
        if (!lines.length) box.appendChild(h('p.muted', T('No entries.')));
      }
      async function load() {
        const r = await get(my, 'log?days=' + range.value);
        if (!r) return;
        lines = (r.ok && r.data.lines) || [];
        from = 0;
        page(r.ok ? '' : errText(r));
      }
      range.onchange = load;
      pane.appendChild(h('div', h('h4', T('Maintenance')), h('div.panel', h('div.mrow', upBtn, upMsg), h('div.mrow', rbBtn, rbMsg), h('div.mrow', dfBtn, dfMsg)),
        h('h4', T('Camera log')), h('div.mrow', range, newer, pos, older), box));
      reread = load;
      load();
    }

    function infoTab(my) {
      reread = async () => {
        const r = await get(my, 'info');
        if (!r) return;
        if (r.ok) keepSeen('info', r);
        draw(r);
      };
      const draw = (r) => {
        pane.textContent = '';
        if (!r.ok) { pane.appendChild(h('p.st-warn', errText(r))); return; }
        const i = r.data, m = i.run_minutes, when = (t) => (/^\d+-\d+-\d+ \d+:\d+:\d+$/.test(t || '') ? VG.fmt.local(t) : t);
        const rows = (l) => l.map(([k, v]) => F.row(k, h('span', v || '-')));
        pane.appendChild(cols(sec(T('Device'), rows([[T('Model'), i.model], [T('Hardware'), i.hardware], [T('Firmware'), i.firmware], [T('Build date'), when(i.built)], [T('Serial no.'), i.serial]])),
          sec(T('Network and time'), rows([[T('IP address'), i.ip], ['MAC', i.mac], [T('Camera time'), when(i.time)],
            [T('Run time'), m == null || m < 0 ? '' : m >= 1440 ? T('{0} d {1} h', Math.floor(m / 1440), Math.floor(m / 60) % 24) : T('{0} h {1} min', Math.floor(m / 60), m % 60)]]))));
      };
      const l = lastSeen('info');
      if (l) draw(l.d);
      if (!l || Date.now() - l.t > FRESH) reread();
    }
    show(tab);
  };

  VG.subpage({ group: 'camera', id: 'channels', title: T('Channels'), perm: 'cameras', render: channelsPage, order: 10, icon: 'cctv' });
  // A link to a camera's settings: the window over the Channels page.
  VG.aliases.push((parts) => (parts[0] === 'camset' ? '#/settings/camera/channels/ipc/' + (Number(parts[1]) || 1) + '/' + (parts[2] || 'encode') : null));
}());
