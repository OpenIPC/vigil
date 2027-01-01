// SPDX-License-Identifier: GPL-3.0-or-later
// ai.js: AI (docs/web.md "Settings"), the screen's AI (ui_ai.c): the
// cameras' detections found again and looked back on. The pages are the
// screen's, their texts its own.
//
//   Event search     by cameras, kinds, time and (one camera) an area drawn
//                    on its picture: the events with their pictures; a row
//                    plays from record.pre_s before, Download saves it, the
//                    picture the camera sent opens larger
//   Day summary      a camera's day as a wall of tiles, a person, vehicle,
//                    face, plate, animal or loitering each, repeats folded
//                    (GET /api/v1/ai/summary); a tile plays from a few
//                    seconds before
//   Licence plates   by (part of) the plate, cameras and time
//   Heatmap          where in a camera's picture things were over a period
//                    (GET /api/v1/ai/heatmap), over its snapshot; a hot
//                    spot's click searches its events there
//   Activity         counts per hour or day in five series, per camera;
//                    line crossings by the hour of the day
//   Lost things      when did a thing go: a recorded picture of a moment,
//                    a box drawn round the thing, the search and its
//                    changes (POST /api/v1/record/lost)
//
// A camera's own detection (what it detects and where) is set in its camera
// form, #/camset/<n>/detection (detPage below, channels.js). The recorder's
// own detection (Events > Recorder events, alarm.js) reports as the camera's
// events, searched and counted here with them. Seeing needs playback,
// changing a camera's detection cameras.
'use strict';
(function () {
  const { h, icon } = VG;
  const F = VG.set;
  const KINDS = [['motion', T('Motion')], ['human', T('People')], ['face', T('Faces')], ['vehicle', T('Vehicles')], ['line_crossing', T('Line crossing')], ['intrusion', T('Intrusion')]];
  const EV_WORD = { motion: T('Motion'), human: T('Person'), face: T('Face'), vehicle: T('Vehicle'), line_crossing: T('Line crossed'), intrusion: T('Intrusion'),
    video_loss: T('Video loss'), tamper: T('Tamper'), alarm_input: T('Alarm input'), other: T('Other'), disk: T('Disk'), plate: T('Plate'), animal: T('Animal'), loitering: T('Loitering') };
  // The screen's type_color: loitering is people's, a plate its vehicle's.
  const EVC = (n) => '--vg-color-ev-' + n;
  const COLOR = { motion: EVC('motion'), human: EVC('human'), face: EVC('human'), loitering: EVC('human'), vehicle: EVC('vehicle'), plate: EVC('vehicle'),
    line_crossing: EVC('line'), intrusion: EVC('field') };
  const colorOf = (t) => 'var(' + (COLOR[t] || EVC('other')) + ')';
  const DIR = [['both', T('Both ways')], ['a_to_b', T('A to B')], ['b_to_a', T('B to A')]];
  const pad = (n) => String(n).padStart(2, '0');
  const when = (t) => VG.fmt.dt(t);
  const errText = (r) => VG.why(r) + (r.data && Array.isArray(r.data.errors) && r.data.errors.length ? ': ' + r.data.errors.map((e) => e.message).join('; ') : '');
  // Event search's kind chips (ui_ai.c KIND_CHIPS): the detections, the rest as one.
  const KIND_CHIPS = [[T('Motion'), ['motion']], [T('People'), ['human', 'face']], [T('Vehicles'), ['vehicle', 'plate']], [T('Lines'), ['line_crossing']],
    [T('Intrusion'), ['intrusion']], [T('Loitering'), ['loitering']], [T('Other'), ['video_loss', 'tamper', 'alarm_input', 'other', 'animal']]];
  // Activity's series (ui_ai.c SERIES): every kind in one of them, so the
  // bars add up to All.
  const SERIES = [[T('Motion'), EVC('motion'), ['motion']], [T('People'), EVC('human'), ['human', 'face']], [T('Vehicles'), EVC('vehicle'), ['vehicle', 'plate']],
    [T('Lines and fields'), EVC('line'), ['line_crossing', 'intrusion']], [T('Other'), EVC('other'), ['video_loss', 'tamper', 'alarm_input', 'other', 'disk', 'animal', 'loitering']]];
  const FOUND_MAX = 210;
  // The cameras for a page a playback user may open: their settings, or,
  // for a user who may not read those, the channels as the status has them.
  async function camList() {
    try { return await VG.get('/config/cameras'); } catch (e) {
      return ((VG.status && VG.status.channels) || []).map((c) => ({ protocol: c.url ? c.url.split(':')[0] : '', name: c.name || '' }));
    }
  }
  // What a recording keeps before and after an event (record.pre_s,
  // post_s), read as a page opens: Play starts there, Download spans it.
  let PRE = 5, POST = 10;
  async function recTimes() {
    const r = await VG.api('GET', '/config/record');
    const d = (r.ok && r.data) || {}, num = (v, def) => (v == null || v === '' || isNaN(Number(v)) ? def : Math.floor(Number(v)));
    PRE = num(d.pre_s, 5);
    POST = num(d.post_s, 10);
  }
  // `keep`: what the page needs to be as it was when Playback's Back opens
  // it again (kept()); Event search and Licence plates have Q and P.
  const play = (cam, t, keep) => VG.playFrom('#/playback/' + cam + '/' + Math.max(0, Math.floor(t) - PRE), keep);
  const kept = () => (VG.kept && VG.kept.keep) || null;

  // ---- the searches' times (ui_ai.c range_of) ----
  const RANGES = [['hour', T('Last hour')], ['today', T('Today')], ['yesterday', T('Yesterday')], ['day', T('Last 24 hours')], ['week', T('Last 7 days')], ['month', T('Last 30 days')],
    ['days', T('Chosen days')]];
  const ymdOf = (d) => d.getFullYear() * 10000 + (d.getMonth() + 1) * 100 + d.getDate();
  const ymdTime = (y, k) => Math.floor(new Date(Math.floor(y / 10000), Math.floor(y / 100) % 100 - 1, y % 100 + (k || 0)).getTime() / 1000);
  // Whole local days [first, last] (yyyymmdd; none: today): from the
  // first's midnight to the midnight after the last, a day of 23 or 25 hours too.
  function daysRange(d) {
    const t = ymdOf(new Date());
    let a = d ? d[0] : t, b = d ? d[1] : a;
    if (b < a) [a, b] = [b, a];
    return [ymdTime(a), ymdTime(b, 1)];
  }
  function daysText(d) {
    const t = ymdOf(new Date()), a = d ? d[0] : t, b = d ? d[1] : a, dm = (y) => VG.fmt.ymd(null, Math.floor(y / 100) % 100, y % 100);
    return a === b ? dm(a) : dm(a) + ' – ' + dm(b);
  }
  // Midnights from the screen's own: 7 days are today and the 6 before.
  function range(sel) {
    const now = Math.floor(Date.now() / 1000), t = ymdOf(new Date());
    return { hour: [now - 3600, now + 1], today: [ymdTime(t), now + 1], yesterday: [ymdTime(t, -1), ymdTime(t)], day: [now - 86400, now + 1],
      week: [ymdTime(t, -6), now + 1], month: [ymdTime(t, -29), now + 1] }[sel] || daysRange(Q.days);
  }
  // What the searches had, kept while the page is left, as the screen's
  // g_q and g_p are; Chosen days are the Heatmap's, handed over.
  const Q = { cams: new Set(), types: new Set(), range: 'today', days: null, area: null, areaCh: 0, run: false, res: null };
  const P = { cams: new Set(), text: '', range: 'today', res: null };

  // ---- Detection ----------------------------------------------------------------------------
  // The camera's own detection, a tab of IPC Settings (channels.js: #/camset/<n>/detection):
  // the picture and what is drawn on it, beside it what the camera detects.
  // `busy(text)` says in the window's header what it waits for; returned: how
  // the window leaves it, whether it was changed, and its reading again.
  async function detPage(pane, ch, busy) {
    // The configuration (this page's permission, not the live status); an
    // analog input has no camera detection.
    const cfg = await VG.get('/config/cameras');
    const c = cfg[ch - 1] || {};
    if (!c.protocol) { pane.appendChild(h('p.muted', T('No camera on this channel yet: add one under Camera.'))); return null; }
    if (c.protocol === 'capture') { pane.appendChild(h('p.muted', T('An analog input has no camera detection.'))); return null; }
    const note = h('p.hidden'), left = h('div.ai-draw'), right = h('div.ai-kinds');
    const say = (text, bad) => { note.textContent = text || ''; note.className = text ? (bad ? 'st-warn' : 'muted') : 'hidden'; };
    pane.append(note, h('div.ai-det', left, right));
    let cur = null, want = null, read = null, tool = 'motion', sel = -1, img = null, gen = 0, readCh = 0;
    const dirty = () => want && read && JSON.stringify(want) !== JSON.stringify(read);
    async function load(cached) {
      const my = ++gen;
      say('');
      busy(T('Asking the camera...'));
      left.textContent = right.textContent = '';
      cur = want = read = null;
      readCh = 0;
      const r = await VG.api('GET', '/channels/' + ch + '/detection' + (cached ? '?cached=1' : ''));
      if (my !== gen) return;
      if (r.ok && cached && r.data.state !== 'ready') return load(false);
      busy('');
      if (!r.ok) { say(errText(r), true); return; }
      cur = r.data;
      if (cur.state !== 'ready') {
        say(cur.state === 'off' ? T('No camera on this channel, or it is disabled.') : cur.state === 'none'
          ? T('This camera has no detection settings vigil can set.{0}', cur.error ? ' ' + cur.error : '') : T('The camera could not be read.{0}', cur.error ? ' ' + cur.error : ''), true);
        return;
      }
      readCh = ch;
      // What it does not have is empty in both: else the page is changed untouched.
      read = Object.assign({ enabled: [], sensitivity: {}, lines: [], fields: [] }, cur.settings);
      want = JSON.parse(JSON.stringify(read));
      const ed = cur.editable || {};
      tool = ed.motion_region ? 'motion' : ed.lines ? 'lines' : ed.fields ? 'fields' : '';
      sel = -1;
      img = null;
      kinds();
      drawPane();
      const q = await VG.raw('GET', '/channels/' + ch + '/snapshot.jpg');
      if (my !== gen) return;
      if (q && q.ok) {
        const u = URL.createObjectURL(await q.blob());
        img = new Image();
        img.onload = () => { if (my === gen) paint(); URL.revokeObjectURL(u); };
        img.src = u;
      } else { img = false; paint(); }
    }
    // What the camera can detect, each switched here or only told of; what it
    // cannot is not listed.
    function kinds() {
      right.textContent = '';
      const ed = cur.editable || {}, box = h('div.panel');
      for (const [k, t] of KINDS) {
        if (!(cur.supported || []).includes(k)) continue;
        const on = want.enabled.includes(k);
        let sw;
        if ((ed.enabled || []).includes(k)) {
          sw = h('input.switch', { type: 'checkbox', title: t });
          sw.checked = on;
          sw.onchange = () => { const l = want.enabled.filter((x) => x !== k).concat(sw.checked ? [k] : []), was = (x) => (read.enabled.indexOf(x) + 1) || 99; want.enabled = l.sort((x, y) => was(x) - was(y)); };
        } else {
          sw = h('span' + (on ? '.st-ok' : '.muted'), { title: k === 'line_crossing' ? T('while a line is drawn') : k === 'intrusion' ? T('while a field is drawn') : T('set in the camera') },
            on ? T('On') : T('Off'));
        }
        const row = h('div.kind', h('div.what', icon(k), h('span', t), sw));
        if (ed.sensitivity && ed.sensitivity[k]) {
          const sl = h('input', { type: 'range', min: 0, max: 100, step: ed.sensitivity[k], value: want.sensitivity[k] != null ? want.sensitivity[k] : 50, title: T('Sensitivity') });
          const v = h('span.num', String(sl.value));
          sl.oninput = () => { want.sensitivity[k] = Number(sl.value); v.textContent = sl.value; };
          row.appendChild(h('div.sens', h('span.muted', T('Sensitivity')), sl, v));
        }
        box.appendChild(row);
      }
      right.append(h('h4', T('Detects')), box);
      alarm();
    }
    // What the camera does itself on motion, and draws on its picture.
    function alarm() {
      const ed = cur.editable || {}, a = ed.alarm, line = (t, c) => h('div.kind', h('div.what', h('span', t), c));
      const sw = (o, k, then) => { const c = h('input.switch', { type: 'checkbox' }); c.checked = !!o[k]; c.onchange = () => { o[k] = c.checked; if (then) then(); }; return c; };
      if (a && (a.siren || a.light)) {
        const v = want.alarm, box = h('div.panel');
        let snd, rep;
        const sync = () => [snd, rep].forEach((c) => { if (c) c.disabled = !v.siren; });
        if (a.siren) box.appendChild(line(T('Siren'), sw(v, 'siren', sync)));
        if (a.siren && a.sounds.length) {
          snd = h('select.wide', { title: T('Sound') }, a.sounds.map((s) => h('option', { value: s.id }, s.name)));
          if (!a.sounds.some((s) => s.id === v.sound)) snd.insertBefore(h('option', { value: v.sound }, '-'), snd.firstChild);
          snd.value = v.sound;
          snd.onchange = () => { v.sound = Number(snd.value); };
          box.appendChild(h('div.kind', snd));
        }
        if (a.repeat) {
          rep = h('input', { type: 'number', min: 0, max: a.repeat, value: v.repeat });
          rep.oninput = () => { v.repeat = Math.max(0, Math.min(a.repeat, Math.round(Number(rep.value)) || 0)); };
          box.appendChild(line(T('Repeat, s'), rep));
        }
        if (a.light) box.appendChild(line(T('Light'), sw(v, 'light')));
        sync();
        right.append(h('h4', T('On motion')), box);
      }
      if (ed.traces) right.append(h('h4', T('On the picture')), h('div.panel', line(T('Traces'), sw(want, 'traces'))));
    }
    // ---- the picture and what is drawn on it ----
    const cv = h('canvas.ai-cv', { width: 1280, height: 720 }), U = 2;       // U: the canvas' pixels to one of a 640 wide picture
    const help = h('p.muted'), tools = h('div.tools'), tabs = h('div.tools');
    function drawPane() {
      left.textContent = '';
      const ed = cur.editable || {};
      if (!ed.motion_region && !ed.lines && !ed.fields) { left.append(cv, h('p.muted', T('No area, line or field is set on this camera from here.'))); paint(); return; }
      tabs.textContent = '';
      for (const [t, label, on] of [['motion', T('Motion area'), ed.motion_region], ['lines', T('Lines'), ed.lines], ['fields', T('Fields'), ed.fields]]) {
        if (!on) continue;
        tabs.appendChild(h('button' + (tool === t ? '.on' : ''), { type: 'button', on: { click: () => { tool = t; sel = -1; drawPane(); } } }, label));
      }
      left.append(h('div.bar', tabs, tools), cv, help);
      toolsBar();
      paint();
    }
    function toolsBar() {
      tools.textContent = '';
      const ed = cur.editable || {};
      if (tool === 'motion') {
        const g = ed.motion_region, set = (fn) => { want.motion_region = Array.from({ length: g.rows }, (_, r) => Array.from({ length: g.columns }, (_, c) => fn(r, c) ? '1' : '0').join('')); paint(); };
        const cell = (r, c) => ((want.motion_region || [])[r] || '')[c] === '1';
        tools.append(h('button', { type: 'button', on: { click: () => set(() => 1) } }, T('All')), h('button', { type: 'button', on: { click: () => set(() => 0) } }, T('None')),
          h('button', { type: 'button', on: { click: () => set((r, c) => !cell(r, c)) } }, T('Invert')));
        help.textContent = T('Drag over the picture to mark or clear cells.');
      } else if (tool === 'lines') {
        const dir = h('select', DIR.map(([v, t]) => h('option', { value: v }, t)));
        dir.disabled = sel < 0 || !ed.line_direction;
        if (sel >= 0) dir.value = want.lines[sel].direction || 'both';
        dir.onchange = () => { if (sel >= 0) { want.lines[sel].direction = dir.value; paint(); } };
        tools.append(h('button', { type: 'button', on: { click: () => {
          if (want.lines.length >= ed.lines || (ed.lines_and_fields && want.lines.length + want.fields.length >= ed.lines_and_fields)) { VG.toast(T('The camera takes no more lines'), 'bad'); return; }
          adding = 'line'; help.textContent = T('Drag across the picture from A to B.');
        } } }, T('New line')), h('button', { type: 'button', on: { click: () => { if (sel < 0) { VG.toast(T('Click a line first'), 'bad'); return; } want.lines.splice(sel, 1); sel = -1; toolsBar(); paint(); } } }, T('Delete')), dir);
        help.textContent = T('Drag a line or its ends; click one to pick it.');
      } else if (tool === 'fields') {
        tools.append(h('button', { type: 'button', on: { click: () => {
          if (want.fields.length >= ed.fields || (ed.lines_and_fields && want.lines.length + want.fields.length >= ed.lines_and_fields)) { VG.toast(T('The camera takes no more fields'), 'bad'); return; }
          adding = 'field'; poly = []; help.textContent = T('Click the corners; click the first corner again (or Finish) to close the field.');
        } } }, T('New field')), h('button', { type: 'button', on: { click: finish } }, T('Finish')),
        h('button', { type: 'button', on: { click: () => { if (sel < 0) { VG.toast(T('Click a field first'), 'bad'); return; } want.fields.splice(sel, 1); sel = -1; paint(); } } }, T('Delete')));
        help.textContent = T('Drag a field or its corners; click one to pick it.');
      }
    }
    let adding = null, poly = [], drag = null;
    const css = (n) => getComputedStyle(document.documentElement).getPropertyValue(n).trim() || '#f44';
    function paint() {
      const W = cv.width, H = cv.height, x = cv.getContext('2d');
      x.clearRect(0, 0, W, H);
      if (img) x.drawImage(img, 0, 0, W, H); else { x.fillStyle = '#111'; x.fillRect(0, 0, W, H); x.fillStyle = '#888'; x.font = 14 * U + 'px sans-serif';
        x.fillText(img === false ? T('No picture from this camera: the areas are drawn on the whole frame.') : T('Getting the camera\'s picture...'), 12 * U, 22 * U); }
      if (!want || !cur) return;
      const ed = cur.editable || {};
      if (tool === 'motion' && ed.motion_region) {
        const g = ed.motion_region, cw = W / g.columns, rh = H / g.rows;
        x.fillStyle = 'rgba(255, 64, 64, .35)';
        for (let r = 0; r < g.rows; ++r) for (let c = 0; c < g.columns; ++c) if (((want.motion_region || [])[r] || '')[c] === '1') x.fillRect(c * cw + 1, r * rh + 1, cw - 2, rh - 2);
        x.lineWidth = 1;
        x.strokeStyle = 'rgba(255,255,255,.2)';
        for (let c = 1; c < g.columns; ++c) { x.beginPath(); x.moveTo(c * cw, 0); x.lineTo(c * cw, H); x.stroke(); }
        for (let r = 1; r < g.rows; ++r) { x.beginPath(); x.moveTo(0, r * rh); x.lineTo(W, r * rh); x.stroke(); }
      }
      x.lineWidth = 3 * U;
      x.font = 'bold ' + 14 * U + 'px sans-serif';
      // The mode's own shapes plain, the others' faint.
      want.lines.forEach((l, i) => {
        x.globalAlpha = tool === 'lines' ? 1 : 0.45;
        x.strokeStyle = x.fillStyle = i === sel && tool === 'lines' ? css('--vg-color-accent') : css('--vg-color-warn');
        const a = [l.a[0] * W, l.a[1] * H], b = [l.b[0] * W, l.b[1] * H];
        x.beginPath(); x.moveTo(a[0], a[1]); x.lineTo(b[0], b[1]); x.stroke();
        x.fillText('A' + (i + 1), Math.min(a[0] + 6 * U, W - 22 * U), a[1] - 6 * U); x.fillText('B' + (i + 1), Math.min(b[0] + 6 * U, W - 22 * U), b[1] - 6 * U);
        if (l.direction && l.direction !== 'both') {
          const mx = (a[0] + b[0]) / 2, my = (a[1] + b[1]) / 2, dx = b[0] - a[0], dy = b[1] - a[1], n = Math.hypot(dx, dy) || 1, s = l.direction === 'a_to_b' ? 1 : -1;
          const px = -dy / n * 18 * U * s, py = dx / n * 18 * U * s;
          x.beginPath(); x.moveTo(mx, my); x.lineTo(mx + px, my + py); x.stroke();
        }
      });
      const fd = (pts, picked) => {
        x.strokeStyle = picked ? css('--vg-color-accent') : css('--vg-color-ok');
        x.fillStyle = 'rgba(64, 200, 120, .18)';
        x.beginPath();
        pts.forEach((p, k) => (k ? x.lineTo(p[0] * W, p[1] * H) : x.moveTo(p[0] * W, p[1] * H)));
        x.closePath(); x.fill(); x.stroke();
      };
      x.globalAlpha = tool === 'fields' ? 1 : 0.45;
      want.fields.forEach((f, i) => fd(f, i === sel && tool === 'fields'));
      x.globalAlpha = 1;
      if (adding === 'field' && poly.length) {
        x.strokeStyle = css('--vg-color-accent');
        x.beginPath(); poly.forEach((p, k) => (k ? x.lineTo(p[0] * W, p[1] * H) : x.moveTo(p[0] * W, p[1] * H))); x.stroke();
      }
    }
    function finish() {
      if (adding !== 'field') return;
      if (poly.length < 3) { VG.toast(T('A field has 3 corners at least'), 'bad'); return; }
      const ed = cur.editable || {};
      want.fields.push(poly.slice(0, ed.field_points || 8));
      adding = null; poly = []; sel = want.fields.length - 1; toolsBar(); paint();
    }
    const at = (e) => { const b = cv.getBoundingClientRect(); return [Math.max(0, Math.min(1, (e.clientX - b.left) / b.width)), Math.max(0, Math.min(1, (e.clientY - b.top) / b.height))]; };
    const near = (p, q, r) => Math.hypot((p[0] - q[0]) * cv.width, (p[1] - q[1]) * cv.height) < (r || 12) * U;
    const inPoly = (p, pts) => { let c = false; for (let i = 0, j = pts.length - 1; i < pts.length; j = i++) { const a = pts[i], b = pts[j];
      if ((a[1] > p[1]) !== (b[1] > p[1]) && p[0] < (b[0] - a[0]) * (p[1] - a[1]) / (b[1] - a[1]) + a[0]) c = !c; } return c; };
    const segDist = (p, a, b) => { const W = cv.width, H = cv.height, ax = a[0] * W, ay = a[1] * H, bx = b[0] * W, by = b[1] * H, px = p[0] * W, py = p[1] * H;
      const t = Math.max(0, Math.min(1, ((px - ax) * (bx - ax) + (py - ay) * (by - ay)) / (((bx - ax) ** 2 + (by - ay) ** 2) || 1))); return Math.hypot(px - ax - t * (bx - ax), py - ay - t * (by - ay)); };
    cv.onpointerdown = (e) => {
      if (!want || !cur || e.button) return;
      try { cv.setPointerCapture(e.pointerId); } catch (err) { /* an old browser */ }
      const p = at(e), ed = cur.editable || {};
      if (tool === 'motion' && ed.motion_region) {
        const g = ed.motion_region, c = Math.min(g.columns - 1, Math.floor(p[0] * g.columns)), r = Math.min(g.rows - 1, Math.floor(p[1] * g.rows));
        if (!want.motion_region) want.motion_region = Array.from({ length: g.rows }, () => '0'.repeat(g.columns));
        const on = (want.motion_region[r] || '')[c] !== '1';
        drag = { kind: 'cells', on };
        cellSet(p);
      } else if (tool === 'lines') {
        if (adding === 'line') { const l = { a: p, b: p.slice(), direction: 'both' }; want.lines.push(l); sel = want.lines.length - 1; drag = { kind: 'end', l, end: 'b' }; adding = null; return; }
        sel = -1;
        want.lines.forEach((l, i) => { if (sel < 0 && (near(p, l.a) || near(p, l.b))) { sel = i; drag = { kind: 'end', l, end: near(p, l.a) ? 'a' : 'b' }; } });
        if (sel < 0) want.lines.forEach((l, i) => { if (sel < 0 && segDist(p, l.a, l.b) < 8 * U) { sel = i; drag = { kind: 'line', l, from: p, a: l.a.slice(), b: l.b.slice() }; } });
        toolsBar();
      } else if (tool === 'fields') {
        if (adding === 'field') { if (poly.length >= 3 && near(p, poly[0])) finish(); else { poly.push(p); paint(); } return; }
        sel = -1;
        want.fields.forEach((f, i) => f.forEach((q, k) => { if (sel < 0 && near(p, q)) { sel = i; drag = { kind: 'corner', f, k }; } }));
        if (sel < 0) want.fields.forEach((f, i) => { if (sel < 0 && inPoly(p, f)) { sel = i; drag = { kind: 'field', f, from: p, pts: f.map((q) => q.slice()) }; } });
      }
      paint();
    };
    function cellSet(p) {
      const g = cur.editable.motion_region, c = Math.min(g.columns - 1, Math.floor(p[0] * g.columns)), r = Math.min(g.rows - 1, Math.floor(p[1] * g.rows));
      const row = (want.motion_region[r] || '0'.repeat(g.columns)).split('');
      row[c] = drag.on ? '1' : '0';
      want.motion_region[r] = row.join('');
    }
    // The move a whole shape may make: no point past the picture's edges.
    const inside = (pts, dx, dy) => {
      const xs = pts.map((q) => q[0]), ys = pts.map((q) => q[1]);
      return [Math.max(-Math.min(...xs), Math.min(1 - Math.max(...xs), dx)), Math.max(-Math.min(...ys), Math.min(1 - Math.max(...ys), dy))];
    };
    cv.onpointermove = (e) => {
      if (!drag) return;
      const p = at(e);
      if (drag.kind === 'cells') cellSet(p);
      else if (drag.kind === 'end') drag.l[drag.end] = p;
      else if (drag.kind === 'line') { const [dx, dy] = inside([drag.a, drag.b], p[0] - drag.from[0], p[1] - drag.from[1]); drag.l.a = [drag.a[0] + dx, drag.a[1] + dy]; drag.l.b = [drag.b[0] + dx, drag.b[1] + dy]; }
      else if (drag.kind === 'corner') drag.f[drag.k] = p;
      else if (drag.kind === 'field') { const [dx, dy] = inside(drag.pts, p[0] - drag.from[0], p[1] - drag.from[1]); drag.pts.forEach((q, k) => { drag.f[k] = [q[0] + dx, q[1] + dy]; }); }
      paint();
    };
    const up = () => {
      if (drag && drag.kind === 'end' && near(drag.l.a, drag.l.b, 20)) { want.lines.splice(want.lines.indexOf(drag.l), 1); sel = -1; toolsBar(); paint(); }  // a slip
      drag = null;
    };
    cv.onpointerup = cv.onpointercancel = up;
    pane.appendChild(F.saveBar(async () => {
      if (!want || !dirty()) { VG.toast(T('Nothing changed'), 'ok'); return; }
      if (!VG.can('cameras')) { VG.toast(T('Changing a camera\'s detection needs the cameras permission'), 'bad'); return; }
      if (!readCh) { VG.toast(T('Still reading the camera'), 'bad'); return; }
      say('');
      busy(T('Writing to the camera...'));
      const r = await VG.api('PUT', '/channels/' + readCh + '/detection', { settings: want });
      busy('');
      if (!r.ok) { VG.toast(r.status === 409 && /busy/.test(VG.whyEn(r)) ? T('The camera is busy: try again') : 'CAM' + readCh + ': ' + (VG.why(r) || T('the camera refused the settings')), 'bad'); return; }
      VG.toast(r.data.verified === false ? T('CAM{0} answered, but reads back otherwise: {1}', readCh, (r.data.mismatch || []).join(', ')) : T('Written to CAM{0} and read back', readCh),
        r.data.verified === false ? 'bad' : 'ok');
      load(true);
    }, () => { if (dirty()) load(true); }));
    load(true);
    return { stop: () => { ++gen; }, dirty: () => !!dirty(), reread: () => load(false) };
  }

  // ---- the searches: what they share ------------------------------------------------------------
  // The configured channels, as the screen's chips offer them.
  async function chanList() {
    const cfg = await camList();
    return cfg.map((c, i) => ({ n: i + 1, name: c.name || '' })).filter((x, i) => cfg[i].protocol);
  }
  // A row of chips over a Set: All first, lit when none is chosen or every
  // one is (both search all), a click on it clears the Set; a chip's click
  // flips its keys. `items`: [label, keys, why]; a chip with `why` is
  // refused (struck through, the reason under the pointer), as the screen's
  // ui_chan_btn_refuse.
  function chipRow(items, set, changed) {
    const box = h('span.chpick');
    const draw = () => {
      box.textContent = '';
      const keys = items.flatMap((x) => x[1]), every = !set.size || keys.every((k) => set.has(k));
      box.appendChild(h('button' + (every ? '.on' : ''), { type: 'button', on: { click: () => { set.clear(); draw(); } } }, T('All')));
      for (const [label, ks, why] of items) {
        const b = h('button' + (!why && ks.some((k) => set.has(k)) ? '.on' : ''), { type: 'button', title: why || '', on: { click: () => {
          if (why) return;
          for (const k of ks) { if (set.has(k)) set.delete(k); else set.add(k); }
          draw();
        } } }, label);
        if (why) { b.classList.add('nocam'); b.style.textDecoration = 'line-through'; }
        box.appendChild(b);
      }
      if (changed) changed();
    };
    draw();
    return { el: box, draw };
  }
  // The cameras' chips, an analog input's too: its video loss and the
  // recorder's own detections on it are its events (as the screen's).
  const camItems = (chans) => chans.map((x) => [String(x.n), [x.n], '']);
  const kindItems = () => KIND_CHIPS.map(([t, ks]) => [t, ks, '']);
  const imgSrc = (id, kind) => '/api/v1/ai/images/' + encodeURIComponent(id) + '/image' + (kind ? '?kind=' + kind : '');
  // For a list: the recorder makes it small (the picture may be a 4K frame).
  const small = (src) => src + (src.includes('?') ? '&' : '?') + 'small=1';
  // A result's picture: what the camera sent (`kind`, else its target, else
  // its frame), else the snapshot taken, else the recording's (GET
  // /api/v1/ai/thumb, made as it is shown), else nothing. The camera's own
  // opens the viewer; a click elsewhere on the row plays.
  // A recording's picture there was no decoder for (the live view has
  // them): its place stays, and it is asked again a few times.
  function again(im) {
    const src = im.getAttribute('src');
    let n = 0;
    im.addEventListener('error', () => {
      if (++n <= 4) setTimeout(() => { if (im.isConnected) im.src = src + '&again=' + n; }, 2000 * n);
    });
    return im;
  }
  function thumb(e, kind) {
    const mine = e.image && (e.pictures || []).length;
    const src = mine ? small(imgSrc(e.image, kind)) : e.snapshot ? small('/api/v1/snapshots/' + encodeURIComponent(e.snapshot))
      : e.recorded ? '/api/v1/ai/thumb?camera=' + e.camera + '&time=' + Math.floor(e.time) : null;
    if (!src) return h('span.ai-th');
    const im = h('img.ai-th', { src, alt: '', loading: 'lazy' });
    if (!mine && !e.snapshot) again(im);
    if (mine) {
      im.style.cursor = 'zoom-in';
      im.onclick = (x) => { x.stopPropagation(); viewer(e.image, e.camera, e.time); };
    }
    return im;
  }
  const rowBtns = (onPlay, onSave, recorded) => {
    const bb = h('button', { type: 'button', on: { click: (x) => { x.stopPropagation(); onSave(); } } }, icon('download'), T(' Download'));
    bb.disabled = !recorded || !VG.can('playback');
    return h('span.ops', h('button', { type: 'button', on: { click: (x) => { x.stopPropagation(); onPlay(); } } }, icon('play'), T(' Play')), bb);
  };
  function resultTable(rows, cols, onRow) {
    return h('div.scroll', h('table.t.ai-res', h('thead', h('tr', cols.map((c) => h('th', c[0])))),
      h('tbody', rows.map((e) => h('tr', { on: { click: () => onRow(e) } }, cols.map((c) => h('td', c[1](e))))))));
  }
  // A box for a picture there is none of, with why.
  const noPic = (w, text) => h('div.muted', { style: { width: w + 'px', maxWidth: '100%', aspectRatio: '16 / 9', background: '#000', display: 'flex',
    alignItems: 'center', justifyContent: 'center', textAlign: 'center' } }, text);

  // The viewer (ui_ai.c view_open): a detection's frame with its target's
  // box drawn on it, the target beside it, and what the camera said.
  async function viewer(id, cam, t) {
    const r = await VG.api('GET', '/ai/images/' + encodeURIComponent(id));
    if (!r.ok) { VG.toast(T('The pictures of that detection are gone'), 'bad'); return; }
    const im = r.data, p = im.pictures || {}, full = p.full || {}, b = im.box;
    let frame = noPic(560, T('The camera sent no frame'));
    if (p.full) {
      let mark = null;
      if (b && b.w > 0 && full.width > 0 && full.height > 0) {
        // a camera whose box is not in the frame's pixels but in XM's 0..8191
        const fx = b.x + b.w > full.width || b.y + b.h > full.height ? 8192 : full.width, fy = fx === 8192 ? 8192 : full.height;
        mark = h('i', { style: { position: 'absolute', left: (b.x * 100 / fx) + '%', top: (b.y * 100 / fy) + '%', width: (b.w * 100 / fx) + '%',
          height: (b.h * 100 / fy) + '%', border: '3px solid var(--vg-color-accent)', boxSizing: 'border-box' } });
      }
      frame = h('span', { style: { position: 'relative', display: 'inline-block', lineHeight: '0' } }, h('img.ai-big', { src: imgSrc(id, 'full'), alt: '' }), mark);
    }
    const tgt = p.target ? h('img.ai-tgt', { src: imgSrc(id, 'target'), alt: '' }) : noPic(260, T('No target picture'));
    // the plate cut out of the picture it was read in, under the car's close-up
    const own = p.plate ? h('img.ai-tgt', { src: imgSrc(id, 'plate'), alt: '', style: { display: 'block', marginTop: '6px' } }) : null;
    const lines = [[T('Plate'), im.plate], [T('Colour'), im.plate_color], [T('Confidence'), im.confidence != null ? im.confidence + ' %' : ''], [T('Time'), when(im.time)],
      [T('Camera'), 'CAM' + im.camera], [T('Object'), im.object], [T('Detection'), im.detect], [T('Frame'), full.width ? full.width + ' x ' + full.height : '']].filter((x) => x[1]);
    const veil = h('div.veil'), close = () => veil.remove();
    veil.appendChild(h('div.ask.win', h('h3', { style: { whiteSpace: 'pre' } }, h('i.dot', { style: { background: colorOf(im.type) } }), ' ',
      'CAM' + im.camera + '   ' + when(im.time) + '   ' + (EV_WORD[im.type] || T('Detection')) + (im.plate ? ' ' + im.plate : '')),
    h('div.acts', { style: { alignItems: 'flex-start' } }, frame, h('div', tgt, own, F.kv(lines))),
    h('div.acts', h('button', { type: 'button', on: { click: () => { close(); play(cam, t); } } }, icon('play'), T(' Play')), h('button', { type: 'button', on: { click: close } }, T('Close')))));
    veil.addEventListener('mousedown', (x) => { if (x.target === veil) close(); });
    document.body.appendChild(veil);
  }

  // ---- the live view's AI events (ui_feed.c) ----
  // What the cameras detected, the newest on top, in a bar beside the
  // tiles: `/ai/events`' own, the last hour first, then the last day while
  // there is room; after that the last FEED_WIN s, when a camera's event
  // comes (the page's WebSocket gives `event`), and for a while after it: the
  // camera's picture comes seconds behind its event. Which cameras and kinds
  // may show, and how close repeats are one entry, is the recorder's
  // (Display > AI Events; `feed=1` keeps to it and tells it); the kinds chosen
  // in the bar's list are this browser's.
  const FEED_TYPES = ['human', 'face', 'vehicle', 'plate', 'line_crossing', 'intrusion', 'animal', 'loitering'];
  VG.feedTypes = FEED_TYPES.map((t) => [t, EV_WORD[t]]);
  const FEED_MAX = 30, FEED_EVS = 150, FEED_WIN = 90, FEED_PIC = 40, FEED_REC = 12;
  VG.aiFeed = (onClose) => {
    const list = h('div.ai-feed-list', h('p.muted', T('Loading...')));
    const what = h('button.what', { type: 'button', on: { click: () => (menu ? menuClose() : menuOpen()) } });
    const el = h('div.ai-feed', h('div.ai-feed-h', what, h('button', { type: 'button', title: T('Close'), on: { click: onClose } }, icon('x'))), list);
    let conf = null, may = FEED_TYPES, repeat = 0, show = VG.load('ai_show', []), evs = [], gen = 0, menu = null;
    if (!Array.isArray(show)) show = [];
    // those chosen of those allowed; none of them allowed any more: all that are
    const types = () => { const t = may.filter((x) => show.includes(x)); return t.length ? t : may; };
    function title() {
      const t = types();
      what.replaceChildren(h('b', t.length === may.length ? T('AI Events') : t.length === 1 ? EV_WORD[t[0]] : T('AI Events') + ' (' + t.length + ')'), ' ▾');
    }
    const menuOut = (e) => { if (menu && !menu.contains(e.target) && !what.contains(e.target)) menuClose(); };
    const menuKey = (e) => { if (e.key === 'Escape') { e.stopPropagation(); menuClose(); what.focus(); } };
    function menuClose() {
      if (!menu) return;
      menu.remove(); menu = null;
      document.removeEventListener('mousedown', menuOut, true);
      document.removeEventListener('keydown', menuKey, true);
    }
    function menuDraw() {
      const t = types(), every = t.length === may.length;
      const one = (label, on, fn) => h('button' + (on ? '.on' : ''), { type: 'button', 'aria-pressed': String(on), on: { click: () => { fn(); VG.store('ai_show', show); menuDraw(); restart(); } } }, h('span', label), icon('check'));
      menu.replaceChildren(one(T('All'), every, () => { show = []; }), ...may.map((x) => one(EV_WORD[x], !every && t.includes(x), () => {
        show = every ? [x] : t.includes(x) ? t.filter((y) => y !== x) : t.concat(x);
        if (show.length === may.length) show = [];
      })));
    }
    function menuOpen() {
      menu = h('div.ctxmenu.ticks');
      menuDraw();
      const b = el.getBoundingClientRect(), w = what.getBoundingClientRect();
      menu.style.left = b.left + 'px';
      menu.style.top = w.bottom + 'px';
      document.body.appendChild(menu);
      document.addEventListener('mousedown', menuOut, true);
      document.addEventListener('keydown', menuKey, true);
    }
    // others are looked for now: from the start
    function restart() {
      ++gen; evs = []; rows = []; span = 3600; looked = 0; busy = false;
      title(); list.replaceChildren(h('p.muted', T('Loading...')));
      ask();
    }
    title();
    let rows = [], span = 3600, looked = 0, busy = false, want = true, failed = false, asked = 0, stopped = false;
    // the recorder's clock: its events are told by it
    const now = () => Math.floor(Date.now() / 1000 + skew);
    let skew = 0;
    const clock = () => { if (VG.status && VG.status.time) skew = VG.status.time - Date.now() / 1000; };
    clock();
    const offStatus = VG.on('status', clock);
    const offOpen = VG.on('ws-open', () => { want = true; });     // what came while it was away
    const offConf = VG.on('config', () => { want = true; });      // what may show was maybe changed
    const key = (e) => [e.time, e.camera, e.type, e.plate || ''].join();
    // Which picture the event has now ('' none yet): the camera's, the
    // snapshot, the recording's once it is written.
    function picOf(e, was) {
      if (e.image && (e.pictures || []).length) return 'img' + e.image + e.pictures.join();
      if (e.snapshot) return 'snap' + e.snapshot;
      if (e.recorded && now() - e.time >= FEED_REC) return 'rec';
      return was || '';
    }
    function pic(e, p) {
      const none = () => h('span.ai-th', { style: { color: colorOf(e.type) } }, icon(e.type === 'plate' ? 'vehicle' : e.type));
      if (!p) return none();
      const im = thumb(e);
      // gone, or not to be made; a recording's is asked for again first (thumb)
      let left = p === 'rec' ? 4 : 0;
      im.addEventListener('error', () => { if (left-- <= 0) im.replaceWith(none()); });
      return im;
    }
    const time = (t) => (ymdOf(new Date(t * 1000)) === ymdOf(new Date(now() * 1000)) ? VG.fmt.time(t) : when(t));
    function row(e, p) {
      const word = h('span'), at = h('span');
      const el = h('div.ai-feed-row', { on: { click: () => { if (e.image) viewer(e.image, e.camera, e.time); else play(e.camera, e.time); } } }, pic(e, p),
        h('div', h('i.dot', { style: { background: colorOf(e.type) } }), word, e.plate ? h('b', e.plate) : null),
        h('div', at, h('span.muted', 'CAM' + e.camera)));
      return { k: key(e), e, p, el, tell(g) { word.textContent = (EV_WORD[e.type] || T('Event')) + (g.n > 1 ? ' ×' + g.n : ''); at.textContent = time(g.time); } };
    }
    // The events as entries (ui_feed.c fold): the same kind (and plate) of a
    // camera again within `repeat` s of the one before it is its entry's,
    // shown by the newest that has a picture.
    function fold() {
      const out = [], hasPic = (e) => !!(e.snapshot || (e.image && (e.pictures || []).length));
      for (const e of evs) {
        const g = repeat && out.find((x) => x.e.camera === e.camera && x.e.type === e.type && (x.e.plate || '') === (e.plate || '') && x.first - e.time <= repeat);
        if (g) { g.first = e.time; ++g.n; if (!hasPic(g.e) && hasPic(e)) g.e = e; } else if (out.length < FEED_MAX) out.push({ e, time: e.time, first: e.time, n: 1 });
      }
      return out;
    }
    function take(got, from) {
      evs = got.concat(evs.filter((e) => e.time < from)).slice(0, FEED_EVS);
      const old = new Map(rows.map((r) => [r.k, r]));
      rows = fold().map((g) => {
        const e = g.e, o = old.get(key(e)), p = picOf(e, o && o.p), r = o && o.p === p ? Object.assign(o, { e }) : row(e, p);
        r.time = g.time;
        r.tell(g);
        return r;
      });
      if (!rows.length) list.replaceChildren(h('p.muted', span ? T('Loading...') : T('No events yet')));
      else if (rows.length !== list.children.length || rows.some((r, i) => list.children[i] !== r.el)) list.replaceChildren(...rows.map((r) => r.el));
    }
    async function ask() {
      const t = now();
      if (looked && (t - looked > 3600 || t < looked - 1)) span = 3600;
      const from = span ? t - span : Math.min(t, looked) - FEED_WIN;
      const g = gen;
      busy = true; want = false; asked = Date.now();
      const r = await VG.api('GET', '/ai/events?feed=1&from=' + from + '&to=' + (t + 1) + '&type=' + types().join() + '&limit=' + FEED_EVS);
      if (stopped || g !== gen) return;         // others were chosen meanwhile
      busy = false;
      if (r.ok) {
        const f = r.data.feed || {}, c = JSON.stringify(f), got = r.data.events || [];
        if (c !== conf) {
          const first = conf === null, was = types();
          conf = c;
          may = !f.kinds && f.kinds !== '' || f.kinds === 'all' ? FEED_TYPES : FEED_TYPES.filter((x) => f.kinds.split(',').includes(x));
          repeat = f.repeat_s || 0;
          menuClose();
          title();
          // the first answer kept to them already, unless none of those asked for may show
          if (!first || !was.some((x) => may.includes(x))) { restart(); return; }
        }
        looked = t;
        take(got, from);
        if (span) { span = rows.length >= FEED_MAX || got.length >= FEED_EVS || span >= 86400 ? 0 : 86400; want = !!span; if (!span) take([], Infinity); }
      } else want = true;
      failed = !r.ok;
    }
    const waits = (any) => rows.some((r) => now() - r.time <= FEED_PIC && (any ? !r.e.image : !r.p));
    const iv = setInterval(() => {
      if (busy || document.hidden) return;
      const ago = Date.now() - asked;
      // the camera's own picture may still replace the recorder's
      if ((want && ago >= (failed ? 10000 : 2000)) || (ago >= 3000 && waits()) || (ago >= 10000 && waits(true))) ask();
    }, 500);
    recTimes().then(() => { if (!stopped && !busy) ask(); });
    return {
      el,
      event(d) { if (d.plate || (d.state === 'start' && FEED_TYPES.includes(d.event))) want = true; },
      stop() { stopped = true; menuClose(); clearInterval(iv); offStatus(); offOpen(); offConf(); el.remove(); },
    };
  };

  // An area of camera `ch`'s picture drawn with a drag: a window with its
  // snapshot; resolves [x, y, w, h] (fractions), undefined when cancelled.
  function drawArea(ch, cur, title, hint) {
    return new Promise((done) => {
      const cv = h('canvas.ai-cv', { width: 640, height: 360 });
      const veil = h('div.veil');
      let img = null, box = cur ? cur.slice() : null, from = null, nopic = T('Getting the camera\'s picture...');
      const paint = () => {
        const x = cv.getContext('2d'), W = cv.width, H = cv.height;
        x.clearRect(0, 0, W, H);
        if (img) x.drawImage(img, 0, 0, W, H);
        else {
          x.fillStyle = '#000'; x.fillRect(0, 0, W, H);
          x.fillStyle = '#9aa3af'; x.font = '14px sans-serif'; x.textAlign = 'center'; x.fillText(nopic, W / 2, H / 2); x.textAlign = 'start';
        }
        if (!box) return;
        x.fillStyle = 'rgba(45, 140, 240, .2)';
        x.strokeStyle = getComputedStyle(document.documentElement).getPropertyValue('--vg-color-accent').trim() || '#2d8cf0';
        x.lineWidth = 3;
        x.fillRect(box[0] * W, box[1] * H, box[2] * W, box[3] * H);
        x.strokeRect(box[0] * W, box[1] * H, box[2] * W, box[3] * H);
      };
      const at = (e) => { const b = cv.getBoundingClientRect(); return [Math.max(0, Math.min(1, (e.clientX - b.left) / b.width)), Math.max(0, Math.min(1, (e.clientY - b.top) / b.height))]; };
      cv.onmousedown = (e) => { from = at(e); box = [from[0], from[1], 0, 0]; paint(); };
      cv.onmousemove = (e) => {
        if (!from) return;
        const p = at(e);
        box = [Math.min(from[0], p[0]), Math.min(from[1], p[1]), Math.abs(p[0] - from[0]), Math.abs(p[1] - from[1])];
        paint();
      };
      // a click, not a drag: no box
      const up = () => { if (from && box && (box[2] < 0.02 || box[3] < 0.02)) { box = null; paint(); } from = null; };
      document.addEventListener('mouseup', up);
      const close = (v) => { document.removeEventListener('mouseup', up); veil.remove(); done(v); };
      const ok = h('button.primary', { type: 'button', on: { click: () => { if (!box) { VG.toast(T('Drag across the picture to draw the area'), 'bad'); return; } close(box); } } }, 'OK');
      veil.appendChild(h('div.ask.win', h('h3', title || T('The area to search on CAM{0}', ch)), cv, h('p.muted', hint || T('Drag across the picture: only the events whose detections were in the box are listed.')),
        h('div.acts', h('button', { type: 'button', on: { click: () => close(undefined) } }, T('Cancel')), ok)));
      document.body.appendChild(veil);
      paint();
      VG.raw('GET', '/channels/' + ch + '/snapshot.jpg').then(async (q) => {
        if (!q || !q.ok) { nopic = T('No picture from this camera: draw on the whole frame.'); paint(); return; }
        const u = URL.createObjectURL(await q.blob());
        img = new Image();
        img.onload = () => { paint(); URL.revokeObjectURL(u); };
        img.onerror = () => { img = null; nopic = T('No picture from this camera: draw on the whole frame.'); paint(); URL.revokeObjectURL(u); };
        img.src = u;
      });
    });
  }

  // The chosen cameras searched at once, the newest FOUND_MAX kept: the
  // API takes one camera a request, the screen a set. `res`: {total, list}
  // or {total: -1, err}.
  // A question being answered: a turning mark, "Loading..." (how far,
  // when it is known) and Cancel, as the screen's (ui_ai.c, wait_*). A
  // later start, Cancel, or the page left makes an answer stale.
  function waitRow() {
    const lbl = h('span', T('Loading...')), cancel = h('button', { type: 'button' }, icon('x'), T(' Cancel'));
    const el = h('div.acts.ai-wait', { style: { display: 'none' } }, h('i.ai-mark'), lbl, cancel);
    let gen = 0, onStop = null;
    cancel.onclick = () => { ++gen; el.style.display = 'none'; if (onStop) onStop(); };
    return {
      el,
      start(stopped) { onStop = stopped; el.style.display = ''; lbl.textContent = T('Loading...'); return ++gen; },
      live(my) { return my === gen && el.isConnected; },
      pct(p) { lbl.textContent = T('Loading... {0} %', p); },
      done(my) { if (my === gen) el.style.display = 'none'; },
    };
  }

  async function searchCams(cams, path, field) {
    const rs = await Promise.all((cams.size ? [...cams].sort((a, b) => a - b) : [0]).map((c) => VG.api('GET', path + (c ? '&camera=' + c : ''))));
    const bad = rs.find((r) => !r.ok);
    if (bad) return { total: -1, err: bad.status === 503 ? '' : VG.why(bad) };
    const list = rs.flatMap((r) => r.data[field] || []).sort((a, b) => b.time - a.time);
    return { total: rs.reduce((n, r) => n + (r.data.total || 0), 0), list: list.slice(0, FOUND_MAX) };
  }
  const oneCam = (set) => (set.size === 1 ? [...set][0] : 0);
  const headLine = (q, n) => n + (q.total > q.list.length ? ', ' + T('the newest {0} shown', q.list.length) : '');

  async function searchPage(pane) {
    const [chans] = await Promise.all([chanList(), recTimes()]);
    const kinds = chipRow(kindItems(), Q.types);
    const rng = h('select', RANGES.map(([v, t]) => h('option', { value: v }, t)));
    rng.value = Q.range;
    const daysLbl = h('span.muted');
    const syncDays = () => { daysLbl.textContent = rng.value === 'days' ? daysText(Q.days) : ''; };
    rng.onchange = syncDays;
    syncDays();
    // The area: one camera's, forgotten when another is chosen (it was
    // drawn on that camera's picture).
    const areaBtn = h('button', { type: 'button' }, icon('adjust'), T(' Draw on the picture')), areaLbl = h('span.muted');
    const areaClr = h('button', { type: 'button', on: { click: () => { Q.area = null; areaSync(); } } }, T('Clear'));
    function areaSync() {
      const one = oneCam(Q.cams);
      if (Q.area && one !== Q.areaCh) Q.area = null;
      areaBtn.disabled = !one;
      areaLbl.textContent = Q.area ? T('Area set') : !one ? T('Anywhere (one camera to draw)') : T('Anywhere');
      areaClr.style.display = Q.area ? '' : 'none';
    }
    areaBtn.onclick = async () => {
      const one = oneCam(Q.cams), v = await drawArea(one, Q.area && Q.areaCh === one ? Q.area : null);
      if (v !== undefined) { Q.area = v; Q.areaCh = one; areaSync(); }
    };
    const cams = chipRow(camItems(chans), Q.cams, areaSync);
    const go = h('button.primary', { type: 'button' }, icon('search'), T(' Search'));
    const count = h('span'), out = h('div'), wait = waitRow();
    pane.append(F.kv([[T('Cameras'), cams.el], [T('Kinds'), kinds.el], [T('When'), h('span.acts', rng, daysLbl, h('span', T('Area')), areaBtn, areaLbl, areaClr, go)]]),
      h('div.acts', count), wait.el, out);
    const q3 = (v) => Math.round(v * 1000) / 1000;
    function show() {
      out.textContent = '';
      const q = Q.res;
      if (!q) { count.textContent = T('Choose cameras, kinds and a time, then Search.'); return; }
      if (q.total < 0) { count.textContent = q.err || T('The events cannot be read here.'); return; }
      count.textContent = headLine(q, T.n(q.total, '{0} event', '{0} events', q.total));
      if (!q.list.length) { out.appendChild(h('p.muted', T('Nothing in that time.'))); return; }
      out.appendChild(resultTable(q.list, [['', (e) => thumb(e)], [T('Time'), (e) => when(e.time)], [T('Camera'), (e) => 'CAM' + e.camera],
        [T('Event'), (e) => {
          const dur = e.plate ? ' ' + e.plate.slice(0, 20) : e.duration > 0 ? '   ' + T('{0} s', Math.ceil(e.duration)) : '';
          return h('span', { style: { whiteSpace: 'pre' } }, h('i.dot', { style: { background: colorOf(e.type) } }), ' ', (EV_WORD[e.type] || T('Event')) + dur + '   ',
            h('span.muted', e.source === 'alarm_log' ? T('alarm log only') : e.recorded ? T('recorded') : T('not recorded')));
        }],
        ['', (e) => rowBtns(() => play(e.camera, e.time), () => VG.download([{ camera: e.camera, stream: 'main', from: e.time - PRE, to: e.time + (e.duration > 0 ? Math.ceil(e.duration) : 1) + POST }]), e.recorded)]], (e) => play(e.camera, e.time)));
    }
    go.onclick = async () => {
      Q.range = rng.value;
      const [from, to] = range(Q.range), one = oneCam(Q.cams);
      const ar = Q.area && one === Q.areaCh ? '&area=' + Q.area.map(q3).join(',') : '';
      out.textContent = '';
      count.textContent = '';
      const my = wait.start(() => { count.textContent = T('Stopped. Search to look again.'); });
      const res = await searchCams(Q.cams, '/ai/events?from=' + from + '&to=' + to + (Q.types.size ? '&type=' + [...Q.types].join(',') : '') + ar + '&limit=' + FOUND_MAX, 'events');
      if (!wait.live(my)) return;
      wait.done(my);
      Q.res = res;
      show();
    };
    show();
    // a Heatmap's hot spot: its camera, period, kinds and area, searched at once
    if (Q.run) { Q.run = false; go.onclick(); }
  }

  // ---- Licence plates (ui_ai.c plates_open) ----------------------------------------------------
  async function platesPage(pane) {
    const [chans] = await Promise.all([chanList(), recTimes()]);
    const q = h('input', { placeholder: 'A123BC', spellcheck: 'false', autocapitalize: 'characters', maxlength: 20, value: P.text });
    const cams = chipRow(camItems(chans), P.cams);
    const rng = h('select', RANGES.map(([v, t]) => h('option', { value: v }, t)));
    rng.value = P.range;
    const go = h('button.primary', { type: 'button' }, icon('search'), T(' Search'));
    const count = h('span'), out = h('div'), wait = waitRow();
    pane.append(F.kv([[T('Plate'), h('span.acts', q, h('span.muted', T('any part; Latin or Cyrillic letters; ? one character, * any number')))], [T('Cameras'), cams.el],
      [T('When'), h('span.acts', rng, go)]]), h('div.acts', count), wait.el, out);
    function show() {
      out.textContent = '';
      const r = P.res;
      if (!r) { count.textContent = T('Type a plate or part of it (or nothing for all), then Search.'); return; }
      if (r.total < 0) { count.textContent = r.err || T('The plates cannot be read here.'); return; }
      count.textContent = headLine(r, T.n(r.total, '{0} plate', '{0} plates', r.total));
      if (!r.list.length) { out.appendChild(h('p.muted', P.text ? T('No such plate in that time.') : T('No plates in that time.'))); return; }
      out.appendChild(resultTable(r.list, [
        // the car and its plate side by side, as the camera sent them; else the one picture
        ['', (e) => { const kinds = e.image ? ['full', 'target', 'plate'].filter((k) => (e.pictures || []).includes(k)) : [];
          return kinds.length > 1 ? h('span.acts', { style: { flexWrap: 'nowrap' } }, kinds.map((k) => thumb(e, k))) : thumb(e); }],
        [T('Plate'), (e) => h('b', { style: { fontSize: '1.25em', letterSpacing: '2px' } }, e.plate)],
        ['', (e) => h('span.muted', { style: { whiteSpace: 'pre' } }, when(e.time) + '   CAM' + e.camera + (e.country ? '   ' + e.country : '') +
          (e.confidence != null ? '   ' + e.confidence + ' %' : '') + '   ' + (e.recorded ? T('recorded') : T('not recorded')))],
        ['', (e) => rowBtns(() => play(e.camera, e.time), () => VG.download([{ camera: e.camera, stream: 'main', from: e.time - PRE, to: e.time + 1 + POST }]), e.recorded)]],
      (e) => play(e.camera, e.time)));
    }
    const run = async () => {
      P.range = rng.value;
      P.text = q.value.trim();
      const [from, to] = range(P.range);
      out.textContent = '';
      count.textContent = '';
      const my = wait.start(() => { count.textContent = T('Stopped. Search to look again.'); });
      const res = await searchCams(P.cams, '/ai/plates?from=' + from + '&to=' + to + (P.text ? '&plate=' + encodeURIComponent(P.text) : '') + '&limit=' + FOUND_MAX, 'plates');
      if (!wait.live(my)) return;
      wait.done(my);
      P.res = res;
      show();
    };
    go.onclick = run;
    q.onkeydown = (e) => { if (e.key === 'Enter') run(); };
    show();
  }

  // ---- Day summary ----------------------------------------------------------------------------
  // The screen's (ui_ai.c): a camera, a day, repeats within; a tile per
  // thing seen with its picture: the camera's target, else its frame or
  // the snapshot cut around the box (here, by the browser), else the
  // recording's (GET /api/v1/ai/thumb, made and cached by vigild).
  const SUM_PAGE = 28, TW = 152, TH = 86;
  // day_sum.c's day_sum_crop: the box with room around it, the tile's shape
  function sumCrop(b) {
    const cx = b[0] + b[2] / 2, cy = b[1] + b[3] / 2;
    let w = b[2] * 1.5, hh = b[3] * 1.5;
    if (w < hh) w = hh; else hh = w;
    if (w < 0.2) { hh *= 0.2 / w; w = 0.2; }
    if (hh < 0.2) { w *= 0.2 / hh; hh = 0.2; }
    if (w > 1) { hh /= w; w = 1; }
    if (hh > 1) { w /= hh; hh = 1; }
    const x = Math.max(0, Math.min(1 - w, cx - w / 2)), y = Math.max(0, Math.min(1 - hh, cy - hh / 2));
    return [x, y, w, hh];
  }
  function sumPic(t) {
    if (t.image && (t.pictures || []).includes('target'))
      return h('img.ai-sum-img', { src: '/api/v1/ai/images/' + encodeURIComponent(t.image) + '/image?kind=target&small=1', alt: '', loading: 'lazy' });
    const src = t.image ? '/api/v1/ai/images/' + encodeURIComponent(t.image) + '/image?kind=full' : t.snapshot ? '/api/v1/snapshots/' + encodeURIComponent(t.snapshot) : null;
    if (src && t.box) {
      const c = sumCrop(t.box);
      return h('span.ai-sum-pic', h('img', { src, alt: '', loading: 'lazy',
        style: { width: (TW / c[2]) + 'px', height: (TH / c[3]) + 'px', left: (-c[0] * TW / c[2]) + 'px', top: (-c[1] * TH / c[3]) + 'px' } }));
    }
    if (src) return h('img.ai-sum-img', { src: small(src), alt: '', loading: 'lazy' });
    if (t.recorded) return again(h('img.ai-sum-img', { src: '/api/v1/ai/thumb?camera=' + t.camera + '&time=' + Math.floor(t.picture_time) + (t.box_key ? '&box=' + t.box_key : ''), alt: '', loading: 'lazy' }));
    return h('span.ai-sum-pic', h('span.ai-sum-ic', icon(t.type === 'plate' ? 'vehicle' : t.type)));
  }
  async function summaryPage(pane) {
    // every channel with a camera, the analog inputs too: the recorder's
    // own detection looks at them (recdet.h), as the screen offers them
    const [cfg] = await Promise.all([camList(), recTimes()]);
    const cams = cfg.map((c, i) => ({ n: i + 1, c })).filter((x) => x.c.protocol);
    if (!cams.length) { pane.appendChild(h('p.muted', T('No camera yet: add one under Camera.'))); return null; }
    const cam = h('select', cams.map((x) => h('option', { value: String(x.n) }, VG.chanName(x.n, x.c.name))));
    const day = h('select', [['today', T('Today')], ['yesterday', T('Yesterday')], ['custom', T('Chosen day')]].map(([v, t]) => h('option', { value: v }, t)));
    const dPick = VG.fmt.dateField(ymd(new Date()));
    const gap = h('select', [['60', T('1 minute')], ['300', T('5 minutes')], ['900', T('15 minutes')], ['0', T('Every event')]].map(([v, t]) => h('option', { value: v }, t)));
    const count = h('span'), pageLbl = h('span'), grid = h('div.ai-sum'), wait = waitRow();
    const prev = h('button', { type: 'button' }, '‹'), next = h('button', { type: 'button' }, '›');
    const pager = h('span.acts', prev, pageLbl, next);
    pane.append(F.kv([[T('Camera'), cam], [T('Day'), h('span.acts', day, dPick)], [T('Repeats within'), gap]]),
      h('div.acts', count, h('span.muted', T('A tile plays from a few seconds before it.')), h('span', { style: { flex: '1' } }), pager), wait.el, grid);
    let page = 0, total = 0;
    const k = kept();
    if (k) { cam.value = k.cam; day.value = k.day; dPick.value = k.date; gap.value = k.gap; page = k.page; }
    const span = () => {
      const mid = new Date(); mid.setHours(0, 0, 0, 0);
      let a = mid;
      if (day.value === 'yesterday') { a = new Date(mid); a.setDate(a.getDate() - 1); }
      if (day.value === 'custom') { a = new Date(dPick.value + 'T00:00:00'); if (isNaN(a)) return null; }
      const b = new Date(a); b.setDate(b.getDate() + 1);
      return [Math.floor(a.getTime() / 1000), Math.floor(b.getTime() / 1000)];
    };
    async function draw() {
      dPick.style.display = day.value === 'custom' ? '' : 'none';
      const sp = span();
      if (!sp) return;
      count.textContent = '';
      pager.style.display = 'none';
      grid.textContent = '';
      const my = wait.start(() => { count.textContent = T('Stopped.'); });
      const r = await VG.api('GET', '/ai/summary?camera=' + cam.value + '&from=' + sp[0] + '&to=' + sp[1] + '&gap=' + gap.value + '&offset=' + page * SUM_PAGE + '&limit=' + SUM_PAGE);
      if (!wait.live(my)) return;
      wait.done(my);
      grid.textContent = '';
      if (!r.ok) { count.textContent = r.status === 503 ? T('The events cannot be read here.') : VG.why(r); pager.style.display = 'none'; return; }
      total = r.data.total || 0;
      const pages = Math.max(1, Math.ceil(total / SUM_PAGE));
      count.textContent = T.n(r.data.events, '{0} seen, from {1} event', '{0} seen, from {1} events', total, r.data.events || 0);
      pager.style.display = pages > 1 ? '' : 'none';
      pageLbl.textContent = (page + 1) + ' / ' + pages;
      if (!total) { grid.appendChild(h('p.muted', T('Nobody and nothing seen that day.'))); return; }
      for (const t of r.data.tiles || []) {
        const hm = VG.fmt.time(t.time);
        grid.appendChild(h('button.ai-sum-tile', { type: 'button', title: (EV_WORD[t.type] || t.type) + (t.plate ? ' ' + t.plate : '') + ', ' + when(t.time), on: { click: () => play(t.camera, t.time,
          { cam: cam.value, day: day.value, date: dPick.value, gap: gap.value, page }) } },
          sumPic(t), h('span.ai-sum-cap', h('i', { style: { color: colorOf(t.type) } }, icon(t.type === 'plate' ? 'vehicle' : t.type)),
            ' ' + hm + (t.plate ? ' ' + t.plate : t.count > 1 ? '  x' + t.count : ''))));
      }
    }
    const reload = () => { page = 0; draw(); };
    cam.onchange = reload;
    day.onchange = reload;
    dPick.onchange = reload;
    gap.onchange = reload;
    prev.onclick = () => { if (page > 0) { --page; draw(); } };
    next.onclick = () => { if ((page + 1) * SUM_PAGE < total) { ++page; draw(); } };
    draw();
  }

  // ---- Face search ----------------------------------------------------------------------------
  // The screen's: where the recorder has a face-recognition model, the
  // week's faces to pick one from (or, here, a picture of one sent),
  // then the faces like it, newest first, how alike each is.
  async function facesPage(pane) {
    const [st] = await Promise.all([VG.api('GET', '/ai/recorder'), recTimes()]);
    const un = (st.ok && st.data.unavailable) || {};
    if (!st.ok || !st.data.face_search) {
      pane.appendChild(h('p', T.m(un.face_search) || (st.ok && !(st.data.kinds || []).length ? T('This recorder has no neural-network engine') : T('No face embedding model on this recorder'))));
      pane.appendChild(h('p.muted', T('Face search finds a person again by their face: where the recorder has a face-recognition model, each face its own detection keeps (Events > Recorder events, Face) is kept with its likeness, and a face picked here lists the faces like it, newest first.')));
      return null;
    }
    const head = h('span'), grid = h('div.ai-sum'), wait = waitRow();
    const back = h('button', { type: 'button' }, T('‹ Another face'));
    const file = h('input', { type: 'file', accept: 'image/jpeg', style: { display: 'none' } });
    const up = h('button', { type: 'button', on: { click: () => file.click() } }, icon('download'), T(' A picture of the face'));
    pane.append(h('div.acts', back, head, h('span', { style: { flex: '1' } }), up, file), wait.el, grid);
    const now = () => Math.floor(Date.now() / 1000);
    const tile = (src, line, fn) => h('button.ai-sum-tile', { type: 'button', on: { click: fn } },
      src ? h('img.ai-sum-img', { src, alt: '', loading: 'lazy' }) : h('span.ai-sum-pic', h('span.ai-sum-ic', icon('face'))), h('span.ai-sum-cap', line));
    const pic = (id) => (id ? '/api/v1/ai/images/' + encodeURIComponent(id) + '/image?kind=target' : null);
    async function pick() {
      back.style.display = 'none';
      grid.textContent = '';
      head.textContent = '';
      const my = wait.start(() => { head.textContent = T('Stopped.'); });
      const r = await VG.api('GET', '/ai/events?type=face&from=' + (now() - 7 * 86400) + '&to=' + (now() + 1) + '&limit=210');
      if (!wait.live(my)) return;
      wait.done(my);
      head.textContent = T('Pick a face (the last 7 days\' faces):');
      const faces = r.ok ? (r.data.events || []).filter((e) => e.image && (e.pictures || []).includes('target')).slice(0, 32) : [];
      if (!faces.length) { grid.appendChild(h('p.muted', T('No face kept in that time.'))); return; }
      for (const e of faces) grid.appendChild(tile(pic(e.image), 'CAM' + e.camera + ' ' + when(e.time), () => like({ image: e.image })));
    }
    async function like(body) {
      back.style.display = '';
      grid.textContent = '';
      head.textContent = '';
      const my = wait.start(() => { head.textContent = T('Stopped.'); });
      const q = '/ai/faces/search?from=' + (now() - 30 * 86400) + '&to=' + (now() + 1) + '&limit=32';
      let r;
      if (body instanceof Blob) {
        const x = await VG.raw('POST', q, body, { 'Content-Type': 'image/jpeg' });
        let data = null;
        try { data = x ? await x.json() : null; } catch (e) { /* none */ }
        r = { status: x ? x.status : 0, ok: !!(x && x.ok), data };
      } else r = await VG.api('POST', q, body);
      if (!wait.live(my)) return;
      wait.done(my);
      const d = r.ok ? r.data : null;
      if (!d) {
        head.textContent = r.status === 503 ? T('No recording disk: no faces kept.') : r.status === 404 && /likeness/.test(VG.whyEn(r))
          ? T('No likeness kept of that face: it was found before the model was here.') : T('Not searched: {0}', VG.why(r));
        return;
      }
      alike(d);
    }
    function alike(d) {
      back.style.display = '';
      head.textContent = T.n(d.total, '{0} face like it in the last 30 days, newest first{1}:', '{0} faces like it in the last 30 days, newest first{1}:', d.total, d.total > (d.faces || []).length ? T(' (the newest shown)') : '');
      for (const f of d.faces || []) {
        const t = new Date(f.time_ms);
        grid.appendChild(tile(pic(f.image), Math.round(f.similarity * 100) + ' % CAM' + f.camera + ' ' + VG.fmt.day(t) + ' ' + VG.fmt.time(t, false),
          () => play(f.camera, f.time, { faces: d })));
      }
    }
    back.onclick = pick;
    file.onchange = () => { if (file.files[0]) like(file.files[0]); file.value = ''; };
    const k = kept();
    if (k) alike(k.faces); else pick();
    return null;
  }


  // ---- Heatmap ----------------------------------------------------------------------------
  // As the screen draws it (ui_ai.c): the thermal camera's palette, deep
  // blue (none, least) through cyan, green and yellow to orange (most);
  // the grid blurred 1-2-1 each way, sqrt of each cell's share of the
  // busiest, upsampled bilinearly, blended over the picture in grey. Made
  // once when the data or the picture comes, not per frame.
  const HEAT_PAL = [[0x0b, 0x1a, 0x5c], [0x1e, 0x50, 0xc8], [0x19, 0xb4, 0xdc], [0x3c, 0xc8, 0x5a], [0xf0, 0xe1, 0x3c], [0xff, 0x8c, 0x1e]];
  const HEAT_ALPHA = 141 / 256;
  function heatPal(t) {
    const x = Math.max(0, Math.min(1, t)) * 5, i = Math.min(4, Math.floor(x)), f = x - i;
    return HEAT_PAL[i].map((v, j) => Math.floor(v + (HEAT_PAL[i + 1][j] - v) * f));
  }
  function heatGrid(cells, W, H) {
    const a = new Float32Array(W * H), t = new Float32Array(W * H);
    for (let y = 0; y < H; ++y) for (let x = 0; x < W; ++x) {
      const l = x ? x - 1 : x, r = x < W - 1 ? x + 1 : x;
      a[y * W + x] = (cells[y * W + l] + 2 * cells[y * W + x] + cells[y * W + r]) / 4;
    }
    let mx = 0;
    for (let y = 0; y < H; ++y) for (let x = 0; x < W; ++x) {
      const u = y ? y - 1 : y, d = y < H - 1 ? y + 1 : y;
      const v = (a[u * W + x] + 2 * a[y * W + x] + a[d * W + x]) / 4;
      t[y * W + x] = v;
      if (v > mx) mx = v;
    }
    for (let i = 0; i < W * H; ++i) t[i] = mx > 0 ? Math.sqrt(t[i] / mx) : 0;
    return t;
  }
  function heatRender(x, w, h, d, img) {
    if (img) x.drawImage(img, 0, 0, w, h); else { x.fillStyle = '#282828'; x.fillRect(0, 0, w, h); }
    const id = x.getImageData(0, 0, w, h), p = id.data, colour = d && d.kept !== false;
    const t = colour ? heatGrid(d.cells, d.w, d.h) : null, lut = [];
    for (let i = 0; i < 256; ++i) lut.push(heatPal(i / 255));
    for (let y = 0; y < h; ++y) {
      let gy = (y + 0.5) * (colour ? d.h : 1) / h - 0.5;
      const r0 = colour ? Math.max(0, Math.min(d.h - 1, Math.floor(Math.max(0, gy)))) : 0, r1 = colour ? Math.min(d.h - 1, r0 + 1) : 0;
      if (colour) gy = Math.max(0, Math.min(d.h - 1, gy));
      const fy = colour ? gy - r0 : 0;
      for (let xx = 0; xx < w; ++xx) {
        const o = (y * w + xx) * 4, grey = (p[o] * 77 + p[o + 1] * 150 + p[o + 2] * 29) >> 8;
        if (!colour) { p[o] = p[o + 1] = p[o + 2] = grey; continue; }
        const gx = Math.max(0, Math.min(d.w - 1, (xx + 0.5) * d.w / w - 0.5)), c0 = Math.floor(gx), c1 = Math.min(d.w - 1, c0 + 1), fx = gx - c0;
        const top = t[r0 * d.w + c0] + (t[r0 * d.w + c1] - t[r0 * d.w + c0]) * fx, bot = t[r1 * d.w + c0] + (t[r1 * d.w + c1] - t[r1 * d.w + c0]) * fx;
        const c = lut[Math.round((top + (bot - top) * fy) * 255) & 255];
        for (let j = 0; j < 3; ++j) p[o + j] = Math.floor(grey * (1 - HEAT_ALPHA) + c[j] * HEAT_ALPHA);
      }
    }
    x.putImageData(id, 0, 0);
  }
  // The screen's order, All the default.
  const HKINDS = [['motion', T('Motion')], ['people', T('People')], ['vehicles', T('Vehicles')], ['all', T('All')]];
  const HTYPES = { motion: ['motion'], people: ['human', 'face'], vehicles: ['vehicle', 'plate'], all: [] };
  const ymd = (d) => d.getFullYear() + '-' + pad(d.getMonth() + 1) + '-' + pad(d.getDate());
  const ymdIn = (v) => Number(String(v).replace(/-/g, '')) || 0;
  async function heatPage(pane) {
    const cfg = await camList();
    const cams = cfg.map((c, i) => ({ n: i + 1, c })).filter((x) => x.c.protocol);
    if (!cams.length) { pane.appendChild(h('p.muted', T('No camera yet: add one under Camera.'))); return null; }
    const cam = h('select', cams.map((x) => h('option', { value: String(x.n) }, VG.chanName(x.n, x.c.name))));
    const per = h('select', [['today', T('Today')], ['yesterday', T('Yesterday')], ['week', T('Last 7 days')], ['custom', T('Custom')]].map(([v, t]) => h('option', { value: v }, t)));
    const today = new Date();
    const dFrom = VG.fmt.dateField(ymd(new Date(today.getFullYear(), today.getMonth(), today.getDate() - 6))), dTo = VG.fmt.dateField(ymd(today));
    const custom = h('span.acts', h('span.muted', T('From')), dFrom, h('span.muted', T('to')), dTo);
    const kind = h('select', HKINDS.map(([v, t]) => h('option', { value: v }, t)));
    kind.value = 'all';
    const cv = h('canvas.ai-cv.ai-heat', { width: 1280, height: 720 });
    const most = h('span'), note = h('span'), wait = waitRow();
    const ramp = h('span.ai-ramp', { style: { background: 'linear-gradient(to right, ' + [0, 0.2, 0.4, 0.6, 0.8, 1].map((t) => 'rgb(' + heatPal(t).join(',') + ')').join(', ') + ')' } });
    const scale = h('span.ai-legend', { style: { display: 'none' } }, h('span', '0'), ramp, most);
    const under = h('div.ai-under', scale, note, wait.el);
    pane.append(h('div.acts', h('span.muted', T('Camera')), cam, h('span.muted', T('Period')), per, custom, h('span.muted', T('Kind')), kind), cv, under);
    // the pane's width, or what the row above and the scale under it leave of its height
    const fit = () => {
      const st = getComputedStyle(pane), top = cv.getBoundingClientRect().top - pane.getBoundingClientRect().top + pane.scrollTop;
      cv.style.maxWidth = Math.max(280, Math.floor((pane.clientHeight - top - under.offsetHeight - parseFloat(st.paddingBottom) - 1) * 16 / 9)) + 'px';
    };
    if (window.ResizeObserver) { const ro = new ResizeObserver(() => { if (cv.isConnected) fit(); else ro.disconnect(); }); ro.observe(pane); }
    let d = null, img = null, gen = 0;
    // ui_ai.c heat_period: Custom is whole days, the first to the last
    const span = () => {
      const t = ymdOf(new Date()), now = Math.floor(Date.now() / 1000);
      if (per.value === 'today') return [ymdTime(t), now + 1];
      if (per.value === 'yesterday') return [ymdTime(t, -1), ymdTime(t)];
      if (per.value === 'week') return [ymdTime(t, -6), now + 1];
      const a = ymdIn(dFrom.value), b = ymdIn(dTo.value);
      return a && b ? daysRange([a, b]) : null;
    };
    function paint() { heatRender(cv.getContext('2d', { willReadFrequently: true }), cv.width, cv.height, d, img); }
    async function draw() {
      custom.style.display = per.value === 'custom' ? '' : 'none';
      fit();
      const sp = span();
      if (!sp) return;
      const my = ++gen, ch = Number(cam.value);
      note.textContent = '';
      const w = wait.start(() => { note.textContent = T('Stopped.'); });
      const r = await VG.api('GET', '/ai/heatmap?camera=' + ch + '&from=' + sp[0] + '&to=' + sp[1] + '&kind=' + kind.value);
      if (my !== gen || !wait.live(w)) return;
      wait.done(w);
      d = r.ok ? r.data : null;
      most.textContent = d ? T('{0} s', d.max || 0) : '';
      scale.style.display = d && d.kept !== false && d.max ? '' : 'none';
      note.textContent = !d ? T('The activity cannot be read here.') : d.kept === false ? T('The heatmap is kept with the recordings: it needs a recording disk, and there is none now.')
        : !d.max ? T('Nothing seen in that time.') : '';
      paint();
      if (img) return;
      const q = await VG.raw('GET', '/channels/' + ch + '/snapshot.jpg');
      if (my !== gen || !q || !q.ok) return;
      const u = URL.createObjectURL(await q.blob());
      const im = new Image();
      im.onload = () => { if (my === gen) { img = im; paint(); } URL.revokeObjectURL(u); };
      im.src = u;
    }
    // A hot spot: Event search of that camera, the period, the kind's
    // events and the 3 x 3 cells around it, searched at once.
    cv.onclick = (e) => {
      if (!d) return;
      const b = cv.getBoundingClientRect();
      const c = Math.min(d.w - 1, Math.floor((e.clientX - b.left) / b.width * d.w)), r = Math.min(d.h - 1, Math.floor((e.clientY - b.top) / b.height * d.h));
      if (!(d.cells[r * d.w + c] > 0)) { VG.toast(T('Nothing was seen there in that time'), 'bad'); return; }
      const c0 = Math.max(0, c - 1), c1 = Math.min(d.w - 1, c + 1), r0 = Math.max(0, r - 1), r1 = Math.min(d.h - 1, r + 1);
      const n = Number(cam.value);
      Q.cams = new Set([n]);
      Q.types = new Set(HTYPES[kind.value]);
      Q.area = [c0 / d.w, r0 / d.h, (c1 - c0 + 1) / d.w, (r1 - r0 + 1) / d.h];
      Q.areaCh = n;
      Q.range = per.value === 'custom' ? 'days' : per.value;
      if (per.value === 'custom') Q.days = [ymdIn(dFrom.value), ymdIn(dTo.value)].sort((x, y) => x - y);
      Q.run = true;
      VG.go('#/settings/ai/events');
    };
    cam.onchange = () => { img = null; draw(); };
    per.onchange = kind.onchange = dFrom.onchange = dTo.onchange = () => draw();
    draw();
    return null;
  }

  // ---- Activity (ui_ai.c stats_open) ----------------------------------------------------------
  // Totals, the five series stacked per hour or day, a row per camera, and
  // the line crossings by the hour of the day; an empty range keeps them
  // all, at nought.
  let statRange = 'week', statCam = 0;
  async function activityPage(pane) {
    const chans = await chanList();
    const rng = h('select', [['today', T('Today, by hour')], ['day', T('Last 24 hours, by hour')], ['week', T('Last 7 days')], ['month', T('Last 30 days')]]
      .map(([v, t]) => h('option', { value: v }, t)));
    rng.value = statRange;
    if (statCam && !chans.some((x) => x.n === statCam)) statCam = 0;
    // one camera or all, as the screen's ui_chan_pick with All first
    const pick = h('span.chpick');
    const drawPick = () => {
      pick.textContent = '';
      for (const x of [{ n: 0 }].concat(chans)) {
        const b = h('button' + (x.n === statCam ? '.on' : ''), { type: 'button', on: { click: () => { statCam = x.n; drawPick(); draw(); } } },
          x.n ? String(x.n) : T('All'));
        pick.appendChild(b);
      }
    };
    drawPick();
    const out = h('div'), wait = waitRow();
    pane.append(h('div.acts', rng, h('span', T('Camera')), pick, h('button', { type: 'button', on: { click: () => draw() } }, icon('search'), T(' Refresh'))), wait.el, out);
    const addKinds = (a, b) => { for (const [k, v] of Object.entries(b || {})) a[k] = (a[k] || 0) + v; return a; };
    function merge(a, d) {
      for (const k of ['events', 'people', 'vehicles', 'plates']) a[k] = (a[k] || 0) + (d[k] || 0);
      a.totals = addKinds(a.totals || {}, d.totals);
      a.buckets = (a.buckets || []).concat(d.buckets || []);
      a.to = d.to;
      a.hours = Array.from({ length: 24 }, (_, i) => addKinds(Object.assign({}, (a.hours || [])[i]), (d.hours || [])[i]));
      const cams = new Map((a.cameras || []).map((c) => [c.camera, c]));
      for (const c of d.cameras || []) {
        const o = cams.get(c.camera);
        if (o) addKinds(o.counts, c.counts); else cams.set(c.camera, { camera: c.camera, counts: Object.assign({}, c.counts) });
      }
      a.cameras = [...cams.values()].sort((x, y) => x.camera - y.camera);
      return a;
    }
    // Days a day at a time: how far it is, and Cancel between them, as
    // the screen's count goes (a past day is counted once and kept).
    async function counts(t, from, to, b, days, my) {
      const ask = (a, z) => VG.api('GET', '/ai/stats?from=' + a + '&to=' + z + '&bucket=' + b + (statCam ? '&camera=' + statCam : ''));
      if (!days) return ask(from, to);
      // each day from where the last answer ended: the recorder's own
      // midnights (its zone may not be the browser's), so no day is counted twice
      let acc = null, a = ymdTime(t, 1 - days);
      for (let i = 0; i < days; ++i) {
        const r = await ask(a, a + 86400);
        if (!wait.live(my)) return null;
        if (!r.ok) return r;
        acc = acc ? merge(acc, r.data) : r.data;
        a = r.data.to > a ? r.data.to : a + 86400;
        wait.pct(Math.round((i + 1) * 100 / days));
      }
      return { ok: true, data: acc };
    }
    const sum = (counts, types) => types.reduce((n, t) => n + ((counts || {})[t] || 0), 0);
    const bars = (cols, cls, top, labels) => [h('span.muted', String(top)), h('div.ai-chart' + cls, cols), h('div.ai-hlab', labels.map((t) => h('span', t)))];
    async function draw() {
      statRange = rng.value;
      const t = ymdOf(new Date()), now = Math.floor(Date.now() / 1000);
      const [from, to, b] = { today: [ymdTime(t), ymdTime(t, 1), 'hour'], day: [now - 23 * 3600, now + 1, 'hour'], week: [ymdTime(t, -6), ymdTime(t, 1), 'day'],
        month: [ymdTime(t, -29), ymdTime(t, 1), 'day'] }[statRange];
      out.textContent = '';
      const my = wait.start(() => { out.textContent = ''; out.appendChild(h('p.muted', T('Stopped. Refresh to count again.'))); });
      const r = await counts(t, from, to, b, { week: 7, month: 30 }[statRange] || 0, my);
      if (!r || !wait.live(my)) return;
      wait.done(my);
      if (!r.ok) { out.appendChild(h('p.muted', T('The events cannot be counted here.'))); return; }
      const d = r.data, bk = d.buckets || [];
      const tile = (label, v, c) => h('div.panel', { style: { width: '200px', padding: '8px' } }, h('div', { style: { fontSize: '28px', color: 'var(' + c + ')' } }, String(v || 0)),
        h('div.muted', label));
      out.appendChild(h('div.acts', tile(T('Events'), d.events, '--vg-color-text'), tile(T('People'), d.people, EVC('human')), tile(T('Vehicles'), d.vehicles, EVC('vehicle')),
        tile(T('Motion'), (d.totals || {}).motion, EVC('motion'))));
      out.appendChild(h('div.acts', SERIES.map(([n, c]) => h('span', h('i.dot', { style: { background: 'var(' + c + ')', borderRadius: '0' } }), ' ' + n))));
      // under the bars: hours every third, days every one (every fifth past 10)
      const every = b === 'hour' ? 3 : bk.length > 10 ? 5 : 1;
      const top = Math.max(1, ...bk.map((x) => SERIES.reduce((n, s) => n + sum(x.counts, s[2]), 0)));
      out.append(...bars(bk.map((x) => h('div.ai-col', { title: VG.fmt.dt(x.start, false) }, SERIES.map(([n, c, ty]) => {
        const v = sum(x.counts, ty);
        return v ? h('i', { title: n + ': ' + v, style: { height: (v * 100 / top) + '%', background: 'var(' + c + ')' } }) : null;
      }))), '', top, bk.map((x, i) => { if (i % every) return ''; const s = new Date(x.start * 1000); return b === 'hour' ? VG.fmt.hour(s.getHours()) : VG.fmt.day(s); })));
      const rows = (d.cameras || []).map((c) => [c.camera, SERIES.map((s) => sum(c.counts, s[2])), Object.values(c.counts || {}).reduce((a, v) => a + v, 0)]).filter((x) => x[2]);
      out.appendChild(rows.length ? h('div.scroll', h('table.t', h('thead', h('tr', [T('Camera')].concat(SERIES.map((s) => s[0]), [T('All')]).map((x) => h('th', x)))),
        h('tbody', rows.map(([c, v, all]) => h('tr', h('td', 'CAM' + c), v.map((n) => h('td', String(n))), h('td', String(all)))))))
        : h('p.muted', T('No events in that time.')));
      // line crossings by the hour of the day they happened in, over the range
      const hours = Array.from({ length: 24 }, (_, i) => ((d.hours || [])[i] || {}).line_crossing || 0), lines = hours.reduce((a, v) => a + v, 0);
      out.appendChild(h('h4', T('Line crossings by the hour of the day')));
      if (!lines) { out.appendChild(h('p.muted', T('No line crossings in this time.'))); return; }
      out.appendChild(h('p.muted', T.n(lines, '{0} line crossing in that time, by the hour of the day', '{0} line crossings in that time, by the hour of the day', lines)));
      const lt = Math.max(1, ...hours);
      out.append(...bars(hours.map((v, i) => h('div.ai-col', { title: VG.fmt.min(i * 60) + '  ' + v }, v ? h('i', { style: { height: (v * 100 / lt) + '%', background: 'var(' + EVC('line') + ')' } }) : null)),
        '.ai-hours', lt, hours.map((_, i) => (i % 3 ? '' : VG.fmt.hour(i)))));
    }
    rng.onchange = draw;
    draw();
  }


  // ---- Lost things ----------------------------------------------------------------------------
  // The screen's (ui_ai.c, lo_*): a camera's recording, its picture of a
  // moment to find the thing in (GET /api/v1/ai/frame: a still, no
  // player), the day under it (GET /api/v1/record/spans: recorded, its
  // events) to click or step through, a box dragged round the thing, then
  // the search in vigild (POST /api/v1/record/lost, followed with GET) and
  // its changes, surest first, the pictures before and after; Play plays
  // from just before, Show goes there here. #/ai/lost/<camera>/<time>: at
  // that moment.
  const LO_KIND = { gone: T('Gone'), back: T('Returned'), day_night: T('Day/night') };
  async function lostPage(pane, args) {
    const cfg = await camList();
    const cams = cfg.map((c, i) => ({ n: i + 1, c })).filter((x) => x.c.protocol);
    if (!cams.length) { pane.appendChild(h('p.muted', T('No camera yet: add one under Camera.'))); return null; }
    let cam = Number(args && args[0]) || cams[0].n;
    if (!cams.some((x) => x.n === cam)) cam = cams[0].n;
    let t = Number(args && args[1]) || Math.floor(Date.now() / 1000) - 3600;
    const camSel = h('select', cams.map((x) => h('option', { value: String(x.n) }, VG.chanName(x.n, x.c.name))));
    camSel.value = String(cam);
    const dayLbl = h('span'), timeLbl = h('b.tnum');
    const prevDay = h('button', { type: 'button' }, '‹'), nextDay = h('button', { type: 'button' }, '›');
    const cv = h('canvas.ai-cv.ai-lost-cv', { width: 1280, height: 720 }), bar = h('canvas.ai-lost-day', { width: 640, height: 36 });
    const steps = [[-600, T('-10m')], [-60, T('-1m')], [-10, T('-10s')], [10, T('+10s')], [60, T('+1m')], [600, T('+10m')]]
      .map(([d, l]) => h('button', { type: 'button', on: { click: () => setTime(t + d) } }, l));
    const opt = ([v, l]) => h('option', { value: String(v) }, l);
    const way = h('select', { title: T('Which way from this picture') }, [['after', T('After')], ['before', T('Before')], ['around', T('Around')]].map(opt));
    const len = h('select', { title: T('How long (each way, for Around)') }, [[1, T('1 hour')], [3, T('3 hours')], [6, T('6 hours')], [12, T('12 hours')], [24, T('24 hours')], [72, T('3 days')], [168, T('7 days')], [720, T('30 days')]].map(opt));
    len.value = '6';
    // the stretch chosen: at most 31 days, nothing after now
    const range = () => {
      const s = Number(len.value) * 3600, b = Math.min(Math.floor(Date.now() / 1000), way.value === 'before' ? t + 120 : t + s);
      return [Math.max(0, way.value === 'after' ? t : t - s, b - 31 * 86400), b];
    };
    const goB = h('button.primary', { type: 'button', on: { click: () => search() } }, T('Search'));
    const status = h('p.muted', T('Find a moment the thing is there, drag a box round it on the picture, then Search.'));
    const stopB = h('button', { type: 'button', style: { display: 'none' } }, T('Stop')), list = h('div.ai-lost-list');
    pane.append(F.kv([[T('Camera'), camSel]]),
      h('div.ai-lost', h('div', cv, bar, h('div.acts', prevDay, dayLbl, nextDay, h('span', { style: { flex: '1' } }), steps.slice(0, 3), timeLbl, steps.slice(3))),
        h('div', h('div.ai-lost-go', way, len, goB, stopB), status, list)));
    let img = null, nopic = T('Getting the picture...'), box = null, from = null, day0 = 0, spans = [], events = [], gen = 0, l = null, timer = 0, shown = '';
    const midnight = (s) => { const d = new Date(s * 1000); d.setHours(0, 0, 0, 0); return Math.floor(d.getTime() / 1000); };
    const addDays = (s, n) => { const d = new Date(s * 1000); d.setDate(d.getDate() + n); return Math.floor(d.getTime() / 1000); };
    const accent = () => getComputedStyle(document.documentElement).getPropertyValue('--vg-color-accent').trim() || '#2d8cf0';
    const warn = () => getComputedStyle(document.documentElement).getPropertyValue('--vg-color-warn').trim() || '#f0a020';
    function paint() {
      // px: a pixel of the screen, in the picture's
      const x = cv.getContext('2d'), W = cv.width, H = cv.height, px = W / (cv.clientWidth || W);
      x.fillStyle = '#000'; x.fillRect(0, 0, W, H);
      if (img) x.drawImage(img, 0, 0, W, H);
      else { x.fillStyle = '#9aa3af'; x.font = Math.round(14 * px) + 'px sans-serif'; x.textAlign = 'center'; x.fillText(nopic, W / 2, H / 2); x.textAlign = 'start'; }
      if (!box) return;
      x.strokeStyle = warn(); x.lineWidth = 3 * px;
      x.strokeRect(box[0] * W, box[1] * H, box[2] * W, box[3] * H);
    }
    function paintDay() {
      // as wide as it is shown: its labels keep their shape
      if (bar.clientWidth && bar.width !== bar.clientWidth) bar.width = bar.clientWidth;
      const x = bar.getContext('2d'), W = bar.width, H = bar.height, ty = 15, xs = (s) => Math.max(0, Math.min(W - 1, (s - day0) * (W - 1) / 86400));
      x.clearRect(0, 0, W, H);
      x.fillStyle = 'rgba(128,128,128,.25)'; x.fillRect(0, ty, W, H - ty);
      x.fillStyle = getComputedStyle(document.documentElement).getPropertyValue('--vg-color-rec').trim() || '#2e9e5b';
      for (const s of spans) x.fillRect(xs(s.from), ty, Math.max(1, xs(s.to) - xs(s.from)), H - ty);
      for (const e of events) { x.fillStyle = getComputedStyle(document.documentElement).getPropertyValue(COLOR[e.type] || EVC('other')).trim() || '#888'; x.fillRect(xs(e.time), ty, 1, (H - ty) / 3); }
      x.fillStyle = '#9aa3af'; x.font = '11px sans-serif';
      for (let hh = 0; hh < 24; hh += 3) { const px = xs(day0 + hh * 3600); if (hh) x.fillRect(px, ty, 1, 4); x.fillText(VG.fmt.hour(hh), px + 2, 11); }
      if (l && l.camera === cam) { x.fillStyle = warn(); for (const c of l.changes || []) if (c.after >= day0 && c.after < day0 + 86400) x.fillRect(xs(c.after) - 1, ty, 3, H - ty); }
      const [ra, rb] = range();
      x.fillStyle = accent();
      if (rb > day0 && ra < day0 + 86400) x.fillRect(xs(ra), H - 4, Math.max(1, xs(rb) - xs(ra)), 4);
      x.fillRect(xs(t) - 1, ty - 2, 3, H - ty + 2);
    }
    async function loadDay() {
      const my = ++gen;
      spans = []; events = [];
      const r = await VG.api('GET', '/record/spans?camera=' + cam + '&stream=auto&from=' + day0 + '&to=' + (day0 + 86400));
      if (my !== gen || !r.ok) { paintDay(); return; }
      spans = r.data.spans || [];
      events = spans.flatMap((s) => s.events || []);
      paintDay();
    }
    let picTimer = 0, picGen = 0;
    function setTime(nt) {
      const now = Math.floor(Date.now() / 1000);
      t = Math.max(0, Math.min(now, Math.floor(nt)));
      const d0 = midnight(t);
      if (d0 !== day0) { day0 = d0; loadDay(); }
      timeLbl.textContent = VG.fmt.time(t);
      dayLbl.textContent = [T('Mon'), T('Tue'), T('Wed'), T('Thu'), T('Fri'), T('Sat'), T('Sun')][(new Date(day0 * 1000).getDay() + 6) % 7] + ' ' + VG.fmt.date(day0);
      paintDay();
      clearTimeout(picTimer);
      picTimer = setTimeout(loadPic, 250);
    }
    async function loadPic() {
      const my = ++picGen;
      nopic = T('Getting the picture...');
      const q = await VG.raw('GET', '/ai/frame?camera=' + cam + '&time=' + t + '&w=1280&h=720');
      if (my !== picGen) return;
      if (!q || !q.ok) { img = null; nopic = T('No picture at this moment: nothing recorded then'); paint(); sync(); return; }
      const u = URL.createObjectURL(await q.blob());
      const im = new Image();
      im.onload = () => { if (my === picGen) { img = im; cv.width = im.naturalWidth; cv.height = im.naturalHeight; paint(); sync(); } URL.revokeObjectURL(u); };
      im.onerror = () => { URL.revokeObjectURL(u); };
      im.src = u;
    }
    const at = (e, el) => { const b = el.getBoundingClientRect(); return [Math.max(0, Math.min(1, (e.clientX - b.left) / b.width)), Math.max(0, Math.min(1, (e.clientY - b.top) / b.height))]; };
    // pointer events: a finger draws too
    cv.onpointerdown = (e) => { from = at(e, cv); box = [from[0], from[1], 0, 0]; paint(); };
    cv.onpointermove = (e) => {
      if (!from) return;
      const p = at(e, cv);
      box = [Math.min(from[0], p[0]), Math.min(from[1], p[1]), Math.abs(p[0] - from[0]), Math.abs(p[1] - from[1])];
      paint();
    };
    const up = () => {
      if (from && box && (box[2] < 0.02 || box[3] < 0.02)) { box = null; VG.toast(T('Drag a box round the thing on the picture'), 'bad'); paint(); }
      from = null;
      sync();
    };
    document.addEventListener('pointerup', up);
    let barDown = false;
    const barAt = (e) => setTime(day0 + Math.round(at(e, bar)[0] * 86399));
    bar.onpointerdown = (e) => { barDown = true; barAt(e); };
    bar.onpointermove = (e) => { if (barDown) barAt(e); };
    const barUp = () => { barDown = false; };
    document.addEventListener('pointerup', barUp);
    function sync() {
      const running = l && l.state === 'running';
      goB.disabled = !box || !img;
      goB.style.display = running ? 'none' : '';
      stopB.style.display = running ? '' : 'none';
    }
    async function search() {
      if (!box) return;
      const [a, b] = range();
      if (b <= a + 60) { VG.toast(T('Nothing to search after this moment yet'), 'bad'); return; }
      // in 255ths, never past the edge: x and w each round up at it
      const q = (v) => Math.max(0, Math.min(255, Math.round(v * 255)));
      const x = Math.min(254, q(box[0])), y = Math.min(254, q(box[1]));
      const bx = [x, y, Math.max(1, Math.min(255 - x, q(box[2]))), Math.max(1, Math.min(255 - y, q(box[3])))].map((v) => pad(v.toString(16))).join('');
      const r = await VG.api('POST', '/record/lost?camera=' + cam + '&at=' + t + '&box=' + bx + '&from=' + a + '&to=' + b);
      if (!r.ok) { VG.toast(T('Lost things: {0}', VG.why(r)), 'bad'); return; }
      l = r.data;
      follow();
    }
    stopB.onclick = async () => { const r = await VG.api('DELETE', '/record/lost'); if (r.ok) { l = r.data; show(); } };
    function show() {
      if (!l || l.state === 'idle') return;
      const pct = l.total ? Math.floor(l.done * 100 / l.total) : 0, n = (l.changes || []).length, c = 'CAM' + l.camera + ': ';
      status.textContent = c + (l.state === 'running' ? (l.phase === 'refine' ? T.n(n, 'looking closer at {0} change...', 'looking closer at {0} changes...', n) : l.phase === 'scan' ? T('searching... {0} %', pct) : T('reading the picture drawn on...'))
        : l.state === 'done' ? (n ? T.n(n, '{0} change found, surest first.', '{0} changes found, surest first.', n) : T('no change found, it looks the same throughout.'))
        : l.state === 'failed' ? T('the search failed: {0}', l.error || '') : T.n(n, 'stopped at {0} %; {1} change found.', 'stopped at {0} %; {1} changes found.', pct, n));
      const key = l.state + ':' + (l.changes || []).map((x) => x.after).join(',');
      if (key !== shown) {
        shown = key;
        list.textContent = '';
        for (const ch of l.changes || []) {
          const pic = (s2) => again(h('img.ai-lost-pic', { src: '/api/v1/ai/thumb?camera=' + l.camera + '&time=' + Math.floor(s2) + '&box=' + l.box, alt: '', loading: 'lazy' }));
          list.appendChild(h('div.ai-lost-row',
            h('div', h('b', (LO_KIND[ch.kind] || ch.kind) + '  '), when(ch.after),
              ch.gap ? h('div.muted', T('In a gap of the recording')) : ch.night ? h('div.muted', T('At night')) : null),
            h('div.ai-lost-pics', pic(ch.before), pic(ch.after)),
            h('div', h('div.acts', h('button', { type: 'button', on: { click: () => VG.playFrom('#/playback/' + l.camera + '/' + Math.max(0, Math.floor(ch.before) - 3),
                { cam, t, box, way: way.value, len: len.value }) } }, icon('play'), T(' Play')),
                h('button', { type: 'button', on: { click: () => { if (cam !== l.camera) { cam = l.camera; camSel.value = String(cam); day0 = 0; } setTime(ch.after); } } }, T('Show'))))));
        }
      }
      sync();
      paintDay();
    }
    async function follow() {
      clearTimeout(timer);
      if (!pane.isConnected) return;
      const r = await VG.api('GET', '/record/lost');
      if (r.ok) { l = r.data; show(); }
      if (l && l.state === 'running') timer = setTimeout(follow, 700);
    }
    way.onchange = len.onchange = paintDay;
    camSel.onchange = () => { cam = Number(camSel.value); box = null; day0 = 0; setTime(t); paint(); };
    prevDay.onclick = () => setTime(addDays(day0, -1) + (t - day0));
    nextDay.onclick = () => setTime(addDays(day0, 1) + (t - day0));
    const k = kept();
    if (k) { cam = k.cam; camSel.value = String(cam); t = k.t; box = k.box; way.value = k.way; len.value = k.len; }
    paint();
    setTime(t);
    follow();
    sync();
    window.addEventListener('resize', paintDay);
    return () => { window.removeEventListener('resize', paintDay); clearTimeout(timer); clearTimeout(picTimer); document.removeEventListener('pointerup', up); document.removeEventListener('pointerup', barUp); };
  }


  // The camera's own detection is in its camera form (channels.js).
  VG.aiDetPage = detPage;
  VG.aiDrawArea = drawArea;     // Recorder events' Loitering (alarm.js)
  VG.subpage({ group: 'ai', id: 'events', title: T('Event search'), perm: 'playback', render: searchPage, order: 20, icon: 'search' });
  VG.subpage({ group: 'ai', id: 'summary', title: T('Day summary'), perm: 'playback', render: summaryPage, order: 25, icon: 'grid' });
  VG.subpage({ group: 'ai', id: 'plates', title: T('Licence plates'), perm: 'playback', render: platesPage, order: 30, icon: 'vehicle' });
  VG.subpage({ group: 'ai', id: 'heatmap', title: T('Heatmap'), perm: 'playback', render: heatPage, order: 40, icon: 'adjust' });
  VG.subpage({ group: 'ai', id: 'faces', title: T('Face search'), perm: 'playback', render: facesPage, order: 60, icon: 'face' });
  VG.subpage({ group: 'ai', id: 'activity', title: T('Activity'), perm: 'playback', render: activityPage, order: 50, icon: 'pie' });
  VG.subpage({ group: 'ai', id: 'lost', title: T('Lost things'), perm: 'playback', render: lostPage, order: 70, icon: 'lost' });
}());
