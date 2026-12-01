// SPDX-License-Identifier: GPL-3.0-or-later
// app.js: the web interface's frame (docs/web.md): the bar, the pages and
// their routes (#/<page>/<args>), the API behind them (/api/v1 on this
// port, as the logged-in user), the status and events pushed over
// /api/v1/ws. Other files register pages with VG.page (live.js,
// settings.js, kvm.js; a feature branch adds one more file).
'use strict';
(function () {
  // Tabler Icons (MIT, src/ui/icons/): each a list of path data; "F": filled.
  const ICONS = {
    motion: 'M3 12h4l3 8l4 -16l3 8h4',
    human: 'M12 4a1 1 0 1 0 2 0a1 1 0 1 0 -2 0|M7 21l3 -4|M16 21l-2 -4l-3 -3l1 -6|M6 12l2 -3l4 -1l3 3l3 1',
    face: 'M4 8v-2a2 2 0 0 1 2 -2h2|M4 16v2a2 2 0 0 0 2 2h2|M16 4h2a2 2 0 0 1 2 2v2|M16 20h2a2 2 0 0 0 2 -2v-2|M9 10l.01 0|M15 10l.01 0|M9.5 15a3.5 3.5 0 0 0 5 0',
    vehicle: 'M5 17a2 2 0 1 0 4 0a2 2 0 1 0 -4 0|M15 17a2 2 0 1 0 4 0a2 2 0 1 0 -4 0|M5 17h-2v-6l2 -5h9l4 5h1a2 2 0 0 1 2 2v4h-2m-4 0h-6m-6 -6h15m-6 0v-5',
    line_crossing: 'M8 12h-6|M5 15l-3 -3l3 -3|M22 12h-6|M19 15l3 -3l-3 -3|M12 4v16',
    intrusion: 'M4 12v4h16v-4z|M6 16v4h4v-4m0 -4v-6l-2 -2l-2 2v6|M14 16v4h4v-4m0 -4v-6l-2 -2l-2 2v6',
    video_loss: 'M3 3l18 18|M15 11v-1l4.553 -2.276a1 1 0 0 1 1.447 .894v6.764a1 1 0 0 1 -.675 .946|M10 6h3a2 2 0 0 1 2 2v3m0 4v1a2 2 0 0 1 -2 2h-8a2 2 0 0 1 -2 -2v-8a2 2 0 0 1 2 -2h1',
    tamper: 'M10.585 10.587a2 2 0 0 0 2.829 2.828|M16.681 16.673a8.717 8.717 0 0 1 -4.681 1.327c-3.6 0 -6.6 -2 -9 -6c1.272 -2.12 2.712 -3.678 4.32 -4.674m2.86 -1.146a9.055 9.055 0 0 1 1.82 -.18c3.6 0 6.6 2 9 6c-.666 1.11 -1.379 2.067 -2.138 2.87|M3 3l18 18',
    alarm_input: 'M13.5 17h-9.5a4 4 0 0 0 2 -3v-3a7 7 0 0 1 4 -6a2 2 0 1 1 4 0a7 7 0 0 1 4 6v1|M9 17v1a3 3 0 0 0 4.368 2.67|M19 16l-2 3h4l-2 3',
    other: 'M12 9v4|M10.363 3.591l-8.106 13.534a1.914 1.914 0 0 0 1.636 2.871h16.214a1.914 1.914 0 0 0 1.636 -2.87l-8.106 -13.536a1.914 1.914 0 0 0 -3.274 0z|M12 16h.01',
    animal: 'M14.7 13.5c-1.1 -2 -1.441 -2.5 -2.7 -2.5c-1.259 0 -1.736 .755 -2.836 2.747c-.942 1.703 -2.846 1.845 -3.321 3.291c-.097 .265 -.145 .677 -.143 .962c0 1.176 .787 2 1.8 2c1.259 0 3 -1 4.5 -1s3.241 1 4.5 1c1.013 0 1.8 -.823 1.8 -2c0 -.285 -.049 -.697 -.146 -.962c-.475 -1.451 -2.512 -1.835 -3.454 -3.538z|M20.188 8.082a1.039 1.039 0 0 0 -.406 -.082h-.015c-.735 .012 -1.56 .75 -1.993 1.866c-.519 1.335 -.28 2.7 .538 3.052c.129 .055 .267 .082 .406 .082c.739 0 1.575 -.742 2.011 -1.866c.516 -1.335 .273 -2.7 -.54 -3.052z|M9.474 9c.055 0 .109 0 .163 -.011c.944 -.128 1.533 -1.346 1.32 -2.722c-.203 -1.297 -1.047 -2.267 -1.932 -2.267c-.055 0 -.109 0 -.163 .011c-.944 .128 -1.533 1.346 -1.32 2.722c.204 1.293 1.048 2.267 1.933 2.267z|M16.456 6.733c.214 -1.376 -.375 -2.594 -1.32 -2.722a1.164 1.164 0 0 0 -.162 -.011c-.885 0 -1.728 .97 -1.93 2.267c-.214 1.376 .375 2.594 1.32 2.722c.054 .007 .108 .011 .162 .011c.885 0 1.73 -.974 1.93 -2.267z|M5.69 12.918c.816 -.352 1.054 -1.719 .536 -3.052c-.436 -1.124 -1.271 -1.866 -2.009 -1.866c-.14 0 -.277 .027 -.407 .082c-.816 .352 -1.054 1.719 -.536 3.052c.436 1.124 1.271 1.866 2.009 1.866c.14 0 .277 -.027 .407 -.082z',
    rec: 'FM8 5.072a8 8 0 1 1 -3.995 7.213l-.005 -.285l.005 -.285a8 8 0 0 1 3.995 -6.643z',
    cctv: 'M3 4a1 1 0 0 1 1 -1h16a1 1 0 0 1 1 1v2a1 1 0 0 1 -1 1h-16a1 1 0 0 1 -1 -1l0 -2|M8 14a4 4 0 1 0 8 0a4 4 0 1 0 -8 0|M19 7v7a7 7 0 0 1 -14 0v-7|M12 14l.01 0',
    settings: 'M10.325 4.317c.426 -1.756 2.924 -1.756 3.35 0a1.724 1.724 0 0 0 2.573 1.066c1.543 -.94 3.31 .826 2.37 2.37a1.724 1.724 0 0 0 1.065 2.572c1.756 .426 1.756 2.924 0 3.35a1.724 1.724 0 0 0 -1.066 2.573c.94 1.543 -.826 3.31 -2.37 2.37a1.724 1.724 0 0 0 -2.572 1.065c-.426 1.756 -2.924 1.756 -3.35 0a1.724 1.724 0 0 0 -2.573 -1.066c-1.543 .94 -3.31 -.826 -2.37 -2.37a1.724 1.724 0 0 0 -1.065 -2.572c-1.756 -.426 -1.756 -2.924 0 -3.35a1.724 1.724 0 0 0 1.066 -2.573c-.94 -1.543 .826 -3.31 2.37 -2.37c1 .608 2.296 .07 2.572 -1.065|M9 12a3 3 0 1 0 6 0a3 3 0 0 0 -6 0',
    storage: 'M4 6a8 3 0 1 0 16 0a8 3 0 1 0 -16 0|M4 6v6a8 3 0 0 0 16 0v-6|M4 12v6a8 3 0 0 0 16 0v-6',
    network: 'M6 9a6 6 0 1 0 12 0a6 6 0 0 0 -12 0|M12 3c1.333 .333 2 2.333 2 6s-.667 5.667 -2 6|M12 3c-1.333 .333 -2 2.333 -2 6s.667 5.667 2 6|M6 9h12|M3 20h7|M14 20h7|M10 20a2 2 0 1 0 4 0a2 2 0 0 0 -4 0|M12 15v3',
    user: 'M3 12a9 9 0 1 0 18 0a9 9 0 1 0 -18 0|M9 10a3 3 0 1 0 6 0a3 3 0 1 0 -6 0|M6.168 18.849a4 4 0 0 1 3.832 -2.849h4a4 4 0 0 1 3.834 2.855',
    desktop: 'M3 5a1 1 0 0 1 1 -1h16a1 1 0 0 1 1 1v10a1 1 0 0 1 -1 1h-16a1 1 0 0 1 -1 -1v-10|M7 20h10|M9 16v4|M15 16v4',
    display: 'M3 5a1 1 0 0 1 1 -1h16a1 1 0 0 1 1 1v10a1 1 0 0 1 -1 1h-16a1 1 0 0 1 -1 -1v-10|M7 20h10|M9 16v4|M15 16v4',
    play: 'M7 4v16l13 -8l-13 -8',
    pause: 'M6 5h4v14h-4z|M14 5h4v14h-4z',
    camera: 'M5 7h1a2 2 0 0 0 2 -2a1 1 0 0 1 1 -1h6a1 1 0 0 1 1 1a2 2 0 0 0 2 2h1a2 2 0 0 1 2 2v9a2 2 0 0 1 -2 2h-14a2 2 0 0 1 -2 -2v-9a2 2 0 0 1 2 -2|M9 13a3 3 0 1 0 6 0a3 3 0 0 0 -6 0',
    download: 'M4 17v2a2 2 0 0 0 2 2h12a2 2 0 0 0 2 -2v-2|M7 11l5 5l5 -5|M12 4l0 12',
    backup: 'M4 6c0 1.657 3.582 3 8 3s8 -1.343 8 -3s-3.582 -3 -8 -3s-8 1.343 -8 3|M4 6v6c0 1.657 3.582 3 8 3c1.118 0 2.183 -.086 3.15 -.241|M20 12v-6|M4 12v6c0 1.657 3.582 3 8 3c.157 0 .312 -.002 .466 -.005|M16 19h6|M19 16l3 3l-3 3',
    search: 'M3 10a7 7 0 1 0 14 0a7 7 0 1 0 -14 0|M21 21l-6 -6',
    plus: 'M12 5l0 14|M5 12l14 0',
    users: 'M5 7a4 4 0 1 0 8 0a4 4 0 1 0 -8 0|M3 21v-2a4 4 0 0 1 4 -4h4a4 4 0 0 1 4 4v2|M16 3.13a4 4 0 0 1 0 7.75|M21 21v-2a4 4 0 0 0 -3 -3.85',
    clock: 'M3 12a9 9 0 1 0 18 0a9 9 0 0 0 -18 0|M12 7v5l3 3',
    // drawn here
    expand: 'M4 8v-4h4|M20 8v-4h-4|M4 16v4h4|M20 16v4h-4',
    full: 'M4 4l6 6|M20 4l-6 6|M4 20l6 -6|M20 20l-6 -6|M4 9v-5h5|M15 4h5v5|M4 15v5h5|M20 15v5h-5',
    back: 'M15 6l-6 6l6 6',
    next: 'M9 6l6 6l-6 6',
    keyboard: 'M2 8a2 2 0 0 1 2 -2h16a2 2 0 0 1 2 2v8a2 2 0 0 1 -2 2h-16a2 2 0 0 1 -2 -2z|M6 10h.01|M10 10h.01|M14 10h.01|M18 10h.01|M7 14h10',
    ptz: 'M12 3l3 3h-6z|M12 21l3 -3h-6z|M3 12l3 -3v6z|M21 12l-3 -3v6z|M10 12a2 2 0 1 0 4 0a2 2 0 1 0 -4 0',
    logs: 'M9 5h-2a2 2 0 0 0 -2 2v12a2 2 0 0 0 2 2h10a2 2 0 0 0 2 -2v-12a2 2 0 0 0 -2 -2h-2|M9 3h6v4h-6z|M9 12h6|M9 16h6',
    mic: 'M9 5a3 3 0 0 1 3 -3a3 3 0 0 1 3 3v5a3 3 0 0 1 -3 3a3 3 0 0 1 -3 -3z|M5 10a7 7 0 0 0 14 0|M8 21l8 0|M12 17l0 4',
  };
  const SVGNS = 'http://www.w3.org/2000/svg';
  function icon(name, title) {
    let d = ICONS[name] || ICONS.other;
    const s = document.createElementNS(SVGNS, 'svg');
    s.setAttribute('viewBox', '0 0 24 24');
    s.setAttribute('class', 'icon' + (d[0] === 'F' ? ' f' : ''));
    if (d[0] === 'F') d = d.slice(1);
    if (title) { const t = document.createElementNS(SVGNS, 'title'); t.textContent = title; s.appendChild(t); }
    for (const p of d.split('|')) {
      const e = document.createElementNS(SVGNS, 'path');
      e.setAttribute('d', p);
      s.appendChild(e);
    }
    return s;
  }

  // h('div.cls#id', {props, on: {click}}, children...): elements without
  // innerHTML, so nothing from the recorder is ever parsed as markup.
  function h(sel, props, ...kids) {
    const m = /^([a-z0-9]+)?((?:[.#][\w-]+)*)$/i.exec(sel) || [];
    const e = document.createElement(m[1] || 'div');
    for (const part of (m[2] || '').match(/[.#][\w-]+/g) || []) {
      if (part[0] === '.') e.classList.add(part.slice(1)); else e.id = part.slice(1);
    }
    if (props && (typeof props !== 'object' || props instanceof Node || Array.isArray(props))) { kids.unshift(props); props = null; }
    for (const [k, v] of Object.entries(props || {})) {
      if (k === 'on') for (const [ev, fn] of Object.entries(v)) e.addEventListener(ev, fn);
      else if (k === 'class') e.className = v;
      else if (k === 'style') Object.assign(e.style, v);
      else if (k === 'dataset') Object.assign(e.dataset, v);
      else if (k in e && typeof v !== 'string') e[k] = v;
      else if (v !== false && v != null) e.setAttribute(k, v === true ? '' : v);
    }
    const add = (c) => {
      if (c == null || c === false) return;
      if (Array.isArray(c)) c.forEach(add);
      else e.appendChild(c instanceof Node ? c : document.createTextNode(String(c)));
    };
    kids.forEach(add);
    return e;
  }

  const listeners = {};
  let cur = null, cleanup = null, started = false;
  const VG = window.VG = {
    h, icon,
    me: null,               // {user, permissions: [...], console}
    status: null,           // the last GET /api/v1/status, as the WebSocket pushes it
    pages: {},              // id -> page (VG.page)
    store(k, v) { try { localStorage.setItem('vigil-web-' + k, JSON.stringify(v)); } catch (e) { /* none */ } },
    load(k, def) { try { const v = localStorage.getItem('vigil-web-' + k); return v == null ? def : JSON.parse(v); } catch (e) { return def; } },
    can(p) { return !!VG.me && VG.me.permissions.indexOf(p) >= 0; },
    on(type, fn) { (listeners[type] = listeners[type] || []).push(fn); return () => VG.off(type, fn); },
    off(type, fn) { listeners[type] = (listeners[type] || []).filter((f) => f !== fn); },
    emit(type, data) { for (const f of (listeners[type] || []).slice()) { try { f(data); } catch (e) { console.error(e); } } },
  };

  // ---- what a channel can do ----------------------------------------------------
  // /api/v1/status's channels[].caps (Operation > Mode): an IP camera has
  // them all, an analog input none yet. VG.lacks(cam, cap): '' when it has
  // `cap`, else why not, as the recorder's screen says it ("CAM2: analog
  // input, no camera analytics"). VG.chanOptions(n, cap, sel): <option>s
  // CAM1..CAMn for a <select>, those lacking `cap` disabled with the reason.
  const LACK = { analytics: 'no camera analytics', camset: 'no camera settings', ptz: 'no PTZ', talk: 'no talk',
    camera_events: 'no camera events' };
  VG.lacks = function (cam, cap) {
    const c = ((VG.status && VG.status.channels) || [])[cam - 1];
    if (!c || !Array.isArray(c.caps) || c.caps.indexOf(cap) >= 0) return '';
    return 'CAM' + cam + ': ' + (c.kind === 'analog' ? 'analog input' : 'this channel') + ', ' + (LACK[cap] || 'not here');
  };
  VG.chanOptions = function (n, cap, sel) {
    return Array.from({ length: n }, (_, i) => {
      const why = cap ? VG.lacks(i + 1, cap) : '';
      const o = h('option', { value: String(i + 1), title: why }, 'CAM' + (i + 1) + (why ? ' (analog)' : ''));
      if (why) o.disabled = true;
      if (sel === i + 1 && !why) o.selected = true;
      return o;
    });
  };

  // ---- the API -----------------------------------------------------------------
  // Every call carries X-Vigil-Request: the server refuses a change without
  // it, which another site's page cannot add without a CORS preflight.
  VG.api = async function (method, path, body) {
    const opt = { method, cache: 'no-store', credentials: 'same-origin', headers: { 'X-Vigil-Request': '1' } };
    if (body !== undefined) { opt.body = JSON.stringify(body); opt.headers['Content-Type'] = 'application/json'; }
    let r;
    try { r = await fetch('/api/v1' + path, opt); } catch (e) { return { status: 0, ok: false, data: { error: 'the recorder does not answer' } }; }
    if (r.status === 401) { location.href = '/login'; return { status: 401, ok: false, data: { error: 'log in first' } }; }
    let data = null;
    try { data = await r.json(); } catch (e) { /* none */ }
    return { status: r.status, ok: r.ok, data };
  };
  // A request whose body or answer is not JSON (a file up, a file down):
  // the Response itself, after the same header and the same 401.
  VG.raw = async function (method, path, body, headers) {
    const h = Object.assign({ 'X-Vigil-Request': '1' }, headers || {});
    let r;
    try { r = await fetch('/api/v1' + path, { method, body, headers: h, cache: 'no-store', credentials: 'same-origin' }); } catch (e) { return null; }
    if (r.status === 401) location.href = '/login';
    return r;
  };
  // A file the browser saves: a Blob, under `name`.
  VG.save = function (blob, name) {
    const a = h('a', { href: URL.createObjectURL(blob), download: name });
    document.body.appendChild(a);
    a.click();
    setTimeout(() => { URL.revokeObjectURL(a.href); a.remove(); }, 1000);
  };
  // Local time as the recorder's files name it: 20261128-153101.
  VG.stamp = (d) => { const p = (n) => String(n).padStart(2, '0'); d = d || new Date();
    return d.getFullYear() + p(d.getMonth() + 1) + p(d.getDate()) + '-' + p(d.getHours()) + p(d.getMinutes()) + p(d.getSeconds()); };
  VG.get = async function (path) { const r = await VG.api('GET', path); if (!r.ok) throw new Error(VG.why(r)); return r.data; };
  VG.why = (r) => (r.data && (r.data.error === 'permission denied' && r.data.needs ? 'permission denied: needs ' + r.data.needs : r.data.error)) ||
    (r.status ? 'HTTP ' + r.status : 'no answer');
  // A job (202 {"job": n}) followed to its end.
  VG.job = async function (id, onStep) {
    for (;;) {
      await new Promise((res) => setTimeout(res, 700));
      const r = await VG.api('GET', '/jobs/' + id);
      if (!r.ok) return r.data || {};
      if (onStep) onStep(r.data);
      if (r.data.state === 'done' || r.data.state === 'failed') return r.data;
    }
  };

  // A question in the page, for what cannot be undone: a warning, what is
  // asked (`body`, nodes), a red button (`yes`) and Cancel, which has the
  // focus so that Enter does not destroy anything by accident. Never a
  // word typed to confirm. Resolves true for the red button, else false.
  VG.ask = function (opt) {
    return new Promise((done) => {
      const yes = h('button.danger.solid', { type: 'button' }, opt.yes || 'OK');
      const no = h('button', { type: 'button' }, 'Cancel');
      const box = h('div.ask', { role: 'dialog', 'aria-modal': 'true' }, h('h3', opt.title || ''), opt.body || null,
        h('div.acts', no, yes));
      const veil = h('div.veil', box);
      const end = (v) => { veil.remove(); document.removeEventListener('keydown', key); done(v); };
      const key = (e) => { if (e.key === 'Escape') end(false); };
      yes.onclick = () => end(true);
      no.onclick = () => end(false);
      document.addEventListener('keydown', key);
      document.body.appendChild(veil);
      no.focus();
    });
  };

  VG.toast = function (text, kind) {
    const t = h('div', { class: kind || '' }, text);
    document.getElementById('toast').appendChild(t);
    setTimeout(() => t.remove(), kind === 'bad' ? 6000 : 3000);
  };

  // ---- pushed status and events --------------------------------------------------
  let ws = null, wsRetry = 0;
  function statusWs() {
    if (!VG.can('live')) return;
    ws = new WebSocket((location.protocol === 'https:' ? 'wss://' : 'ws://') + location.host + '/api/v1/ws');
    ws.onopen = () => { wsRetry = 0; };
    ws.onmessage = (e) => {
      let m;
      try { m = JSON.parse(e.data); } catch (err) { return; }
      if (m.type === 'status') {
        VG.status = m.data;
        const host = document.getElementById('host');
        if (host) host.textContent = m.data.hostname || '';
      }
      VG.emit(m.type, m.data);
    };
    ws.onclose = () => {
      ws = null;
      fetch('/session', { cache: 'no-store' }).then((r) => {
        if (r.status === 401) { location.href = '/login'; return; }
        setTimeout(statusWs, Math.min(10, 1 << Math.min(wsRetry++, 4)) * 1000);
      }).catch(() => setTimeout(statusWs, 5000));
    };
  }

  // ---- pages and routes ------------------------------------------------------------
  // VG.page({id, title, icon, nav: 'main' | false, order, perm, probe,
  //          render(el, args) -> optional cleanup function})
  // `probe`: an API path whose 404 means the feature is not in this
  // vigild; the entry then shows "not available yet". A page registered
  // again with the same id replaces the first (a feature branch's real
  // page replaces the placeholder below).
  VG.page = function (p) {
    const old = VG.pages[p.id];
    VG.pages[p.id] = Object.assign({ nav: 'main', order: 50 }, old && old.placeholder ? { probe: old.probe } : {}, p);
    if (started) { buildNav(); probe(VG.pages[p.id]); if (cur && cur.id === p.id) route(); }
  };

  // What other branches deliver: placeholders until their page is here.
  function later(id, title, ic, perm, probe, what, order) {
    VG.page({
      id, title, icon: ic, perm, probe, order, placeholder: true,
      render(el) {
        const avail = VG.pages[id].avail;
        el.appendChild(h('div.na-page', icon(ic),
          h('h2', title),
          h('p', avail ? 'This recorder\'s API has it, but its web page is not built in yet.' : 'Not available yet: ' + what),
          VG.me.console ? h('p', 'The ', h('a', { href: '#/console' }, 'Console'), ' (the recorder\'s own screen) may have it.') : null));
      },
    });
  }
  later('backup', 'Backup', 'backup', 'playback', '/backup', 'copying recordings to a disk or a share.', 30);

  const main = () => document.getElementById('main');

  function allowed(p) { return !p.perm || VG.can(p.perm); }

  function buildNav() {
    const nav = document.getElementById('nav');
    nav.textContent = '';
    const list = Object.values(VG.pages).filter((p) => p.nav && allowed(p) && p.avail !== 'hidden' && !(p.hidden && p.hidden()))
      .sort((a, b) => a.order - b.order);
    for (const p of list) {
      const a = h('a', { href: '#/' + p.id, title: p.title + (p.avail === false ? ': not available yet' : '') },
        icon(p.icon), h('span', p.title));
      if (p.avail === false) a.classList.add('na');
      if (cur && cur.id === p.id) a.classList.add('cur');
      nav.appendChild(a);
    }
  }

  // Which features this vigild has: a 404 is "not yet", a 403 "not for
  // this user" (hidden), anything else is there.
  async function probe(p) {
    if (!p.probe || !allowed(p)) return;
    const r = await VG.api('GET', p.probe);
    p.avail = r.status === 404 || r.status === 0 ? false : r.status === 403 ? 'hidden' : true;
    buildNav();
  }

  function route() {
    const parts = location.hash.replace(/^#\/?/, '').split('/').filter(Boolean).map(decodeURIComponent);
    const p = VG.pages[parts[0]];
    if (!p) {
      // the first page this user may open: the live view, or the settings
      const first = Object.values(VG.pages).filter((x) => x.nav && allowed(x) && !x.placeholder)
        .sort((x, y) => x.order - y.order)[0];
      if (first) { location.replace('#/' + first.id); return; }
    }
    if (cleanup) { try { cleanup(); } catch (e) { console.error(e); } cleanup = null; }
    const el = main();
    el.textContent = '';
    cur = p;
    buildNav();
    if (!p) { el.appendChild(h('div.na-page', h('h2', 'Nothing here'))); return; }
    if (!allowed(p)) {
      el.appendChild(h('div.na-page', h('h2', p.title), h('p', 'Your group has no ' + p.perm + ' permission.')));
      return;
    }
    document.title = p.title + ' - vigil';
    const r = p.render(el, parts.slice(1));
    cleanup = typeof r === 'function' ? r : null;
  }
  VG.go = (hash) => { if (location.hash === hash) route(); else location.hash = hash; };
  VG.route = route;

  async function start() {
    const r = await fetch('/session', { cache: 'no-store' });
    if (r.status === 401) { location.href = '/login'; return; }
    VG.me = await r.json();
    document.getElementById('user').textContent = VG.me.user;
    started = true;
    statusWs();
    // The first status, before the WebSocket's.
    if (VG.can('live')) VG.api('GET', '/status').then((s) => { if (s.ok && !VG.status) { VG.status = s.data; VG.emit('status', s.data); document.getElementById('host').textContent = s.data.hostname || ''; } });
    window.addEventListener('hashchange', route);
    route();
    for (const p of Object.values(VG.pages)) probe(p);
  }
  // after the other files' pages (all scripts are deferred, in order)
  document.addEventListener('DOMContentLoaded', () => { start().catch((e) => { main().textContent = 'Cannot start: ' + e; }); });
})();
