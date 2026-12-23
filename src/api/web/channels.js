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
  const PROTOS = [['netip', 'NETIP'], ['onvif', 'ONVIF'], ['dhip', 'DHIP (Dahua)'], ['sadp', 'SADP (Hikvision)']];
  const PROTO_WORD = { netip: 'NETIP', onvif: 'ONVIF', dhip: 'DHIP', sadp: 'SADP', rtsp: 'RTSP', dahua: 'Dahua', hikvision: 'Hikvision', rtmp: 'RTMP', rtmps: 'RTMPS', hls: 'HLS', hlss: 'HLS', capture: 'Local' };
  const MANUAL = [['netip', 'NETIP (XMeye)', 34567], ['onvif', 'ONVIF', 80], ['dahua_tcp', 'Dahua (TCP 37777, DHIP)', 37777],
    ['dahua', 'Dahua RTSP', 554], ['hikvision', 'Hikvision', 554], ['rtsp', 'Generic RTSP', 554],
    ['rtmp', 'RTMP server', 1935], ['rtmps', 'RTMPS server', 443], ['hls', 'HLS stream (.m3u8)', 443]];
  // RTSP and the RTMP servers: paths, no device channel; an RTMP server no login.
  // HLS: its address alone, pasted whole (the camera: hls over http, hlss over https).
  const HLS = (k) => k === 'hls' || k === 'hlss';
  const PATHS = (k) => ['rtsp', 'rtmp', 'rtmps', 'hls', 'hlss'].includes(k), RTMP = (k) => k === 'rtmp' || k === 'rtmps' || HLS(k);
  const MANUAL_HINT = {
    netip: 'Main and sub-stream over NETIP (sub-stream: stream=extra).',
    onvif: 'The streams are asked from the camera (GetProfiles, GetStreamUri).',
    dahua: 'RTSP port; main and sub-stream: /cam/realmonitor?channel=N&subtype=0 and 1.',
    rtsp: 'A path (/stream1) or a whole rtsp:// URL for each stream.',
    dahua_tcp: 'Dahua\'s own protocol: login, events, PTZ over DHIP or DVRIP; video over DVRIP on this port.',
    hikvision: 'RTSP port; /Streaming/Channels/N01 and N02, events, PTZ and pictures over ISAPI on port 80.',
    rtmp: 'A stream an RTMP server plays: /live/cam1 (a token after ?); no login. 1935.',
    rtmps: 'The same over TLS, the server\'s certificate checked. 443.',
    hls: '',
  };
  const STATE_WORD = { empty: '-', disabled: 'Disabled', connecting: 'Connecting', live: 'Live', no_video: 'No video',
    offline: 'Offline', auth: 'Authentication error', codec: 'Unsupported codec' };
  const kbit = (k) => (k >= 1000 ? (k / 1000).toFixed(1) + ' Mbit/s' : Math.round(k) + ' kbit/s');
  const errText = (r) => VG.why(r) + (r.data && Array.isArray(r.data.errors) && r.data.errors.length
    ? ': ' + r.data.errors.map((e) => (e.path ? e.path + ': ' : '') + (e.message || '')).join('; ') : '');

  // A window over the page, as the screen's popups and sub-pages: its title,
  // what it holds, Close; Escape closes it. onclose runs once.
  function win(title, opt) {
    opt = opt || {};
    const body = h('div.wbody');
    const box = h('div.ask.win', { role: 'dialog', 'aria-modal': 'true' }, h('h3', title), body);
    const veil = h('div.veil', box);
    let done = false;
    const close = () => {
      if (done) return;
      done = true;
      veil.remove();
      document.removeEventListener('keydown', key);
      if (opt.onclose) opt.onclose();
    };
    const key = (e) => { if (e.key === 'Escape') close(); };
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
    return h('div.scroll', h('table.t', h('thead', h('tr', ['Device', 'Address', kind === 'auto' ? 'Channel' : 'New address', 'Protocol', 'Result'].map((x) => h('th', x)))),
      h('tbody', rs.map((x) => h('tr', h('td', x.device || ''), h('td', x.ip || ''), h('td', kind === 'auto' ? (x.channel ? String(x.channel) : '-') : x.new_ip || ''),
        h('td', PROTO_WORD[x.protocol] || x.protocol || ''),
        h('td' + (!x.done ? '.muted' : x.ok ? (j.dry_run ? '' : '.st-ok') : '.st-bad'), !x.done ? 'waiting' : x.message || ''))))));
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
      protoBtn.textContent = S.protos.size === PROTOS.length ? 'All protocols ▾' : !S.protos.size ? 'No protocol ▾'
        : PROTOS.filter(([k]) => S.protos.has(k)).map(([, t]) => t.split(' ')[0]).join(', ') + ' ▾';
    };
    const allCb = h('input', { type: 'checkbox' });
    allCb.checked = true;
    allCb.onchange = () => { S.protos = new Set(allCb.checked ? PROTOS.map((p) => p[0]) : []); for (const c of protoBox.querySelectorAll('input[data-k]')) c.checked = allCb.checked; syncProto(); };
    protoBox.appendChild(h('label.chk', allCb, ' All protocols'));
    for (const [k, t] of PROTOS) {
      const c = h('input', { type: 'checkbox', dataset: { k } });
      c.checked = true;
      c.onchange = () => { if (c.checked) S.protos.add(k); else S.protos.delete(k); allCb.checked = S.protos.size === PROTOS.length; syncProto(); };
      protoBox.appendChild(h('label.chk', c, ' ' + t));
    }
    protoBtn.onclick = () => protoBox.classList.toggle('hidden');
    syncProto();
    const searchBtn = h('button.primary', { type: 'button' }, icon('search'), ' Search');
    const addBtn = h('button', { type: 'button' }, icon('plus'), ' Add');
    const ipBtn = h('button', { type: 'button' }, icon('pencil'), ' Change IP...');
    const autoBtn = h('button', { type: 'button' }, 'Auto add all');
    const pwBtn = h('button', { type: 'button' }, 'Set password');
    const allBtn = h('button', { type: 'button' }, 'Select all');
    const showSel = h('select', [['all', 'All'], ['new', 'Not added'], ['added', 'Added']].map(([v, t]) => h('option', { value: v }, t)));
    const hint = h('span.muted'), status = h('span.muted.grow');
    const user = h('input', { value: 'admin', autocomplete: 'off', spellcheck: 'false', size: '10' });
    const pass = h('input', { type: 'password', autocomplete: 'new-password', size: '10' });
    const setBox = h('div.hidden');
    const setBtn = h('button', { type: 'button', on: { click: () => setBox.classList.toggle('hidden') } }, icon('settings'), ' Search settings');
    top.appendChild(h('div.phead', h('h3', icon('search'), 'Search'), h('span.rel', protoBtn, protoBox), searchBtn, h('span.sp'),
      addBtn, ipBtn, autoBtn, pwBtn, setBtn));
    top.appendChild(h('div.phead', allBtn, h('label.inl', 'Show ', showSel), hint, status,
      h('label.inl', 'Add with user ', user), h('label.inl', 'password ', pass)));
    top.appendChild(setBox);
    const devBox = h('div.scroll');
    top.appendChild(devBox);

    const COLS = [['#', null], ['', null], ['IP address', 'ip'], ['Port', 'port'], ['MAC', 'mac'], ['Vendor', 'vendor'],
      ['Model', 'model'], ['Hostname', 'name'], ['Protocols', 'protocols'], ['Status', 'status'], ['Preview', null], ['', null]];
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
        devBox.appendChild(h('p.muted', !S.devs.length ? 'No devices yet: Search finds the cameras on the network.'
          : S.show === 'new' ? 'Every device found is on a channel.' : 'None of the devices found is on a channel.'));
      } else {
        const free = emptyChannels();
        devBox.appendChild(h('table.t.devs', h('thead', h('tr', COLS.map(([t, k]) => h('th' + (k ? '.sort' : ''), k ? {
          on: { click: () => { if (S.sort === k) S.desc = !S.desc; else { S.sort = k; S.desc = false; } drawDevs(); } } } : {},
        t + (k && S.sort === k ? (S.desc ? ' ▼' : ' ▲') : ''))))),
        h('tbody', list.map((d, i) => {
          const cb = h('input', { type: 'checkbox', title: 'Check ' + d.ip });
          cb.checked = S.checked.has(d.device);
          cb.onchange = () => { if (cb.checked) S.checked.add(d.device); else S.checked.delete(d.device); sync(); };
          const to = h('select', { title: 'Add to...' }, h('option', { value: '' }, 'Add to...'), free.map((n) => h('option', { value: String(n) }, 'Add to channel ' + n)));
          to.disabled = !!d.channel || !free.length;
          to.onchange = () => { if (to.value) assign([d], [Number(to.value)]); };
          return h('tr' + (d.answered === false ? '.dim' : ''), h('td', String(i + 1)), h('td', cb), h('td', d.ip), h('td', String(portOf(d))),
            h('td', d.mac || ''), h('td', d.vendor || '-'), h('td.cut', { title: d.model || '' }, d.model || '-'), h('td.cut', { title: d.name || '' }, d.name || '-'),
            h('td', (d.protocols || []).map((p) => PROTO_WORD[p] || p).join(', ')),
            h('td', d.channel ? h('span.st-ok', 'CH' + String(d.channel).padStart(2, '0')) : d.answered === false ? h('span.muted', 'No answer') : 'New'),
            h('td', h('button.icon-btn', { type: 'button', title: 'Preview ' + d.ip, on: { click: () => preview(d) } }, icon('camera'))), h('td', to));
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
      hint.textContent = n ? n + ' checked' : '';
      delBtn.disabled = !S.chk.size;
    }
    let timer = null;
    async function poll() {
      const r = await VG.api('GET', '/discovery');
      if (!r.ok) { status.textContent = VG.why(r); return; }
      const d = r.data;
      S.running = d.running;
      searchBtn.textContent = '';
      searchBtn.append(icon(d.running ? 'stop' : 'search'), d.running ? ' Stop' : ' Search');
      status.textContent = d.running ? 'Searching... ' + (d.job ? d.job.found + ' found' : '') : d.count + ' found' + (d.job && d.job.kind === 'scan' && d.job.message ? ': ' + d.job.message : '');
      if (d.generation !== S.gen) { S.gen = d.generation; S.devs = d.devices || []; drawDevs(); }
      clearTimeout(timer);
      timer = setTimeout(poll, d.running ? 500 : 3000);
    }
    searchBtn.onclick = async () => {
      if (S.running) { await VG.api('POST', '/discovery/stop'); poll(); return; }
      if (!S.protos.size) { VG.toast('No protocol to ask: tick one', 'bad'); return; }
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
      if (!fresh.length) { VG.toast(devs.length ? 'The devices checked are on channels already' : 'Check the devices to add first', 'bad'); return; }
      if (!(at || emptyChannels()).length) { VG.toast('No empty channel', 'bad'); return; }
      let ok = 0, left = 0;
      for (let k = 0; k < fresh.length; ++k) {
        // A device may take several channels (an NVR's, a multi-sensor
        // camera's), so the empty ones are read again for each.
        const free = at || emptyChannels();
        if (!free.length) { left = fresh.length - k; break; }
        const to = at ? at[k] : free[0];
        if (!to) { left = fresh.length - k; break; }
        status.textContent = 'Adding ' + fresh[k].ip + ' as CAM' + to + '...';
        const r = await VG.api('POST', '/channels/' + to + '/assign', { device: fresh[k].device, user: user.value, password: pass.value });
        const j = await follow(r);
        const res = (j.results || [])[0] || {};
        if (j.failed || res.ok === false || (!r.ok && r.status !== 202)) VG.toast(fresh[k].ip + ': ' + (res.message || j.message || errText(r)), 'bad');
        else ++ok;
        if (!at) await reload();
      }
      if (left) VG.toast(left + ' left out: no empty channel', 'bad');
      if (ok) VG.toast(ok + ' added', 'ok');
      S.checked.clear();
      await reload();
      poll();
    }
    addBtn.onclick = () => assign(S.devs.filter((d) => S.checked.has(d.device)));
    ipBtn.onclick = () => { const l = S.devs.filter((d) => S.checked.has(d.device)); if (l.length === 1) changeIp(l[0]); else if (l.length) mass(l); };
    autoBtn.onclick = () => autoAdd();
    pwBtn.onclick = () => setPassword(S.devs.filter((d) => S.checked.has(d.device)));
    const credRows = (w) => {
      const u = h('input', { value: user.value, autocomplete: 'off', spellcheck: 'false' });
      const p = h('input', { type: 'password', autocomplete: 'new-password', value: pass.value });
      w.body.appendChild(h('div.panel', F.row('User', u), F.row('Password', p)));
      return [u, p];
    };
    function jobWin(title, about, kind, fields, run, runText) {
      const w = win(title, { onclose: () => { reload(); poll(); } });
      if (about) w.body.appendChild(h('p.muted', about));
      if (fields) w.body.appendChild(fields);
      const [u, p] = credRows(w);
      const state = h('span.muted'), out = h('div');
      const go = h('button.primary', { type: 'button' }, runText);
      const pre = kind === 'mass' ? h('button', { type: 'button' }, 'Preview') : null;
      let plan = null;
      if (pre) go.disabled = true;
      const step = (j) => { state.textContent = (j.running ? '⟳ ' : '') + (j.message || ''); out.textContent = ''; out.appendChild(resultsTable(j, kind)); };
      const start = async (dry) => {
        go.disabled = true;
        if (pre) pre.disabled = true;
        state.textContent = '⟳ Starting...';
        const j = await follow(await run(u.value, p.value, dry, plan), step);
        if (j.failed && !(j.results || []).length) state.textContent = j.message || 'Cannot start';
        if (pre) {
          pre.disabled = false;
          plan = dry ? (j.results || []).filter((x) => x.ok && x.new_ip).map((x) => ({ device: x.device, ip: x.new_ip })) : null;
          go.disabled = !plan || !plan.length;
        } else go.disabled = false;
      };
      go.onclick = () => start(false);
      if (pre) pre.onclick = () => start(true);
      w.body.appendChild(h('div.acts', pre, go, state));
      w.body.appendChild(out);
      w.body.appendChild(h('div.acts', h('button', { type: 'button', on: { click: w.close } }, 'Close')));
      return w;
    }
    const ipIn = (v) => h('input', { value: v || '', spellcheck: 'false', size: '15', inputmode: 'decimal' });
    function changeIp(d) {
      const ip = ipIn(d.ip), mask = ipIn(d.mask || '255.255.255.0'), gw = ipIn(d.gateway);
      jobWin('Change IP: ' + d.ip, [d.vendor, d.model].filter(Boolean).join(' ') + '  ' + d.ip + '  MAC ' + (d.mac || '-') + '  (' + (d.protocols || []).map((p) => PROTO_WORD[p] || p).join(', ') + ')', 'ip',
        h('div.panel', F.row('New IP address', ip), F.row('Subnet mask', mask), F.row('Gateway', gw)),
        (u, p) => VG.api('POST', '/discovery/ip', { device: d.device, ip: ip.value, mask: mask.value, gateway: gw.value, user: u, password: p }), 'Change');
    }
    function mass(l) {
      const d0 = l[0];
      const start = ipIn(d0.ip), mask = ipIn(d0.mask || '255.255.255.0'), gw = ipIn(d0.gateway);
      jobWin('Mass change of addresses', l.length + ' device' + (l.length === 1 ? '' : 's') + ' get addresses one after another from the start address; addresses in use are skipped. Preview first, then Apply.', 'mass',
        h('div.panel', F.row('Start address', start), F.row('Subnet mask', mask), F.row('Gateway', gw)),
        (u, p, dry, plan) => VG.api('POST', '/discovery/ip', dry
          ? { devices: l.map((d) => d.device), start: start.value, mask: mask.value, gateway: gw.value, dry_run: true }
          : { devices: plan, mask: mask.value, gateway: gw.value, user: u, password: p }), 'Apply');
    }
    function autoAdd() {
      const fresh = S.devs.filter((d) => !d.channel).length, free = emptyChannels().length;
      jobWin('Auto add all', fresh + ' new device' + (fresh === 1 ? '' : 's') + ' go to the ' + free + ' empty channel' + (free === 1 ? '' : 's') + ' in address order, with this user and password.', 'auto', null,
        (u, p) => VG.api('POST', '/discovery/autoadd', { user: u, password: p }), 'Add all');
    }
    function setPassword(l) {
      const w = win('Set password: ' + l.length + ' device' + (l.length === 1 ? '' : 's'), { modal: true });
      w.body.appendChild(h('p.muted', 'The user\'s password on the devices checked, signed in to with the password they have now. A channel using one of them with that user takes the new password too.'));
      const np = h('input', { type: 'password', autocomplete: 'new-password' }), cf = h('input', { type: 'password', autocomplete: 'new-password' });
      const eye = h('button.icon-btn', { type: 'button', title: 'Show', on: { click: () => { np.type = cf.type = np.type === 'password' ? 'text' : 'password'; } } }, icon('search'));
      const pr = h('select', [['auto', 'Auto (by preference)'], ['netip', 'NETIP'], ['dhip', 'DHIP (Dahua)'], ['onvif', 'ONVIF']].map(([v, t]) => h('option', { value: v }, t)));
      const u = h('input', { value: user.value, autocomplete: 'off', spellcheck: 'false' }), p = h('input', { type: 'password', autocomplete: 'new-password', value: pass.value });
      w.body.appendChild(h('div.panel', F.row('New password', h('span', np, ' ', eye)), F.row('Confirm', cf), F.row('Protocol', pr), F.row('User', u), F.row('Password now', p)));
      const out = h('div'), state = h('span.muted');
      const go = h('button.primary', { type: 'button' }, 'Set password');
      go.onclick = async () => {
        if (!np.value) { VG.toast('Type the new password', 'bad'); return; }
        if (np.value !== cf.value) { VG.toast('The new password and its confirmation differ', 'bad'); return; }
        go.disabled = true;
        const j = await follow(await VG.api('POST', '/discovery/password', { devices: l.map((d) => d.device), protocol: pr.value, user: u.value, password: p.value, new_password: np.value }),
          (x) => { state.textContent = (x.running ? '⟳ ' : '') + (x.message || ''); out.textContent = ''; out.appendChild(resultsTable(x, 'pw')); });
        if (j.failed && !(j.results || []).length) state.textContent = j.message || 'Cannot start';
        go.disabled = false;
      };
      w.body.appendChild(out);
      w.body.appendChild(h('div.acts', state, h('button', { type: 'button', on: { click: () => { np.value = cf.value = p.value = ''; w.close(); } } }, 'Close'), go));
    }
    // Preview: the device's own picture with the login Add would use.
    function preview(d) {
      let t = null, url = null, closed = false;
      const img = h('img.pv', { alt: '' }), line = h('p.muted');
      const w = win('Preview: ' + d.ip, { onclose: () => { closed = true; clearTimeout(t); if (url) URL.revokeObjectURL(url); VG.api('DELETE', '/discovery/preview'); } });
      w.body.appendChild(img);
      w.body.appendChild(line);
      w.body.appendChild(h('div.acts', h('button', { type: 'button', on: { click: w.close } }, 'Close')));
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
    const clrBtn = h('button', { type: 'button' }, icon('trash'), ' Clear');
    const delBtn = h('button', { type: 'button' }, icon('x'), ' Delete');
    const ttlBtn = h('button', { type: 'button' }, icon('keyboard'), ' Title');
    const roBtn = h('button', { type: 'button' }, 'Reorder');
    bot.appendChild(h('div.phead', h('h3', icon('cctv'), 'Channels'), h('span.muted', 'Bandwidth'), bw, chint, clrBtn, delBtn, ttlBtn, roBtn));
    const chBox = h('div.scroll'), editor = h('div');
    bot.appendChild(chBox);
    bot.appendChild(editor);
    function where(c, i) {
      if (!c.protocol) return '';
      if (c.protocol === 'capture') {
        // its signal as the decoder chip reports it, as the screen's list says it
        const x = live(i), s = VG.sigStatus(x, x.status);
        if (s === 'live' && x.signal === true && x.signal_label) return x.signal_label;
        if (s === 'live' && x.live && x.streams && x.streams[0]) return x.streams[0].width + 'x' + x.streams[0].height;
        return s === 'no_video' ? 'No signal' : 'Analog input';
      }
      const host = (c.host || '?').indexOf(':') >= 0 ? '[' + c.host + ']' : c.host || '?';
      return host + (c.port ? ':' + c.port : '');
    }
    function stateCell(i) {
      const c = live(i), s = VG.sigStatus(c, c.status || 'empty');
      if (s === 'empty') return h('span.muted', '-');
      const cls = s === 'live' ? 'st-ok' : s === 'disabled' ? 'muted' : s === 'connecting' ? 'st-warn' : 'st-bad';
      const word = s === 'live' && c.no_decoder ? 'Live, no decoder' : STATE_WORD[s] || c.state || 'Error';
      const more = s === 'live' ? [c.codec, c.width ? c.width + 'x' + c.height : '', c.fps ? c.fps + ' fps' : ''].filter(Boolean).join(' ') : '';
      return h('span', { class: cls, title: more }, word);
    }
    function bandwidth() {
      const chans = st().channels || [];
      const k = chans.reduce((a, x) => a + (x.main_kbps || 0) + (x.sub_kbps || 0), 0), max = st().platform && st().platform.max_in_kbps;
      bw.textContent = kbit(k) + (max ? ' of ' + kbit(max) : '');
      bw.className = max && k > max ? 'st-bad' : max && k >= max * 0.8 ? 'st-warn' : '';
    }
    function drawChans() {
      const n = Math.min(nCh(), (secs.cameras && secs.cameras.max_items) || 64);
      for (const i of [...S.chk]) if (i >= n) S.chk.delete(i);
      const all = h('input', { type: 'checkbox', title: 'Every channel' });
      all.checked = n > 0 && S.chk.size === n;
      all.onchange = () => { S.chk = new Set(all.checked ? [...Array(n).keys()] : []); drawChans(); };
      const tb = h('tbody');
      for (let i = 0; i < n; ++i) {
        const c = S.cams[i] || {}, ana = c.protocol === 'capture';
        const cb = h('input', { type: 'checkbox', title: 'Check CAM' + (i + 1) });
        cb.checked = S.chk.has(i);
        cb.onchange = () => { if (cb.checked) S.chk.add(i); else S.chk.delete(i); sync(); all.checked = S.chk.size === n; };
        const ops = ana ? h('span.muted', { title: 'An analog input stays where the Mode puts it' }, 'Mode') : h('span.ops',
          h('button.icon-btn', { type: 'button', title: (c.protocol ? 'Edit' : 'Add') + ' CAM' + (i + 1), on: { click: () => editCam(i) } }, icon(c.protocol ? 'pencil' : 'plus')),
          c.protocol ? h('button.icon-btn.bad', { type: 'button', title: 'Delete CAM' + (i + 1), on: { click: () => remove([i]) } }, icon('trash')) : null);
        const en = h('input.switch', { type: 'checkbox', title: 'Enable CAM' + (i + 1) });
        en.checked = c.enabled !== false;
        en.onchange = () => saveList((l) => { l[i] = Object.assign({}, c, { enabled: en.checked }); });
        const mv = (d) => {
          const j = i + d, b = h('button.icon-btn', { type: 'button', title: 'Move CAM' + (i + 1) + (d < 0 ? ' up' : ' down'), on: { click: () => swap(i, j) } }, icon(d < 0 ? 'arrow-up' : 'arrow-down'));
          b.disabled = j < 0 || j >= n || (S.cams[j] || {}).protocol === 'capture';
          return b;
        };
        const net = c.protocol && !ana;
        tb.appendChild(h('tr', { dataset: { path: 'cameras[' + i + '].host' } }, h('td', String(i + 1)), h('td', cb),
          h('td', { style: { wordBreak: 'break-all' } }, where(c, i) || h('span.muted', 'Empty')), h('td', ops),
          h('td', c.protocol ? PROTO_WORD[c.protocol] || c.protocol : h('span.muted', '-')), h('td', stateCell(i)),
          h('td', c.protocol ? c.name || live(i).title || 'CAM' + (i + 1) : h('span.muted', '-')),
          h('td', net ? h('button.icon-btn', { type: 'button', title: 'Diag CAM' + (i + 1), on: { click: () => diag(i) } }, icon('heartbeat')) : null),
          h('td', net ? h('a.icon-btn', { href: '#/camset/' + (i + 1), title: 'Camera settings of CAM' + (i + 1), class: VG.lacks(i + 1, 'camset') ? 'dim' : '' }, icon('adjust')) : null),
          h('td', c.protocol && !ana ? h('span.ops', mv(-1), mv(1)) : null),
          h('td', c.protocol && !ana ? en : null)));
      }
      chBox.textContent = '';
      chBox.appendChild(h('table.t', h('thead', h('tr', ['#', all, 'IP address', '', 'Protocol', 'State', 'Channel name', 'Diag', 'Camera', 'Order', 'Enable'].map((x) => h('th', x)))), tb));
      chint.textContent = S.chk.size ? S.chk.size + ' checked' : '';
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
      if (!r.ok) { VG.toast('Not saved: ' + errText(r), 'bad'); await reload(); return false; }
      S.cams = r.data;
      drawChans();
      return true;
    }
    // The screen's question (ui_channels.c, rm_ask) and its toast.
    async function remove(list, all) {
      const cams = list.filter((i) => S.cams[i] && S.cams[i].protocol && S.cams[i].protocol !== 'capture');
      if (!cams.length) { VG.toast('No camera on the channels checked', 'bad'); return; }
      const n = cams.length;
      const q = all ? 'Clear every channel? The ' + n + ' camera' + (n === 1 ? ' is' : 's are') + ' removed at once.'
        : n === 1 ? 'Delete the camera of channel ' + (cams[0] + 1) + '? It is removed at once.'
          : 'Delete the cameras of channels ' + cams.map((i) => i + 1).join(', ') + '? They are removed at once.';
      if (!await VG.ask({ title: q, yes: all ? 'Clear' : 'Delete' })) return;
      if (await saveList((l) => { for (const i of cams) l[i] = { protocol: '' }; })) {
        S.chk.clear();
        VG.toast(n === 1 ? 'Channel ' + (cams[0] + 1) + ' cleared' : n + ' channels cleared', 'ok');
        drawChans();
      }
    }
    clrBtn.onclick = () => remove([...Array(nCh()).keys()], true);
    delBtn.onclick = () => remove([...S.chk].sort((a, b) => a - b));
    async function swap(i, j) {
      const r = await VG.api('POST', '/channels/swap', { a: i + 1, b: j + 1 });
      if (!r.ok) { VG.toast(errText(r), 'bad'); return; }
      await reload();
      VG.toast('CAM' + (i + 1) + ' moved to ' + (j + 1), 'ok');
    }

    // Manual add, and Edit: the screen's window (Test, Save, More settings...).
    function editCam(i) {
      const c = S.cams[i] || {};
      if (!c.protocol) return manual(i, null);
      const m = fromFields(c);
      if (!m) return moreSettings(i);
      manual(i, m);
    }
    // A camera's settings back into the window's fields (ui_cam_url.c); null:
    // the window cannot show it (capture, a main stream that is the sub).
    function fromFields(c) {
      const m = { host: c.host || '', user: c.user || '', password: c.password || '', channel: 1 };
      if (!m.host) return null;
      if (['netip', 'dahua', 'hikvision'].includes(c.protocol)) {
        if ((c.stream || '')[0] === 's') return null;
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
      const dh = (p, s) => { const x = /^\/cam\/realmonitor\?channel=(\d+)&subtype=(\d)$/.exec(p || ''); return x && Number(x[2]) === s ? Number(x[1]) : -1; };
      const d0 = dh(c.path, 0);
      if (d0 > 0 && dh(c.sub_path, 1) === d0) { m.protocol = 'dahua'; m.channel = d0; return m; }
      m.main = c.path || '/';
      m.sub = c.sub_path || '';
      if (c.onvif_path || c.onvif_port) { m.protocol = 'onvif'; m.port = c.onvif_port || 80; m.channel = (c.channel || 0) + 1; } else m.protocol = 'rtsp';
      return m;
    }
    function manual(at, ed) {
      const w = win(ed ? 'Edit CAM' + (at + 1) : 'Add a camera', { modal: true, onclose: () => { reload(); poll(); } });
      const proto = h('select', MANUAL.map(([v, t]) => h('option', { value: v }, t)));
      const host = h('input', { placeholder: '192.168.1.10 or a host name', spellcheck: 'false' });
      const port = h('input', { type: 'number', min: 1, max: 65535, style: { width: '7em' } }), portHint = h('div.help');
      const u = h('input', { value: ed ? ed.user : user.value, autocomplete: 'off', spellcheck: 'false' });
      const p = h('input', { type: 'password', autocomplete: 'new-password', value: ed ? ed.password : pass.value });
      const devch = h('input', { type: 'number', min: 1, max: 256, placeholder: 'All', style: { width: '5em' } });
      const tr = h('select', [['auto', 'Auto'], ['dhip', 'DHIP'], ['dvrip', 'DVRIP']].map(([v, t]) => h('option', { value: v }, t)));
      const mainp = h('input', { placeholder: '/stream1', spellcheck: 'false' }), subp = h('input', { placeholder: 'optional', spellcheck: 'false' });
      const mainHint = h('div.help', 'The stream\'s whole address. Experimental.');
      const target = h('select');
      // an analog input is not a place for a camera: the Mode puts it on its channel
      for (let i = 0; i < nCh(); ++i) {
        const c = S.cams[i] || {};
        if (live(i).kind === 'analog' || c.protocol === 'capture') continue;
        target.appendChild(h('option', { value: String(i + 1) }, (i + 1) + '  ' + (c.protocol ? (c.name || live(i).title || 'CAM' + (i + 1)) + ' (replace)' : 'empty')));
      }
      const name = h('input', { placeholder: 'optional', maxlength: 31, value: ed ? (S.cams[at] || {}).name || '' : '' });
      const en = h('input.switch', { type: 'checkbox' });
      en.checked = ed ? (S.cams[at] || {}).enabled !== false : true;
      // where its events come from (cameras[].events), as the screen's camera form: advanced, Auto by default
      const evFrom = h('select', [['auto', 'Auto'], ['onvif', 'ONVIF'], ['netip', 'NETIP'], ['majestic', 'majestic'], ['off', 'Off']]
        .map(([v, t]) => h('option', { value: v }, t)));
      evFrom.value = ed ? (S.cams[at] || {}).events || 'auto' : 'auto';
      const rows = {
        devch: F.row('Device channel', h('span', devch, h('span.muted', '  of an NVR or DVR; empty: all of a NETIP or ONVIF device\'s'))),
        tr: F.row('Transport', h('span', tr, h('span.muted', '  login and calls; video over DVRIP'))),
        host: F.row('Address', host), port: F.row('Port', h('div', port, portHint)),
        main: F.row('Main stream', h('div', mainp, mainHint)), sub: F.row('Sub-stream', subp),
        user: F.row('User', u),
        pass: F.row('Password', h('div', p, ed && ed.password === '***' ? h('div.help', 'the stored one; clear it to type another') : null)),
      };
      const kind = () => proto.value;
      let old = 'netip';
      const syncRows = () => {
        const k = kind();
        if (!port.value || Number(port.value) === (MANUAL.find((x) => x[0] === old) || [])[2]) port.value = (MANUAL.find((x) => x[0] === k) || [])[2];
        old = k;
        rows.devch.classList.toggle('hidden', PATHS(k));
        rows.tr.classList.toggle('hidden', k !== 'dahua_tcp');
        rows.main.classList.toggle('hidden', !PATHS(k));
        rows.sub.classList.toggle('hidden', !PATHS(k) || HLS(k));
        rows.host.classList.toggle('hidden', HLS(k));
        rows.port.classList.toggle('hidden', HLS(k));
        mainHint.classList.toggle('hidden', !HLS(k));
        mainp.placeholder = HLS(k) ? 'https://.../stream.m3u8' : '/stream1';
        rows.user.classList.toggle('hidden', RTMP(k));
        rows.pass.classList.toggle('hidden', RTMP(k));
        portHint.textContent = MANUAL_HINT[k];
      };
      if (ed) {
        proto.value = ed.protocol;
        old = ed.protocol;
        host.value = ed.host;
        port.value = ed.port;
        devch.value = ed.channel || 1;
        if (ed.transport) tr.value = ed.transport;
        mainp.value = ed.main || '';
        subp.value = ed.sub || '';
        // its own channel, as the screen's: moving a camera is not this window's
        target.textContent = '';
        target.appendChild(h('option', { value: String(at + 1) }, (at + 1) + '  this camera'));
        target.disabled = true;
      } else {
        port.value = 34567;
        const first = [...target.options].find((o) => /empty$/.test(o.textContent));
        if (at >= 0) target.value = String(at + 1); else if (first) target.value = first.value;
      }
      proto.onchange = syncRows;
      syncRows();
      const ttl = () => { w.title.textContent = ed ? 'Edit CAM' + (at + 1) : 'Add channel ' + target.value; };
      target.onchange = ttl;
      ttl();
      w.body.appendChild(h('div.panel', F.row('Protocol', proto), rows.host, rows.port, rows.user,
        rows.pass, rows.devch, rows.tr, rows.main, rows.sub, F.row('Channel', target), F.row('Name', name), ed ? F.row('Enable', h('span', en, h('span.muted', '  off: the camera stays on its channel, not connected'))) : null,
        ed ? F.row('Events from', evFrom, 'advanced. Auto: over the protocol it is connected with. ONVIF for an RTSP camera whose events come over ONVIF; ' +
          'majestic for an OpenIPC camera\'s own feed; Off silences the camera.', 'cameras.events') : null));
      const result = h('span'), detail = h('div.help');
      const read = () => {
        const m = { protocol: kind(), address: host.value.trim(), port: Number(port.value) || undefined, user: u.value, password: p.value };
        // empty: all its channels (NETIP, ONVIF), or 1 (the others, and an edit)
        if (!PATHS(kind()) && (Number(devch.value) || ed)) m.channel = Number(devch.value) || 1;
        if (PATHS(kind())) { m.main = mainp.value; m.sub = subp.value; }
        if (HLS(kind())) { m.address = m.user = m.password = m.sub = ''; m.port = undefined; }
        if (kind() === 'dahua_tcp') m.transport = tr.value;
        if (ed) m.stored = at + 1;
        return m;
      };
      const show = (word, det, cls) => { result.textContent = word; result.className = cls || ''; detail.textContent = det || ''; };
      for (const x of [proto, host, port, u, p, devch, tr, mainp, subp]) x.addEventListener('input', () => show('', ''));
      const test = h('button', { type: 'button' }, 'Test');
      test.onclick = async () => {
        if (!(HLS(kind()) ? mainp : host).value.trim()) { show('Check the values', 'an address', 'st-bad'); return; }
        show('Testing...', '', 'muted');
        const j = await follow(await VG.api('POST', '/devices/test', read()));
        const x = (j.results || [])[0] || {};
        if (x.ok) show(x.message || 'OK', x.url || '', 'st-ok');
        else show('Error', x.message || j.message || '', 'st-bad');
      };
      const save = h('button.primary', { type: 'button' }, 'Save');
      save.onclick = async () => {
        if (!(HLS(kind()) ? mainp : host).value.trim()) { show('Check the values', 'an address', 'st-bad'); return; }
        const ch = ed ? at + 1 : Number(target.value);
        show('Saving...', '', 'muted');
        let r;
        if (ed) {
          const m = read(), o = Object.assign({}, ed, { stored: at + 1 });
          const same = m.protocol === o.protocol && m.address === o.host && (m.port || 0) === (o.port || 0) && m.user === o.user && m.password === o.password &&
            (m.channel || 1) === (o.channel || 1) && (m.main || '') === (o.main || '') && (m.sub || '') === (o.sub || '') && (m.transport || '') === (o.transport || '');
          r = await VG.api('POST', '/channels/' + ch + '/edit', { manual: same ? null : m, name: name.value });
        } else {
          const c = S.cams[ch - 1] || {};
          if (c.protocol) {
            if (!await VG.ask({ title: 'Channel ' + ch + ' has a camera. Replace it?', yes: 'Replace' })) { show('', ''); return; }
          }
          r = await VG.api('POST', '/channels/' + ch + '/assign', { manual: read(), name: name.value, replace: !!c.protocol });
        }
        const j = await follow(r);
        const x = (j.results || [])[0] || {};
        if (j.failed || x.ok === false || (!r.ok && r.status !== 202)) { show('Not saved', x.message || j.message || errText(r), 'st-bad'); return; }
        const evWas = ed ? (S.cams[at] || {}).events || 'auto' : 'auto';
        if (ed && (en.checked !== ((S.cams[at] || {}).enabled !== false) || evFrom.value !== evWas)) {
          await reload();
          // saveList has said why and reloaded: the window stays open to try again
          if (!await saveList((l) => { l[at] = Object.assign({}, l[at], { enabled: en.checked, events: evFrom.value }); })) return;
        }
        VG.toast('Saved', 'ok');
        w.close();
      };
      const more = h('button', { type: 'button', on: { click: () => { w.close(); moreSettings(ed ? at : Number(target.value) - 1); } } }, icon('settings'), ' More settings...');
      w.body.appendChild(h('div.acts', test, save, more, h('span', result, detail)));
      w.body.appendChild(h('div.acts', h('button', { type: 'button', on: { click: w.close } }, 'Cancel')));
      host.focus();
    }
    // More settings...: the whole camera form (the schema's), under the table.
    const uses = {
      host: (p) => p && p !== 'capture', port: (p) => p && p !== 'capture', user: (p) => p && p !== 'capture' && !RTMP(p), password: (p) => p && p !== 'capture' && !RTMP(p),
      channel: (p) => ['netip', 'dahua', 'hikvision', 'capture'].includes(p), stream: (p) => ['netip', 'dahua', 'hikvision'].includes(p),
      transport: (p) => p === 'dahua', path: (p) => PATHS(p), sub_path: (p) => PATHS(p) && !HLS(p),
    };
    function moreSettings(i) {
      editor.textContent = '';
      const s = secs.cameras;
      const doc = Object.assign({}, S.cams[i] || {});
      if (!S.cams[i] || !S.cams[i].protocol) for (const f of s.fields) doc[f.key] = f.default;
      const f = F.objForm(s, doc);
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
      editor.appendChild(h('h4', 'CAM' + (i + 1) + ': every setting'));
      editor.appendChild(f.el);
      editor.appendChild(h('div.acts', h('button', { type: 'button', on: { click: () => { editor.textContent = ''; } } }, icon('x'), 'Close'),
        h('button.primary', { type: 'button', on: { click: async () => {
          if (await saveList((l) => { while (l.length < i) l.push({ protocol: '' }); l[i] = f.collect(); })) { editor.textContent = ''; VG.toast('Saved', 'ok'); }
        } } }, icon('floppy'), 'Save')));
      editor.scrollIntoView({ behavior: 'smooth', block: 'nearest' });
    }

    // Title: every channel's name, the cameras' own titles where they can
    // be set (read from each camera first; the others greyed).
    async function titles() {
      const w = win('Channel titles', { modal: true });
      w.body.appendChild(h('p.muted', 'The name each camera draws on its picture and the screen shows. Only online cameras that let it be changed can be edited.'));
      const grid = h('div.ttl');
      w.body.appendChild(grid);
      const ins = [];
      for (let i = 0; i < nCh(); ++i) {
        const c = S.cams[i] || {};
        const t = h('input', { value: c.protocol ? c.name || '' : '', maxlength: 31, disabled: true, placeholder: c.protocol ? 'Reading the camera...' : 'Empty' });
        ins.push({ i, t, cam: null, orig: t.value });
        grid.appendChild(h('label', h('span', String(i + 1)), t));
      }
      const read = async (x) => {
        const c = S.cams[x.i] || {};
        if (!c.protocol || c.protocol === 'capture' || c.enabled === false || live(x.i).status !== 'live') {
          x.t.placeholder = !c.protocol ? 'Empty' : c.enabled === false ? 'Off' : c.protocol === 'capture' ? 'Local input' : 'Offline';
          return;
        }
        const r = await VG.api('GET', '/channels/' + (x.i + 1) + '/camera');
        const nm = r.ok && r.data.state === 'ready' && r.data.osd && r.data.osd.name;
        if (!nm) { x.t.placeholder = 'No title to set'; return; }
        x.cam = nm.value || '';
        if (!x.t.value) x.t.value = x.cam;
        x.orig = x.t.value;
        x.t.maxLength = Math.min(31, nm.max_length || 31);
        x.t.disabled = false;
      };
      ins.forEach((x) => read(x));
      const go = h('button.primary', { type: 'button' }, 'Save');
      go.onclick = async () => {
        const ch = ins.filter((x) => !x.t.disabled && x.t.value !== x.orig);
        if (!ch.length) { w.close(); return; }
        if (!await saveList((l) => { for (const x of ch) l[x.i] = Object.assign({}, l[x.i], { name: x.t.value }); })) return;
        w.close();
        for (const x of ch) {
          const r = await VG.api('PUT', '/channels/' + (x.i + 1) + '/camera', { osd: { name: x.t.value } });
          VG.toast('CAM' + (x.i + 1) + ': ' + (r.ok ? (r.data.refused && r.data.refused.length ? 'the camera refused: ' + r.data.refused.join(', ') : 'title set') : errText(r)), r.ok && !(r.data.refused || []).length ? 'ok' : 'bad');
        }
      };
      w.body.appendChild(h('div.acts', h('button', { type: 'button', on: { click: w.close } }, 'Cancel'), go));
    }
    ttlBtn.onclick = titles;

    // Diag: the link to a channel's camera, probed once a second.
    function diag(i) {
      let t = null, closed = false;
      const w = win('CAM' + (i + 1) + ': link diagnostics', { onclose: () => { closed = true; clearTimeout(t); VG.api('DELETE', '/channels/' + (i + 1) + '/diag'); } });
      const how = h('p.muted'), note = h('p.st-warn'), err = h('p.st-bad');
      const vals = ['RTT min', 'avg', 'max', 'Jitter', 'Loss'].map((n) => { const v = h('b', '-'); return [h('span.stat', h('span.muted', n + ' '), v), v]; });
      const graph = h('div.dgraph'), rate = h('span'), ms = h('span'), ss = h('span');
      w.body.append(how, note, h('div.acts', vals.map((x) => x[0])), graph, h('p.muted', 'The last 2 minutes, a probe a second; red: no answer'), err,
        F.kv([['Bitrate', rate], ['Main stream', ms], ['Sub stream', ss]]), h('div.acts', h('button', { type: 'button', on: { click: w.close } }, 'Close')));
      const fmt = (v) => (v == null ? '-' : v < 10 ? v.toFixed(2) + ' ms' : v < 100 ? v.toFixed(1) + ' ms' : Math.round(v) + ' ms');
      const draw = (d) => {
        how.textContent = d.method ? d.method + (d.target ? ' to ' + d.target : '') : 'Not probing';
        note.textContent = d.note || '';
        err.textContent = d.error || '';
        [d.min_ms, d.avg_ms, d.max_ms, d.jitter_ms].forEach((v, k) => { vals[k][1].textContent = fmt(v); });
        vals[4][1].textContent = d.sent ? d.loss_percent.toFixed(1) + ' %' : '-';
        const l = d.rtt_ms || [], top = Math.max(1, ...l.filter((x) => x != null)) * 1.125;
        graph.textContent = '';
        for (const x of l) graph.appendChild(h('i' + (x == null ? '.lost' : ''), { style: { height: (x == null ? 100 : Math.max(2, x * 100 / top)) + '%' } }));
        const c = live(i);
        rate.textContent = kbit((c.main_kbps || 0) + (c.sub_kbps || 0));
        ms.textContent = c.main ? STATE_WORD[VG.sigStatus(c, c.main.status)] || c.main.state || '-' : '-';
        ss.textContent = c.sub ? STATE_WORD[VG.sigStatus(c, c.sub.status)] || c.sub.state || '-' : '-';
      };
      (async () => {
        const r = await VG.api('POST', '/channels/' + (i + 1) + '/diag');
        // closed before the probe started: it is stopped, not left running
        if (closed) { if (r.ok) VG.api('DELETE', '/channels/' + (i + 1) + '/diag'); return; }
        if (!r.ok) { err.textContent = 'Diag: ' + errText(r); return; }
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
      const w = win('Reorder channels', { modal: true });
      const hint = h('p'), list = h('ol.reo');
      w.body.appendChild(hint);
      w.body.appendChild(list);
      const fixedAt = (k) => (S.cams[order[k] - 1] || {}).protocol === 'capture';
      let drag = -1, sel = -1;
      const trade = (a, b) => {
        if (a === b || a < 0 || b < 0) return;
        if (fixedAt(a) || fixedAt(b)) { VG.toast('An analog input stays where the Mode puts it', 'warn'); return; }
        const x = order.slice();
        [x[a], x[b]] = [x[b], x[a]];
        order = x;
      };
      const draw = () => {
        list.textContent = '';
        const moved = order.filter((from, k) => from !== k + 1).length;
        const local = S.cams.some((c) => c && c.protocol === 'capture');
        // outside the recorder a camera is its channel's number (RTSP /chN, ONVIF profiles, a CMS's channels)
        hint.textContent = moved ? moved + ' channel' + (moved === 1 ? '' : 's') + ' in a new place: Apply saves the order. ' +
          'Clients that ask for a channel by number (RTSP, ONVIF, CMS) then get its new camera.'
          : 'Drag a channel onto another to trade places, or click one and then the other.' + (local ? ' Analog inputs (greyed) stay where the Mode puts them.' : '');
        hint.className = moved ? 'st-ok' : 'muted';
        order.forEach((from, k) => {
          const c = S.cams[from - 1] || {}, fixed = c.protocol === 'capture';
          const li = h('li' + (fixed ? '.fixed' : ''), { draggable: !fixed, style: k === sel ? { outline: '2px solid var(--vg-color-accent)' } : {} },
            h('b', String(k + 1)), h('span', c.protocol ? c.name || live(from - 1).title || 'CAM' + from : h('span.muted', 'Empty')),
            from !== k + 1 && c.protocol ? h('span.muted', 'was ' + from) : null);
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
      w.body.appendChild(h('div.acts', h('button', { type: 'button', on: { click: () => { order = [...Array(n).keys()].map((i) => i + 1); sel = -1; draw(); } } }, 'Reset'),
        h('button', { type: 'button', on: { click: w.close } }, 'Cancel'),
        h('button.primary', { type: 'button', on: { click: async () => {
          const r = await VG.api('POST', '/channels/order', { order });
          if (!r.ok) { VG.toast('Not changed: ' + errText(r), 'bad'); return; }
          w.close();
          await reload();
          VG.toast('Channels reordered: recordings and settings went with their cameras', 'ok');
        } } }, 'Apply')));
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
    await F.sectionPage('discovery', { inline: true })(setBox);
    const off = VG.on('status', () => { drawChans(); drawDevs(); });
    return () => { clearTimeout(timer); off(); };
  }

  // ---- a camera's own settings (ui_camset.c): Image, Encoding, OSD, Detection ----------------------------
  const DN = { auto: 'Auto', day: 'Day (colour)', night: 'Night (black and white)' };
  const CODEC = { h264: 'H.264', h265: 'H.265' };
  const BRM = { cbr: 'Constant (CBR)', vbr: 'Variable (VBR)' };
  const PROF = { baseline: 'Baseline', main: 'Main', high: 'High' };
  const POS = { top_left: 'Top left', top_right: 'Top right', bottom_left: 'Bottom left', bottom_right: 'Bottom right', custom: 'Where the camera has it' };
  function camsetPage(el, args) {
    const ch = Number(args[0]) || 1, part = ['image', 'encoding', 'osd', 'detection'].includes(args[1]) ? args[1] : 'image';
    const PARTS = [['image', 'Image', 'adjust'], ['encoding', 'Encoding', 'film'], ['osd', 'OSD', 'clock'], ['detection', 'Detection', 'cctv']];
    const f = VG.frame(el, { crumbs: ['CAM' + ch + ' camera settings', PARTS.find((p) => p[0] === part)[1]], back: '#/settings/camera/channels',
      side: PARTS.map(([id, t, ic]) => ({ href: '#/camset/' + ch + '/' + id, title: t, icon: ic, cur: id === part })) });
    const pane = f.pane;
    // what the camera detects and where (ai.js), read from and written to it
    if (part === 'detection') {
      let stop = null;
      VG.aiDetPage(pane, ch).then((r) => { stop = r; });
      return () => { if (stop) stop(); };
    }
    // The screen's head (ui_camset.c): the camera and its name, how it was
    // read, the permission it needs, what the last write came to.
    const nm = ((VG.status && VG.status.channels) || [])[ch - 1] || {};
    const line = h('span.muted'), result = h('p.hidden'), body = h('div');
    pane.appendChild(h('div.phead', h('b', 'CAM' + ch + (nm.title && nm.title !== 'CAM' + ch ? '  ' + nm.title : '')), line));
    if (!VG.can('cameras')) pane.appendChild(h('p.warn', '⚠ Changing a camera\'s settings needs the cameras permission.'));
    pane.appendChild(result);
    pane.appendChild(body);
    const WORDS = { image: 'image', encoding: 'encoding', osd: 'OSD' };
    const showResult = (t, bad) => { result.textContent = t; result.className = !t ? 'hidden' : bad ? 'st-warn' : 'muted'; };
    const readLine = () => {
      const be = cam && cam.state === 'ready' && (cam.backend || {})[part];
      line.textContent = be ? 'Read from the camera over ' + (be === 'netip' ? 'NETIP' : be === 'onvif' ? 'ONVIF' : be) : '';
    };
    // Its main stream over the Mode's largest picture (the screen's note,
    // ui_camset.c): shown from the sub-stream; the sizes that fit.
    let capped = null;
    if (part === 'encoding') {
      Promise.all([VG.api('GET', '/status'), VG.api('GET', '/system/mode')]).then(([st, md]) => {
        const c = st.ok && (st.data.channels || []).find((x) => x.camera === ch);
        const n = md.ok && md.data.nvr;
        const r = n && n.resolutions.find((x) => x.key === n.max_res);
        // drawn again only while nothing was changed on the page: a redraw drops the edits
        if (c && c.main_capped && r && c.streams && c.streams[0]) { capped = { r, w: c.streams[0].width, h: c.streams[0].height }; if (!changed()) draw(); }
      });
    }
    // What changed, by part: image and osd flat, encoding per stream.
    let cam = null, want = {};
    const enc = { main: {}, sub: {} };
    const changed = () => Object.keys(want).length || Object.keys(enc.main).length || Object.keys(enc.sub).length;
    const ctl = (sec, k, label, words, help, into) => {
      const s = sec[k];
      if (!s) return null;
      const set = (v) => { (into || want)[k] = v; };
      let c;
      if (s.options) {
        c = h('select', s.options.map((o) => h('option', { value: o, disabled: o === 'custom' }, (words && words[o]) || o)));
        c.value = s.value;
        c.onchange = () => set(c.value);
      } else if (typeof s.value === 'boolean') {
        c = h('input.switch', { type: 'checkbox' });
        c.checked = s.value;
        c.onchange = () => set(c.checked);
      } else if (typeof s.value === 'string') {
        c = h('input', { value: s.value, maxlength: s.max_length || 31 });
        c.oninput = () => set(c.value);
      } else {
        c = h('input', { type: 'number', min: s.min, max: s.max, value: s.value, style: { width: '7em' } });
        c.oninput = () => set(Number(c.value));
      }
      return F.row(label, h('span', c, s.unit ? h('span.muted', ' ' + s.unit) : null, s.min != null && s.max != null ? h('span.muted', '  ' + s.min + '..' + s.max) : null), help);
    };
    function draw() {
      body.textContent = '';
      want = {};
      enc.main = {};
      enc.sub = {};
      if (!cam) return;
      if (cam.state !== 'ready') {
        body.appendChild(h('p.st-warn', cam.state === 'off' ? 'No camera on this channel, or it is switched off.' : cam.state === 'none'
          ? 'The camera has no settings vigil can set: ' + cam.error : 'The camera cannot be read: ' + (cam.error || cam.state)));
        return;
      }
      const sec = (title, rows) => { const r = rows.filter(Boolean); if (r.length) { body.appendChild(h('h4', title)); body.appendChild(h('div.panel', r)); } };
      if (part === 'image') {
        const im = cam.image || {};
        sec('Picture', [ctl(im, 'brightness', 'Brightness'), ctl(im, 'contrast', 'Contrast'), ctl(im, 'saturation', 'Saturation'), ctl(im, 'sharpness', 'Sharpness'), ctl(im, 'hue', 'Hue')]);
        // A camera that only turns its picture (ONVIF's Rotate 180) takes
        // mirror and flip together: one switch, as the screen's; the core
        // refuses the two apart.
        let orient = [ctl(im, 'mirror', 'Mirror', null, 'Left and right swapped.'), ctl(im, 'flip', 'Flip', null, 'Upside down.')];
        if (im.mirror_and_flip_together && im.mirror && im.flip) {
          const sw = h('input.switch', { type: 'checkbox' });
          sw.checked = !!(im.mirror.value && im.flip.value);
          sw.onchange = () => { want.mirror = want.flip = sw.checked; };
          orient = [F.row('Turned 180 degrees', sw, 'Mirrored and flipped at once: the camera turns its picture, it does not do one alone.')];
        }
        sec('Day, night and orientation', [ctl(im, 'day_night', 'Day and night', DN, 'Auto: the camera switches its IR-cut filter by the light.')].concat(orient));
        sec('Wide dynamic range', [ctl(im, 'wdr', 'WDR', null, 'Bright and dark parts both visible (a window behind a person).'), ctl(im, 'wdr_level', 'Level')]);
        if (!Object.keys(im).length) body.appendChild(h('p.muted', 'The camera offers no picture settings over NETIP or ONVIF.'));
      } else if (part === 'encoding') {
        if (!(cam.encoding || {}).main) { body.appendChild(h('p.muted', 'The camera offers no encoding settings over NETIP or ONVIF.')); return; }
        if (capped) {
          const res = (((cam.encoding || {}).main || {}).resolution || {}).options || [];
          const fit = res.filter((o) => { const m = /^(\d+)x(\d+)$/.exec(o); return m && m[1] * m[2] <= capped.r.width * capped.r.height; }).slice(0, 4);
          body.appendChild(h('p.warn', '⚠ ' + capped.r.name + ' mode (Operation > Mode): this camera\'s ' + capped.w + 'x' + capped.h +
            ' main stream is over it, so full screen and playback show its sub-stream. ' +
            (fit.length ? 'Lower its resolution below to show the main stream: ' + fit.join(', ') + '.' : 'Its resolutions are all over it.')));
        }
        for (const [k, t] of [['main', 'Main stream'], ['sub', 'Sub-stream']]) {
          const e = (cam.encoding || {})[k];
          if (!e) continue;
          const ctlS = (kk, label, words, help) => ctl(e, kk, label, words, help, enc[k]);
          const rows = [ctlS('codec', 'Codec', CODEC), ctlS('resolution', 'Resolution'), ctlS('fps', 'Frame rate', null, 'Frames a second.'),
            ctlS('bitrate_mode', 'Bitrate mode', BRM), ctlS('bitrate', 'Bitrate', null, 'kbit/s; with a variable bitrate, its most.'),
            ctlS('gop', 'GOP', null, e.gop && e.gop.unit === 's' ? 'Seconds between keyframes.' : 'Frames between keyframes.'),
            ctlS('profile', 'Profile', PROF), ctlS('quality', 'Quality', null, 'Higher is better; with a variable bitrate.')];
          sec(t, rows);
        }
        body.appendChild(h('p.muted', 'After a change the recorder connects to the camera again and records the new stream.'));
      } else {
        const o = cam.osd || {};
        sec('Channel name', [ctl(o, 'name', 'Name', null, 'What the camera writes on its picture (the recordings too).'), ctl(o, 'name_shown', 'Shown'), ctl(o, 'name_position', 'Position', POS)]);
        sec('Date and time', [ctl(o, 'time_shown', 'Shown'), ctl(o, 'time_position', 'Position', POS)]);
        if (!Object.keys(o).length) body.appendChild(h('p.muted', 'The camera offers no OSD settings over NETIP or ONVIF.'));
      }
    }
    async function load(cached) {
      line.textContent = '⟳ Reading the camera...';
      const r = await VG.api('GET', '/channels/' + ch + '/camera' + (cached ? '?cached=1' : ''));
      if (!r.ok) { line.textContent = errText(r); cam = null; draw(); return; }
      cam = r.data;
      readLine();
      draw();
    }
    // What a write came to, as the screen says it (ui_camset.c, result_of_write).
    function written(got) {
      const who = 'CAM' + ch;
      if (got.state !== 'ready') {
        showResult('Not written: ' + (got.error || 'the camera refused'), true);
        VG.toast(who + ': ' + (got.error || 'the camera refused the settings'), 'bad');
        return;
      }
      if (!(got.written || []).length) { showResult(''); VG.toast(who + ' already has these ' + WORDS[part] + ' settings', 'ok'); return; }
      const ref = got.refused || [];
      const t = (ref.length ? 'The camera refused: ' + ref.join('; ') : '') +
        (got.verified === false && got.mismatch ? (ref.length ? '. ' : '') + 'It reads back otherwise: ' + got.mismatch : '');
      showResult(t, !!t);
      if (!t) VG.toast('Written to ' + who + ' and read back', 'ok');
      else if (ref.length) VG.toast(who + ' refused part of it: ' + ref[0], 'warn');
      else VG.toast(who + ' answered, but reads back otherwise: ' + got.mismatch, 'warn');
    }
    pane.appendChild(h('div.acts.sticky', h('button', { type: 'button', on: { click: async () => {
      if (changed() && !await VG.ask({ title: 'Discard the changes and read the camera again?', yes: 'Discard' })) return;
      showResult('');
      load(false);
    } } }, icon('search'), ' Read again'),
    h('button.primary', { type: 'button', on: { click: async () => {
      if (!VG.can('cameras')) { VG.toast('Changing a camera\'s settings needs the cameras permission', 'warn'); return; }
      const body2 = {};
      if (part === 'encoding') {
        const e = {};
        if (Object.keys(enc.main).length) e.main = enc.main;
        if (Object.keys(enc.sub).length) e.sub = enc.sub;
        if (Object.keys(e).length) body2.encoding = e;
      } else if (Object.keys(want).length) body2[part] = Object.assign({}, want);
      if (!Object.keys(body2).length) { VG.toast('Nothing changed', 'ok'); return; }
      if (!await VG.ask({ title: 'Write these ' + WORDS[part] + ' settings to CAM' + ch + '? The camera\'s own settings change' +
        (part === 'encoding' ? ', and its stream connects again' : '') + '.', yes: 'Write to the camera' })) return;
      line.textContent = '⟳ Writing to the camera...';
      showResult('');
      const r = await VG.api('PUT', '/channels/' + ch + '/camera', body2);
      if (!r.ok) { VG.toast(r.status === 409 && /busy/.test(VG.why(r)) ? 'The camera is busy: try again' : errText(r), 'bad'); load(true); return; }
      written(r.data);
      // what the camera has now: its settings as read back
      if (r.data.state === 'ready') cam = r.data;
      readLine();
      draw();
    } } }, icon('floppy'), ' Save')));
    load(true).then(() => { if (!cam || cam.state !== 'ready') load(false); });
    return null;
  }

  VG.subpage({ group: 'camera', id: 'channels', title: 'Channels', perm: 'cameras', render: channelsPage, order: 10, icon: 'cctv' });
  VG.page({ id: 'camset', title: 'Camera settings', icon: 'adjust', nav: false, navAs: 'menu', perm: 'cameras', render: camsetPage });
}());
