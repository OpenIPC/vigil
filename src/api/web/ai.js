// SPDX-License-Identifier: GPL-3.0-or-later
// ai.js: AI (docs/web.md "Settings"), the screen's AI (ui_ai.c): what the
// cameras detect, and their detections found again.
//
//   Detection        per camera: the kinds it detects, each on or off and
//                    how sensitive, and drawn on its picture the motion
//                    cells, lines (two ends, the direction that counts) and
//                    fields; read from the camera, Save asks, writes, reads
//                    back (GET/PUT /api/v1/channels/<n>/detection)
//   Event search     by cameras, kinds and time: the events with their
//                    pictures, Play from a few seconds before, Back up
//   Licence plates   by (part of) the plate, camera and time
//   Statistics       counts per hour or day, stacked by kind, per camera
//
// Detection is what the cameras detect on their chips; the recorder's own
// detection (Events > Recorder events, alarm.js) reports as the camera's
// events, searched and counted here with them. Seeing needs playback,
// changing a camera's detection cameras.
'use strict';
(function () {
  const { h, icon } = VG;
  const F = VG.set;
  const KINDS = [['motion', 'Motion'], ['human', 'People'], ['face', 'Faces'], ['vehicle', 'Vehicles'], ['line_crossing', 'Line crossing'], ['intrusion', 'Intrusion']];
  const EV_WORD = { motion: 'Motion', human: 'Person', face: 'Face', vehicle: 'Vehicle', line_crossing: 'Line crossed', intrusion: 'Intrusion',
    video_loss: 'Video loss', tamper: 'Tamper', alarm_input: 'Alarm input', other: 'Other', disk: 'Disk', plate: 'Plate', animal: 'Animal' };
  const COLOR = { motion: '--vg-color-track-motion', human: '--vg-color-track-human', face: '--vg-color-track-human', vehicle: '--vg-color-accent',
    line_crossing: '--vg-color-track-alarm', intrusion: '--vg-color-track-alarm', plate: '--vg-color-warn' };
  const DIR = [['both', 'Both ways'], ['a_to_b', 'A to B'], ['b_to_a', 'B to A']];
  const pad = (n) => String(n).padStart(2, '0');
  const when = (t) => { const d = new Date(t * 1000); return d.getFullYear() + '-' + pad(d.getMonth() + 1) + '-' + pad(d.getDate()) + ' ' + pad(d.getHours()) + ':' + pad(d.getMinutes()) + ':' + pad(d.getSeconds()); };
  const errText = (r) => VG.why(r) + (r.data && Array.isArray(r.data.errors) && r.data.errors.length ? ': ' + r.data.errors.map((e) => e.message).join('; ') : '');
  const nCh = () => { const s = VG.status || {}; return Math.max((s.platform && s.platform.max_channels) || 0, (s.channels || []).length, 1); };
  // The ranges the screen offers, ending now.
  function range(sel) {
    const now = Math.floor(Date.now() / 1000), mid = new Date(); mid.setHours(0, 0, 0, 0);
    const m = Math.floor(mid.getTime() / 1000);
    return { hour: [now - 3600, now], today: [m, now], yesterday: [m - 86400, m], day: [now - 86400, now], week: [now - 7 * 86400, now], month: [now - 30 * 86400, now] }[sel];
  }
  const RANGES = [['hour', 'Last hour'], ['today', 'Today'], ['yesterday', 'Yesterday'], ['day', 'Last 24 hours'], ['week', 'Last 7 days'], ['month', 'Last 30 days']];

  // ---- Detection ----------------------------------------------------------------------------
  async function detPage(pane) {
    // The cameras set up (the configuration: this page's permission, not
    // the live status, which a user without live does not get); an analog
    // input has no camera detection.
    const cfg = await VG.get('/config/cameras');
    const cams = cfg.map((c, i) => ({ n: i + 1, c })).filter((x) => x.c.protocol && x.c.protocol !== 'capture');
    if (!cams.length) { pane.appendChild(h('p.muted', cfg.some((c) => c.protocol === 'capture') ? 'No IP camera yet: analog inputs have no camera detection.' : 'No camera yet: add one under Camera.')); return; }
    const pick = h('select', cams.map((x) => h('option', { value: String(x.n) }, 'CAM' + x.n + (x.c.name ? ' ' + x.c.name : ''))));
    const line = h('span.muted');
    const left = h('div.ai-kinds'), right = h('div.ai-draw');
    pane.appendChild(h('div.acts', h('span.muted', 'Camera'), pick, h('button', { type: 'button', on: { click: () => reread() } }, icon('search'), ' Read again'), line));
    pane.appendChild(h('div.ai-det', left, right));
    pane.appendChild(h('p.muted', 'The cameras detect on their own chips; the recorder only sets them and takes their events. Save writes to the camera (after asking) and reads it back.'));
    let cur = null, want = null, read = null, tool = 'motion', sel = -1, img = null, gen = 0, readCh = 0;
    const dirty = () => want && read && JSON.stringify(want) !== JSON.stringify(read);
    async function load(cached) {
      const my = ++gen, ch = Number(pick.value);
      line.textContent = 'Asking the camera...';
      left.textContent = right.textContent = '';
      cur = want = read = null;
      readCh = 0;
      const r = await VG.api('GET', '/channels/' + ch + '/detection' + (cached ? '?cached=1' : ''));
      if (my !== gen) return;
      if (!r.ok) { line.textContent = errText(r); cur = null; return; }
      cur = r.data;
      if (cached && cur.state !== 'ready') return load(false);
      line.textContent = cur.state === 'ready' ? (cur.backend === 'netip' ? 'NETIP' : 'ONVIF') : '';
      if (cur.state !== 'ready') {
        left.appendChild(h('p.st-warn', cur.state === 'off' ? 'No camera on this channel, or it is disabled.' : cur.state === 'none'
          ? 'This camera has no detection settings vigil can set.' + (cur.error ? ' ' + cur.error : '') : 'The camera could not be read.' + (cur.error ? ' ' + cur.error : '')));
        return;
      }
      readCh = ch;
      read = JSON.parse(JSON.stringify(cur.settings || {}));
      want = JSON.parse(JSON.stringify(read));
      want.enabled = want.enabled || [];
      want.sensitivity = want.sensitivity || {};
      want.lines = want.lines || [];
      want.fields = want.fields || [];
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
    async function reread() {
      if (dirty() && !await VG.ask({ title: 'Discard the changes and read the camera again?', yes: 'Discard' })) return;
      load(false);
    }
    let lastCh = pick.value;
    pick.onchange = async () => {
      if (dirty() && !await VG.ask({ title: 'Discard the changes to this camera\'s detection?', yes: 'Discard' })) { pick.value = lastCh; return; }
      lastCh = pick.value;
      load(true);
    };
    function kinds() {
      left.textContent = '';
      left.appendChild(h('h4', 'WHAT IT DETECTS'));
      const ed = cur.editable || {}, sup = cur.supported || [];
      for (const [k, t] of KINDS) {
        const row = h('div.row');
        row.appendChild(h('label', t));
        if (!sup.includes(k)) { row.appendChild(h('div.ctl.muted', 'Not supported by this camera')); left.appendChild(row); continue; }
        const sw = h('input.switch', { type: 'checkbox' });
        sw.checked = want.enabled.includes(k);
        sw.disabled = !(ed.enabled || []).includes(k);
        sw.onchange = () => { want.enabled = want.enabled.filter((x) => x !== k).concat(sw.checked ? [k] : []); };
        const ctl = h('div.ctl', sw);
        if (ed.sensitivity && ed.sensitivity[k]) {
          const step = ed.sensitivity[k];
          const sl = h('input', { type: 'range', min: 0, max: 100, step, value: want.sensitivity[k] != null ? want.sensitivity[k] : 50 });
          const v = h('span.muted', String(sl.value));
          sl.oninput = () => { want.sensitivity[k] = Number(sl.value); v.textContent = sl.value; };
          ctl.appendChild(h('div', h('span.muted', 'Sensitivity '), sl, ' ', v));
        }
        row.appendChild(ctl);
        left.appendChild(row);
      }
    }
    // ---- the picture and what is drawn on it ----
    const cv = h('canvas.ai-cv', { width: 640, height: 360 });
    const help = h('p.muted'), tools = h('div.acts'), tabs = h('div.acts');
    function drawPane() {
      right.textContent = '';
      const ed = cur.editable || {};
      if (!ed.motion_region && !ed.lines && !ed.fields) { right.appendChild(h('p.muted', 'No area, line or field is set on this camera here.')); return; }
      tabs.textContent = '';
      for (const [t, label, on] of [['motion', 'Motion area', ed.motion_region], ['lines', 'Lines', ed.lines], ['fields', 'Fields', ed.fields]]) {
        if (!on) continue;
        tabs.appendChild(h('button' + (tool === t ? '.on' : ''), { type: 'button', on: { click: () => { tool = t; sel = -1; drawPane(); } } }, label));
      }
      right.append(tabs, cv, tools, help);
      toolsBar();
      paint();
    }
    function toolsBar() {
      tools.textContent = '';
      const ed = cur.editable || {};
      if (tool === 'motion') {
        const g = ed.motion_region, set = (fn) => { want.motion_region = Array.from({ length: g.rows }, (_, r) => Array.from({ length: g.columns }, (_, c) => fn(r, c) ? '1' : '0').join('')); paint(); };
        const cell = (r, c) => ((want.motion_region || [])[r] || '')[c] === '1';
        tools.append(h('button', { type: 'button', on: { click: () => set(() => 1) } }, 'All'), h('button', { type: 'button', on: { click: () => set(() => 0) } }, 'None'),
          h('button', { type: 'button', on: { click: () => set((r, c) => !cell(r, c)) } }, 'Invert'));
        help.textContent = 'Drag across the cells: from a cell not watched, the cells passed are watched; from a watched one, they are not.';
      } else if (tool === 'lines') {
        const dir = h('select', DIR.map(([v, t]) => h('option', { value: v }, t)));
        dir.disabled = sel < 0 || !ed.line_direction;
        if (sel >= 0) dir.value = want.lines[sel].direction || 'both';
        dir.onchange = () => { if (sel >= 0) { want.lines[sel].direction = dir.value; paint(); } };
        tools.append(h('button', { type: 'button', on: { click: () => {
          if (want.lines.length >= ed.lines || (ed.lines_and_fields && want.lines.length + want.fields.length >= ed.lines_and_fields)) { VG.toast('The camera takes no more lines', 'bad'); return; }
          adding = 'line'; help.textContent = 'Drag across the picture from A to B.';
        } } }, 'New line'), h('button', { type: 'button', on: { click: () => { if (sel < 0) { VG.toast('Click a line first', 'bad'); return; } want.lines.splice(sel, 1); sel = -1; toolsBar(); paint(); } } }, 'Delete'), dir);
        help.textContent = 'Drag an end to move it, the line to move it whole; a click on a line picks it.';
      } else if (tool === 'fields') {
        tools.append(h('button', { type: 'button', on: { click: () => {
          if (want.fields.length >= ed.fields || (ed.lines_and_fields && want.lines.length + want.fields.length >= ed.lines_and_fields)) { VG.toast('The camera takes no more fields', 'bad'); return; }
          adding = 'field'; poly = []; help.textContent = 'Click the corners; click the first corner again (or Finish) to close the field.';
        } } }, 'New field'), h('button', { type: 'button', on: { click: finish } }, 'Finish'),
        h('button', { type: 'button', on: { click: () => { if (sel < 0) { VG.toast('Click a field first', 'bad'); return; } want.fields.splice(sel, 1); sel = -1; paint(); } } }, 'Delete'));
        help.textContent = 'Drag a corner to move it, the field to move it whole; a click in a field picks it.';
      }
    }
    let adding = null, poly = [], drag = null;
    const css = (n) => getComputedStyle(document.documentElement).getPropertyValue(n).trim() || '#f44';
    function paint() {
      const W = cv.width, H = cv.height, x = cv.getContext('2d');
      x.clearRect(0, 0, W, H);
      if (img) x.drawImage(img, 0, 0, W, H); else { x.fillStyle = '#111'; x.fillRect(0, 0, W, H); x.fillStyle = '#888'; x.font = '14px sans-serif';
        x.fillText(img === false ? 'No picture from this camera: the areas are drawn on the whole frame.' : 'Getting the camera\'s picture...', 12, 22); }
      if (!want || !cur) return;
      const ed = cur.editable || {};
      if (tool === 'motion' && ed.motion_region) {
        const g = ed.motion_region, cw = W / g.columns, rh = H / g.rows;
        x.fillStyle = 'rgba(255, 64, 64, .35)';
        for (let r = 0; r < g.rows; ++r) for (let c = 0; c < g.columns; ++c) if (((want.motion_region || [])[r] || '')[c] === '1') x.fillRect(c * cw + 1, r * rh + 1, cw - 2, rh - 2);
        x.strokeStyle = 'rgba(255,255,255,.15)';
        for (let c = 1; c < g.columns; ++c) { x.beginPath(); x.moveTo(c * cw, 0); x.lineTo(c * cw, H); x.stroke(); }
        for (let r = 1; r < g.rows; ++r) { x.beginPath(); x.moveTo(0, r * rh); x.lineTo(W, r * rh); x.stroke(); }
      }
      x.lineWidth = 3;
      x.font = 'bold 14px sans-serif';
      want.lines.forEach((l, i) => {
        x.strokeStyle = x.fillStyle = i === sel && tool === 'lines' ? css('--vg-color-accent') : css('--vg-color-warn');
        const a = [l.a[0] * W, l.a[1] * H], b = [l.b[0] * W, l.b[1] * H];
        x.beginPath(); x.moveTo(a[0], a[1]); x.lineTo(b[0], b[1]); x.stroke();
        x.fillText('A', a[0] + 6, a[1] - 6); x.fillText('B', b[0] + 6, b[1] - 6);
        if (l.direction && l.direction !== 'both') {
          const mx = (a[0] + b[0]) / 2, my = (a[1] + b[1]) / 2, dx = b[0] - a[0], dy = b[1] - a[1], n = Math.hypot(dx, dy) || 1, s = l.direction === 'a_to_b' ? 1 : -1;
          const px = -dy / n * 18 * s, py = dx / n * 18 * s;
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
      want.fields.forEach((f, i) => fd(f, i === sel && tool === 'fields'));
      if (adding === 'field' && poly.length) {
        x.strokeStyle = css('--vg-color-accent');
        x.beginPath(); poly.forEach((p, k) => (k ? x.lineTo(p[0] * W, p[1] * H) : x.moveTo(p[0] * W, p[1] * H))); x.stroke();
      }
    }
    function finish() {
      if (adding !== 'field') return;
      if (poly.length < 3) { VG.toast('A field has 3 corners at least', 'bad'); return; }
      const ed = cur.editable || {};
      want.fields.push(poly.slice(0, ed.field_points || 8));
      adding = null; poly = []; sel = want.fields.length - 1; toolsBar(); paint();
    }
    const at = (e) => { const b = cv.getBoundingClientRect(); return [Math.max(0, Math.min(1, (e.clientX - b.left) / b.width)), Math.max(0, Math.min(1, (e.clientY - b.top) / b.height))]; };
    const near = (p, q, r) => Math.hypot((p[0] - q[0]) * cv.width, (p[1] - q[1]) * cv.height) < (r || 12);
    const inPoly = (p, pts) => { let c = false; for (let i = 0, j = pts.length - 1; i < pts.length; j = i++) { const a = pts[i], b = pts[j];
      if ((a[1] > p[1]) !== (b[1] > p[1]) && p[0] < (b[0] - a[0]) * (p[1] - a[1]) / (b[1] - a[1]) + a[0]) c = !c; } return c; };
    const segDist = (p, a, b) => { const W = cv.width, H = cv.height, ax = a[0] * W, ay = a[1] * H, bx = b[0] * W, by = b[1] * H, px = p[0] * W, py = p[1] * H;
      const t = Math.max(0, Math.min(1, ((px - ax) * (bx - ax) + (py - ay) * (by - ay)) / (((bx - ax) ** 2 + (by - ay) ** 2) || 1))); return Math.hypot(px - ax - t * (bx - ax), py - ay - t * (by - ay)); };
    cv.onmousedown = (e) => {
      if (!want || !cur) return;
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
        if (sel < 0) want.lines.forEach((l, i) => { if (sel < 0 && segDist(p, l.a, l.b) < 8) { sel = i; drag = { kind: 'line', l, from: p, a: l.a.slice(), b: l.b.slice() }; } });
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
    cv.onmousemove = (e) => {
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
    document.addEventListener('mouseup', up);
    pane.appendChild(F.saveBar(async () => {
      if (!want || !dirty()) { VG.toast('Nothing changed', 'ok'); return; }
      if (!VG.can('cameras')) { VG.toast('Changing a camera\'s detection needs the cameras permission', 'bad'); return; }
      if (!await VG.ask({ title: 'Write to the camera?', yes: 'Write to the camera', body: h('p', 'CAM' + readCh + '\'s own detection settings change.') })) return;
      line.textContent = 'Writing...';
      if (!readCh || readCh !== Number(pick.value)) { VG.toast('Still reading the camera', 'bad'); return; }
      const r = await VG.api('PUT', '/channels/' + readCh + '/detection', { settings: want });
      if (!r.ok) { VG.toast(r.status === 409 && /busy/.test(VG.why(r)) ? 'The camera is busy: try again' : errText(r), 'bad'); line.textContent = ''; return; }
      VG.toast(r.data.verified === false ? 'Written; the camera kept its own: ' + (r.data.mismatch || []).join(', ') : 'Saved', r.data.verified === false ? 'bad' : 'ok');
      load(true);
    }, () => reread()));
    load(true);
    return () => document.removeEventListener('mouseup', up);
  }

  // ---- the searches: what they share ------------------------------------------------------------
  function camChips(all) {
    const set = new Set(all);
    const box = h('span.chpick');
    const draw = () => {
      box.textContent = '';
      const every = all.every((n) => set.has(n));
      box.appendChild(h('button' + (every ? '.on' : ''), { type: 'button', on: { click: () => { if (every) set.clear(); else all.forEach((n) => set.add(n)); draw(); } } }, 'All'));
      for (const n of all) box.appendChild(h('button' + (set.has(n) ? '.on' : ''), { type: 'button', on: { click: () => { if (set.has(n)) set.delete(n); else set.add(n); draw(); } } }, String(n)));
    };
    draw();
    return { el: box, list: () => all.filter((n) => set.has(n)), every: () => all.every((n) => set.has(n)) };
  }
  const thumb = (e) => {
    const src = e.image ? '/api/v1/ai/images/' + encodeURIComponent(e.image) + '/image' : e.snapshot ? '/api/v1/snapshots/' + encodeURIComponent(e.snapshot) : null;
    return src ? h('img.ai-th', { src, alt: '', loading: 'lazy' }) : h('span.ai-th');
  };
  const play = (cam, t) => VG.go('#/playback/' + cam + '/' + Math.max(0, Math.floor(t) - 5));
  async function backup(list) {
    const spans = list.slice(0, 256).map((e) => ({ camera: e.camera, from: Math.floor(e.time) - 5, to: Math.ceil(e.time + (e.duration || 0)) + 10, stream: 'main' }));
    const d = await VG.api('GET', '/backup/destinations');
    const dest = d.ok && (d.data.destinations || []).find((x) => x.usable);
    if (!dest) { VG.toast('No USB disk or share to back up to: plug one in', 'bad'); return; }
    if (!await VG.ask({ title: 'Back up ' + spans.length + ' event' + (spans.length === 1 ? '' : 's') + '?', yes: 'Back up', body: h('p', 'To ' + dest.label + ', from 5 s before each to 10 s after.') })) return;
    const r = await VG.api('POST', '/backup/jobs', { spans, dest: dest.id, gaps: 'split' });
    VG.toast(r.ok ? 'Backup ' + r.data.id + ' queued: Backup > Jobs' : 'The backup cannot start: ' + VG.why(r), r.ok ? 'ok' : 'bad');
  }
  function detail(e) {
    const veil = h('div.veil'), close = () => veil.remove();
    const full = e.image ? h('img.ai-big', { src: '/api/v1/ai/images/' + encodeURIComponent(e.image) + '/image?kind=full', alt: '' }) : null;
    const tgt = e.image ? h('img.ai-tgt', { src: '/api/v1/ai/images/' + encodeURIComponent(e.image) + '/image', alt: '' }) : e.snapshot ? h('img.ai-big', { src: '/api/v1/snapshots/' + encodeURIComponent(e.snapshot), alt: '' }) : null;
    const box = h('div.ask.win', h('h3', (EV_WORD[e.type] || e.type) + (e.plate ? ' ' + e.plate : '') + ': CAM' + e.camera),
      h('div.acts', full, tgt), F.kv([['Time', when(e.time)], e.plate ? ['Plate', e.plate] : null, e.color || e.plate_color ? ['Colour', e.color || e.plate_color] : null,
        e.confidence != null ? ['Confidence', String(e.confidence)] : null]),
      h('div.acts', h('button', { type: 'button', on: { click: () => { close(); play(e.camera, e.time); } } }, icon('play'), ' Play'), h('button', { type: 'button', on: { click: close } }, 'Close')));
    veil.appendChild(box);
    veil.addEventListener('mousedown', (x) => { if (x.target === veil) close(); });
    document.body.appendChild(veil);
  }
  function resultTable(rows, cols) {
    return h('div.scroll', h('table.t.ai-res', h('thead', h('tr', cols.map((c) => h('th', c[0])))),
      h('tbody', rows.map((e) => h('tr', { on: { click: (x) => { if (x.target.closest('button')) return; detail(e); } } }, cols.map((c) => h('td', c[1](e))))))));
  }
  const rowActs = (e) => h('span.ops', h('button', { type: 'button', on: { click: () => play(e.camera, e.time) } }, icon('play'), ' Play'),
    h('button', { type: 'button', on: { click: () => backup([e]) } }, icon('download'), ' Back up'));

  async function searchPage(pane) {
    const all = Array.from({ length: nCh() }, (_, i) => i + 1).filter((n) => (((VG.status || {}).channels || [])[n - 1] || {}).running !== false);
    const chips = camChips(all);
    // every kind a camera reports (the search's), not only those set here
    const SK = [['motion', 'Motion'], ['human', 'Person'], ['face', 'Face'], ['vehicle', 'Vehicle'], ['line_crossing', 'Line crossed'], ['intrusion', 'Intrusion'],
      ['animal', 'Animal'], ['video_loss', 'Video loss'], ['tamper', 'Tamper'], ['alarm_input', 'Alarm input'], ['other', 'Other'], ['plate', 'Plate']];
    const kinds = new Set(SK.map((k) => k[0]));
    const kb = h('span.chpick');
    const drawK = () => {
      kb.textContent = '';
      for (const [k, t] of SK) kb.appendChild(h('button' + (kinds.has(k) ? '.on' : ''), { type: 'button', on: { click: () => { if (kinds.has(k)) kinds.delete(k); else kinds.add(k); drawK(); } } }, t));
    };
    drawK();
    const rng = h('select', RANGES.map(([v, t]) => h('option', { value: v }, t)));
    rng.value = 'today';
    const out = h('div'), sum = h('p.muted');
    let found = [];
    const go = h('button.primary', { type: 'button' }, icon('search'), ' Search');
    const bk = h('button', { type: 'button', disabled: true, on: { click: () => backup(found) } }, icon('download'), ' Back up');
    pane.append(F.kv([['Cameras', chips.el], ['Kinds', kb], ['When', rng]]), h('div.acts', go, bk, sum), out);
    out.appendChild(h('p.muted', 'Choose cameras, kinds and a time, then Search.'));
    go.onclick = async () => {
      const [from, to] = range(rng.value), cams = chips.list();
      out.textContent = '';
      found = [];
      bk.disabled = true;
      if (!kinds.size) { out.appendChild(h('p.st-warn', 'Choose a kind first.')); return; }
      if (!cams.length) { out.appendChild(h('p.st-warn', 'Choose a camera first.')); return; }
      for (const c of chips.every() ? [null] : cams) {
        const r = await VG.api('GET', '/ai/events?from=' + from + '&to=' + to + (c ? '&camera=' + c : '') + (kinds.size < SK.length ? '&type=' + [...kinds].join(',') : '') + '&limit=210');
        if (!r.ok) { out.appendChild(h('p.st-bad', r.status === 503 ? 'The events cannot be read here.' : VG.why(r))); return; }
        found = found.concat(r.data.events || []);
      }
      found.sort((a, b) => b.time - a.time);
      bk.disabled = !found.length;
      sum.textContent = found.length ? found.length + ' event' + (found.length === 1 ? '' : 's') : '';
      if (!found.length) { out.appendChild(h('p.muted', 'Nothing in that time.')); return; }
      out.appendChild(resultTable(found, [['', thumb], ['Time', (e) => when(e.time)], ['Camera', (e) => 'CAM' + e.camera],
        ['Event', (e) => h('span', h('i.dot', { style: { background: 'var(' + (COLOR[e.type] || '--vg-color-track-motion') + ')' } }), ' ', (EV_WORD[e.type] || e.type) + (e.plate ? ' ' + e.plate : ''))],
        ['', rowActs]]));
    };
  }

  async function platesPage(pane) {
    const all = Array.from({ length: nCh() }, (_, i) => i + 1);
    const cam = h('select', h('option', { value: '' }, 'All'), all.map((n) => h('option', { value: String(n) }, 'CAM' + n)));
    const q = h('input', { placeholder: 'A123BC', spellcheck: 'false', autocapitalize: 'characters' });
    const rng = h('select', RANGES.map(([v, t]) => h('option', { value: v }, t)));
    rng.value = 'week';
    const out = h('div');
    const go = h('button.primary', { type: 'button' }, icon('search'), ' Search');
    pane.append(h('div.acts', q, cam, rng, go), out);
    out.appendChild(h('p.muted', 'Type a plate or part of it (or nothing for all), then Search.'));
    const run = async () => {
      const [from, to] = range(rng.value);
      const r = await VG.api('GET', '/ai/plates?from=' + from + '&to=' + to + (cam.value ? '&camera=' + cam.value : '') + (q.value.trim() ? '&plate=' + encodeURIComponent(q.value.trim()) : ''));
      out.textContent = '';
      if (!r.ok) { out.appendChild(h('p.st-bad', r.status === 503 ? 'The plates cannot be read here.' : VG.why(r))); return; }
      const l = (r.data.plates || []).map((p) => Object.assign({ type: 'plate' }, p));
      if (!l.length) { out.appendChild(h('p.muted', q.value.trim() ? 'No such plate in that time.' : 'No plates in that time.')); return; }
      out.appendChild(resultTable(l, [['', thumb], ['Plate', (e) => h('b', e.plate)], ['Time', (e) => when(e.time)], ['Camera', (e) => 'CAM' + e.camera],
        ['', (e) => [e.country, e.kind, e.confidence != null ? e.confidence + ' %' : ''].filter(Boolean).join(' · ')], ['', rowActs]]));
    };
    go.onclick = run;
    q.onkeydown = (e) => { if (e.key === 'Enter') run(); };
  }

  async function statsPage(pane) {
    const rng = h('select', [['today', 'Today, by hour', 'hour'], ['day', 'Last 24 hours, by hour', 'hour'], ['week', 'Last 7 days', 'day'], ['month', 'Last 30 days', 'day']]
      .map(([v, t, b]) => h('option', { value: v, dataset: { b } }, t)));
    const out = h('div');
    const camSel = h('select', h('option', { value: '' }, 'All cameras'), Array.from({ length: nCh() }, (_, i) => h('option', { value: String(i + 1) }, 'CAM' + (i + 1))));
    camSel.onchange = () => draw();
    pane.append(h('div.acts', rng, camSel, h('button', { type: 'button', on: { click: () => draw() } }, icon('search'), ' Refresh')), out);
    async function draw() {
      const [from, to] = range(rng.value), b = rng.selectedOptions[0].dataset.b;
      const r = await VG.api('GET', '/ai/stats?from=' + from + '&to=' + to + '&bucket=' + b + (camSel.value ? '&camera=' + camSel.value : ''));
      out.textContent = '';
      if (!r.ok) { out.appendChild(h('p.st-bad', r.status === 503 ? 'The events cannot be counted here.' : VG.why(r))); return; }
      const d = r.data;
      if (!d.events) { out.appendChild(h('p.muted', 'No events in that time.')); return; }
      out.appendChild(h('div.acts', h('b', d.events + ' events'), h('span', 'People ' + (d.people || 0)), h('span', 'Vehicles ' + (d.vehicles || 0)), h('span', 'Plates ' + (d.plates || 0))));
      // stacked bars, a bucket each
      const kinds = Object.keys(d.totals || {}).filter((k) => d.totals[k]);
      const top = Math.max(1, ...(d.buckets || []).map((x) => Object.values(x.counts || {}).reduce((a, v) => a + v, 0)));
      const chart = h('div.ai-chart');
      for (const x of d.buckets || []) {
        const col = h('div.ai-col', { title: new Date(x.start * 1000).toLocaleString() });
        for (const k of kinds) { const v = (x.counts || {})[k] || 0; if (v) col.appendChild(h('i', { title: (EV_WORD[k] || k) + ': ' + v, style: { height: (v * 100 / top) + '%', background: 'var(' + (COLOR[k] || '--vg-color-track-motion') + ')' } })); }
        chart.appendChild(col);
      }
      out.appendChild(chart);
      out.appendChild(h('div.acts', kinds.map((k) => h('span', h('i.dot', { style: { background: 'var(' + (COLOR[k] || '--vg-color-track-motion') + ')' } }), ' ' + (EV_WORD[k] || k) + ' ' + d.totals[k]))));
      if ((d.cameras || []).length) out.appendChild(h('div.scroll', h('table.t', h('thead', h('tr', h('th', 'Camera'), kinds.map((k) => h('th', EV_WORD[k] || k)))),
        h('tbody', d.cameras.map((c) => h('tr', h('td', 'CAM' + c.camera), kinds.map((k) => h('td', String((c.counts || {})[k] || 0)))))))));
    }
    rng.onchange = draw;
    draw();
  }

  // Detection reads and writes the cameras (the API's cameras permission).
  VG.subpage({ group: 'ai', id: 'detection', title: 'Detection', perm: 'cameras', render: detPage, order: 10, icon: 'cctv' });
  VG.subpage({ group: 'ai', id: 'events', title: 'Event search', perm: 'playback', render: searchPage, order: 20, icon: 'search' });
  VG.subpage({ group: 'ai', id: 'plates', title: 'Licence plates', perm: 'playback', render: platesPage, order: 30, icon: 'vehicle' });
  VG.subpage({ group: 'ai', id: 'stats', title: 'Statistics', perm: 'playback', render: statsPage, order: 40, icon: 'pie' });
}());
