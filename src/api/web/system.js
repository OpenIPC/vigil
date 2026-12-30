// SPDX-License-Identifier: GPL-3.0-or-later
// system.js: the System, Operation and Account screens' pages
// (docs/web.md "Settings"), as the screen's (ui_set_system.c, ui_system.c,
// ui_users.c): General, HTTP API, Zero channel; Status, Bitrate, Upgrade,
// Maintenance, Mode, Export, Import, Factory reset; Users, Groups.
'use strict';
(function () {
  const { h, icon } = VG;
  // settings.js's helpers
  const { S, fmtTime, kv, objForm, row, saveBar, sectionPage, sections, serviceAction, showErrors, title } = VG.set;

  // ---- System ---------------------------------------------------------------------------
  // System > General, in the screen's sections (ui_set_system.c):
  // Device, Language and formats, Date and time, NTP, Log in.
  const LANGS = Object.fromEntries(T.langs);
  async function general(pane) {
    title(pane, T('General'), T('The device name, the language, the clock and logging in on the screen.'));
    const host = await VG.get('/system/hostname');
    const tm = await VG.get('/system/time');
    const zones = await VG.get('/system/zones').catch(() => []);
    const uis = (await sections()).ui, uidoc = await VG.get('/config/ui');
    const name = h('input', { value: host.hostname, spellcheck: 'false' });
    if (tm.zone && !zones.some((z) => z.name === tm.zone)) zones.unshift({ name: tm.zone });
    const zone = h('select', [h('option', { value: '' }, T('Custom ({0})', tm.tz || T('POSIX string')))].concat(zones.map((z) => h('option', { value: z.name }, z.name))));
    zone.value = zones.some((z) => z.name === tm.zone) ? tm.zone : '';
    const ntp = h('input', { type: 'checkbox' });
    ntp.checked = tm.ntp.enabled;
    const servers = h('input', { value: (tm.ntp.servers || []).join(', '), spellcheck: 'false', placeholder: T('the firmware\'s') });
    const interval = h('input', { type: 'number', value: tm.ntp.interval, min: '1' });
    // the clock now, in the recorder's zone: how far that is from UTC turns
    // what is typed back into a time, wherever the browser is
    const utc = (iso, sec) => { const v = iso.split('-').map(Number); return Date.UTC(v[0], v[1] - 1, v[2]) / 1000 + sec; };
    const [lday, lclock] = tm.local.split(' '), zoneOff = utc(lday, VG.fmt.readTime(lclock)) - tm.time;
    const nowD = VG.fmt.dateField(lday), nowT = VG.fmt.timeField(VG.fmt.readTime(lclock), true);
    if (!tm.managed) pane.appendChild(h('p.muted', T('vigild does not manage this system\'s time: shown, not changed.')));

    pane.appendChild(h('h4', T('Device')));
    pane.appendChild(h('div.panel', row(T('Device name'), name, T('The host name: on the network, in the HTTP API\'s status.'), 'hostname')));

    pane.appendChild(h('h4', T('Language and formats')));
    const fmt = objForm(uis, uidoc, ['language', 'date_format', 'time_format']);
    for (const o of fmt.ws.language.el.options) o.textContent = LANGS[o.value] || o.value;
    pane.appendChild(fmt.el);

    pane.appendChild(h('h4', T('Date and time')));
    pane.appendChild(h('div.panel', row(T('Now'), h('span', VG.fmt.local(tm.local))),
      row(T('Set the clock'), h('div.acts', nowD, nowT, h('button', { type: 'button', on: { click: async () => {
        if (!nowD.value || nowT.seconds == null) { VG.toast(T('Type a time as {0}', VG.fmt.hint(true)), 'bad'); return; }
        const r = await VG.api('PUT', '/system/time', { time: utc(nowD.value, nowT.seconds) - zoneOff });
        VG.toast(r.ok ? T('Clock set') : VG.why(r), r.ok ? 'ok' : 'bad');
      } } }, T('Set'))), null, 'time'),
      row(T('Time zone'), zone, null, 'zone')));

    pane.appendChild(h('h4', 'NTP'));
    pane.appendChild(h('div.panel', row(T('Synchronise with NTP'), ntp, T('Set the clock from time servers.'), 'ntp.enabled'),
      row(T('Servers'), servers, T('Up to four, separated by commas.'), 'ntp.servers'),
      row(T('Check every (min)'), interval, T('How often vigild checks the clock itself.'), 'ntp.interval'),
      row(T('Sync now'), h('div.acts', serviceAction('/system/time/sync', T('Sync now')),
        h('span.muted', T('Last: {0}{1}', fmtTime(tm.ntp.last_ok), tm.ntp.result ? ': ' + tm.ntp.result : ''))))));

    pane.appendChild(h('h4', T('Log in')));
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
      VG.toast(T('Saved'), 'ok');
      if (VG.fmt.set({ date: uidoc.date_format, time: uidoc.time_format })) VG.route();     // the page, in them
    }, () => VG.route()));
  }

  // System > Zero channel, as the screen's one page (ui_set_system.c):
  // the browser's pictures (web, its port being the Ports page's) and the
  // video stream (zero_channel), the stream's state under them.
  function zeroStatus(z) {
    if (!z) return '';
    if (z.state === 'running')
      return T('Running: {0}x{1}, {2} fps, {3} kbit/s, {4}, rtsp://<this recorder>{5}', z.width, z.height, z.fps, z.kbps, String(z.codec || '').toUpperCase().replace('H26', 'H.26'), z.rtsp || '/ch0');
    if (z.state === 'off') return T('Off');
    if (z.state === 'unsupported') return T('Not available on this recorder: {0}', z.why || '');
    if (z.state === 'over budget') return T('Not running: no room beside the cameras in the mode in force (Operation -> Mode): {0}', z.why || '');
    return T('Not running: {0}', z.why || T('the encoder did not start'));
  }
  async function zeroPage(pane) {
    title(pane, T('Zero channel'), T('The recorder\'s own screen for the web interface\'s Console, and as a video stream.'));
    const secs = await sections();
    // Each part as its section's permission has it: the web's is users',
    // the stream's system's.
    const wdoc = await VG.get('/config/web'), zdoc = VG.can('system') ? await VG.get('/config/zero_channel') : null;
    pane.appendChild(h('h4', T('Web interface')));
    const wf = objForm(secs.web, wdoc, null, ['listen']);
    pane.appendChild(wf.el);
    pane.appendChild(h('h4', T('Video stream')));
    const zf = zdoc ? objForm(secs.zero_channel, zdoc) : null;
    pane.appendChild(zf ? zf.el : h('p.muted', T('Its settings need the system permission.')));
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
      VG.toast(T('Saved'), 'ok');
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
  const mib = (b) => (b >= 1 << 30 ? T('{0} GB', (b / (1 << 30)).toFixed(1)) : T('{0} MB', Math.round(b / (1 << 20))));
  const kbit = (k) => (k >= 1000 ? T('{0} Mbit/s', (k / 1000).toFixed(1)) : T('{0} kbit/s', Math.round(k)));
  const dur = (sec) => { const d = Math.floor(sec / 86400), hh = Math.floor(sec / 3600) % 24, mm = Math.floor(sec / 60) % 60;
    return d ? T('{0} d {1} h {2} min', d, hh, mm) : T('{0} h {1} min', hh, mm); };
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
  // what comes in upward from the middle, what goes out downward, one scale
  function spark2(up, down) {
    const top = Math.max(1000, ...(up || []).concat(down || []).filter((x) => x != null));
    const a = spark(up, top), b = spark(down, top);
    b.classList.add('down');
    return h('div.spark2', a, b);
  }
  function tile(name, ic, main, level, lines, graph) {
    return h('div.stile' + (level ? '.' + level : ''), h('div.shead', icon(ic), name), h('div.sbig', main),
      (lines || []).filter(Boolean).map((x) => h('div.sline', x)), graph || null);
  }
  // vigil's version: its date, the commit smaller beside it
  const vigilVer = (v, hash) => h('span', v || '-', hash ? h('small.vhash', ' (' + hash + ')') : null);
  async function statusPage(pane) {
    title(pane, T('Status'), T('The recorder now, sampled every 2 seconds, as the screen\'s Status page.'));
    const grid = h('div.stiles');
    pane.appendChild(grid);
    const draw = async () => {
      const [r, sr] = await Promise.all([VG.api('GET', '/system/stats'), VG.api('GET', '/status')]);
      grid.textContent = '';
      if (!r.ok) { grid.appendChild(h('p.muted', r.status === 503 ? T('No samples yet.') : VG.why(r))); return; }
      const d = r.data, st = sr.ok ? sr.data : { channels: [], platform: {} };
      const c = d.cpu, m = d.memory;
      grid.appendChild(tile('CPU', 'chartline', c.load == null ? '—' : Math.round(c.load) + ' %',
        worst(lvl(c.load == null ? null : c.load * 10, LIM.load), lvl(c.temperature, LIM.temp)),
        [c.temperature == null ? T('No temperature sensor') : c.temperature + ' °C'], spark(c.load_hist, 1000)));
      const pm = m.total ? Math.round(m.used * 1000 / m.total) : null;
      const heapFree = m.heap_total ? Math.round(m.heap_free * 1000 / m.heap_total) : null;
      grid.appendChild(tile(T('Memory'), 'server', mib(m.used) + ' / ' + mib(m.total), worst(lvl(pm, LIM.mem),
        heapFree == null ? '' : heapFree <= 30 ? 'bad' : heapFree <= 100 ? 'warn' : 'ok'),
        [m.heap_total ? T('Media heap: {0} / {1} used', mib(m.heap_total - m.heap_free), mib(m.heap_total)) : null], spark(m.used_hist, 1000)));
      // The cameras are /status's (live): without it, not known, never "0 / 0".
      if (sr.ok) {
        const chans = (st.channels || []).filter((x) => x.enabled && (x.url || x.host));
        const live = chans.filter((x) => x.live).length;
        const inK = chans.reduce((a, x) => a + (x.main_kbps || 0) + (x.sub_kbps || 0), 0), rate = st.platform && st.platform.max_in_kbps;
        grid.appendChild(tile(T('Cameras'), 'cctv', T('{0} / {1} live', live, chans.length),
          worst(live < chans.length ? 'warn' : 'ok', rate ? lvl(Math.round(inK * 1000 / rate), LIM.in) : ''),
          [rate ? T('In {0} of {1}', kbit(inK), kbit(rate)) : T('In {0}', kbit(inK))], spark(d.network.cameras_in_hist, rate || null)));
      } else {
        grid.appendChild(tile(T('Cameras'), 'cctv', '—', '', [sr.status === 403 ? T('Needs the live permission') : VG.why(sr)], spark(d.network.cameras_in_hist)));
      }
      grid.appendChild(tile(T('Decoders'), 'film', T('{0} open', d.decoders.open + (d.decoders.max ? ' / ' + d.decoders.max : '')), '',
        [d.decoders.detection_pct != null ? T('Detection engine: {0} % used', d.decoders.detection_pct) : null],
        spark(d.decoders.open_hist, d.decoders.max || null)));
      if (!d.network.interfaces.length) grid.appendChild(tile(T('Network'), 'network', '—'));
      for (const x of d.network.interfaces) {
        const t = tile(T('Network'), 'network', [h('span.in', '↓ ' + kbit(x.rx * 8 / 1000)), ' ', h('span.out', '↑ ' + kbit(x.tx * 8 / 1000))], '', [], spark2(x.rx_hist, x.tx_hist));
        t.classList.add('net');
        t.querySelector('.shead').appendChild(h('b', x.name));
        grid.appendChild(t);
      }
      grid.appendChild(tile(T('Disks'), 'storage', d.disks.length ? d.disks.length + '' : T('None'),
        worst(...d.disks.map((x) => worst(x.fault || x.health === 'failing' ? 'bad' : x.health === 'warning' ? 'warn' : '', lvl(x.temperature, LIM.dtemp),
          x.size && !x.pool ? lvl(Math.round(x.used * 1000 / x.size), LIM.full) : ''))),
        d.disks.map((x) => x.name + (x.model ? ' (' + x.model + ')' : '') + ': ' + (x.size ? mib(x.used) + ' / ' + mib(x.size) : T.m(x.state) || T('not mounted')) +
          (x.temperature != null ? ', ' + x.temperature + ' °C' : '') + (x.health ? ', ' + T.m(x.health) : '') + (x.state && x.size ? ', ' + T.m(x.state) : ''))));
      grid.appendChild(tile(T('Network shares'), 'share', d.shares.length ? d.shares.filter((x) => x.mounted).length + ' / ' + d.shares.length + ' ' + T('mounted') : T('None'),
        d.shares.some((x) => !x.mounted) ? 'warn' : '', d.shares.map((x) => x.name + ': ' + (x.size ? mib(x.used) + ' / ' + mib(x.size) : x.mounted ? T('mounted') : T('not mounted')))));
      const rc = d.recording;
      grid.appendChild(tile(T('Recording'), 'rec', kbit(rc.rate * 8 / 1000), rc.targets.some((x) => x.fault) ? 'bad' : '',
        rc.targets.map((x) => x.id + ': ' + T.m(x.state) + (x.oldest ? T(', since {0}', VG.fmt.date(x.oldest)) : '')).concat(
          rc.images.ready ? [T('Event images: {0}, {1}{2}', rc.images.count, mib(rc.images.used), rc.images.limit ? ' / ' + mib(rc.images.limit) : '')] : []),
        spark(rc.rate_hist)));
      grid.appendChild(tile(T('Alarms'), 'alarm', T('{0} active', d.alarms.active), d.alarms.active ? 'bad' : 'ok', [], spark(d.alarms.active_hist)));
      grid.appendChild(tile(T('System'), 'info', vigilVer(st.version, st.hash), '', [T('Up {0}', dur(d.uptime)), T('vigild {0}', dur(d.running)),
        d.p2p.enabled ? T('P2P: {0} / {1} connected', d.p2p.connected, d.p2p.enabled) : null]));
    };
    await draw();
    const t = setInterval(draw, 2000);
    return () => clearInterval(t);
  }

  // Operation > Bitrate: the screen's table (ui_system.c), every channel,
  // the total under it; Channel info opens the screen's second table.
  const STATE_WORD = { empty: '-', disabled: T('Disabled'), connecting: T('Connecting'), live: T('Live'), no_video: T('No video'),
    offline: T('Offline'), auth: T('Authentication error'), codec: T('Unsupported codec') };
  const stateWord = (status, state, noDec) => (status === 'live' && noDec ? T('Live, no decoder') : STATE_WORD[status] || state || T('Error'));
  const stateLvl = (s) => (s === 'live' ? 'ok' : s === 'empty' || s === 'disabled' ? '' : s === 'connecting' ? 'warn' : 'bad');
  async function bitratePage(pane) {
    title(pane, T('Bitrate'), T('What each channel\'s streams bring in now.'));
    const box = h('div'), info = h('div');
    pane.appendChild(box);
    let infoOn = false;
    pane.appendChild(h('div.acts', h('button', { type: 'button', on: { click: () => { infoOn = !infoOn; draw(); } } }, icon('info'), T(' Channel info'))));
    pane.appendChild(info);
    const res = (s) => (s && s.width ? s.width + 'x' + s.height : '-');
    const cell = (txt, lv) => h('td' + (lv ? '.st-' + lv : ''), txt);
    async function draw() {
      const r = await VG.api('GET', '/status');
      if (!r.ok) { box.textContent = VG.why(r); return; }
      const chans = r.data.channels || [];
      let sum = 0;
      box.textContent = '';
      box.appendChild(h('div.scroll', h('table.t', h('thead', h('tr', ['#', T('Main res'), T('Sub res'), T('State'), T('Bitrate')].map((x) => h('th', x)))),
        h('tbody', chans.map((x) => {
          const on = x.running && x.status !== 'empty';
          const s = on && x.main ? VG.sigStatus(x, x.main.status) : 'empty', k = (x.main_kbps || 0) + (x.sub_kbps || 0);
          sum += k;
          const st = x.streams || [];
          return h('tr', h('td', VG.chanNum(x.camera)), h('td', res(st[0])), h('td', res(st[1])),
            cell(s === 'live' ? T('Connected') : stateWord(s, x.main && x.main.state), stateLvl(s)), h('td', on && k ? kbit(k) : '-'));
        })))));
      box.appendChild(h('p', T('Total: {0}', kbit(sum))));
      info.textContent = '';
      if (!infoOn) return;
      info.appendChild(h('h4', T('Channel info')));
      info.appendChild(h('div.scroll', h('table.t', h('thead', h('tr', ['#', T('Name'), T('State'), T('Stream'), T('Codec'), T('Resolution'), 'FPS', T('Main stream'), T('Recording'), T('Events')].map((x) => h('th', x)))),
        h('tbody', chans.map((x) => {
          // an analog input by its signal, its format detected as its resolution (the screen's)
          const s = VG.sigStatus(x, x.status), live = s === 'live', hasMain = x.running && x.status !== 'disabled' && x.main;
          const ms = hasMain ? VG.sigStatus(x, x.main.status) : '';
          const res = live && x.kind === 'analog' && x.signal_label ? x.signal_label : live && x.width ? x.width + 'x' + x.height : '-';
          return h('tr', h('td', String(x.camera)), h('td', x.status === 'empty' ? '-' : x.name || x.title || 'CAM' + x.camera),
            cell(stateWord(s, x.state, x.no_decoder), stateLvl(s)), h('td', live && x.view ? x.view : '-'),
            h('td', live && x.codec ? x.codec : '-'), h('td', res), h('td', live ? String(x.fps) : '-'),
            cell(hasMain ? stateWord(ms, x.main.state) : '-', hasMain ? stateLvl(ms) : ''), h('td', T.m(x.rec_state) || T('off')),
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
  const fwMB = (b) => (b >= 100 << 20 ? mib(b) : T('{0} MB', (b / (1 << 20)).toFixed(1)));
  const fwDay = (t) => (t ? VG.fmt.local(new Date(t * 1000).toISOString()).split('  ')[0] : '-');
  const fwFrom = (c) => (c && c.version ? (c.build || '?') + ' (' + c.version + ')' : (c && c.build) || T('unknown'));
  const fwTo = (u) => (u.to && u.to.text ? u.to.text : u.to && u.to.kernel ? T('not known before writing (kernel {0}, built {1})', u.to.kernel, fwDay(u.to.kernel_time))
    : T('not known before writing'));
  const FW_BUSY = ['receiving', 'downloading', 'verifying'], FW_FLASH = ['stopping', 'flashing'];
  const fwWhy = (st, d) => VG.why({ status: st, data: d }) + (d && d.errors && d.errors.length ? ': ' + d.errors.map((e) => e.message || String(e)).join(', ') : '');
  async function upgradePage(pane) {
    title(pane, T('Upgrade'));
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
      if (!r) { VG.toast(T('the recorder does not answer'), 'bad'); return; }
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
      const yes = await VG.ask({ title: T('Upgrade the firmware?'), yes: u.wipe ? T('Reset and upgrade') : T('Upgrade now'),
        body: [kv([[T('Running now'), fwFrom(fw.current)], [T('New firmware'), fwTo(u)],
          [T('Source'), u.source === 'file' ? u.what + ' (' + fwMB(u.size || (u.to && u.to.size) || 0) + ')'
            : u.source === 'online' ? (u.what === 'nightly' || u.what === 'latest' ? T('downloaded from the build index, the {0} channel', u.what) : T('downloaded from the build index'))
            : T('uploaded: {0}', u.what || '')],
          [T('Settings'), u.wipe ? T('RESET to the factory defaults: every camera, user, password and setting is erased') : T('kept (cameras, users, recordings)')]]),
        h('p.muted', T('Recording stops, the flash is written and the recorder restarts by itself in a few minutes. Do not power it off meanwhile. The boot loader is not touched.'))] });
      // About this upgrade only (its start): another one waiting meanwhile
      // is looked at again, never confirmed or cancelled unseen.
      const r = await VG.api('POST', '/system/firmware/upgrade/' + (yes ? 'confirm' : 'cancel'), u.started ? { started: u.started } : {});
      if (!r.ok) VG.toast(VG.why(r), 'bad');
      else if (!yes) VG.toast(T('Upgrade cancelled: nothing was changed'), 'ok');
      asked = false;
      look(true);
    }
    function steps(u) {
      const got = u.source === 'upload' ? T('Received the file') : u.source === 'online' ? T('Downloaded') : T('Read from the disk');
      const DONE = [got, T('Checked'), T('Recording stopped'), T('Written'), ''];
      const STEP = [T('Get the firmware'), T('Check it'), T('Stop recording'), T('Write it to the flash'), T('Restart on the new firmware')];
      const cur = u.state === 'stopping' ? 2 : 3, pct = Math.max(0, Math.min(100, u.percent || 0));
      return h('div.panel',
        h('h3', icon('download'), T(' Firmware upgrade')), h('p.muted', fwFrom(fw.current) + '  →  ' + fwTo(u)),
        STEP.map((x, k) => h('div' + (k < cur ? '.st-ok' : k === cur ? '' : '.muted'), (k < cur ? '✓ ' : k === cur ? '→ ' : '   ') + (k < cur ? DONE[k] : x))),
        h('progress', { max: 100, value: pct, style: { width: '100%' } }), h('p', (u.stage || '') + '  ' + pct + ' %'),
        h('p.st-warn', T('Do not power off or unplug the recorder.')),
        h('p', T('The recording has stopped. While the flash is written vigil is not running: this page waits, and the recorder restarts by itself on the new firmware when it is done, in a few minutes.')),
        h('p' + (u.wipe ? '.st-bad' : '.muted'), u.wipe ? T('The settings are reset to the factory defaults: cameras, users and passwords are erased.') : T('The settings are kept.')));
    }
    function build() {
      body.textContent = '';
      if (!fw) return;
      const u = fw.upgrade || { state: 'idle' }, c = fw.current || {};
      if (gone) {
        body.appendChild(steps(u));
        return;
      }
      if (!fw.managed) body.appendChild(h('p.st-warn', T('vigild does not manage this system (it is not OpenIPC firmware): there is no firmware to upgrade here.')));
      body.appendChild(kv([['SoC', c.soc || c.platform || '-'],
        [T('Firmware'), (c.build || T('unknown')) + (/_/.test(c.platform || '') ? ', ' + c.platform.replace(/.*_/, '') : '')],
        ['Vigil', vigilVer(fw.vigil, fw.vigil_hash)]]));
      if (FW_BUSY.includes(u.state) || u.state === 'ready') {
        const sec = h('div.panel');
        sec.appendChild(h('h4', u.state === 'ready' ? T('Ready to upgrade') : T('Getting the firmware')));
        if (u.state === 'ready') {
          sec.appendChild(h('p', fwFrom(c) + '  →  ' + fwTo(u)));
          sec.appendChild(h('p' + (u.wipe ? '.st-bad' : '.muted'), u.wipe ? T('The settings will be reset to the factory defaults.') : T('The settings are kept.')));
        } else {
          const v = u.state === 'verifying' ? (u.percent - 40) * 10 : u.total ? u.bytes * 100 / u.total : 0;
          sec.appendChild(h('progress', { max: 100, value: Math.max(0, Math.min(100, v)), style: { width: '100%' } }));
          sec.appendChild(h('p.muted', (u.state === 'downloading' || u.state === 'receiving') && u.total ? T('{0}: {1} of {2}', u.stage, fwMB(u.bytes), fwMB(u.total))
            : u.state === 'receiving' ? u.stage + ': ' + fwMB(u.bytes) : u.stage || ''));
        }
        sec.appendChild(h('div.acts', h('button', { type: 'button', on: { click: async () => {
          const r = await VG.api('POST', '/system/firmware/upgrade/cancel', u.started ? { started: u.started } : {});
          VG.toast(r.ok ? T('Upgrade cancelled: nothing was changed') : VG.why(r), r.ok ? 'ok' : 'bad');
          look(true);
        } } }, T('Cancel')),
          u.state === 'ready' ? h('button.primary', { type: 'button', on: { click: ask } }, icon('download'), T(' Upgrade...')) : null));
        body.appendChild(sec);
        if (u.state === 'ready' && !asked) { asked = true; ask(); }
        return;
      }
      if (FW_FLASH.includes(u.state)) { body.appendChild(steps(u)); return; }
      if (u.state === 'failed' || u.state === 'done') {
        const ok = u.state === 'done';
        body.appendChild(h('div.panel.' + (ok ? 'st-ok' : 'st-bad'), h('h3', ok ? '✓ Upgraded' : T('⚠ The upgrade did not happen')), h('p', u.message || '-'),
          h('div.acts', h('button', { type: 'button', on: { click: async () => { await VG.api('POST', '/system/firmware/upgrade/dismiss'); look(true); } } }, 'OK'))));
      }
      // Online
      const on = fw.online || {};
      body.appendChild(h('h4', T('Online')));
      const chk = h('button', { type: 'button', disabled: !!on.running || !fw.managed, on: { click: async () => {
        const r = await VG.api('POST', '/system/firmware/check');
        if (!r.ok) VG.toast(VG.why(r), 'bad');
        look(true);
      } } }, on.running ? T('Checking...') : T('Check online'));
      const when = on.checked ? VG.fmt.dt(on.checked, false) : '';
      const builds = on.builds || [];
      if (!on.checked) body.appendChild(h('div.acts', chk, h('span.muted', T(' The OpenIPC build index: which builds exist for this recorder.'))));
      else if (!on.ok) body.appendChild(h('div', h('div.acts', chk), h('p.st-warn', T('⚠ The check at {0} failed: {1}', when, on.error || ''))));
      else if (!builds.length) body.appendChild(h('div', h('div.acts', chk), h('p.muted', T('Checked {0}: no builds for {1} yet. Upgrade from a file below.', when, on.platform || T('this board')))));
      else {
        const n = on.nightly, newer = n && !n.current && n.date > (c.date || 0);
        body.appendChild(h('div.acts', chk));
        body.appendChild(h('p' + (newer ? '.st-ok' : '.muted'), T('Checked {0}: {1}', when, n && n.current ? T('this is the newest nightly build.')
          : newer ? T('a newer build is out.') : T('{0} build(s) for {1}.', builds.length, on.platform))));
        const txt = (o) => o.build + '  (' + fwDay(o.date) + ', ' + fwMB(o.size || 0) + (o.current ? T(', running now') : '') + ')';
        const opts = [];
        if (on.nightly) opts.push([{ channel: 'nightly' }, T('Nightly: {0}', txt(on.nightly))]);
        if (on.latest) opts.push([{ channel: 'latest' }, T('Latest: {0}', txt(on.latest))]);
        for (const b of builds) opts.push([{ build: b.build }, txt(b)]);
        const sel = h('select', opts.map(([, t], k) => h('option', { value: String(k) }, t)));
        sel.value = String(ver < opts.length ? ver : 0);
        sel.onchange = () => { ver = Number(sel.value); };
        body.appendChild(h('div.panel', row(T('Version'), h('div.acts', sel, h('button.primary', { type: 'button', on: { click: () => start(Object.assign({}, opts[Number(sel.value)][0])) } },
          icon('download'), T(' Upgrade...'))))));
        if (!on.listed && c.build) body.appendChild(h('p.muted', T('{0} is not in the index (a local build, or an old one): a build chosen here cannot take you back to it.', c.build)));
      }
      // From a USB stick or disk (and, in a browser, a file from this computer)
      body.appendChild(h('h4', T('From a USB stick or disk')));
      const files = fw.archives || [];
      if (!files.length) body.appendChild(h('p.muted', T('No firmware found. Put the firmware .tgz from the releases page on a USB stick and plug it in.') + (fw.other_archives ? T(' (Other .tgz files are there, not named like a release archive.)') : '')));
      else body.appendChild(h('div.panel', files.map((f) => {
        const name = f.path.slice(f.path.lastIndexOf('/') + 1), dir = f.path.slice(0, Math.max(1, f.path.lastIndexOf('/')));
        return row(name, h('div.acts', h('span.muted', T('{0}   {1}   in {2}', fwMB(f.size), VG.fmt.dt(f.mtime, false), dir)),
          f.ours ? h('button', { type: 'button', on: { click: () => start({ path: f.path }) } }, icon('download'), T(' Upgrade...')) : h('span.st-warn', T('for {0}', f.soc))));
      })));
      const pick = h('input', { type: 'file', accept: '.tgz,application/gzip' });
      body.appendChild(h('div.panel', row(T('A file from this computer'), h('div.acts', pick, h('button', { type: 'button', on: { click: () => sendFile(pick.files[0]) } },
        icon('download'), T(' Upgrade...'))), T('The firmware .tgz from the releases page.'))));
      // After the upgrade
      body.appendChild(h('h4', T('After the upgrade')));
      const wd = h('select', h('option', { value: '0' }, T('Keep them')), h('option', { value: '1' }, T('Reset to the factory defaults')));
      wd.value = wipe ? '1' : '0';
      wd.onchange = () => { wipe = wd.value === '1'; build(); };
      body.appendChild(h('div.panel', row(T('Settings'), wd)));
      body.appendChild(h('p' + (wipe ? '.st-bad' : '.muted'), wipe ? T('⚠ Every camera, user, password and setting is erased: the recorder starts as from the factory. Recordings on the disks stay.')
        : T('Cameras, users, passwords and every setting carry over to the new firmware.')));
      body.appendChild(h('p.muted', T('The boot loader is not touched.')));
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
    title(pane, T('Maintenance'), T('A reboot by the clock, and the board\'s hardware watchdog: vigild feeds it while the screen, the cameras and the recording keep turning, so a board that hangs resets itself.'));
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
      VG.toast(T('Saved'), 'ok');
    }, () => VG.route()));
  }


  // ---- Accounts ---------------------------------------------------------------------------
  const PERMS = [['live', T('Live')], ['playback', T('Playback')], ['ptz', 'PTZ'], ['cameras', T('Cameras')], ['storage', T('Storage')],
    ['network', T('Network')], ['system', T('System')], ['users', T('Users')], ['remote', T('Remote (Console)')]];

  async function users(pane) {
    title(pane, T('Users'), T('vigil\'s own users, each in a group that says what it may do. The system account (root) always logs in, as an administrator.'));
    const box = h('div'), ed = h('div');
    // as the screen's (ui_set_account.c): Add user and the system
    // account's password above the list, each opening its editor here
    pane.appendChild(h('div.acts', h('button', { type: 'button', on: { click: () => edit(null) } }, icon('plus'), T(' Add user')),
      h('button', { type: 'button', on: { click: () => rootPw() } }, T('System account password'))));
    pane.appendChild(ed);
    pane.appendChild(h('h4', T('Users')));
    pane.appendChild(box);
    function rootPw() {
      ed.textContent = '';
      const a = h('input', { type: 'password', autocomplete: 'new-password' }), b = h('input', { type: 'password', autocomplete: 'new-password' });
      ed.appendChild(h('h4', T('The system account\'s password (root)')));
      ed.appendChild(h('p.muted', T('The board\'s console and SSH login too, and what RTSP, ONVIF and NETIP clients log in with as root. Only the system account itself may change it.')));
      ed.appendChild(h('div.panel', row(T('New password'), a, null, 'user.password'), row(T('Again'), b)));
      ed.appendChild(h('div.acts', h('button.primary', { type: 'button', on: { click: async () => {
        if (a.value !== b.value) { VG.toast(T('The two passwords differ'), 'bad'); return; }
        const r = await VG.api('PUT', '/users/root', { password: a.value });
        if (!r.ok) { showErrors(ed, r); return; }
        ed.textContent = '';
        VG.toast(T('Password changed: log in again'), 'ok');
      } } }, T('Change password')), h('button', { type: 'button', on: { click: () => { ed.textContent = ''; } } }, T('Cancel'))));
    }
    let groups = [];
    async function draw() {
      const list = await VG.get('/users');
      groups = await VG.get('/groups');
      box.textContent = '';
      box.appendChild(h('div.scroll', h('table.t', h('thead', h('tr', [T('Name'), T('Group'), T('Enabled'), T('Password'), ''].map((x) => h('th', x)))),
        h('tbody', list.map((u) => h('tr', h('td', u.name), h('td', u.group), h('td', u.enabled ? T('yes') : T('no')), h('td', u.password_set ? T('set') : T('none')),
          h('td', h('button', { type: 'button', on: { click: () => edit(u) } }, T('Edit')), ' ',
            h('button.danger', { type: 'button', on: { click: async () => {
              if (!confirm(T('Remove {0}?', u.name))) return;
              const r = await VG.api('DELETE', '/users/' + encodeURIComponent(u.name));
              VG.toast(r.ok ? T('Removed') : VG.why(r), r.ok ? 'ok' : 'bad');
              draw();
            } } }, T('Remove')))))))));
      if (!list.length) box.appendChild(h('p.muted', T('No users yet: only the system account logs in.')));
    }
    function edit(u) {
      ed.textContent = '';
      const name = h('input', { value: u ? u.name : '', disabled: !!u, autocapitalize: 'none', spellcheck: 'false' });
      const grp = h('select', groups.map((g) => h('option', { value: g.name }, g.name)));
      grp.value = u ? u.group : 'user';
      const en = h('input', { type: 'checkbox' });
      en.checked = u ? u.enabled : true;
      const pw = h('input', { type: 'password', autocomplete: 'new-password', placeholder: u ? T('unchanged') : '' });
      ed.appendChild(h('h4', u ? T('Change the user') : T('A new user')));
      const f = h('div.panel', row(T('Name'), name, T('1 to 31 of a-z 0-9 _ . -'), 'user.name'), row(T('Group'), grp, null, 'user.group'),
        row(T('Enabled'), en, null, 'user.enabled'), row(T('Password'), pw, u ? T('Empty: kept.') : T('At least 4 characters.'), 'user.password'));
      ed.appendChild(f);
      ed.appendChild(h('div.acts', h('button.primary', { type: 'button', on: { click: async () => {
        const body = { group: grp.value, enabled: en.checked };
        if (pw.value) body.password = pw.value;
        if (!u) body.name = name.value;
        const r = u ? await VG.api('PUT', '/users/' + encodeURIComponent(u.name), body) : await VG.api('POST', '/users', body);
        if (!r.ok) { showErrors(ed, r); return; }
        VG.toast(T('Saved'), 'ok');
        ed.textContent = '';
        draw();
      } } }, u ? T('Save user') : T('Add user')), h('button', { type: 'button', on: { click: () => { ed.textContent = ''; } } }, T('Cancel'))));
    }
    await draw();
  }

  async function groupsPage(pane) {
    title(pane, T('Groups'), T('What each group\'s users may do. admin has every permission; user cannot be removed.'));
    const box = h('div.scroll');
    pane.appendChild(box);
    const extra = h('div');                 // what the plugins let each group do
    pane.appendChild(extra);
    let list = [], boxes = {}, picks = [];
    async function drawRights() {
      const d = await VG.get('/rights?lang=' + T.lang);
      extra.textContent = '';
      picks = [];
      for (const r of d.rights) {
        const pick = (who, label, value, off) => {
          const el = r.type === 'clients' ? h('select', { disabled: off }, [['off', T('Off')], ['view', T('View only')], ['full', T('Full')]].map(([v, l]) => h('option', { value: v }, l)))
            : h('input', { type: 'checkbox', disabled: off });
          if (r.type === 'clients') el.value = value; else el.checked = value;
          picks.push([who, r.id, () => (r.type === 'clients' ? el.value : el.checked), value]);
          return row(label, el);
        };
        extra.appendChild(h('h4', r.plugin + ': ' + r.label));
        extra.appendChild(h('div.panel', Object.keys(d.groups).map((g) => pick(g, g, d.groups[g][r.id], false)),
          pick(null, T('System account'), d.system[r.id], !d.system_editable)));
      }
    }
    async function saveRights() {
      const body = {};
      for (const [who, id, get, was] of picks) {
        if (get() === was) continue;
        const at = who === null ? (body.system = body.system || {}) : ((body.groups = body.groups || {})[who] = body.groups[who] || {});
        at[id] = get();
      }
      if (!Object.keys(body).length) return true;
      const r = await VG.api('PUT', '/rights', body);
      if (!r.ok) VG.toast(VG.why(r), 'bad');
      return r.ok;
    }
    async function draw() {
      list = await VG.get('/groups');
      boxes = {};
      box.textContent = '';
      box.appendChild(h('table.t', h('thead', h('tr', h('th', T('Group')), PERMS.map(([, l]) => h('th', l)), h('th'))),
        h('tbody', list.map((g) => h('tr', h('td', g.name + (g.members ? ' (' + g.members + ')' : '')), PERMS.map(([k]) => {
          const c = h('input', { type: 'checkbox', disabled: !g.editable });
          c.checked = !!g.permissions[k];
          (boxes[g.name] = boxes[g.name] || {})[k] = c;
          return h('td', c);
        }), h('td', g.builtin ? '' : h('button.danger', { type: 'button', on: { click: async () => {
          if (!confirm(T('Remove the group {0}?', g.name))) return;
          const r = await VG.api('DELETE', '/groups/' + encodeURIComponent(g.name));
          VG.toast(r.ok ? T('Removed') : VG.why(r), r.ok ? 'ok' : 'bad');
          draw();
        } } }, T('Remove'))))))));
      await drawRights();
    }
    const nn = h('input', { placeholder: T('new group'), autocapitalize: 'none', spellcheck: 'false' });
    pane.appendChild(h('div.acts', nn, h('button', { type: 'button', on: { click: async () => {
      const r = await VG.api('POST', '/groups', { name: nn.value, permissions: { live: true } });
      if (!r.ok) { VG.toast(VG.why(r) + ((r.data && r.data.errors) || []).map((e) => ': ' + e.message).join(''), 'bad'); return; }
      nn.value = '';
      draw();
    } } }, icon('plus'), T(' Add group'))));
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
      if (!await saveRights()) return;
      VG.toast(T('Saved'), 'ok');
      draw();
    }, () => draw()));
  }


  // ---- System -> Configuration: export, import, reset --------------------------------------
  // Operation's Export, Import and Factory reset, as on the screen
  // (ui_set_backup.c): `part` the one shown.
  const configPart = (part) => (pane) => configuration(pane, part);
  async function configuration(pane, part) {
    title(pane, T('Configuration'), part === 'reset' ? T('vigil\'s settings, or the whole firmware overlay, back to the image\'s. Recordings stay.')
      : T('Every setting, the users and the passwords in one file, to keep or to set up another recorder (docs/management.md). Recordings are not in it.'));
    const files = await VG.api('GET', '/system/config/files');
    const dests = files.ok ? files.data.destinations || [] : [];
    const disk = files.ok ? files.data.files || [] : [];
    const fname = (r, def) => { const m = /filename="?([^";]+)/.exec(r.headers.get('Content-Disposition') || ''); return m ? m[1] : def; };
    const why = async (r) => { if (!r) return T('no answer'); try { const d = await r.json(); return d.error || T('HTTP {0}', r.status); } catch (e) { return T('HTTP {0}', r.status); } };

    // export
    const secrets = h('select', h('option', { value: 'password' }, T('Sealed with a password')), h('option', { value: 'none' }, T('Left out')));
    const epw = h('input', { type: 'password', autocomplete: 'new-password' });
    const dest = h('select', h('option', { value: '' }, T('Download to this computer')), dests.map((d) => h('option', { value: d.path }, d.label || d.path)));
    secrets.onchange = () => { epw.disabled = secrets.value !== 'password'; };
    if (part === 'export') {
    pane.appendChild(h('div.panel', row(T('Passwords'), secrets, T('Left out: the cameras\' and users\' passwords must be typed again after an import.')),
      row(T('Password of the file'), epw, T('At least 4 characters; asked at the import.'), 'password'), row(T('Where'), dest)));
    pane.appendChild(h('div.acts', h('button.primary', { type: 'button', on: { click: async () => {
      const body = { secrets: secrets.value };
      if (secrets.value === 'password') body.password = epw.value;
      if (dest.value) body.destination = dest.value;
      VG.toast(T('Exporting…'));
      const r = await VG.raw('POST', '/system/config/export', JSON.stringify(body), { 'Content-Type': 'application/json' });
      if (!r || !r.ok) { VG.toast(T('Export: {0}', await why(r)), 'bad'); return; }
      if (dest.value) { const d = await r.json(); VG.toast(T('Written to {0}', d.path), 'ok'); return; }
      VG.save(await r.blob(), fname(r, 'vigil-config.tar'));
    } } }, icon('download'), T(' Export'))));
    }

    // import
    const file = h('input', { type: 'file', accept: '.tar,application/x-tar' });
    const from = h('select', h('option', { value: '' }, T('A file from this computer')), disk.map((f) => h('option', { value: f.path }, f.name)));
    const ipw = h('input', { type: 'password', autocomplete: 'off' });
    const keepHost = h('input', { type: 'checkbox' });
    const sum = h('div');
    if (part === 'import') pane.appendChild(h('div.panel', row(T('Source'), from), row(T('File'), file), row(T('Password of the file'), ipw),
      row(T('Keep this recorder\'s host name'), keepHost)));
    async function imp(dry) {
      let r;
      if (from.value) {
        r = await VG.raw('POST', '/system/config/import', JSON.stringify({ path: from.value, password: ipw.value || undefined, dry_run: dry, hostname: !keepHost.checked }),
          { 'Content-Type': 'application/json' });
      } else {
        if (!file.files[0]) { VG.toast(T('Choose a file'), 'bad'); return; }
        const hd = { 'Content-Type': 'application/x-tar' };
        if (ipw.value) hd['X-Config-Password'] = ipw.value;
        r = await VG.raw('POST', '/system/config/import?dry_run=' + (dry ? 1 : 0) + '&hostname=' + (keepHost.checked ? 0 : 1), file.files[0], hd);
      }
      sum.textContent = '';
      let d = null;
      try { d = await r.json(); } catch (e) { /* none */ }
      if (!r || !r.ok) { VG.toast(T('Import: {0}', (d && d.error) || (r ? T('HTTP {0}', r.status) : T('no answer'))), 'bad'); }
      const s2 = d && (d.summary || (d.lines ? d : null));
      if (s2) {
        sum.appendChild(h('div.panel', (s2.lines || []).map((l) => h('div.row.ro', h('label', l.kind), h('div.ctl', { class: l.kind === 'warning' ? 'lv-warning' : '' }, l.text)))));
        if (s2.from) sum.appendChild(h('p.muted', T('Made on {0}, {1}, vigil {2}', s2.from.hostname || '?', s2.from.created || '', s2.from.vigil_version || '')));
      }
      if (r && r.ok && dry) sum.appendChild(h('div.acts', h('button.danger', { type: 'button', on: { click: () => { if (confirm(T('Replace this recorder\'s settings and users with the file\'s?'))) imp(false); } } }, T('Import it'))));
      if (r && r.ok && !dry) {
        VG.toast(T('Imported'), 'ok');
        if (d.reboot_required) sum.appendChild(h('div.acts', h('span', T('The network settings come in with a reboot. ')),
          h('button.danger', { type: 'button', on: { click: () => VG.api('POST', '/system/reboot') } }, T('Reboot now'))));
      }
    }
    if (part === 'import') {
      pane.appendChild(h('div.acts', h('button', { type: 'button', on: { click: () => imp(true) } }, T('Check the file'))));
      pane.appendChild(sum);
    }
    if (part !== 'reset') return;

    // reset
    const net = h('input', { type: 'checkbox' });
    pane.appendChild(h('div.panel', row(T('Also the network'), net, T('The interfaces and the Wi-Fi network, then a reboot: the recorder may come back at another address.'))));
    const reset = async (body, ask) => {
      if (!confirm(ask) || !confirm(T('Sure? This cannot be undone.'))) return;
      const r = await VG.api('POST', '/system/reset', body);
      VG.toast(r.ok ? T('Reset{0}', r.data.rebooting ? T(': rebooting') : '') : VG.why(r), r.ok ? 'ok' : 'bad');
    };
    pane.appendChild(h('div.acts',
      h('button.danger', { type: 'button', on: { click: () => reset({ level: 'vigil', network: net.checked }, T('Reset vigil\'s settings: the cameras, the users (all but root) and every setting go back to the image\'s?')) } }, T('Reset vigil\'s settings')),
      h('button.danger', { type: 'button', on: { click: () => reset({ level: 'factory' }, T('Factory reset: the whole firmware overlay is erased and the recorder reboots. Recordings stay.')) } }, T('Factory reset'))));
  }


  // ---- System -> Mode: the recorder's channel mode (docs/web.md, docs/api.md) -------------
  // As on the screen (Operation > Mode): an NVR's channel counts, or a
  // DVR's table, a row a mode, a column a kind of input; a row chosen says
  // what applying it does (dry_run) above a red Apply; the recorder saves
  // it and reboots.
  // An NVR whose decoders and analytics share its video memory (d.nvr):
  // as the screen's (ui_set_mode.c nvr_build): Decoding, the largest
  // picture and the local display, each change computing the table again;
  // a row per channel count with the analytics that fit, the one chosen
  // saying why a kind does not; the warning and Apply.
  const DISP_HELP = {
    live: T('Cameras and menus on this screen.'),
    menus: T('Menus only here; cameras on the web and the app.'),
    none: T('Nothing here, no zero channel; use the web and the app.'),
  };
  // the mode running (the platform's own when none is chosen) is no row
  const noMatch = (d) => h('p.warn', T('The mode running now, {0}, is none of these rows.', d.current.name));
  async function modeNvr(pane, d) {
    const n = d.nvr, ai = n.analytics !== false, vm = d.video_memory;
    pane.textContent = '';
    title(pane, T('Mode'), ai ? T('Channels, decoding and the analytics, in the video memory.') : T('Channels and decoding, in the video memory.'));
    const resName = (k) => (n.resolutions.find((x) => x.key === k) || {}).name;
    const dispName = (k) => T((n.displays.find((x) => x.key === k) || { name: '' }).name);
    // what is in force: the dropdowns and the row chosen; a trade saved
    // but not laid out yet says it waits
    if (n.pending) pane.appendChild(h('p.warn', T('Saved: takes effect after {0}', d.platform.reboots ? T('the reboot.') : T('vigild restarts.'))));
    const resSel = h('select', { name: 'max_res' }, n.resolutions.map((x) => h('option', { value: x.key }, T(x.name))));
    resSel.value = n.table_max_res;
    const dispSel = h('select', { name: 'display' }, n.displays.map((x) => h('option', { value: x.key }, T(x.name))));
    dispSel.value = n.table_display;
    // Playback, as the screen's (ui_set_mode.c): the main streams at once,
    // a number; beside it the sub-streams the row chosen leaves room for
    const plays = n.playbacks || [];
    const playSel = h('select', { name: 'playback' }, plays.map((x) => h('option', { value: String(x) }, String(x))));
    if (plays.length) playSel.value = String(n.table_playback);
    const subsIn = h('input', { name: 'sub_playback', readonly: true, tabindex: -1, size: 3, style: { width: '4em', marginLeft: '6px' } });
    const again = async () => {
      const r = await VG.api('GET', '/system/mode?max_res=' + encodeURIComponent(resSel.value) + '&display=' + encodeURIComponent(dispSel.value) +
        (plays.length ? '&playback=' + encodeURIComponent(playSel.value) : ''));
      if (r.ok && r.data.nvr) modeNvr(pane, r.data);
    };
    resSel.addEventListener('change', again);
    dispSel.addEventListener('change', again);
    playSel.addEventListener('change', again);
    pane.appendChild(h('h4', T('Decoding')));
    pane.appendChild(h('div.panel',
      row(T('Max Resolution'), resSel, T('Larger cameras show their sub-stream.')),
      row(T('Local display'), dispSel, DISP_HELP[n.table_display]),
      plays.length && n.table_display === 'live'
        ? row(T('Playback'), h('span', playSel, h('span.muted', { style: { marginLeft: '16px' } }, T('Sub-stream playback')), subsIn),
          T('Main streams at once; sub-streams: cameras that record one.')) : null));
    pane.appendChild(h('h4', ai ? T('Channels and analytics') : T('Channels')));
    const kinds = ai ? n.kinds : [];
    const body = h('tbody');
    const why = h('div.kinds'), what = h('div.panel.hidden'), act = h('div.acts.hidden');
    let sel = null;
    const pick = (m) => {
      sel = m;
      subsIn.value = m.fits && m.sub_playback != null ? String(m.sub_playback) : '-';
      why.textContent = '';
      if (!m.fits) why.appendChild(h('p.bad', T('{0} channels: {1}.', m.channels, m.why)));
      else if (!ai) why.appendChild(h('p', T('{0} channels: decoders {1} MB, {2} MB free.', m.channels, m.decoders_mb, m.analytics_mb)));
      else why.appendChild(h('p', T('{0} channels: decoders {1} MB, analytics {2} MB.', m.channels, m.decoders_mb, m.analytics_mb)));
      if (m.fits && m.decoders_note) why.appendChild(h('p.note', T('Only shown tiles decode: {0}.', m.decoders_note)));
      if (m.fits && m.rate_note) why.appendChild(h('p.warn', T('⚠ Near the limit: {0}.', m.rate_note)));
      if (m.fits && m.playback_note) why.appendChild(h('p.warn', T('⚠ Playback: {0}.', m.playback_note)));
      if (m.fits && ai) {
        for (const k of kinds) if (!m.kinds[k.key].fits) why.appendChild(h('p.note', T(k.name) + ': ' + m.kinds[k.key].why + '.'));
        if (m.analysed) why.appendChild(h('p.note', T.n(m.analysed, 'Detection on up to {0} camera, each every {1} s.', 'Detection on up to {0} cameras, each every {1} s.', m.analysed, (m.look_ms / 1000).toFixed(1))));
      }
      what.textContent = '';
      if ((m.current && !(vm && vm.split_needed)) || !m.fits) { what.classList.add('hidden'); act.classList.add('hidden'); return; }
      what.classList.remove('hidden');
      what.appendChild(h('p.warn', T('⚠ {0} channels at {1}, {2}: the recorder reboots, no recording for about a minute.', m.channels, resName(n.table_max_res), dispName(n.table_display).toLowerCase())));
      act.classList.remove('hidden');
    };
    let first = null;
    for (const m of n.rows) {
      const radio = h('input', { type: 'radio', name: 'mode', value: m.id, on: { change: () => pick(m) } });
      if (m.current || (m.channels_in_force && !first)) { radio.checked = true; first = m; }
      body.appendChild(h('tr' + (m.fits ? '' : '.na'), { dataset: { mode: m.id } },
        h('td', h('label', radio, T(' {0} channels', m.channels))),
        kinds.map((k) => h('td' + (m.fits && m.kinds[k.key].fits ? '.ok' : '.na'), m.fits && m.kinds[k.key].fits ? '✓' : '-')),
        h('td' + (m.fits ? '' : '.bad'), m.fits ? T('{0} MB', (ai ? m.analytics_mb : m.decoders_mb)) : T('does not fit'))));
    }
    pane.appendChild(h('div.panel', h('p.note', (ai ? T('What fits in {0} MB of video memory at {1}.', n.video_mb, resName(n.table_max_res))
      : T('No analytics engine. Video memory: {0} MB at {1}.', n.video_mb, resName(n.table_max_res))) +
      (n.decoder === false ? T(' No decoder yet.') : '') + (n.measured === false ? T(' Estimated, not measured.') : '')),
      vm && vm.short ? h('p.warn', vm.split_needed
        ? T('{0} MB of video memory needed, {1} MB set. Applying again sets {2} MB and {3} MB for Linux.', vm.needed_mb, vm.set_mb, vm.split_needed.media_mb, vm.split_needed.linux_mb)
        : T('{0} MB of video memory needed, {1} MB is the most here: large cameras may show their sub-stream.', vm.needed_mb, vm.set_mb)) : null,
      first ? null : noMatch(d),
      h('table.t.modes', h('thead', h('tr', h('th', T('Channels')), kinds.map((k) => h('th', T(k.name))), h('th', ai ? T('For analytics') : T('Video memory')))), body), why));
    pane.appendChild(what);
    act.appendChild(h('button.danger', { type: 'button', on: { click: async () => {
      if (!sel || !confirm(T('Apply {0} channels at {1}, {2}? The recorder reboots; recording stops until it is back.', sel.channels, resName(n.table_max_res), dispName(n.table_display)))) return;
      const a = await VG.api('PUT', '/system/mode', Object.assign({ id: sel.id, max_res: n.table_max_res, display: n.table_display },
        plays.length && n.table_playback ? { playback: Number(n.table_playback) } : {}));
      VG.toast(a.ok ? (a.data.rebooting ? T('Saved: the recorder reboots') : (a.data.message || T('Saved'))) : VG.why(a), a.ok ? 'ok' : 'bad');
    } } }, d.platform.reboots ? T('Apply and reboot') : T('Apply')));
    pane.appendChild(act);
    if (first) pick(first);
  }

  async function modePage(pane) {
    const r = await VG.api('GET', '/system/mode');
    if (!r.ok) { pane.appendChild(h('p.note', VG.why(r))); return; }
    if (r.data.nvr) return modeNvr(pane, r.data);
    const d = r.data, dvr = d.platform.analog_inputs > 0;
    title(pane, T('Mode'), dvr
      ? T('Each row is a mode: how many channels of each kind it runs. Analog inputs are always the first channels (CAM1 on), the IP cameras after them. Only the modes this recorder can run are listed.')
      : T('How many channels the recorder runs, as many as it can decode.'));
    const fmtName = (k) => k.toUpperCase();
    const cols = [];
    if (dvr) {
      for (const m of d.modes) if (m.analog && cols.indexOf('a:' + m.analog_format) < 0) cols.push('a:' + m.analog_format);
      for (const m of d.modes) if (m.ip && cols.indexOf('i:' + m.ip_format) < 0) cols.push('i:' + m.ip_format);
    }
    const head = h('tr', h('th', ''), dvr ? cols.map((c) => h('th', (c[0] === 'i' ? 'IP ' : '') + fmtName(c.slice(2)))) : h('th', T('Channels')), h('th', ''));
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
      if (!p.ok) { what.appendChild(h('p.bad', T('{0} cannot run here: {1}', m.name, VG.why(p)))); act.classList.add('hidden'); return; }
      what.appendChild(h('p.warn', T('Applying {0}{1}', m.name, d.platform.reboots
        ? T(' restarts the recorder: the mode is saved{0} and the recorder reboots. Nothing is recorded until it is back, about a minute.', p.data.linux_mb ? T(', Linux gets {0} MB and the video {1} MB of the memory,', p.data.linux_mb, p.data.media_mb) : '')
        : T(' saves it; vigild does not reboot this system, so restart vigild for the new channels.'))));
      if (p.data.moved.length) what.appendChild(h('p', T('Analog inputs come first: {0}.', p.data.moved.map((x) => T('CAM{0} becomes CAM{1}', x.from, x.to)).join(', '))));
      if (p.data.dropped.length) what.appendChild(h('p.bad', T('No room for {0}, taken off the channels (their recordings stay on the disk): {1}', p.data.dropped.length === 1 ? T('this IP camera') : T('these IP cameras'), p.data.dropped.map((x) => VG.chanName(x.camera, x.name)).join(', '))));
      if (!m.verified) what.appendChild(h('p.note', T('Not verified: this mode fits what the recorder\'s chips are rated for, but has not been run on such a board yet.')));
      act.classList.remove('hidden');
    };
    for (const m of d.modes) {
      const radio = h('input', { type: 'radio', name: 'mode', value: m.id, on: { change: () => pick(m) } });
      if (m.current) radio.checked = true;
      const cells = dvr ? cols.map((c) => h('td', String(c === 'a:' + m.analog_format ? m.analog : c === 'i:' + m.ip_format ? m.ip : '') || ''))
        : h('td', m.name);
      body.appendChild(h('tr', { dataset: { mode: m.id } }, h('td', radio), cells, h('td', m.current ? T('In force') : m.verified ? '' : T('Not verified'))));
    }
    if (d.modes.length && !d.modes.some((m) => m.current)) pane.appendChild(noMatch(d));
    pane.appendChild(h('table.t.modes', h('thead', head), body));
    pane.appendChild(what);
    act.appendChild(h('button.danger', { type: 'button', on: { click: async () => {
      if (!sel || !confirm(T('Apply {0}? {1}', sel.name, d.platform.reboots ? T('The recorder reboots; recording stops until it is back.') : T('The channels change.')))) return;
      const a = await VG.api('PUT', '/system/mode', { id: sel.id });
      VG.toast(a.ok ? (a.data.rebooting ? T('Saved: the recorder reboots') : (a.data.message || T('Saved'))) : VG.why(a), a.ok ? 'ok' : 'bad');
    } } }, d.platform.reboots ? T('Apply and reboot') : T('Apply')));
    pane.appendChild(act);
  }

  // ---- the list (settings.js's S: the group, id, title, permission, page, order, icon) ----
  S('system', 'general', T('General'), 'system', general, 10, 'settings');
  S('system', 'api', T('HTTP API'), 'users', sectionPage('api'), 20, 'network');
  VG.subpage({ group: 'system', id: 'zero', title: T('Zero channel'), perm: 'users', order: 30, icon: 'desktop', render: zeroPage });
  S('operation', 'status', T('Status'), 'system', statusPage, 10, 'chartline');
  // its figures are /status's (live)
  VG.subpage({ group: 'operation', id: 'bitrate', title: T('Bitrate'), perm: 'system', perms: ['system', 'live'], order: 20, icon: 'traffic', render: bitratePage });
  VG.subpage({ group: 'operation', id: 'firmware', title: T('Upgrade'), perm: 'system', order: 30, icon: 'download', render: upgradePage });
  S('operation', 'maintenance', T('Maintenance'), 'system', maintenancePage, 50, 'calendar');
  S('operation', 'mode', T('Mode'), 'system', modePage, 60, 'operation');
  for (const [id, t, ord, ic] of [['export', T('Export'), 70, 'floppy'], ['import', T('Import'), 80, 'server'], ['reset', T('Factory reset'), 90, 'stethoscope']]) {
    VG.subpage({ group: 'operation', id, title: t, perm: 'system', perms: ['system', 'users'], order: ord, icon: ic, render: configPart(id) });
  }
  // Logs at 100 (logs.js).
  S('account', 'users', T('Users'), 'users', users, 10, 'users');
  S('account', 'groups', T('Groups'), 'users', groupsPage, 20, 'usersgroup');
})();
