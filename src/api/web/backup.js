// SPDX-License-Identifier: GPL-3.0-or-later
// backup.js: Backup (docs/web.md "Settings"), the screen's BACKUP
// (ui_backup.c): recordings found and downloaded to this computer, or
// copied to a disk or share of the recorder by jobs that run in vigild
// (docs/api.md, Video backup).
//
//   Search   what to look for: cameras (All, or each), stream, all
//            recordings or events (of a type), the days on a calendar that
//            marks those with video (a click a day, a second click the range
//            to it), the hours; what was found, a row per segment to tick
//            (each a file of its own) or download alone, the total; where
//            they go: this computer (Download), or a destination with its
//            free room, the files' layout, gaps, size, unmount when done
//            (Back up).
//   Timelapse a camera's days as one short MP4 (docs/recording.md,
//            "Time-lapse"): from, to, the hours of each day, how long or how
//            fast; what it would be is asked as they change.
//   Jobs     the backups, newest first: progress, speed, time left, Cancel;
//            once done the files, Unmount (safe to remove) and Remove.
'use strict';
(function () {
  const { h, icon } = VG;
  const EVENTS = [['', T('All recordings')], ['any', T('Events: any')], ['motion', T('Motion')], ['human', T('Human')], ['face', T('Face')], ['vehicle', T('Vehicle')],
    ['line_crossing', T('Line crossing')], ['intrusion', T('Intrusion')], ['video_loss', T('Video loss')], ['tamper', T('Tamper')], ['alarm_input', T('Alarm input')], ['other', T('Other')]];
  // The names of what a recording may hold: those searched for, and the rest.
  const EV_NAME = Object.assign(Object.fromEntries(EVENTS.slice(2)), { disk: T('Disk'), plate: T('Plate'), animal: T('Animal'), loitering: T('Loitering') });
  // A row's last word: for events searched for, which are in it; else how it
  // was recorded, all the time or for an event (then which).
  const kindOf = (s, byEvent) => {
    const names = (s.events || []).map((e) => EV_NAME[e] || e).join(', ');
    return byEvent || s.kind === 'event' ? names || T('Event') : T('Continuous');
  };
  const MONTHS = [T('January'), T('February'), T('March'), T('April'), T('May'), T('June'), T('July'), T('August'), T('September'), T('October'), T('November'), T('December')];
  const pad = (n) => String(n).padStart(2, '0');
  const SPANS_MAX = 256;
  const PC = 'pc';                          // the destination that is this computer, not one of the recorder's
  const mb = (b) => (b >= 1e9 ? T('{0} GB', (b / 1e9).toFixed(1)) : T('{0} MB', (b / 1e6).toFixed(1)));
  const F = VG.fmt, hm = (t) => F.time(t, false), dt = (t) => F.dt(t);
  const len = (s) => { s = Math.max(0, Math.round(s)); return T('{0} min {1} s', (s >= 3600 ? Math.floor(s / 3600) + ' h ' : '') + pad(Math.floor(s / 60) % 60), pad(s % 60)); };
  const midnight = (d) => new Date(d.getFullYear(), d.getMonth(), d.getDate()).getTime() / 1000;

  // What a search chose stays while the page is open elsewhere, as the
  // screen keeps it (this page's module, not the browser's storage).
  const G = { cams: null, stream: 'main', ev: '', month: null, from: null, to: null, picking: false, fromS: 0, toS: 86340,
    spans: [], ticked: new Set(), searched: false, layout: 'frag', gaps: 'keep', split: 0, byEvent: false, eject: false, dest: PC, zip: false };

  // The live status, asked for when the page is opened before it has come.
  const status = async () => VG.status || (VG.can('live') && (await VG.api('GET', '/status')).data) || {};

  async function searchPage(pane) {
    const st = await status();
    const chans = (st.channels || []).map((c, i) => ({ n: i + 1, on: !!(c.running || c.url || c.host) }));
    const any = chans.some((c) => c.on);
    const cams = chans.filter((c) => !any || c.on).map((c) => c.n);
    if (!G.cams) G.cams = new Set(cams);
    const today = new Date();
    if (!G.month) G.month = new Date(today.getFullYear(), today.getMonth(), 1);
    if (G.from == null) { G.from = G.to = midnight(today); }
    const left = h('div.bk-left'), right = h('div.bk-right');
    pane.appendChild(h('div.bk', left, right));
    pane.appendChild(h('p.muted', T('Search finds the recordings: tick them and download, or back them up to a disk of the recorder.')));

    // ---- left: what to look for ----
    const chips = h('div.chpick');
    const drawChips = () => {
      chips.textContent = '';
      const all = cams.length && cams.every((n) => G.cams.has(n));
      chips.appendChild(h('button' + (all ? '.on' : ''), { type: 'button', on: { click: () => { G.cams = new Set(all ? [] : cams); drawChips(); loadDays(); } } }, T('All')));
      for (const n of cams) {
        chips.appendChild(h('button' + (G.cams.has(n) ? '.on' : ''), { type: 'button', on: { click: () => { if (G.cams.has(n)) G.cams.delete(n); else G.cams.add(n); drawChips(); loadDays(); } } }, String(n)));
      }
    };
    const stream = h('select', h('option', { value: 'main' }, T('Main stream')), h('option', { value: 'sub' }, T('Sub-stream')));
    stream.value = G.stream;
    stream.onchange = () => { G.stream = stream.value; loadDays(); };
    const ev = h('select', EVENTS.map(([v, t]) => h('option', { value: v }, t)));
    ev.value = G.ev;
    ev.onchange = () => { G.ev = ev.value; };
    const calMon = h('b'), calDays = h('div.days');
    const cal = h('div.cal', h('div.mon', h('button', { type: 'button', title: T('Previous month'), on: { click: () => { G.month = new Date(G.month.getFullYear(), G.month.getMonth() - 1, 1); loadDays(); } } }, '‹'),
      calMon, h('button', { type: 'button', title: T('Next month'), on: { click: () => { G.month = new Date(G.month.getFullYear(), G.month.getMonth() + 1, 1); loadDays(); } } }, '›')), calDays);
    const fromL = h('span'), toL = h('span');
    const fromT = F.timeField(G.fromS), toT = F.timeField(G.toS);
    const range = () => {
      fromL.textContent = F.date(G.from);
      toL.textContent = F.date(G.to);
    };
    let gen = 0;
    async function loadDays() {
      const my = ++gen, m = G.month;
      calMon.textContent = MONTHS[m.getMonth()] + ' ' + m.getFullYear();
      const has = new Set();
      for (const n of G.cams) {
        const r = await VG.api('GET', '/record/days?camera=' + n + '&stream=' + G.stream + '&month=' + m.getFullYear() + '-' + pad(m.getMonth() + 1));
        if (r.ok) for (const d of r.data.days) has.add(d);
      }
      if (my !== gen) return;
      calDays.textContent = '';
      for (const w of [T('Mo'), T('Tu'), T('We'), T('Th'), T('Fr'), T('Sa'), T('Su')]) calDays.appendChild(h('span.wd', w));
      for (let i = (m.getDay() + 6) % 7; i > 0; --i) calDays.appendChild(h('span'));
      const n = new Date(m.getFullYear(), m.getMonth() + 1, 0).getDate();
      const tday = midnight(today);
      for (let d = 1; d <= n; ++d) {
        const t = new Date(m.getFullYear(), m.getMonth(), d).getTime() / 1000;
        const b = h('button', { type: 'button', title: F.date(t) + (has.has(d) ? T(': video') : T(': no video')) }, String(d));
        if (has.has(d)) b.classList.add('has');
        if (t >= G.from && t <= G.to) b.classList.add('sel');
        if (t === tday) b.classList.add('today');
        // The first click: that day; the second: the range to it.
        b.onclick = () => {
          if (G.picking) { if (t < G.from) { G.to = G.from; G.from = t; } else G.to = t; G.picking = false; } else { G.from = G.to = t; G.picking = true; }
          range();
          loadDays();
        };
        calDays.appendChild(b);
      }
      range();
    }
    const go = h('button.primary.wide', { type: 'button' }, icon('search'), T(' Search'));
    left.append(h('div.muted', T('Cameras')), chips, h('div.acts', stream, ev), cal,
      h('div.acts', h('span.muted.lab', T('From')), fromL, fromT), h('div.acts', h('span.muted.lab', T('To')), toL, toT), go);

    // ---- right: what was found, where it goes ----
    const found = h('h4', T('Results')), selAll = h('input', { type: 'checkbox' });
    const list = h('div.bk-list'), sum = h('p');
    const dest = h('select'), destNote = h('p.muted');
    const layout = h('select', h('option', { value: 'frag' }, T('Fragmented MP4')));
    layout.disabled = true;                 // classic MP4 waits for the store to make it (docs/api.md)
    const gaps = h('select', [['keep', T('Gaps kept')], ['remove', T('Gaps removed')], ['split', T('A file per span')]].map(([v, t]) => h('option', { value: v }, t)));
    gaps.value = G.gaps;
    gaps.onchange = () => { G.gaps = gaps.value; };
    const split = h('select', [[0, T('Size: auto')], [512, T('Up to 512 MB')], [1024, T('Up to 1 GB')], [2048, T('Up to 2 GB')]].map(([v, t]) => h('option', { value: String(v) }, t)));
    split.value = String(G.split);
    split.onchange = () => { G.split = Number(split.value); };
    const eject = h('input.switch', { type: 'checkbox' });
    eject.checked = G.eject;
    eject.onchange = () => { G.eject = eject.checked; };
    const back = h('button.primary', { type: 'button' });
    const pack = h('select', h('option', { value: '' }, T('One MP4 per camera')), h('option', { value: 'zip' }, T('ZIP, a file per recording')));
    pack.value = G.zip ? 'zip' : '';
    pack.onchange = () => { G.zip = !!pack.value; };
    const here = h('div.acts', h('span.muted.lab', T('Files')), pack);
    // What only a copy on the recorder's disk has.
    const disk = h('div', h('div.acts', h('span.muted.lab', T('Files')), layout, gaps, split), h('div.acts', h('span.muted.lab', ''), h('label', eject, T(' Unmount when done (safe to remove)'))),
      h('p.muted', T('CAM<n>_<name>_<start>-<end>.mp4 in vigil-backup on the destination; each file plays on its own (VLC, a browser).')));
    right.append(found, list, sum, h('div.acts', h('span.muted.lab', T('Copy to')), dest), destNote, disk, here, back);
    // Who may back up but not play has the recorder's disks only.
    const pc = VG.can('playback');
    let dests = [], was = null;
    const span = (s) => ({ camera: s.camera, from: s.from, to: s.to, stream: s.stream || G.stream });
    const chosenBytes = () => G.spans.reduce((a, s, i) => a + (G.ticked.has(i) ? s.bytes || 0 : 0), 0);
    function destSync() {
      const d = dests.find((x) => x.id === dest.value);
      const need = chosenBytes(), mine = dest.value === PC;
      disk.hidden = mine;
      here.hidden = !mine;
      if (was !== mine) back.replaceChildren(icon('download'), mine ? T(' Download') : T(' Back up'));
      was = mine;
      destNote.className = 'muted';
      destNote.hidden = mine;
      if (mine) destNote.textContent = '';
      else if (!dests.length) destNote.textContent = T('No USB disk or share: plug in a disk (Storage > Disk Manager mounts it) or add a share (Storage > Network Storage).');
      else if (d && !d.usable) { destNote.textContent = d.why || T('not usable'); destNote.className = 'st-warn'; }
      else if (d) {
        destNote.textContent = T('{0} free of {1}{2}{3}', mb(d.available), mb(d.total), d.fs ? ', ' + d.fs : '', d.split_4g ? T('; files under 4 GB (vfat)') : '');
        if (need > d.available) { destNote.textContent += T(': the backup does not fit'); destNote.className = 'st-warn'; }
      }
      back.disabled = !G.ticked.size || (!mine && (!d || !d.usable));
    }
    async function loadDests() {
      const r = await VG.api('GET', '/backup/destinations');
      const sel = dest.value || G.dest;
      dests = r.ok ? r.data.destinations : [];
      dest.textContent = '';
      if (pc) dest.appendChild(h('option', { value: PC }, T('This computer')));
      else if (!dests.length) dest.appendChild(h('option', { value: '' }, T('None')));
      for (const d of dests) dest.appendChild(h('option', { value: d.id, disabled: !d.usable }, d.label + (d.removable ? ' (USB)' : '') + '  ' + mb(d.available) + T(' free')));
      if (dests.some((d) => d.id === sel)) dest.value = sel;
      destSync();
    }
    dest.onchange = () => { G.dest = dest.value; destSync(); };
    function drawResults() {
      list.textContent = '';
      if (!G.searched) { list.appendChild(h('p.muted', T('Choose cameras and days, then Search.'))); sum.textContent = ''; destSync(); return; }
      if (!G.spans.length) { list.appendChild(h('p.muted', T('Nothing recorded then.'))); sum.textContent = ''; destSync(); return; }
      found.textContent = T('Results: {0}', G.spans.length);
      list.appendChild(h('table.t', h('thead', h('tr', [selAll, T('Camera'), T('Start'), T('End'), T('Length'), T('Size'), '', ''].map((x) => h('th', x)))),
        h('tbody', G.spans.map((s, i) => {
          const cb = h('input', { type: 'checkbox' });
          cb.checked = G.ticked.has(i);
          cb.onchange = () => { if (cb.checked) G.ticked.add(i); else G.ticked.delete(i); total(); };
          return h('tr', h('td', cb), h('td', 'CAM' + s.camera), h('td', dt(s.from)), h('td', hm(s.to)), h('td', len(s.to - s.from)), h('td', mb(s.bytes || 0)),
            h('td.muted', kindOf(s, G.byEvent)),
            h('td', pc ? h('button.icon-btn', { type: 'button', title: T('Download'), on: { click: () => VG.download([span(s)]) } }, icon('download')) : null));
        }))));
      total();
    }
    function total() {
      const n = G.ticked.size;
      sum.textContent = T('{0} of {1} chosen, {2}', n, G.spans.length, mb(chosenBytes()));
      selAll.checked = n === G.spans.length;
      selAll.indeterminate = n > 0 && n < G.spans.length;
      selAll.title = selAll.checked ? T('Choose none') : T('Choose all');
      destSync();
    }
    selAll.onchange = () => { G.ticked = new Set(selAll.checked ? G.spans.map((_, i) => i) : []); drawResults(); };
    go.onclick = async () => {
      const a = fromT.seconds, b = toT.seconds;
      if (a == null || b == null) { VG.toast(T('Type a time as {0}', F.hint()), 'bad'); return; }
      if (!G.cams.size) { VG.toast(T('Choose a camera first'), 'bad'); return; }
      G.fromS = a;
      G.toS = b;
      const from = G.from + a, to = G.to + b + 59;
      if (to <= from) { VG.toast(T('The range ends before it starts'), 'bad'); return; }
      list.textContent = '';
      list.appendChild(h('p.muted', T('Looking up the recordings...')));
      const asked = G.ev;                   // the list may be changed meanwhile
      const r = await VG.api('GET', '/backup/search?cameras=' + [...G.cams].join(',') + '&stream=' + G.stream + '&from=' + from + '&to=' + to + (asked ? '&events=' + asked : ''));
      G.searched = true;
      if (!r.ok) { list.textContent = ''; list.appendChild(h('p.st-bad', r.status === 503 ? T('The recordings cannot be searched now.') : VG.why(r))); return; }
      G.spans = r.data.spans || [];
      G.byEvent = !!asked;
      G.ticked = new Set(G.spans.map((_, i) => i));
      drawResults();
    };
    back.onclick = async () => {
      const spans = G.spans.filter((_, i) => G.ticked.has(i)).map(span);
      if (dest.value === PC && !G.zip) {
        back.disabled = true;
        await VG.download(spans);
        destSync();
        return;
      }
      // One backup takes at most SPANS_MAX ranges (the API's, bak_jobs.h), a ZIP too.
      if (spans.length > SPANS_MAX) { VG.toast(T('{0} spans chosen: one backup takes at most {1}. Untick some, or back up fewer days at a time.', spans.length, SPANS_MAX), 'bad'); return; }
      if (dest.value === PC) {
        back.disabled = true;
        await VG.download(spans, true);
        destSync();
        return;
      }
      const body = { spans, stream: G.stream, layout: 'frag', gaps: G.gaps, split_mb: G.split, dest: dest.value, eject: G.eject };
      if (G.ev) { body.events = G.ev === 'any' ? true : [G.ev]; }
      const r = await VG.api('POST', '/backup/jobs', body);
      if (!r.ok) { VG.toast(T('The backup cannot start: {0}', VG.why(r)), 'bad'); return; }
      VG.toast(T('Backup {0} queued', r.data.id), 'ok');
      VG.go('#/settings/backup/jobs');
    };
    drawChips();
    loadDays();
    drawResults();
    await loadDests();
    const t = setInterval(loadDests, 3000);
    return () => clearInterval(t);
  }

  // A camera's recording as one short video. VG.lapse: what Playback had
  // open ({ camera, stream, from, to }), taken once.
  const L = { camera: 0, stream: 'main', from: 0, to: 0, day: true, a: 8 * 3600, b: 18 * 3600, length: 60, speed: 0, dest: PC };
  async function lapsePage(pane) {
    const st = await status();
    const chans = (st.channels || []).map((c, i) => ({ n: i + 1, name: c.name, on: !!(c.running || c.url || c.host) }));
    const any = chans.some((c) => c.on), cams = chans.length ? chans.filter((c) => !any || c.on) : [{ n: 1 }];
    if (!L.to) { const d = midnight(new Date()); L.from = d - 86400; L.to = d; }
    if (VG.lapse) { Object.assign(L, VG.lapse); VG.lapse = null; }
    if (!L.camera) L.camera = cams[0].n;
    if (!cams.some((c) => c.n === L.camera)) cams.push({ n: L.camera });     // one Playback had open, its state not to be seen here
    const row = (t, ...x) => h('div.acts', h('span.muted.lab', { style: { width: '6em' } }, t), x);
    const clock = (s) => { s = Math.round(s); return (s >= 3600 ? Math.floor(s / 3600) + ':' : '') + pad(Math.floor(s / 60) % 60) + ':' + pad(s % 60); };
    const cam = h('select', cams.map((c) => h('option', { value: c.n }, VG.chanName(c.n, c.name))));
    cam.value = L.camera;
    const stream = h('select', h('option', { value: 'main' }, T('Main stream')), h('option', { value: 'sub' }, T('Sub-stream')));
    stream.value = L.stream;
    const iso = (t) => { const d = new Date(t * 1000); return d.getFullYear() + '-' + pad(d.getMonth() + 1) + '-' + pad(d.getDate()); };
    const sod = (t) => { const d = new Date(t * 1000); return d.getHours() * 3600 + d.getMinutes() * 60; };     // by the clock: a day may have 23 or 25 hours
    const fd = F.dateField(iso(L.from)), ft = F.timeField(sod(L.from)), td = F.dateField(iso(L.to)), tt = F.timeField(sod(L.to));
    const day = h('input.switch', { type: 'checkbox', checked: L.day }), ha = F.timeField(L.a), hb = F.timeField(L.b);
    const hours = h('span', ha, ' - ', hb);
    const length = h('input', { type: 'number', min: 1, max: 1440, step: 1, style: { width: '6em' } }), speed = h('input', { type: 'number', min: 1, step: 1, style: { width: '8em' } });
    const info = h('p'), dest = h('select'), note = h('p.muted'), go = h('button.primary', { type: 'button' });
    pane.appendChild(h('div.panel', row(T('Camera'), cam, stream), row(T('From'), fd, ft), row(T('To'), td, tt),
      row(T('All day'), day, hours), row(T('Length'), length, h('span.muted', T('s'))), row(T('Speed'), speed, h('span.muted', 'x')), info));
    pane.appendChild(h('div.panel', row(T('Copy to'), dest), note, h('div.acts', go)));
    const pc = VG.can('playback');
    let dests = [], est = null, gen = 0, timer = 0;
    // The fields show minutes: one left as it was is the moment it came from, to the second.
    const was = { from: L.from, to: L.to };
    const at = (d, t, k) => {
      if (!d.value || t.seconds == null) return null;
      const m = new Date(d.value + 'T' + hh(t.seconds) + ':00').getTime() / 1000;
      return m === Math.floor(was[k] / 60) * 60 ? was[k] : m;
    };
    const hh = (s) => pad(Math.floor(s / 3600)) + ':' + pad(Math.floor(s / 60) % 60);
    function read() {
      L.camera = +cam.value; L.stream = stream.value; L.day = day.checked;
      const a = at(fd, ft, 'from'), b = at(td, tt, 'to');
      if (a == null || b == null || (!L.day && (ha.seconds == null || hb.seconds == null))) return T('Type a time as {0}', F.hint());
      L.from = a; L.to = b;
      if (!L.day) { L.a = ha.seconds; L.b = hb.seconds; }
      return b <= a ? T('The range ends before it starts') : '';
    }
    const what = () => (L.speed ? { speed: L.speed } : { length: L.length });
    const hoursOf = () => (L.day ? '' : hh(L.a) + '-' + hh(L.b));
    const query = (from, to, how) => 'camera=' + L.camera + '&stream=' + L.stream + '&from=' + from + '&to=' + to + (L.day ? '' : '&hours=' + hoursOf()) +
      '&' + Object.entries(how).map((x) => x.join('=')).join('&');
    function sync() {
      const d = dests.find((x) => x.id === dest.value), mine = dest.value === PC;
      go.replaceChildren(icon('download'), mine ? T(' Download') : T(' Back up'));
      note.hidden = mine;
      note.className = 'muted';
      if (!mine) {
        note.textContent = !dests.length ? T('No USB disk or share: plug in a disk (Storage > Disk Manager mounts it) or add a share (Storage > Network Storage).')
          : d && !d.usable ? d.why || T('not usable') : d ? T('{0} free', mb(d.available)) : '';
        if (d && est && est.bytes > d.available) { note.textContent += T(': the backup does not fit'); note.className = 'st-warn'; }
      }
      go.disabled = !est || !est.frames || (!mine && (!d || !d.usable));
    }
    async function ask() {
      const my = ++gen, bad = read();
      hours.hidden = L.day;
      est = null;
      sync();
      if (bad) { info.className = 'st-warn'; info.textContent = bad; return; }
      info.className = 'muted';
      info.textContent = T('Looking up the recordings...');
      const r = await VG.api('GET', '/backup/timelapse?' + query(L.from, L.to, what()));
      if (my !== gen) return;
      if (!r.ok) { info.className = 'st-warn'; info.textContent = r.status === 404 ? T('Nothing recorded then.') : VG.why(r); return; }
      est = r.data;
      if (document.activeElement !== length) length.value = Math.round(est.length);
      if (document.activeElement !== speed) speed.value = Math.round(est.speed);
      const slow = L.speed ? est.speed > L.speed * 1.02 : est.length < L.length * 0.9 && est.speed <= est.slowest * 1.05;
      info.replaceChildren(T('{0} recorded: {1} of video, about {2}', clock(est.recorded), clock(est.length), mb(est.bytes)),
        ...(slow ? [h('br'), T('This is the slowest: {0}x', Math.round(est.speed))] : []),
        ...(est.files.length > 1 ? [h('br'), T('The video changes format: {0} files', est.files.length)] : []));
      sync();
    }
    const later = () => {
      // What was told is of other choices now: nothing to start from it.
      ++gen;
      est = null;
      sync();
      clearTimeout(timer);
      timer = setTimeout(ask, 400);
    };
    for (const x of [cam, stream, fd, ft, td, tt, day, ha, hb]) x.addEventListener('change', later);
    length.oninput = () => { if (+length.value >= 1) { L.length = +length.value; L.speed = 0; later(); } };
    speed.oninput = () => { if (+speed.value >= 1) { L.speed = +speed.value; later(); } };
    length.value = L.length;
    async function loadDests() {
      const r = await VG.api('GET', '/backup/destinations'), sel = dest.value || L.dest;
      dests = r.ok ? r.data.destinations : [];
      dest.replaceChildren(...(pc ? [h('option', { value: PC }, T('This computer'))] : dests.length ? [] : [h('option', { value: '' }, T('None'))]),
        ...dests.map((d) => h('option', { value: d.id, disabled: !d.usable }, d.label + (d.removable ? ' (USB)' : '') + '  ' + mb(d.available) + T(' free'))));
      if (dests.some((d) => d.id === sel)) dest.value = sel;
      sync();
    }
    dest.onchange = () => { L.dest = dest.value; sync(); };
    go.onclick = async () => {
      if (dest.value !== PC) {
        const r = await VG.api('POST', '/backup/jobs', { cameras: [L.camera], stream: L.stream, from: L.from, to: L.to, dest: dest.value,
          timelapse: Object.assign({ hours: hoursOf() }, { speed: est.speed }) });
        if (!r.ok) { VG.toast(T('The backup cannot start: {0}', VG.why(r)), 'bad'); return; }
        VG.toast(T('Backup {0} queued', r.data.id), 'ok');
        VG.go('#/settings/backup/jobs');
        return;
      }
      if (est.files.length > 5) { VG.toast(T('More than 5 files at once: choose fewer days.'), 'bad'); return; }
      go.disabled = true;
      // All the links before the first wait: the fields may change meanwhile.
      const links = est.files.map((f) => '/api/v1/record/timelapse.mp4?' + query(f.from, f.to, { speed: est.speed, fps: est.fps }));
      for (const href of links) {
        const a = h('a', { href, download: '' });
        document.body.appendChild(a);
        a.click();
        a.remove();
        if (links.length > 1) await new Promise((done) => setTimeout(done, 500));    // clicked together, a browser may keep only the last
      }
      sync();
    };
    ask();
    await loadDests();
    const t = setInterval(loadDests, 3000);
    return () => { clearInterval(t); clearTimeout(timer); ++gen; };
  }

  async function jobsPage(pane) {
    const box = h('div');
    pane.appendChild(box);
    pane.appendChild(h('p.muted', T('Search finds the recordings: tick the spans, choose where they go, Back up. The backups run in vigild and go on when this page is left.')));
    const files = {}, open = new Set();     // a list opened stays open through the redraws
    async function draw() {
      const r = await VG.api('GET', '/backup/jobs');
      if (!r.ok) { box.textContent = VG.why(r); return; }
      const jobs = r.data.jobs || [];
      box.textContent = '';
      if (!jobs.length) { box.appendChild(h('p.muted', T('No backups yet.'))); return; }
      const STATES = { queued: T('queued'), running: T('running'), done: T('done'), failed: T('failed'), cancelled: T('cancelled') };
      for (const j of jobs) {
        const run = j.state === 'running' || j.state === 'queued';
        const pct = Math.max(0, Math.min(100, j.progress || 0));
        const card = h('div.panel.bk-job' + (j.state === 'failed' ? '.bad' : j.state === 'done' ? '.ok' : ''));
        card.appendChild(h('div.acts', h('b', T('Backup {0}: {1}', j.id, j.label || j.dest || '')), h('span.muted', (STATES[j.state] || j.state) + (j.held ? T(' (waiting for the recording)') : '')),
          h('span.sp'),
          run ? h('button', { type: 'button', on: { click: async () => { await VG.api('DELETE', '/backup/jobs/' + j.id); VG.toast(T('Backup {0} cancelled', j.id), 'ok'); draw(); } } }, T('Cancel')) : null,
          !run && j.dest && !/^(nas:|\/)/.test(String(j.dest)) && !j.ejected ? h('button', { type: 'button', on: { click: async () => {
            const q = await VG.api('POST', '/backup/destinations/' + encodeURIComponent(j.dest) + '/eject');
            VG.toast(q.ok ? T('Unmounted: safe to remove') : T('Cannot unmount it: {0}', VG.why(q)), q.ok ? 'ok' : 'bad');
            draw();
          } } }, T('Unmount {0}', j.label || j.dest)) : null,
          !run ? h('button', { type: 'button', on: { click: async () => { await VG.api('DELETE', '/backup/jobs/' + j.id); draw(); } } }, T('Remove')) : null));
        if (run || j.state === 'done') card.appendChild(h('progress', { max: 100, value: pct, style: { width: '100%' } }));
        card.appendChild(h('div.muted', [T('{0} of {1} files', j.files_done, j.files_total), T('{0} of {1}', mb(j.bytes_done || 0), mb(j.bytes_total || 0)),
          run && j.speed ? T('{0} MB/s', (j.speed / 1e6).toFixed(1)) : '', run && j.eta ? T('{0} left', len(j.eta)) : '', j.files_failed ? T('{0} could not be read', j.files_failed) : '',
          j.ejected ? T('unmounted: safe to remove') : ''].filter(Boolean).join(' · ')));
        if (run && j.current) card.appendChild(h('div.muted', T('Writing {0}', j.current)));
        if (j.message && j.state !== 'done') card.appendChild(h('div' + (j.state === 'failed' ? '.st-bad' : '.muted'), j.message));
        if (j.eject_note) card.appendChild(h('div.st-warn', j.eject_note));
        if (!run && j.files_total) {
          const fl = h('div');
          const show = async () => {
            if (!files[j.id]) { const q = await VG.api('GET', '/backup/jobs/' + j.id); files[j.id] = q.ok ? q.data.files || [] : []; }
            fl.textContent = '';
            fl.appendChild(h('table.t', h('tbody', files[j.id].slice(0, 10).map((f) => h('tr', h('td', f.name), h('td', mb(f.bytes || 0)), h('td.muted', f.state))))));
            if (files[j.id].length > 10) fl.appendChild(h('p.muted', T('... and {0} more, in {1}', files[j.id].length - 10, j.dir || 'vigil-backup')));
          };
          const det = h('details', { on: { toggle: (e) => { if (e.target.open) { open.add(j.id); show(); } else open.delete(j.id); } } }, h('summary', T('Files')), fl);
          if (open.has(j.id)) { det.open = true; show(); }
          card.appendChild(det);
        }
        box.appendChild(card);
      }
    }
    await draw();
    const t = setInterval(draw, 1000);
    return () => clearInterval(t);
  }

  VG.subpage({ group: 'backup', id: 'search', title: T('Search'), perm: 'backup', render: searchPage, order: 10, icon: 'search' });
  VG.subpage({ group: 'backup', id: 'timelapse', title: T('Timelapse'), perm: 'backup', render: lapsePage, order: 15, icon: 'timelapse' });
  VG.subpage({ group: 'backup', id: 'jobs', title: T('Jobs'), perm: 'backup', render: jobsPage, order: 20, icon: 'backup' });
}());
