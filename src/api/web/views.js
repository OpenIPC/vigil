// SPDX-License-Identifier: GPL-3.0-or-later
// views.js: the user's own split views (views[], docs/ui.md "Views"): their
// windows and which cameras are in them, for the live view (live.js), and
// Display > Views where they are put together, as the screen's
// (ui_set_views.c): shapes dragged onto a small screen, moved and sized
// there on a grid of 24 x 24.
'use strict';
(function () {
  const { h, icon } = VG;
  const GRID = 24, MIN = 3, MAX = 36, VIEWS_MAX = 12, REACH = 3;

  // {name, tiles: 'x,y,w,h[,cam] ...'} as {name, t: [[x, y, w, h, cam]]}
  const read = (v) => ({ name: v.name, t: v.tiles.trim().split(/ +/).map((s) => { const n = s.split(',').map(Number); return [n[0], n[1], n[2], n[3], n[4] || 0]; }) });
  const write = (v) => ({ name: v.name, tiles: v.t.map((t) => t.slice(0, t[4] ? 5 : 4).join(',')).join(' ') });
  const slots = (v) => v.t.filter((t) => !t[4]).length;

  const V = VG.views = {
    GRID, list: [], ready: false,
    async load() {
      const r = await VG.api('GET', '/config/views');
      if (r.ok) V.list = r.data.map(read);
      V.ready = true;
      return V.list;
    },
    find: (name) => V.list.find((v) => v.name === name),
    // as the screen's ui_layout.c: a window's own camera on every page, the
    // others' the remaining ones in order; 0: none
    pages(v, count) {
      const own = v.t.filter((t) => t[4] && t[4] <= count).length, n = slots(v);
      return n ? Math.max(1, Math.ceil((count - own) / n)) : 1;
    },
    cameras(v, page, count) {
      const own = new Set(v.t.map((t) => t[4])), rest = [];
      for (let c = 1; c <= count; ++c) if (!own.has(c)) rest.push(c);
      let k = page * slots(v);
      return v.t.map((t) => (t[4] ? (t[4] <= count ? t[4] : 0) : rest[k++] || 0));
    },
    icon(v) {
      const NS = 'http://www.w3.org/2000/svg', s = document.createElementNS(NS, 'svg');
      s.setAttribute('viewBox', '0 0 24 24');
      s.setAttribute('class', 'icon');
      for (const [x, y, w, hh] of v.t) {
        const r = document.createElementNS(NS, 'rect');
        const a = { x: 2 + x * 20 / GRID + 0.5, y: 2 + y * 20 / GRID + 0.5, width: w * 20 / GRID - 1, height: hh * 20 / GRID - 1, rx: 0.5, fill: 'currentColor', stroke: 'none' };
        for (const k in a) r.setAttribute(k, a[k]);
        s.appendChild(r);
      }
      return s;
    },
  };

  // ---- putting one together (ui_layout.c's ui_view_*) ------------------------------------------
  const free = (v, skip, x, y, w, hh) => x >= 0 && y >= 0 && w >= MIN && hh >= MIN && x + w <= GRID && y + hh <= GRID &&
    !v.t.some((t, i) => i !== skip && x < t[0] + t[2] && t[0] < x + w && y < t[1] + t[3] && t[1] < y + hh);
  function fit(v, skip, x, y, w, hh, reach) {
    let best = null, far = Infinity;
    for (let ny = Math.max(0, y - reach); ny <= Math.min(GRID - hh, y + reach); ++ny)
      for (let nx = Math.max(0, x - reach); nx <= Math.min(GRID - w, x + reach); ++nx) {
        const d = (nx - x) ** 2 + (ny - y) ** 2;
        if (d < far && free(v, skip, nx, ny, w, hh)) { far = d; best = [nx, ny]; }
      }
    return best;
  }
  // to the edges less than the smallest window away: no gap nothing fits in
  function snap(v, skip, x, y, w, hh) {
    const to = (p, len, at, size) => {
      let best = p, far = MIN;
      const e = [0, GRID];
      v.t.forEach((t, i) => { if (i !== skip) e.push(t[at], t[at] + t[size]); });
      for (const q of e.concat(e.map((k) => k - len))) if (q >= 0 && q + len <= GRID && Math.abs(q - p) < far) { far = Math.abs(q - p); best = q; }
      return best;
    };
    return [to(x, w, 0, 2), to(y, hh, 1, 3)];
  }
  const shapeText = (w, hh) => (w === hh ? '16:9' : w === 2 * hh ? '32:9' : hh === 3 * w ? '9:16' : '');
  const SHAPES = [[T('Normal 16:9'), [[6, 6], [8, 8], [12, 12], [18, 18]]], [T('Panoramic 32:9'), [[12, 6], [16, 8], [24, 12]]],
    [T('Corridor 9:16'), [[4, 12], [6, 18], [8, 24]]]];
  const grid = (n) => Array.from({ length: n * n }, (x, i) => [i % n * GRID / n, Math.floor(i / n) * GRID / n, GRID / n, GRID / n, 0]);
  const FROM = [['1x1', () => grid(1)], ['2x2', () => grid(2)],
    ['1+7', () => [[0, 0, 18, 18, 0]].concat(grid(4).filter((t) => t[0] === 18 || t[1] === 18))], ['3x3', () => grid(3)],
    ['2+8', () => [[0, 0, 12, 12, 0], [12, 0, 12, 12, 0]].concat(grid(4).filter((t) => t[1] >= 12))], ['4x4', () => grid(4)], ['36', () => grid(6)]];

  VG.set.S('display', 'views', T('Views'), 'system', async function (pane, args) {
    const get = async () => (await VG.get('/config/views')).map(read);
    let was = await get(), list = was.map((v, i) => Object.assign(read(write(v)), { from: i })), cur = 0, sel = 0;
    const st = VG.status || {};
    const count = Math.max((st.channels || []).length, (st.platform || {}).max_channels || 0, 1);
    const body = h('div.views-ed');
    pane.appendChild(body);
    let canvas = null, camSel = null, delWin = null;
    const v = () => list[cur];

    function add() {
      if (list.length >= VIEWS_MAX) { VG.toast(T('{0} views at most', VIEWS_MAX), 'warn'); return; }
      let k = 1;
      while (list.some((x) => x.name === T('View {0}', k))) ++k;
      list.push({ name: T('View {0}', k), t: [], from: -1 });
      cur = list.length - 1;
      sel = -1;
      build();
    }
    // the windows top to bottom, left to right: the order cameras take them
    function sort() {
      const s = v().t[sel];
      v().t.sort((a, b) => a[1] - b[1] || a[0] - b[0]);
      sel = v().t.indexOf(s);
    }
    function put(x, y, w, hh, reach) {
      if (v().t.length >= MAX) { VG.toast(T('{0} windows at most', MAX), 'warn'); return; }
      const p = fit(v(), -1, x, y, w, hh, reach);
      if (!p) { VG.toast(T('No room for this window'), 'warn'); return; }
      sel = v().t.push([p[0], p[1], w, hh, 0]) - 1;
      sort();
      draw();
    }
    function removeWin() {
      if (sel < 0) return;
      v().t.splice(sel, 1);
      sel = Math.min(sel, v().t.length - 1);
      draw();
    }
    const place = (el, x, y, w, hh) => Object.assign(el.style, { left: x * 100 / GRID + '%', top: y * 100 / GRID + '%', width: w * 100 / GRID + '%', height: hh * 100 / GRID + '%' });

    // The small screen, its windows; `ghost`: where the one dragged would go.
    let ghost = null;
    function draw() {
      const focus = canvas.contains(document.activeElement);
      canvas.textContent = '';
      ghost = null;
      const cams = V.cameras(v(), 0, count);
      v().t.forEach((t, i) => {
        const el = h('div.win' + (i === sel ? '.on' : '') + (t[4] ? '.own' : ''), { tabindex: '0', dataset: { win: String(i) } },
          h('b', t[4] || cams[i] ? 'CAM' + (t[4] || cams[i]) : '-'), h('span', shapeText(t[2], t[3])), h('i.corner'));
        place(el, t[0], t[1], t[2], t[3]);
        el.addEventListener('pointerdown', (e) => grab(e, i, el, e.target.classList.contains('corner')));
        el.addEventListener('keydown', (e) => key(e, i));
        el.addEventListener('focus', () => { if (sel !== i) { sel = i; marks(); } });
        canvas.appendChild(el);
      });
      marks();
      if (focus && sel >= 0) canvas.children[sel].focus();
    }
    function marks() {
      for (const el of canvas.querySelectorAll('.win')) el.classList.toggle('on', Number(el.dataset.win) === sel);
      camSel.disabled = delWin.disabled = sel < 0;
      camSel.value = sel >= 0 ? v().t[sel][4] : 0;
    }
    function aim(x, y, w, hh, ok) {
      if (!ghost) { ghost = h('div.ghost', h('span')); canvas.appendChild(ghost); }
      canvas.classList.add('busy');
      place(ghost, x, y, w, hh);
      ghost.classList.toggle('bad', !ok);
      ghost.firstChild.textContent = shapeText(w, hh);
    }
    function aimEnd() { canvas.classList.remove('busy'); if (ghost) ghost.remove(); ghost = null; }
    const clamp = (x, a, b) => Math.max(a, Math.min(b, x));
    // Where a w x h window whose corner is at px, py (units) goes: [x, y,
    // fits, the window it changes places with]
    function target(px, py, w, hh, skip, at) {
      const s = snap(v(), skip, clamp(Math.round(px), 0, GRID - w), clamp(Math.round(py), 0, GRID - hh), w, hh);
      const p = fit(v(), skip, s[0], s[1], w, hh, REACH);
      if (p) return [p[0], p[1], true, -1];
      const o = skip < 0 ? -1 : v().t.findIndex((t, i) => i !== skip && t[2] === w && t[3] === hh && at[0] >= t[0] && at[1] >= t[1] && at[0] < t[0] + w && at[1] < t[1] + hh);
      return o >= 0 ? [v().t[o][0], v().t[o][1], true, o] : [s[0], s[1], false, -1];
    }
    const units = (e) => { const r = canvas.getBoundingClientRect(); return [(e.clientX - r.left) * GRID / r.width, (e.clientY - r.top) * GRID / r.height]; };
    // follow the pointer from `e` on `el` until it is let go
    function follow(e, el, move, end) {
      const x0 = e.clientX, y0 = e.clientY;
      let moved = false;
      try { el.setPointerCapture(e.pointerId); } catch (x) { /* not a live pointer */ }
      const mv = (q) => { if (!moved && Math.abs(q.clientX - x0) < 5 && Math.abs(q.clientY - y0) < 5) return; moved = true; move(q); };
      const up = (q) => {
        for (const [n, f] of [['pointermove', mv], ['pointerup', up], ['pointercancel', up]]) el.removeEventListener(n, f);
        end(moved && q.type === 'pointerup');
      };
      for (const [n, f] of [['pointermove', mv], ['pointerup', up], ['pointercancel', up]]) el.addEventListener(n, f);
    }
    function grab(e, i, el, corner) {
      if (e.button) return;
      e.preventDefault();
      el.focus({ preventScroll: true });
      sel = i;
      marks();
      const t = v().t[i], p = units(e), dx = p[0] - t[0], dy = p[1] - t[1];
      let to = null;
      follow(e, el, (q) => {
        const c = units(q);
        if (corner) {                         // up to its neighbours, never over them
          const w = clamp(Math.round(c[0]) - t[0], MIN, GRID - t[0]), hh = clamp(Math.round(c[1]) - t[1], MIN, GRID - t[1]);
          if (free(v(), i, t[0], t[1], w, hh)) to = [t[0], t[1], true, -1, w, hh];
          if (to) aim(t[0], t[1], to[4], to[5], true);
          return;
        }
        to = target(c[0] - dx, c[1] - dy, t[2], t[3], i, c);
        aim(to[0], to[1], t[2], t[3], to[2]);
      }, (done) => {
        aimEnd();
        if (!done || !to || !to[2]) return;
        if (to[3] >= 0) { v().t[to[3]][0] = t[0]; v().t[to[3]][1] = t[1]; }
        t[0] = to[0]; t[1] = to[1];
        if (corner) { t[2] = to[4]; t[3] = to[5]; }
        sort();
        draw();
      });
    }
    function key(e, i) {
      const t = v().t[i], d = { ArrowLeft: [-1, 0], ArrowRight: [1, 0], ArrowUp: [0, -1], ArrowDown: [0, 1] }[e.key];
      const g = e.key === '+' || e.key === '=' ? 1 : e.key === '-' ? -1 : 0;
      if (e.ctrlKey || e.metaKey || e.altKey || canvas.classList.contains('busy')) return;
      if (e.key === 'Delete') { e.preventDefault(); removeWin(); return; }
      if (!d && !g) return;
      e.preventDefault();
      const n = d ? [t[0] + d[0], t[1] + d[1], t[2], t[3]]
        : [t[0], t[1], t[2] + (t[2] === 2 * t[3] ? 2 * g : g), t[3] + (t[3] === 3 * t[2] ? 3 * g : g)];
      if (!free(v(), i, n[0], n[1], n[2], n[3])) return;
      n.forEach((x, k) => { t[k] = x; });
      sort();
      draw();
    }
    // a shape dragged onto the screen, a frame of its size under the pointer
    // until it is over it; or clicked
    function shapeGrab(e, w, hh, el) {
      if (e.button) return;
      e.preventDefault();
      const r = canvas.getBoundingClientRect(), ux = r.width / GRID, uy = r.height / GRID;
      const fly = h('div.view-fly');
      Object.assign(fly.style, { width: w * ux + 'px', height: hh * uy + 'px' });
      let to = null;
      follow(e, el, (q) => {
        const c = units(q), inside = c[0] >= 0 && c[1] >= 0 && c[0] <= GRID && c[1] <= GRID;
        if (!fly.parentNode) document.body.appendChild(fly);
        Object.assign(fly.style, { left: q.clientX - w * ux / 2 + 'px', top: q.clientY - hh * uy / 2 + 'px', display: inside ? 'none' : '' });
        to = inside ? target(c[0] - w / 2, c[1] - hh / 2, w, hh, -1, c) : null;
        if (to) aim(to[0], to[1], w, hh, to[2]); else aimEnd();
        el.dataset.moved = '1';
      }, (done) => {
        fly.remove();
        aimEnd();
        if (done && to) put(to[0], to[1], w, hh, 0);
        setTimeout(() => { delete el.dataset.moved; }, 0);         // after the click it ends with
      });
    }

    function build() {
      body.textContent = '';
      const pick = h('select.pick', list.map((x, i) => h('option', { value: String(i) }, x.name)));
      pick.value = String(cur);
      pick.onchange = () => { cur = Number(pick.value); sel = 0; build(); };
      const addBtn = h('button', { type: 'button', on: { click: add } }, icon('plus'), T('Add'));
      if (!v()) {
        body.append(h('div.acts', addBtn), h('p.muted', T('No views yet. A view is a split of your own: windows of any size, a wide one for a panoramic camera, an upright one for a corridor camera. It appears in the Split menu.')));
        return;
      }
      const name = h('input.name', { type: 'text', maxlength: '23', spellcheck: 'false' });
      name.value = v().name;
      name.oninput = () => { v().name = name.value; pick.options[cur].textContent = name.value; };
      const from = h('select.from', h('option', { value: '-1' }, T('Empty')), FROM.map((x, i) => h('option', { value: String(i) }, x[0])));
      from.onchange = () => { v().t = from.value === '-1' ? [] : FROM[from.value][1](); sel = v().t.length ? 0 : -1; sort(); draw(); };
      canvas = h('div.screen');
      canvas.addEventListener('pointerdown', (e) => { if (e.target === canvas) { sel = -1; marks(); } });
      camSel = h('select', h('option', { value: '0' }, T('In order')), Array.from({ length: count }, (x, i) => h('option', { value: String(i + 1) }, 'CAM' + (i + 1))));
      camSel.onchange = () => {
        const c = Number(camSel.value);
        for (const t of v().t) if (c && t[4] === c) t[4] = 0;       // a camera has one window
        v().t[sel][4] = c;
        draw();
      };
      delWin = h('button', { type: 'button', on: { click: removeWin } }, icon('trash'), T('Remove window'));
      const pal = h('div.pal', SHAPES.map(([label, sizes]) => [h('div.muted', label), h('div.shapes', sizes.map(([w, hh]) => {
        const b = h('button.shape', { type: 'button', title: label, dataset: { shape: w + 'x' + hh } });
        Object.assign(b.style, { width: w * 5 + 'px', height: hh * 5 * 9 / 16 + 'px' });
        b.addEventListener('pointerdown', (e) => shapeGrab(e, w, hh, b));
        b.onclick = () => { if (!b.dataset.moved) put(0, 0, w, hh, GRID); };
        return b;
      }))]), h('div.muted', T('Window\'s camera')), camSel, delWin);
      body.append(
        h('div.acts', pick, addBtn, h('button', { type: 'button', on: { click: () => { list.splice(cur, 1); cur = Math.max(0, Math.min(cur, list.length - 1)); sel = 0; build(); } } }, icon('trash'), T('Remove'))),
        h('div.acts', h('label', T('Name') + ' ', name), h('label', T('Start from') + ' ', from)),
        h('div.ed', canvas, pal),
        h('p.muted', T('Drag a shape onto the screen, or click it. Drag a window to move it, its corner to size it.')));
      draw();
    }
    const text = (l) => JSON.stringify(l.map(write));
    pane.vgDirty = () => text(list) !== text(was);
    pane.appendChild(VG.saveBar(async () => {
      const bad = list.find((x) => !x.t.length);
      if (bad) { VG.toast(T('{0} has no windows yet', bad.name), 'warn'); return; }
      const r = await VG.api('PUT', '/config/views', list.map(write));
      if (!r.ok) { VG.set.showErrors(pane, r); return; }
      // renamed: the screen's live view, and this browser's, stay on it
      const to = {};
      for (const x of list) if (x.from >= 0 && was[x.from].name !== x.name) to[was[x.from].name] = x.name;
      const live = await VG.api('GET', '/config/live');
      if (live.ok && to[live.data.view]) await VG.api('PUT', '/config/live', Object.assign({}, live.data, { view: to[live.data.view] }));
      const mine = VG.load('layout', 4);
      if (typeof mine === 'string' && to[mine.slice(5)]) VG.store('layout', 'view:' + to[mine.slice(5)]);
      list.forEach((x, i) => { x.from = i; });
      was = list.map((x) => read(write(x)));
      V.list = was;
      VG.toast(T('Saved'), 'ok');
    }, () => VG.route()));
    if (args && args[0] === 'new') add(); else build();
  }, 30, 'grid');
})();
