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
      grid.appendChild(tile('Decoders', 'film', d.decoders.open + (d.decoders.max ? ' / ' + d.decoders.max : '') + ' open', '',
        [d.decoders.detection_pct != null ? 'Detection engine: ' + d.decoders.detection_pct + ' % used' : null],
        spark(d.decoders.open_hist, d.decoders.max || null)));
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
          const s = on && x.main ? VG.sigStatus(x, x.main.status) : 'empty', k = (x.main_kbps || 0) + (x.sub_kbps || 0);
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
          // an analog input by its signal, its format detected as its resolution (the screen's)
          const s = VG.sigStatus(x, x.status), live = s === 'live', hasMain = x.running && x.status !== 'disabled' && x.main;
          const ms = hasMain ? VG.sigStatus(x, x.main.status) : '';
          const res = live && x.kind === 'analog' && x.signal_label ? x.signal_label : live && x.width ? x.width + 'x' + x.height : '-';
          return h('tr', h('td', String(x.camera)), h('td', x.status === 'empty' ? '-' : x.name || x.title || 'CAM' + x.camera),
            cell(stateWord(s, x.state, x.no_decoder), stateLvl(s)), h('td', live && x.view ? x.view : '-'),
            h('td', live && x.codec ? x.codec : '-'), h('td', res), h('td', live ? String(x.fps) : '-'),
            cell(hasMain ? stateWord(ms, x.main.state) : '-', hasMain ? stateLvl(ms) : ''), h('td', x.rec_state || 'off'),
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
  // An NVR whose decoders and analytics share its video memory (d.nvr):
  // as the screen's (ui_set_mode.c nvr_build): Decoding, the largest
  // picture and the local display, each change computing the table again;
  // a row per channel count with the analytics that fit, the one chosen
  // saying why a kind does not; the warning and Apply.
  const DISP_HELP = {
    live: 'Live view: the cameras on this screen, each tile its sub-stream, full screen and playback the main stream up to the size chosen above.',
    menus: 'Menus only: this screen shows the menus over black, no camera and no playback here; the web and the app still show them (they decode the streams themselves). The live view\'s decoders and its video plane go to the analytics.',
    none: 'None: nothing on this screen and no zero channel (it encodes the screen); use the web and the app. The menus\' plane and the zero channel\'s encoder go to the analytics too.',
  };
  // a recorder without an analytics engine (n.analytics false): what it no longer decodes
  const DISP_HELP_PLAIN = {
    live: DISP_HELP.live,
    menus: 'Menus only: this screen shows the menus over black, no camera and no playback here; the web and the app still show them (they decode the streams themselves). Nothing is decoded here.',
    none: 'None: nothing on this screen and no zero channel (it encodes the screen); use the web and the app. Nothing is decoded or drawn here.',
  };
  // the mode running (the platform's own when none is chosen) is no row
  const noMatch = (d) => h('p.warn', 'The mode running now, ' + d.current.name + ', is none of these rows.');
  async function modeNvr(pane, d) {
    const n = d.nvr, ai = n.analytics !== false;
    pane.textContent = '';
    title(pane, 'Mode', ai ? 'How many channels the recorder runs, the largest camera picture it decodes and what its own screen shows; the video memory left goes to the recorder\'s analytics.'
      : 'How many channels the recorder runs, the largest camera picture it decodes and what its own screen shows, in its video memory.');
    const resName = (k) => (n.resolutions.find((x) => x.key === k) || {}).name;
    const dispName = (k) => (n.displays.find((x) => x.key === k) || {}).name;
    // what is in force: the dropdowns and the row chosen; a trade saved
    // but not laid out yet says it waits
    if (n.pending) pane.appendChild(h('p.warn', 'The mode saved takes effect after the ' + (d.platform.reboots ? 'reboot' : 'restart of vigild') + '.'));
    const resSel = h('select', { name: 'max_res' }, n.resolutions.map((x) => h('option', { value: x.key }, x.name)));
    resSel.value = n.table_max_res;
    const dispSel = h('select', { name: 'display' }, n.displays.map((x) => h('option', { value: x.key }, x.name)));
    dispSel.value = n.table_display;
    // the playback laid out for, as the screen's (ui_set_mode.c)
    const plays = n.playbacks || [];
    const playSel = h('select', { name: 'playback' }, plays.map((x) => h('option', { value: x.key }, x.count + ' from ' + (x.from === 'sub' ? 'sub-streams' : 'main streams'))));
    if (plays.length) playSel.value = n.table_playback;
    const again = async () => {
      const r = await VG.api('GET', '/system/mode?max_res=' + encodeURIComponent(resSel.value) + '&display=' + encodeURIComponent(dispSel.value) +
        (plays.length ? '&playback=' + encodeURIComponent(playSel.value) : ''));
      if (r.ok && r.data.nvr) modeNvr(pane, r.data);
    };
    resSel.addEventListener('change', again);
    dispSel.addEventListener('change', again);
    playSel.addEventListener('change', again);
    const playHelp = 'The cameras the screen\'s Playback plays at once, from their main streams or their recorded sub-streams (a fraction of the decoding). While it is open the live view\'s decoders are given back, so the larger of the two counts.' +
      (n.sub_recorded ? ' ' + n.sub_recorded + ' of the ' + n.cameras + ' cameras record their sub-stream too: they play from it.'
        : ' No camera records its sub-stream (Record > Record Mode): playback from sub-streams needs it.');
    pane.appendChild(h('h4', 'Decoding'));
    pane.appendChild(h('div.panel',
      row('Largest camera picture decoded', resSel, 'The largest main stream decoded for this screen (full screen, playback). A camera whose main stream is larger still records it, and shows its sub-stream. ' +
        (ai ? 'A smaller size leaves more video memory to the analytics.' : 'A smaller size takes less video memory.')),
      row('Local display', dispSel, (ai ? DISP_HELP : DISP_HELP_PLAIN)[n.table_display]),
      plays.length && n.table_display === 'live' ? row('Playback at once', playSel, playHelp) : null));
    pane.appendChild(h('h4', ai ? 'Channels and analytics' : 'Channels'));
    const kinds = ai ? n.kinds : [];
    const body = h('tbody');
    const why = h('div.kinds'), what = h('div.panel.hidden'), act = h('div.acts.hidden');
    let sel = null;
    const pick = (m) => {
      sel = m;
      why.textContent = '';
      if (!m.fits) why.appendChild(h('p.bad', m.channels + ' channels: ' + m.why + '.'));
      else if (!ai) why.appendChild(h('p', m.channels + ' channels: ' + m.decoders_mb + ' MB of video memory for the decoders and the screen, ' + m.analytics_mb + ' MB free.'));
      else why.appendChild(h('p', m.channels + ' channels: ' + m.decoders_mb + ' MB of video memory for the decoders and the screen, ' + m.analytics_mb + ' MB for the analytics.'));
      if (m.fits && m.decoders_note) why.appendChild(h('p.note', 'Only the tiles on screen are decoded: ' + m.decoders_note + '.'));
      if (m.fits && m.rate_note) why.appendChild(h('p.warn', '\u26a0 Near the limit: ' + m.rate_note + '.'));
      if (m.fits && m.playback_note) why.appendChild(h('p.warn', '\u26a0 Playback: ' + m.playback_note + '.'));
      if (m.fits && ai) {
        for (const k of kinds) if (!m.kinds[k.key].fits) why.appendChild(h('p.note', k.name + ': ' + m.kinds[k.key].why + '.'));
        if (m.analysed) why.appendChild(h('p.note', 'Detection on up to ' + m.analysed + ' camera' + (m.analysed === 1 ? '' : 's') + ': with all of them on, the engine looks at each every ' + (m.look_ms / 1000).toFixed(1) + ' s.'));
      }
      what.textContent = '';
      if (m.current || !m.fits) { what.classList.add('hidden'); act.classList.add('hidden'); return; }
      what.classList.remove('hidden');
      what.appendChild(h('p.warn', 'Applying ' + m.channels + ' channels at ' + resName(n.table_max_res) + ', ' + (dispName(n.table_display) || '').toLowerCase() +
        (ai ? ', restarts the recorder: the video memory is laid out again at start (' + m.decoders_mb + ' MB for the decoders, ' + m.analytics_mb + ' MB for the analytics).'
          : ', restarts the recorder: the decoders take up to ' + m.decoders_mb + ' MB of video memory.') + ' Nothing is recorded until it is back, about a minute.'));
      act.classList.remove('hidden');
    };
    let first = null;
    for (const m of n.rows) {
      const radio = h('input', { type: 'radio', name: 'mode', value: m.id, on: { change: () => pick(m) } });
      if (m.current || (m.channels_in_force && !first)) { radio.checked = true; first = m; }
      body.appendChild(h('tr' + (m.fits ? '' : '.na'), { dataset: { mode: m.id } },
        h('td', h('label', radio, ' ' + m.channels + ' channels')),
        kinds.map((k) => h('td' + (m.fits && m.kinds[k.key].fits ? '.ok' : '.na'), m.fits && m.kinds[k.key].fits ? '✓' : '-')),
        h('td' + (m.fits ? '' : '.bad'), m.fits ? (ai ? m.analytics_mb : m.decoders_mb) + ' MB' : 'does not fit')));
    }
    pane.appendChild(h('div.panel', h('p.note', (ai ? 'Each row: how many channels, and which of the recorder\'s own analytics fit beside them in its ' + n.video_mb + ' MB of video memory at ' + resName(n.table_max_res) + '. A kind that does not fit is greyed; choose a row to see why.'
      : 'No analytics engine on this recorder. Each row: how many channels, and the video memory their decoders take of its ' + n.video_mb + ' MB at ' + resName(n.table_max_res) + '. A row that does not fit is greyed; choose it to see why.') +
      (n.decoder === false ? ' No decoder on this recorder yet: no row decodes a camera.' : '') +
      (n.measured === false ? ' The figures are estimated from the SDK\'s sizing, not measured on this recorder.' : '')),
      first ? null : noMatch(d),
      h('table.t.modes', h('thead', h('tr', h('th', 'Channels'), kinds.map((k) => h('th', k.name)), h('th', ai ? 'For analytics' : 'Video memory'))), body), why));
    pane.appendChild(what);
    act.appendChild(h('button.danger', { type: 'button', on: { click: async () => {
      if (!sel || !confirm('Apply ' + sel.channels + ' channels at ' + resName(n.table_max_res) + ', ' + dispName(n.table_display) + '? The recorder reboots; recording stops until it is back.')) return;
      const a = await VG.api('PUT', '/system/mode', Object.assign({ id: sel.id, max_res: n.table_max_res, display: n.table_display },
        n.table_playback ? { playback: n.table_playback } : {}));
      VG.toast(a.ok ? (a.data.rebooting ? 'Saved: the recorder reboots' : (a.data.message || 'Saved')) : VG.why(a), a.ok ? 'ok' : 'bad');
    } } }, d.platform.reboots ? 'Apply and reboot' : 'Apply'));
    pane.appendChild(act);
    if (first) pick(first);
  }

  async function modePage(pane) {
    const r = await VG.api('GET', '/system/mode');
    if (!r.ok) { pane.appendChild(h('p.note', VG.why(r))); return; }
    if (r.data.nvr) return modeNvr(pane, r.data);
    const d = r.data, dvr = d.platform.analog_inputs > 0;
    title(pane, 'Mode', dvr
      ? 'Each row is a mode: how many channels of each kind it runs. Analog inputs are always the first channels (CAM1 on), the IP cameras after them. Only the modes this recorder can run are listed.'
      : 'How many channels the recorder runs, as many as it can decode.');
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
    if (d.modes.length && !d.modes.some((m) => m.current)) pane.appendChild(noMatch(d));
    pane.appendChild(h('table.t.modes', h('thead', head), body));
    pane.appendChild(what);
    act.appendChild(h('button.danger', { type: 'button', on: { click: async () => {
      if (!sel || !confirm('Apply ' + sel.name + '? ' + (d.platform.reboots ? 'The recorder reboots; recording stops until it is back.' : 'The channels change.'))) return;
      const a = await VG.api('PUT', '/system/mode', { id: sel.id });
      VG.toast(a.ok ? (a.data.rebooting ? 'Saved: the recorder reboots' : (a.data.message || 'Saved')) : VG.why(a), a.ok ? 'ok' : 'bad');
    } } }, d.platform.reboots ? 'Apply and reboot' : 'Apply'));
    pane.appendChild(act);
  }

  // ---- the list (settings.js's S: the group, id, title, permission, page, order, icon) ----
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
})();
