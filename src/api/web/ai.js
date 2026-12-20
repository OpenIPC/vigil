// SPDX-License-Identifier: GPL-3.0-or-later
// ai.js: AI (docs/web.md "Settings"), the screen's AI (ui_ai.c): the
// cameras' detections found again and looked back on.
//
//   Event search     by cameras, kinds, time and (one camera) an area drawn
//                    on its picture: the events with their pictures, Play
//                    from a few seconds before, Back up
//   Day summary      a camera's day as a wall of tiles, a person, vehicle,
//                    face, plate, animal or loitering each, repeats folded
//                    (GET /api/v1/ai/summary); a tile plays from a few
//                    seconds before
//   Licence plates   by (part of) the plate, camera and time
//   Heatmap          where in a camera's picture things were over a period
//                    (GET /api/v1/ai/heatmap), over its snapshot; a hot
//                    spot's click searches its events there
//   Activity         counts per hour or day, stacked by kind, per camera;
//                    line crossings by hour of the day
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
  const KINDS = [['motion', 'Motion'], ['human', 'People'], ['face', 'Faces'], ['vehicle', 'Vehicles'], ['line_crossing', 'Line crossing'], ['intrusion', 'Intrusion']];
  const EV_WORD = { motion: 'Motion', human: 'Person', face: 'Face', vehicle: 'Vehicle', line_crossing: 'Line crossed', intrusion: 'Intrusion',
    video_loss: 'Video loss', tamper: 'Tamper', alarm_input: 'Alarm input', other: 'Other', disk: 'Disk', plate: 'Plate', animal: 'Animal', loitering: 'Loitering' };
  const COLOR = { motion: '--vg-color-track-motion', human: '--vg-color-track-human', face: '--vg-color-track-human', vehicle: '--vg-color-accent',
    line_crossing: '--vg-color-track-alarm', intrusion: '--vg-color-track-alarm', plate: '--vg-color-warn', loitering: '--vg-color-track-human' };
  const DIR = [['both', 'Both ways'], ['a_to_b', 'A to B'], ['b_to_a', 'B to A']];
  const pad = (n) => String(n).padStart(2, '0');
  const when = (t) => { const d = new Date(t * 1000); return d.getFullYear() + '-' + pad(d.getMonth() + 1) + '-' + pad(d.getDate()) + ' ' + pad(d.getHours()) + ':' + pad(d.getMinutes()) + ':' + pad(d.getSeconds()); };
  const errText = (r) => VG.why(r) + (r.data && Array.isArray(r.data.errors) && r.data.errors.length ? ': ' + r.data.errors.map((e) => e.message).join('; ') : '');
  const nCh = () => { const s = VG.status || {}; return Math.max((s.platform && s.platform.max_channels) || 0, (s.channels || []).length, 1); };
  // The cameras for a page a playback user may open: their settings, or,
  // for a user who may not read those, the channels as the status has them.
  async function camList() {
    try { return await VG.get('/config/cameras'); } catch (e) {
      return ((VG.status && VG.status.channels) || []).map((c) => ({ protocol: c.url ? c.url.split(':')[0] : '', name: c.name || '' }));
    }
  }
  // The ranges the screen offers, ending now.
  function range(sel) {
    const now = Math.floor(Date.now() / 1000), mid = new Date(); mid.setHours(0, 0, 0, 0);
    const m = Math.floor(mid.getTime() / 1000);
    return { hour: [now - 3600, now], today: [m, now], yesterday: [m - 86400, m], day: [now - 86400, now], week: [now - 7 * 86400, now], month: [now - 30 * 86400, now] }[sel];
  }
  const RANGES = [['hour', 'Last hour'], ['today', 'Today'], ['yesterday', 'Yesterday'], ['day', 'Last 24 hours'], ['week', 'Last 7 days'], ['month', 'Last 30 days']];

  // ---- Detection ----------------------------------------------------------------------------
  // The camera's own detection, in its camera form (channels.js: #/camset/<n>/detection).
  async function detPage(pane, ch) {
    // The configuration (this page's permission, not the live status); an
    // analog input has no camera detection.
    const cfg = await VG.get('/config/cameras');
    const c = cfg[ch - 1] || {};
    if (!c.protocol) { pane.appendChild(h('p.muted', 'No camera on this channel yet: add one under Camera.')); return null; }
    if (c.protocol === 'capture') { pane.appendChild(h('p.muted', 'An analog input has no camera detection.')); return null; }
    const line = h('span.muted');
    const left = h('div.ai-kinds'), right = h('div.ai-draw');
    pane.appendChild(h('div.acts', h('span', 'CAM' + ch + (c.name ? ' ' + c.name : '')), h('button', { type: 'button', on: { click: () => reread() } }, icon('search'), ' Read again'), line));
    pane.appendChild(h('div.ai-det', left, right));
    pane.appendChild(h('p.muted', 'The cameras detect on their own chips; the recorder only sets them and takes their events. Save writes to the camera (after asking) and reads it back.'));
    let cur = null, want = null, read = null, tool = 'motion', sel = -1, img = null, gen = 0, readCh = 0;
    const dirty = () => want && read && JSON.stringify(want) !== JSON.stringify(read);
    async function load(cached) {
      const my = ++gen;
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
      if (!readCh) { VG.toast('Still reading the camera', 'bad'); return; }
      const r = await VG.api('PUT', '/channels/' + readCh + '/detection', { settings: want });
      if (!r.ok) { VG.toast(r.status === 409 && /busy/.test(VG.why(r)) ? 'The camera is busy: try again' : errText(r), 'bad'); line.textContent = ''; return; }
      VG.toast(r.data.verified === false ? 'Written; the camera kept its own: ' + (r.data.mismatch || []).join(', ') : 'Saved', r.data.verified === false ? 'bad' : 'ok');
      load(true);
    }, () => reread()));
    load(true);
    return () => document.removeEventListener('mouseup', up);
  }

  // ---- the searches: what they share ------------------------------------------------------------
  // Camera chips: `all` the cameras offered, `on` those on at first (all).
  function camChips(on, offered) {
    const all = offered || on;
    const set = new Set(on);
    const box = h('span.chpick');
    const api = { el: box, list: () => all.filter((n) => set.has(n)), every: () => all.every((n) => set.has(n)), onchange: null };
    const draw = () => {
      box.textContent = '';
      const every = all.every((n) => set.has(n));
      box.appendChild(h('button' + (every ? '.on' : ''), { type: 'button', on: { click: () => { if (every) set.clear(); else all.forEach((n) => set.add(n)); draw(); } } }, 'All'));
      for (const n of all) box.appendChild(h('button' + (set.has(n) ? '.on' : ''), { type: 'button', on: { click: () => { if (set.has(n)) set.delete(n); else set.add(n); draw(); } } }, String(n)));
      if (api.onchange) api.onchange();
    };
    draw();
    return api;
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

  // An area of camera `ch`'s picture drawn with a drag: a window with its
  // snapshot; resolves [x, y, w, h] (fractions), undefined when cancelled.
  function drawArea(ch, cur, title, hint) {
    return new Promise((done) => {
      const cv = h('canvas.ai-cv', { width: 640, height: 360 });
      const veil = h('div.veil');
      let img = null, box = cur ? cur.slice() : null, from = null;
      const paint = () => {
        const x = cv.getContext('2d'), W = cv.width, H = cv.height;
        x.clearRect(0, 0, W, H);
        if (img) x.drawImage(img, 0, 0, W, H); else { x.fillStyle = '#111'; x.fillRect(0, 0, W, H); }
        if (!box) return;
        x.fillStyle = 'rgba(255, 200, 64, .25)';
        x.strokeStyle = getComputedStyle(document.documentElement).getPropertyValue('--vg-color-accent').trim() || '#fc4';
        x.lineWidth = 2;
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
      const up = () => { if (from && box && (box[2] < 0.02 || box[3] < 0.02)) { box = null; paint(); } from = null; };
      document.addEventListener('mouseup', up);
      const close = (v) => { document.removeEventListener('mouseup', up); veil.remove(); done(v); };
      const ok = h('button.primary', { type: 'button', on: { click: () => { if (!box) { VG.toast('Drag across the picture first', 'bad'); return; } close(box); } } }, 'OK');
      veil.appendChild(h('div.ask.win', h('h3', title || 'The area to search on CAM' + ch), cv, h('p.muted', hint || 'Drag across the picture: only the events whose detections were in the box are listed.'),
        h('div.acts', h('button', { type: 'button', on: { click: () => close(undefined) } }, 'Cancel'), ok)));
      document.body.appendChild(veil);
      paint();
      VG.raw('GET', '/channels/' + ch + '/snapshot.jpg').then(async (q) => {
        if (!q || !q.ok) return;
        const u = URL.createObjectURL(await q.blob());
        img = new Image();
        img.onload = () => { paint(); URL.revokeObjectURL(u); };
        img.src = u;
      });
    });
  }

  async function searchPage(pane) {
    const all = Array.from({ length: nCh() }, (_, i) => i + 1).filter((n) => (((VG.status || {}).channels || [])[n - 1] || {}).running !== false);
    // a Heatmap's hot spot: its camera, period, kinds and area, searched at once
    const pre = VG.aiPreset;
    VG.aiPreset = null;
    if (pre && !all.includes(pre.camera)) all.push(pre.camera);
    all.sort((a, b) => a - b);
    const chips = camChips(pre ? [pre.camera] : all, all);
    // every kind a camera reports (the search's), not only those set here
    const SK = [['motion', 'Motion'], ['human', 'Person'], ['face', 'Face'], ['vehicle', 'Vehicle'], ['line_crossing', 'Line crossed'], ['intrusion', 'Intrusion'],
      ['animal', 'Animal'], ['loitering', 'Loitering'], ['video_loss', 'Video loss'], ['tamper', 'Tamper'], ['alarm_input', 'Alarm input'], ['other', 'Other'], ['plate', 'Plate']];
    const kinds = new Set(pre && pre.types ? pre.types : SK.map((k) => k[0]));
    const kb = h('span.chpick');
    const drawK = () => {
      kb.textContent = '';
      for (const [k, t] of SK) kb.appendChild(h('button' + (kinds.has(k) ? '.on' : ''), { type: 'button', on: { click: () => { if (kinds.has(k)) kinds.delete(k); else kinds.add(k); drawK(); } } }, t));
    };
    drawK();
    // a 7th entry, Chosen days: the period a Heatmap handed over
    const rng = h('select', RANGES.concat(pre && pre.from ? [['preset', 'Chosen days']] : []).map(([v, t]) => h('option', { value: v }, t)));
    rng.value = pre && pre.from ? 'preset' : 'today';
    const span = () => (rng.value === 'preset' ? [pre.from, pre.to] : range(rng.value));
    // the area: one camera's
    let area = pre && pre.area ? pre.area : null;
    const areaBox = h('span.acts');
    const drawArea2 = () => {
      areaBox.textContent = '';
      const one = chips.list().length === 1 ? chips.list()[0] : 0;
      if (area && !one) area = null;
      areaBox.appendChild(h('span.muted', 'Area'));
      areaBox.appendChild(h('button', { type: 'button', disabled: !one, on: { click: async () => { const v = await drawArea(one, area); if (v !== undefined) { area = v; drawArea2(); } } } }, icon('adjust'), ' Draw on the picture'));
      areaBox.appendChild(h('span', area ? 'Area set' : one ? 'Anywhere' : 'Anywhere (one camera to draw)'));
      if (area) areaBox.appendChild(h('button', { type: 'button', on: { click: () => { area = null; drawArea2(); } } }, 'Clear'));
    };
    chips.onchange = drawArea2;
    drawArea2();
    const out = h('div'), sum = h('p.muted');
    let found = [];
    const go = h('button.primary', { type: 'button' }, icon('search'), ' Search');
    const bk = h('button', { type: 'button', disabled: true, on: { click: () => backup(found) } }, icon('download'), ' Back up');
    pane.append(F.kv([['Cameras', chips.el], ['Kinds', kb], ['When', h('span.acts', rng, areaBox)]]), h('div.acts', go, bk, sum), out);
    out.appendChild(h('p.muted', 'Choose cameras, kinds and a time, then Search.'));
    const q3 = (v) => Math.round(v * 1000) / 1000;
    go.onclick = async () => {
      const [from, to] = span(), cams = chips.list();
      out.textContent = '';
      found = [];
      bk.disabled = true;
      if (!kinds.size) { out.appendChild(h('p.st-warn', 'Choose a kind first.')); return; }
      if (!cams.length) { out.appendChild(h('p.st-warn', 'Choose a camera first.')); return; }
      const ar = area && cams.length === 1 ? '&area=' + area.map(q3).join(',') : '';
      for (const c of chips.every() && !ar ? [null] : cams) {
        const r = await VG.api('GET', '/ai/events?from=' + from + '&to=' + to + (c ? '&camera=' + c : '') + (kinds.size < SK.length ? '&type=' + [...kinds].join(',') : '') + ar + '&limit=210');
        if (!r.ok) { out.appendChild(h('p.st-bad', r.status === 503 ? 'The events cannot be read here.' : VG.why(r))); return; }
        found = found.concat(r.data.events || []);
      }
      found.sort((a, b) => b.time - a.time);
      bk.disabled = !found.length;
      sum.textContent = found.length ? found.length + ' event' + (found.length === 1 ? '' : 's') + (ar ? ' in the area' : '') : '';
      if (!found.length) { out.appendChild(h('p.muted', ar ? 'Nothing in that area in that time.' : 'Nothing in that time.')); return; }
      out.appendChild(resultTable(found, [['', thumb], ['Time', (e) => when(e.time)], ['Camera', (e) => 'CAM' + e.camera],
        ['Event', (e) => h('span', h('i.dot', { style: { background: 'var(' + (COLOR[e.type] || '--vg-color-track-motion') + ')' } }), ' ', (EV_WORD[e.type] || e.type) + (e.plate ? ' ' + e.plate : ''),
          e.box_count ? h('span.muted', ' · ' + e.box_count + ' box' + (e.box_count === 1 ? '' : 'es')) : null)],
        ['', rowActs]]));
    };
    if (pre) go.onclick();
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
      return h('img.ai-sum-img', { src: '/api/v1/ai/images/' + encodeURIComponent(t.image) + '/image?kind=target', alt: '', loading: 'lazy' });
    const src = t.image ? '/api/v1/ai/images/' + encodeURIComponent(t.image) + '/image?kind=full' : t.snapshot ? '/api/v1/snapshots/' + encodeURIComponent(t.snapshot) : null;
    if (src && t.box) {
      const c = sumCrop(t.box);
      return h('span.ai-sum-pic', h('img', { src, alt: '', loading: 'lazy',
        style: { width: (TW / c[2]) + 'px', height: (TH / c[3]) + 'px', left: (-c[0] * TW / c[2]) + 'px', top: (-c[1] * TH / c[3]) + 'px' } }));
    }
    if (src) return h('img.ai-sum-img', { src, alt: '', loading: 'lazy' });
    if (t.recorded) return h('img.ai-sum-img', { src: '/api/v1/ai/thumb?camera=' + t.camera + '&time=' + Math.floor(t.picture_time) + (t.box_key ? '&box=' + t.box_key : ''), alt: '', loading: 'lazy' });
    return h('span.ai-sum-pic', h('span.ai-sum-ic', icon(t.type === 'plate' ? 'vehicle' : t.type)));
  }
  async function summaryPage(pane) {
    const cfg = await camList();
    const cams = cfg.map((c, i) => ({ n: i + 1, c })).filter((x) => x.c.protocol && x.c.protocol !== 'capture');
    if (!cams.length) { pane.appendChild(h('p.muted', 'No camera yet: add one under Camera.')); return null; }
    const cam = h('select', cams.map((x) => h('option', { value: String(x.n) }, 'CAM' + x.n + (x.c.name ? ' ' + x.c.name : ''))));
    const day = h('select', [['today', 'Today'], ['yesterday', 'Yesterday'], ['custom', 'Chosen day']].map(([v, t]) => h('option', { value: v }, t)));
    const dPick = h('input', { type: 'date', value: ymd(new Date()) });
    const gap = h('select', [['60', '1 minute'], ['300', '5 minutes'], ['900', '15 minutes'], ['0', 'Every event']].map(([v, t]) => h('option', { value: v }, t)));
    const count = h('span'), pageLbl = h('span'), grid = h('div.ai-sum');
    const prev = h('button', { type: 'button' }, '‹'), next = h('button', { type: 'button' }, '›');
    const pager = h('span.acts', prev, pageLbl, next);
    pane.append(F.kv([['Camera', cam], ['Day', h('span.acts', day, dPick)], ['Repeats within', gap]]),
      h('div.acts', count, h('span.muted', 'A tile plays from a few seconds before it.'), h('span', { style: { flex: '1' } }), pager), grid);
    let page = 0, total = 0, gen = 0;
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
      const my = ++gen;
      const r = await VG.api('GET', '/ai/summary?camera=' + cam.value + '&from=' + sp[0] + '&to=' + sp[1] + '&gap=' + gap.value + '&offset=' + page * SUM_PAGE + '&limit=' + SUM_PAGE);
      if (my !== gen) return;
      grid.textContent = '';
      if (!r.ok) { count.textContent = r.status === 503 ? 'The events cannot be read here.' : VG.why(r); pager.style.display = 'none'; return; }
      total = r.data.total || 0;
      const pages = Math.max(1, Math.ceil(total / SUM_PAGE));
      count.textContent = total + ' seen, from ' + (r.data.events || 0) + ' event' + (r.data.events === 1 ? '' : 's') + (r.data.partial ? ' (the first of a busy day)' : '');
      pager.style.display = pages > 1 ? '' : 'none';
      pageLbl.textContent = (page + 1) + ' / ' + pages;
      if (!total) { grid.appendChild(h('p.muted', 'Nobody and nothing seen that day.')); return; }
      for (const t of r.data.tiles || []) {
        const d = new Date(t.time * 1000), hm = pad(d.getHours()) + ':' + pad(d.getMinutes()) + ':' + pad(d.getSeconds());
        grid.appendChild(h('button.ai-sum-tile', { type: 'button', title: (EV_WORD[t.type] || t.type) + (t.plate ? ' ' + t.plate : '') + ', ' + when(t.time), on: { click: () => play(t.camera, t.time) } },
          sumPic(t), h('span.ai-sum-cap', h('i', { style: { color: 'var(' + (COLOR[t.type] || '--vg-color-track-motion') + ')' } }, icon(t.type === 'plate' ? 'vehicle' : t.type)),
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
    const st = await VG.api('GET', '/ai/recorder');
    const un = (st.ok && st.data.unavailable) || {};
    if (!st.ok || !st.data.face_search) {
      pane.appendChild(h('p', un.face_search || (st.ok && !(st.data.kinds || []).length ? 'This recorder has no neural-network engine' : 'No face embedding model on this recorder')));
      pane.appendChild(h('p.muted', 'Face search finds a person again by their face: where the recorder has a face-recognition model, each face its own ' +
        'detection keeps (Events > Recorder events, Face) is kept with its likeness, and a face picked here lists the faces like it, newest first.'));
      return null;
    }
    const head = h('span'), grid = h('div.ai-sum');
    const back = h('button', { type: 'button' }, '‹ Another face');
    const file = h('input', { type: 'file', accept: 'image/jpeg', style: { display: 'none' } });
    const up = h('button', { type: 'button', on: { click: () => file.click() } }, icon('download'), ' A picture of the face');
    pane.append(h('div.acts', back, head, h('span', { style: { flex: '1' } }), up, file), grid);
    const now = () => Math.floor(Date.now() / 1000);
    const tile = (src, line, fn) => h('button.ai-sum-tile', { type: 'button', on: { click: fn } },
      src ? h('img.ai-sum-img', { src, alt: '', loading: 'lazy' }) : h('span.ai-sum-pic', h('span.ai-sum-ic', icon('face'))), h('span.ai-sum-cap', line));
    const pic = (id) => (id ? '/api/v1/ai/images/' + encodeURIComponent(id) + '/image?kind=target' : null);
    async function pick() {
      back.style.display = 'none';
      grid.textContent = '';
      head.textContent = 'Pick a face (the last 7 days\' faces):';
      const r = await VG.api('GET', '/ai/events?type=face&from=' + (now() - 7 * 86400) + '&to=' + (now() + 1) + '&limit=210');
      const faces = r.ok ? (r.data.events || []).filter((e) => e.image && (e.pictures || []).includes('target')).slice(0, 32) : [];
      if (!faces.length) { grid.appendChild(h('p.muted', 'No face kept in that time.')); return; }
      for (const e of faces) grid.appendChild(tile(pic(e.image), 'CAM' + e.camera + ' ' + when(e.time), () => like({ image: e.image })));
    }
    async function like(body) {
      back.style.display = '';
      grid.textContent = '';
      head.textContent = 'Searching...';
      const q = '/ai/faces/search?from=' + (now() - 30 * 86400) + '&to=' + (now() + 1) + '&limit=32';
      let r;
      if (body instanceof Blob) {
        const x = await VG.raw('POST', q, body, { 'Content-Type': 'image/jpeg' });
        let data = null;
        try { data = x ? await x.json() : null; } catch (e) { /* none */ }
        r = { status: x ? x.status : 0, ok: !!(x && x.ok), data };
      } else r = await VG.api('POST', q, body);
      const d = r.ok ? r.data : null;
      if (!d) { head.textContent = 'Not searched: ' + VG.why(r); return; }
      head.textContent = d.total + ' face' + (d.total === 1 ? '' : 's') + ' like it in the last 30 days, newest first' + (d.total > (d.faces || []).length ? ' (the newest shown)' : '') + ':';
      for (const f of d.faces || []) {
        const t = new Date(f.time_ms);
        grid.appendChild(tile(pic(f.image), Math.round(f.similarity * 100) + ' % CAM' + f.camera + ' ' + pad(t.getDate()) + '.' + pad(t.getMonth() + 1) + ' ' + pad(t.getHours()) + ':' + pad(t.getMinutes()),
          () => play(f.camera, f.time)));
      }
    }
    back.onclick = pick;
    file.onchange = () => { if (file.files[0]) like(file.files[0]); file.value = ''; };
    pick();
    return null;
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
  const HKINDS = [['all', 'All'], ['motion', 'Motion'], ['people', 'People'], ['vehicles', 'Vehicles']];
  const HTYPES = { motion: ['motion'], people: ['human', 'face'], vehicles: ['vehicle', 'plate'], all: null };
  const ymd = (d) => d.getFullYear() + '-' + pad(d.getMonth() + 1) + '-' + pad(d.getDate());
  async function heatPage(pane) {
    const cfg = await camList();
    const cams = cfg.map((c, i) => ({ n: i + 1, c })).filter((x) => x.c.protocol);
    if (!cams.length) { pane.appendChild(h('p.muted', 'No camera yet: add one under Camera.')); return null; }
    const cam = h('select', cams.map((x) => h('option', { value: String(x.n) }, 'CAM' + x.n + (x.c.name ? ' ' + x.c.name : ''))));
    const per = h('select', [['today', 'Today'], ['yesterday', 'Yesterday'], ['week', 'Last 7 days'], ['custom', 'Custom']].map(([v, t]) => h('option', { value: v }, t)));
    const today = new Date();
    const dFrom = h('input', { type: 'date', value: ymd(new Date(today.getTime() - 6 * 86400000)) }), dTo = h('input', { type: 'date', value: ymd(today) });
    const custom = h('span.acts', h('span.muted', 'From'), dFrom, h('span.muted', 'to'), dTo);
    const kind = h('select', HKINDS.map(([v, t]) => h('option', { value: v }, t)));
    const cv = h('canvas.ai-cv.ai-heat', { width: 640, height: 360 });
    const note = h('p.muted'), legend = h('div.ai-legend');
    pane.append(F.kv([['Camera', cam], ['Period', h('span.acts', per, custom)], ['Kind', kind]]), cv, legend, note);
    let d = null, img = null, gen = 0;
    const span = () => {
      const mid = new Date(); mid.setHours(0, 0, 0, 0);
      const m = Math.floor(mid.getTime() / 1000), now = Math.floor(Date.now() / 1000);
      if (per.value === 'today') return [m, now, 'Today'];
      if (per.value === 'yesterday') return [m - 86400, m, 'Yesterday'];
      if (per.value === 'week') return [m - 6 * 86400, now, 'Last 7 days'];
      const a = new Date(dFrom.value + 'T00:00:00'), b = new Date(dTo.value + 'T00:00:00');
      if (isNaN(a) || isNaN(b)) return null;
      const lo = Math.min(a, b) / 1000, hi = Math.max(a, b) / 1000 + 86400;
      return [Math.floor(lo), Math.floor(hi), dFrom.value + ' to ' + dTo.value];
    };
    function paint() { heatRender(cv.getContext('2d', { willReadFrequently: true }), cv.width, cv.height, d, img); }
    async function draw() {
      custom.style.display = per.value === 'custom' ? '' : 'none';
      const sp = span();
      if (!sp) return;
      const my = ++gen, ch = Number(cam.value);
      note.textContent = 'Counting...';
      legend.textContent = '';
      const r = await VG.api('GET', '/ai/heatmap?camera=' + ch + '&from=' + sp[0] + '&to=' + sp[1] + '&kind=' + kind.value);
      if (my !== gen) return;
      if (!r.ok) { note.textContent = VG.why(r); d = null; paint(); return; }
      d = r.data;
      const bar = h('span.ai-ramp', { style: { background: 'linear-gradient(to right, ' + [0, 0.2, 0.4, 0.6, 0.8, 1].map((t) => 'rgb(' + heatPal(t).join(',') + ')').join(', ') + ')' } });
      legend.append(h('span', 'Least'), bar, h('span', d.kept === false ? '' : 'Most: ' + (d.max || 0) + ' s'));
      note.textContent = d.kept === false ? 'The heatmap is kept with the recordings: it needs a recording disk, and there is none now.'
        : 'Seconds something was there in each part of the picture, as a thermal camera shows heat: deep blue none, orange the most. ' +
          (d.max ? 'Click a hot spot to search its events.' : 'Nothing seen in that time.');
      paint();
      const q = await VG.raw('GET', '/channels/' + ch + '/snapshot.jpg');
      if (my !== gen || !q || !q.ok) return;
      const u = URL.createObjectURL(await q.blob());
      const im = new Image();
      im.onload = () => { if (my === gen) { img = im; paint(); } URL.revokeObjectURL(u); };
      im.src = u;
    }
    cv.onclick = (e) => {
      if (!d || !d.max || d.kept === false) return;
      const b = cv.getBoundingClientRect();
      const c = Math.min(d.w - 1, Math.floor((e.clientX - b.left) / b.width * d.w)), r = Math.min(d.h - 1, Math.floor((e.clientY - b.top) / b.height * d.h));
      if (!(d.cells[r * d.w + c] > 0)) return;
      const c0 = Math.max(0, c - 1), c1 = Math.min(d.w - 1, c + 1), r0 = Math.max(0, r - 1), r1 = Math.min(d.h - 1, r + 1);
      const sp = span();
      VG.aiPreset = { camera: Number(cam.value), from: sp[0], to: sp[1], label: sp[2], types: HTYPES[kind.value],
        area: [c0 / d.w, r0 / d.h, (c1 - c0 + 1) / d.w, (r1 - r0 + 1) / d.h] };
      VG.go('#/settings/ai/events');
    };
    cam.onchange = per.onchange = kind.onchange = dFrom.onchange = dTo.onchange = () => { img = null; draw(); };
    draw();
    return null;
  }

  async function activityPage(pane) {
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
      // line crossings by the hour of the day they happened in, over the range
      const hours = (d.hours || []).map((x) => (x || {}).line_crossing || 0), lines = hours.reduce((a, v) => a + v, 0);
      out.appendChild(h('h4', 'Line crossings by hour of the day'));
      if (!lines) out.appendChild(h('p.muted', 'No line crossings in this time.'));
      else {
        const lt = Math.max(1, ...hours), lc = h('div.ai-chart.ai-hours');
        hours.forEach((v, i) => lc.appendChild(h('div.ai-col', { title: pad(i) + ':00 ' + v }, v ? h('i', { style: { height: (v * 100 / lt) + '%', background: 'var(' + COLOR.line_crossing + ')' } }) : null)));
        out.appendChild(lc);
        out.appendChild(h('div.ai-hlab', Array.from({ length: 24 }, (_, i) => h('span', i % 3 ? '' : pad(i)))));
        out.appendChild(h('p.muted', lines + ' line crossing' + (lines === 1 ? '' : 's') + ' in all.'));
      }
      if ((d.cameras || []).length) out.appendChild(h('div.scroll', h('table.t', h('thead', h('tr', h('th', 'Camera'), kinds.map((k) => h('th', EV_WORD[k] || k)))),
        h('tbody', d.cameras.map((c) => h('tr', h('td', 'CAM' + c.camera), kinds.map((k) => h('td', String((c.counts || {})[k] || 0)))))))));
    }
    rng.onchange = draw;
    draw();
  }

  // The camera's own detection is in its camera form (channels.js).
  VG.aiDetPage = detPage;
  VG.aiDrawArea = drawArea;     // Recorder events' Loitering (alarm.js)
  VG.subpage({ group: 'ai', id: 'events', title: 'Event search', perm: 'playback', render: searchPage, order: 20, icon: 'search' });
  VG.subpage({ group: 'ai', id: 'summary', title: 'Day summary', perm: 'playback', render: summaryPage, order: 25, icon: 'grid' });
  VG.subpage({ group: 'ai', id: 'plates', title: 'Licence plates', perm: 'playback', render: platesPage, order: 30, icon: 'vehicle' });
  VG.subpage({ group: 'ai', id: 'heatmap', title: 'Heatmap', perm: 'playback', render: heatPage, order: 40, icon: 'adjust' });
  VG.subpage({ group: 'ai', id: 'faces', title: 'Face search', perm: 'playback', render: facesPage, order: 60, icon: 'face' });
  VG.subpage({ group: 'ai', id: 'activity', title: 'Activity', perm: 'playback', render: activityPage, order: 50, icon: 'pie' });
}());
