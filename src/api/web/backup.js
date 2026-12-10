// SPDX-License-Identifier: GPL-3.0-or-later
// backup.js: Backup (docs/web.md "Settings"), the screen's BACKUP
// (ui_backup.c): recordings found and copied to a disk or share of the
// recorder, by jobs that run in vigild (docs/api.md, Video backup).
//
//   Search   what to look for: cameras (All, or each), stream, all
//            recordings or events (of a type), the days on a calendar that
//            marks those with video (a click a day, a second click the range
//            to it), the hours; what was found, a row per segment to tick
//            (each a file of its own), the total, the destination with its
//            free room, the files' layout, gaps, size, unmount when done;
//            Back up.
//   Jobs     the backups, newest first: progress, speed, time left, Cancel;
//            once done the files, Unmount (safe to remove) and Remove.
//
// A download to this computer is Playback's (a segment's link).
'use strict';
(function () {
  const { h, icon } = VG;
  const EVENTS = [['', 'All recordings'], ['any', 'Events: any'], ['motion', 'Motion'], ['human', 'Human'], ['face', 'Face'], ['vehicle', 'Vehicle'],
    ['line_crossing', 'Line crossing'], ['intrusion', 'Intrusion'], ['video_loss', 'Video loss'], ['tamper', 'Tamper'], ['alarm_input', 'Alarm input'], ['other', 'Other']];
  const MONTHS = ['January', 'February', 'March', 'April', 'May', 'June', 'July', 'August', 'September', 'October', 'November', 'December'];
  const pad = (n) => String(n).padStart(2, '0');
  const SPANS_MAX = 256;
  const mb = (b) => (b >= 1e9 ? (b / 1e9).toFixed(1) + ' GB' : (b / 1e6).toFixed(1) + ' MB');
  const hm = (t) => { const d = new Date(t * 1000); return pad(d.getHours()) + ':' + pad(d.getMinutes()); };
  const dt = (t) => { const d = new Date(t * 1000); return d.getFullYear() + '-' + pad(d.getMonth() + 1) + '-' + pad(d.getDate()) + ' ' + hm(t) + ':' + pad(d.getSeconds()); };
  const len = (s) => { s = Math.max(0, Math.round(s)); return (s >= 3600 ? Math.floor(s / 3600) + ' h ' : '') + pad(Math.floor(s / 60) % 60) + ' min ' + pad(s % 60) + ' s'; };
  const midnight = (d) => new Date(d.getFullYear(), d.getMonth(), d.getDate()).getTime() / 1000;

  // What a search chose stays while the page is open elsewhere, as the
  // screen keeps it (this page's module, not the browser's storage).
  const G = { cams: null, stream: 'main', ev: '', month: null, from: null, to: null, picking: false, fromHm: '00:00', toHm: '23:59',
    spans: [], ticked: new Set(), searched: false, layout: 'frag', gaps: 'keep', split: 0, eject: false, dest: '' };

  async function searchPage(pane) {
    const st = VG.status || {};
    const chans = (st.channels || []).map((c, i) => ({ n: i + 1, on: !!(c.running || c.url || c.host) }));
    const any = chans.some((c) => c.on);
    const cams = chans.filter((c) => !any || c.on).map((c) => c.n);
    if (!G.cams) G.cams = new Set(cams);
    const today = new Date();
    if (!G.month) G.month = new Date(today.getFullYear(), today.getMonth(), 1);
    if (G.from == null) { G.from = G.to = midnight(today); }
    const left = h('div.bk-left'), right = h('div.bk-right');
    pane.appendChild(h('div.bk', left, right));
    pane.appendChild(h('p.muted', 'Search finds the recordings: tick the spans, choose where they go, Back up. The backups run in vigild and go on when this page is left.'));

    // ---- left: what to look for ----
    const chips = h('div.chpick');
    const drawChips = () => {
      chips.textContent = '';
      const all = cams.length && cams.every((n) => G.cams.has(n));
      chips.appendChild(h('button' + (all ? '.on' : ''), { type: 'button', on: { click: () => { G.cams = new Set(all ? [] : cams); drawChips(); loadDays(); } } }, 'All'));
      for (const n of cams) {
        chips.appendChild(h('button' + (G.cams.has(n) ? '.on' : ''), { type: 'button', on: { click: () => { if (G.cams.has(n)) G.cams.delete(n); else G.cams.add(n); drawChips(); loadDays(); } } }, String(n)));
      }
    };
    const stream = h('select', h('option', { value: 'main' }, 'Main stream'), h('option', { value: 'sub' }, 'Sub-stream'));
    stream.value = G.stream;
    stream.onchange = () => { G.stream = stream.value; loadDays(); };
    const ev = h('select', EVENTS.map(([v, t]) => h('option', { value: v }, t)));
    ev.value = G.ev;
    ev.onchange = () => { G.ev = ev.value; };
    const calMon = h('b'), calDays = h('div.days');
    const cal = h('div.cal', h('div.mon', h('button', { type: 'button', title: 'Previous month', on: { click: () => { G.month = new Date(G.month.getFullYear(), G.month.getMonth() - 1, 1); loadDays(); } } }, '‹'),
      calMon, h('button', { type: 'button', title: 'Next month', on: { click: () => { G.month = new Date(G.month.getFullYear(), G.month.getMonth() + 1, 1); loadDays(); } } }, '›')), calDays);
    const fromL = h('span'), toL = h('span');
    const fromT = h('input', { value: G.fromHm, size: 5, maxlength: 5, placeholder: 'HH:MM' }), toT = h('input', { value: G.toHm, size: 5, maxlength: 5, placeholder: 'HH:MM' });
    const range = () => {
      const f = new Date(G.from * 1000), t = new Date(G.to * 1000);
      fromL.textContent = f.toLocaleDateString();
      toL.textContent = t.toLocaleDateString();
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
      for (const w of ['Mo', 'Tu', 'We', 'Th', 'Fr', 'Sa', 'Su']) calDays.appendChild(h('span.wd', w));
      for (let i = (m.getDay() + 6) % 7; i > 0; --i) calDays.appendChild(h('span'));
      const n = new Date(m.getFullYear(), m.getMonth() + 1, 0).getDate();
      const tday = midnight(today);
      for (let d = 1; d <= n; ++d) {
        const t = new Date(m.getFullYear(), m.getMonth(), d).getTime() / 1000;
        const b = h('button', { type: 'button', title: m.getFullYear() + '-' + pad(m.getMonth() + 1) + '-' + pad(d) + (has.has(d) ? ': video' : ': no video') }, String(d));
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
    const go = h('button.primary.wide', { type: 'button' }, icon('search'), ' Search');
    left.append(h('div.muted', 'Cameras'), chips, h('div.acts', stream, ev), cal,
      h('div.acts', h('span.muted.lab', 'From'), fromL, fromT), h('div.acts', h('span.muted.lab', 'To'), toL, toT), go);

    // ---- right: what was found, where it goes ----
    const found = h('h4', 'Results'), selAll = h('button', { type: 'button' }, 'Choose all');
    const list = h('div.bk-list'), sum = h('p');
    const dest = h('select'), destNote = h('p.muted');
    const layout = h('select', h('option', { value: 'frag' }, 'Fragmented MP4'));
    layout.disabled = true;                 // classic MP4 waits for the store to make it (docs/api.md)
    const gaps = h('select', [['keep', 'Gaps kept'], ['remove', 'Gaps removed'], ['split', 'A file per span']].map(([v, t]) => h('option', { value: v }, t)));
    gaps.value = G.gaps;
    gaps.onchange = () => { G.gaps = gaps.value; };
    const split = h('select', [[0, 'Size: auto'], [512, 'Up to 512 MB'], [1024, 'Up to 1 GB'], [2048, 'Up to 2 GB']].map(([v, t]) => h('option', { value: String(v) }, t)));
    split.value = String(G.split);
    split.onchange = () => { G.split = Number(split.value); };
    const eject = h('input.switch', { type: 'checkbox' });
    eject.checked = G.eject;
    eject.onchange = () => { G.eject = eject.checked; };
    const back = h('button.primary', { type: 'button' }, icon('download'), ' Back up');
    right.append(h('div.acts', found, selAll), list, sum, h('div.acts', h('span.muted.lab', 'To'), dest), destNote,
      h('div.acts', h('span.muted.lab', 'Files'), layout, gaps, split), h('div.acts', h('span.muted.lab', ''), h('label', eject, ' Unmount when done (safe to remove)')),
      h('p.muted', 'CAM<n>_<name>_<start>-<end>.mp4 in vigil-backup on the destination; each file plays on its own (VLC, a browser).'), back);
    let dests = [];
    const chosenBytes = () => G.spans.reduce((a, s, i) => a + (G.ticked.has(i) ? s.bytes || 0 : 0), 0);
    function destSync() {
      const d = dests.find((x) => x.id === dest.value);
      const need = chosenBytes();
      destNote.className = 'muted';
      if (!dests.length) destNote.textContent = 'No USB disk or share: plug in a disk (Storage > Disk Manager mounts it) or add a share (Storage > Network Storage).';
      else if (d && !d.usable) { destNote.textContent = d.why || 'not usable'; destNote.className = 'st-warn'; }
      else if (d) {
        destNote.textContent = mb(d.available) + ' free of ' + mb(d.total) + (d.fs ? ', ' + d.fs : '') + (d.split_4g ? '; files under 4 GB (vfat)' : '');
        if (need > d.available) { destNote.textContent += ': the backup does not fit'; destNote.className = 'st-warn'; }
      }
      back.disabled = !G.ticked.size || !d || !d.usable;
    }
    async function loadDests() {
      const r = await VG.api('GET', '/backup/destinations');
      const was = dest.value || G.dest;
      dests = r.ok ? r.data.destinations : [];
      dest.textContent = '';
      if (!dests.length) dest.appendChild(h('option', { value: '' }, 'None'));
      for (const d of dests) dest.appendChild(h('option', { value: d.id, disabled: !d.usable }, d.label + (d.removable ? ' (USB)' : '') + '  ' + mb(d.available) + ' free'));
      if (dests.some((d) => d.id === was)) dest.value = was;
      destSync();
    }
    dest.onchange = () => { G.dest = dest.value; destSync(); };
    function drawResults() {
      list.textContent = '';
      if (!G.searched) { list.appendChild(h('p.muted', 'Choose cameras and days, then Search.')); sum.textContent = ''; destSync(); return; }
      if (!G.spans.length) { list.appendChild(h('p.muted', 'Nothing recorded then.')); sum.textContent = ''; destSync(); return; }
      found.textContent = 'Results: ' + G.spans.length;
      list.appendChild(h('table.t', h('thead', h('tr', ['', 'Camera', 'Start', 'End', 'Length', 'Size', ''].map((x) => h('th', x)))),
        h('tbody', G.spans.map((s, i) => {
          const cb = h('input', { type: 'checkbox' });
          cb.checked = G.ticked.has(i);
          cb.onchange = () => { if (cb.checked) G.ticked.add(i); else G.ticked.delete(i); total(); };
          return h('tr', h('td', cb), h('td', 'CAM' + s.camera), h('td', dt(s.from)), h('td', hm(s.to)), h('td', len(s.to - s.from)), h('td', mb(s.bytes || 0)),
            h('td.muted', s.kind === 'event' ? (s.events || []).map((e) => (EVENTS.find((x) => x[0] === e) || [e, e])[1]).join(', ') || 'Event' : 'Continuous'));
        }))));
      total();
    }
    function total() {
      const n = G.ticked.size;
      sum.textContent = n + ' of ' + G.spans.length + ' chosen, ' + mb(chosenBytes());
      selAll.textContent = n === G.spans.length && n ? 'Choose none' : 'Choose all';
      destSync();
    }
    selAll.onclick = () => { if (G.ticked.size === G.spans.length) G.ticked.clear(); else G.ticked = new Set(G.spans.map((_, i) => i)); drawResults(); };
    const hhmm = (s) => { const m = /^(\d{1,2}):(\d{2})$/.exec(s.trim()); return m && Number(m[1]) < 24 && Number(m[2]) < 60 ? Number(m[1]) * 3600 + Number(m[2]) * 60 : -1; };
    go.onclick = async () => {
      const a = hhmm(fromT.value), b = hhmm(toT.value);
      if (a < 0 || b < 0) { VG.toast('A time is HH:MM, 00:00 to 23:59', 'bad'); return; }
      if (!G.cams.size) { VG.toast('Choose a camera first', 'bad'); return; }
      G.fromHm = fromT.value.trim();
      G.toHm = toT.value.trim();
      const from = G.from + a, to = G.to + b + 59;
      if (to <= from) { VG.toast('The range ends before it starts', 'bad'); return; }
      list.textContent = '';
      list.appendChild(h('p.muted', 'Looking up the recordings...'));
      const r = await VG.api('GET', '/backup/search?cameras=' + [...G.cams].join(',') + '&stream=' + G.stream + '&from=' + from + '&to=' + to + (G.ev ? '&events=' + G.ev : ''));
      G.searched = true;
      if (!r.ok) { list.textContent = ''; list.appendChild(h('p.st-bad', r.status === 503 ? 'The recordings cannot be searched now.' : VG.why(r))); return; }
      G.spans = r.data.spans || [];
      G.ticked = new Set(G.spans.map((_, i) => i));
      drawResults();
    };
    back.onclick = async () => {
      const spans = G.spans.filter((_, i) => G.ticked.has(i)).map((s) => ({ camera: s.camera, from: s.from, to: s.to, stream: s.stream || G.stream }));
      // One backup takes at most SPANS_MAX ranges (the API's, bak_jobs.h).
      if (spans.length > SPANS_MAX) { VG.toast(spans.length + ' spans chosen: one backup takes at most ' + SPANS_MAX + '. Untick some, or back up fewer days at a time.', 'bad'); return; }
      const body = { spans, stream: G.stream, layout: 'frag', gaps: G.gaps, split_mb: G.split, dest: dest.value, eject: G.eject };
      if (G.ev) { body.events = G.ev === 'any' ? true : [G.ev]; }
      const r = await VG.api('POST', '/backup/jobs', body);
      if (!r.ok) { VG.toast('The backup cannot start: ' + VG.why(r), 'bad'); return; }
      VG.toast('Backup ' + r.data.id + ' queued', 'ok');
      VG.go('#/settings/backup/jobs');
    };
    drawChips();
    loadDays();
    drawResults();
    await loadDests();
    const t = setInterval(loadDests, 3000);
    return () => clearInterval(t);
  }

  async function jobsPage(pane) {
    const box = h('div');
    pane.appendChild(box);
    pane.appendChild(h('p.muted', 'Search finds the recordings: tick the spans, choose where they go, Back up. The backups run in vigild and go on when this page is left.'));
    const files = {}, open = new Set();     // a list opened stays open through the redraws
    async function draw() {
      const r = await VG.api('GET', '/backup/jobs');
      if (!r.ok) { box.textContent = VG.why(r); return; }
      const jobs = r.data.jobs || [];
      box.textContent = '';
      if (!jobs.length) { box.appendChild(h('p.muted', 'No backups yet.')); return; }
      for (const j of jobs) {
        const run = j.state === 'running' || j.state === 'queued';
        const pct = Math.max(0, Math.min(100, j.progress || 0));
        const card = h('div.panel.bk-job' + (j.state === 'failed' ? '.bad' : j.state === 'done' ? '.ok' : ''));
        card.appendChild(h('div.acts', h('b', 'Backup ' + j.id + ': ' + (j.label || j.dest || '')), h('span.muted', j.state + (j.held ? ' (waiting for the recording)' : '')),
          h('span.sp'),
          run ? h('button', { type: 'button', on: { click: async () => { await VG.api('DELETE', '/backup/jobs/' + j.id); VG.toast('Backup ' + j.id + ' cancelled', 'ok'); draw(); } } }, 'Cancel') : null,
          !run && j.dest && !/^(nas:|\/)/.test(String(j.dest)) && !j.ejected ? h('button', { type: 'button', on: { click: async () => {
            const q = await VG.api('POST', '/backup/destinations/' + encodeURIComponent(j.dest) + '/eject');
            VG.toast(q.ok ? 'Unmounted: safe to remove' : 'Cannot unmount it: ' + VG.why(q), q.ok ? 'ok' : 'bad');
            draw();
          } } }, 'Unmount ' + (j.label || j.dest)) : null,
          !run ? h('button', { type: 'button', on: { click: async () => { await VG.api('DELETE', '/backup/jobs/' + j.id); draw(); } } }, 'Remove') : null));
        if (run || j.state === 'done') card.appendChild(h('progress', { max: 100, value: pct, style: { width: '100%' } }));
        card.appendChild(h('div.muted', [j.files_done + ' of ' + j.files_total + ' files', mb(j.bytes_done || 0) + ' of ' + mb(j.bytes_total || 0),
          run && j.speed ? (j.speed / 1e6).toFixed(1) + ' MB/s' : '', run && j.eta ? len(j.eta) + ' left' : '', j.ejected ? 'unmounted: safe to remove' : ''].filter(Boolean).join(' · ')));
        if (run && j.current) card.appendChild(h('div.muted', 'Writing ' + j.current));
        if (j.message) card.appendChild(h('div' + (j.state === 'failed' ? '.st-bad' : '.muted'), j.message));
        if (!run && j.files_total) {
          const fl = h('div');
          const show = async () => {
            if (!files[j.id]) { const q = await VG.api('GET', '/backup/jobs/' + j.id); files[j.id] = q.ok ? q.data.files || [] : []; }
            fl.textContent = '';
            fl.appendChild(h('table.t', h('tbody', files[j.id].slice(0, 10).map((f) => h('tr', h('td', f.name), h('td', mb(f.bytes || 0)), h('td.muted', f.state))))));
            if (files[j.id].length > 10) fl.appendChild(h('p.muted', '... and ' + (files[j.id].length - 10) + ' more, in ' + (j.dir || 'vigil-backup')));
          };
          const det = h('details', { on: { toggle: (e) => { if (e.target.open) { open.add(j.id); show(); } else open.delete(j.id); } } }, h('summary', 'Files'), fl);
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

  VG.subpage({ group: 'backup', id: 'search', title: 'Search', perm: 'backup', render: searchPage, order: 10, icon: 'search' });
  VG.subpage({ group: 'backup', id: 'jobs', title: 'Jobs', perm: 'backup', render: jobsPage, order: 20, icon: 'backup' });
}());
