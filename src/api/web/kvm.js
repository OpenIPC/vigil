// SPDX-License-Identifier: GPL-3.0-or-later
// kvm.js: the zero channel (docs/api.md "Zero channel"): the Console page
// of the web interface, and on its own at /console (kvm.html). Pictures
// come over /ws as changed parts, each a JPEG (src/app/kvm_enc.h); the
// mouse, wheel, touch and keyboard go back as JSON (src/app/kvm_input.h).
// Where the recorder encodes its screen (zero_channel.stream, the hello's
// "stream"), the picture is that video instead, from /live as camera 0
// (fMP4 through Media Source Extensions), the canvas over it taking the
// input; the JPEG pictures pause meanwhile, and come back if the video
// cannot play.
'use strict';
(function () {
// The console in `root`, whose elements are #k-screen, #k-wrap, ...;
// returns what stops it.
function mount(root) {
  const $ = (id) => root.querySelector('#k-' + id);
  const cv = $('screen'), ctx = cv.getContext('2d');
  const wrap = $('wrap'), msgEl = $('msg');
  let vid = $('video');
  if (!vid) {
    vid = document.createElement('video');
    vid.id = 'k-video';
    Object.assign(vid, { muted: true, autoplay: true, playsInline: true });
    vid.style.position = 'absolute';
    vid.style.display = 'none';
    vid.style.background = '#000';
    wrap.insertBefore(vid, cv);
  }
  let streamOk = false, useStream = false, lv = null, ms = null, sb = null, q = [];
  let ws = null, scrW = 1280, scrH = 720, retry = 0, chain = Promise.resolve(), stopped = false;
  let drawn = 0, drawnAt = performance.now(), rtt = null, pingT = null;
  const held = new Set();                       // keys down, released on blur
  let buttons = 0;                              // mouse buttons down (bits)

  function store(k, v) { try { localStorage.setItem('vigil-zc-' + k, v); } catch (e) { /* none */ } }
  function load(k) { try { return localStorage.getItem('vigil-zc-' + k); } catch (e) { return null; } }
  for (const id of ['size', 'quality']) {
    const v = load(id);
    if (v && [...$(id).options].some((o) => o.value === v)) $(id).value = v;
    $(id).addEventListener('change', () => { store(id, $(id).value); opts(); cv.focus(); });
  }

  function state(text, cls) {
    $('state').textContent = text;
    $('dot').className = 'kdot' + (cls ? ' ' + cls : '');
  }
  function message(text) { msgEl.textContent = text || ''; msgEl.style.display = text ? 'flex' : 'none'; }
  function send(o) { if (ws && ws.readyState === 1) ws.send(JSON.stringify(o)); }
  function opts() {
    // The pictures' own size and quality mean nothing to the video.
    for (const id of ['size', 'quality']) $(id).style.display = useStream ? 'none' : '';
    send({ t: 'opts', scale: +$('size').value, quality: +$('quality').value, pictures: !useStream });
  }

  // The canvas as large as the window allows at the screen's shape.
  function fit() {
    const W = wrap.clientWidth, H = wrap.clientHeight, s = Math.min(W / scrW, H / scrH);
    const w = Math.max(1, Math.floor(scrW * s)), h = Math.max(1, Math.floor(scrH * s));
    cv.style.width = w + 'px'; cv.style.height = h + 'px';
    cv.style.left = Math.floor((W - w) / 2) + 'px'; cv.style.top = Math.floor((H - h) / 2) + 'px';
    for (const k of ['width', 'height', 'left', 'top']) vid.style[k] = cv.style[k];
  }

  // ---- the video stream (camera 0 of /live) -----------------------------------------------
  function mse() { return window.MediaSource || window.ManagedMediaSource; }
  function codecs() {
    const MS = mse(), l = [];
    if (MS && (MS.isTypeSupported('video/mp4; codecs="avc1.42E01E"') || MS.isTypeSupported('video/mp4; codecs="avc1.640028"'))) l.push('h264');
    if (MS && (MS.isTypeSupported('video/mp4; codecs="hvc1.1.6.L93.B0"') || MS.isTypeSupported('video/mp4; codecs="hev1.1.6.L93.B0"'))) l.push('h265');
    return l;
  }
  function pump() {
    if (!sb || sb.updating || !ms || ms.readyState !== 'open' || !q.length) return;
    try { sb.appendBuffer(q.shift()); } catch (e) { pictures(T('the player refused the video stream')); }
  }
  function edge() {
    const b = vid.buffered;
    if (!b.length) return;
    const end = b.end(b.length - 1), start = b.start(b.length - 1);
    if (vid.currentTime < start || end - vid.currentTime > 1) vid.currentTime = Math.max(start, end - 0.15);
    if (vid.paused) vid.play().catch(() => { /* muted autoplay */ });
    if (b.start(0) < vid.currentTime - 8 && !sb.updating) { try { sb.remove(0, vid.currentTime - 6); } catch (e) { /* busy */ } }
  }
  function track(m) {
    const mime = 'video/mp4; codecs="' + m.codecs + '"', MS = mse();
    if (!MS || !MS.isTypeSupported(mime)) { pictures(T('this browser cannot play the video stream')); return; }
    q = [];
    ms = new MS();
    sb = null;
    const url = URL.createObjectURL(ms);
    vid.src = url;
    ms.addEventListener('sourceopen', () => {
      URL.revokeObjectURL(url);
      try {
        sb = ms.addSourceBuffer(mime);
        sb.mode = 'segments';
        sb.addEventListener('updateend', () => { edge(); pump(); });
      } catch (e) { pictures(T('the player refused the video stream')); return; }
      pump();
    }, { once: true });
    $('rate').textContent = T('video {0}x{1} {2}', m.width, m.height, m.codec.toUpperCase());
    message('');
  }
  function stopVideo() {
    if (lv) { lv.onclose = null; lv.close(); lv = null; }
    if (ms && ms.readyState === 'open') { try { ms.endOfStream(); } catch (e) { /* closed */ } }
    ms = null; sb = null; q = [];
    if (vid.getAttribute('src')) { vid.removeAttribute('src'); vid.load(); }
    vid.style.display = 'none';
    cv.style.background = '';
  }
  // Back to the JPEG pictures (why: shown for a moment).
  function pictures(why) {
    stopVideo();
    useStream = false;
    opts();
    if (why) { message(why); setTimeout(() => message(''), 3000); }
  }
  function video() {
    if (lv || stopped) return;
    useStream = true;
    ctx.clearRect(0, 0, cv.width, cv.height);
    cv.style.background = 'transparent';
    vid.style.display = '';
    opts();
    lv = new WebSocket((location.protocol === 'https:' ? 'wss://' : 'ws://') + location.host + '/live');
    lv.binaryType = 'arraybuffer';
    lv.onmessage = (e) => {
      if (typeof e.data !== 'string') {
        const d = new Uint8Array(e.data);
        if (d[1] !== 0) return;
        const body = e.data.slice(8);
        if (d[0] === 0x49) q = [body]; else q.push(body);
        if (q.length > 200) q = q.slice(-1);
        pump();
        return;
      }
      let m;
      try { m = T.data(JSON.parse(e.data)); } catch (err) { return; }
      if (m.type === 'hello') lv.send(JSON.stringify({ t: 'play', codecs: codecs(), tiles: [{ id: 0, camera: 0, stream: 'main' }] }));
      else if (m.type === 'track' && m.id === 0) track(m);
      else if (m.type === 'error' && m.id === 0) pictures(T('video stream: {0}', m.message));
    };
    lv.onclose = () => { lv = null; if (useStream && !stopped) pictures(T('the video stream ended')); };
  }
  const srcSel = $('src');
  if (srcSel) {
    srcSel.style.display = 'none';         // until the hello says there is a stream
    const v = load('src');
    if (v) srcSel.value = v;
    srcSel.addEventListener('change', () => {
      store('src', srcSel.value);
      if (srcSel.value === 'video' && streamOk) video(); else pictures();
      cv.focus();
    });
  }
  function wantVideo() { return streamOk && (!srcSel || srcSel.value === 'video') && codecs().length > 0; }
  window.addEventListener('resize', fit);
  const ro = window.ResizeObserver ? new ResizeObserver(fit) : null;
  if (ro) ro.observe(wrap);

  // ---- pictures -------------------------------------------------------------------------
  function picture(buf) {
    const dv = new DataView(buf);
    if (dv.getUint8(0) !== 0x46) return;
    if (useStream) { send({ t: 'ack', seq: dv.getUint32(8, true) }); return; }   // one sent before the pause
    const w = dv.getUint16(2, true), h = dv.getUint16(4, true), n = dv.getUint16(6, true);
    const seq = dv.getUint32(8, true), parts = [];
    let off = 12;
    for (let i = 0; i < n; ++i) {
      const x = dv.getUint16(off, true), y = dv.getUint16(off + 2, true), len = dv.getUint32(off + 8, true);
      parts.push({ x, y, blob: new Blob([new Uint8Array(buf, off + 12, len)], { type: 'image/jpeg' }) });
      off += 12 + len;
    }
    // Decoded side by side, drawn in order, then acked: the server sends
    // the next ones as these are drawn.
    chain = chain.then(() => Promise.all(parts.map((p) => createImageBitmap(p.blob)))).then((bms) => {
      if (cv.width !== w || cv.height !== h) { cv.width = w; cv.height = h; }
      bms.forEach((bm, i) => { ctx.drawImage(bm, parts[i].x, parts[i].y); bm.close(); });
      ++drawn;
      message('');
    }).catch(() => { /* a broken part: the next whole picture mends it */ }).then(() => send({ t: 'ack', seq }));
  }

  function connect() {
    if (stopped) return;
    state(retry ? 'reconnecting' : 'connecting', 'wait');
    ws = new WebSocket((location.protocol === 'https:' ? 'wss://' : 'ws://') + location.host + '/ws');
    ws.binaryType = 'arraybuffer';
    let hello = false;
    ws.onopen = () => { retry = 0; };
    ws.onmessage = (e) => {
      if (typeof e.data !== 'string') { picture(e.data); return; }
      let m;
      try { m = T.data(JSON.parse(e.data)); } catch (err) { return; }
      if (m.type === 'hello') {
        hello = true;
        scrW = m.width; scrH = m.height; fit();
        $('user').textContent = m.user;
        state('live', 'live');
        streamOk = !!m.stream;
        $('novideo').style.display = m.video === false && !streamOk ? '' : 'none';
        if (srcSel) srcSel.style.display = streamOk ? '' : 'none';
        if (wantVideo()) video(); else { stopVideo(); useStream = false; }
        opts();
        cv.focus();
      } else if (m.type === 'stats') {
        if (!useStream) $('rate').textContent = T('{0} kbit/s, {1} ms to encode', Math.round(m.kbps), m.ms);
      } else if (m.type === 'pong') {
        rtt = performance.now() - m.c;
        $('rtt').textContent = T('RTT {0} ms', Math.round(rtt));
      } else if (m.type === 'error') {
        message(m.message);
      }
    };
    ws.onclose = () => {
      ws = null;
      stopVideo();
      if (stopped) return;
      releaseAll();
      if (!hello) {
        // Refused at the door: logged out (or the session ended)?
        fetch('/session', { cache: 'no-store' }).then((r) => {
          if (r.status === 401) location.href = '/login';
          else again();
        }).catch(again);
      } else {
        again();
      }
    };
  }
  function again() {
    const s = Math.min(10, 1 << Math.min(retry++, 4));
    state(T('reconnecting in {0} s', s), 'bad');
    setTimeout(connect, s * 1000);
  }

  const tick = setInterval(() => {
    const now = performance.now();
    if (useStream && vid.getVideoPlaybackQuality) {
      const n = vid.getVideoPlaybackQuality().totalVideoFrames;
      drawn = n - (vid._seen || 0);
      vid._seen = n;
    }
    $('fps').textContent = T('{0} fps', (drawn * 1000 / (now - drawnAt)).toFixed(1));
    drawn = 0; drawnAt = now;
    send({ t: 'ping', c: now });
  }, 1000);

  // ---- mouse, wheel, touch ----------------------------------------------------------------
  let moveAt = 0, pending = null, moveTimer = null;
  function pos(e) {
    const r = cv.getBoundingClientRect();
    return { x: Math.round((e.clientX - r.left) * scrW / r.width), y: Math.round((e.clientY - r.top) * scrH / r.height) };
  }
  function flushMove() {
    if (moveTimer) { clearTimeout(moveTimer); moveTimer = null; }
    if (pending) { send({ t: 'move', x: pending.x, y: pending.y }); pending = null; moveAt = performance.now(); }
  }
  function move(p) {
    pending = p;
    const wait = 15 - (performance.now() - moveAt);  // at most ~60 moves a second
    if (wait <= 0) flushMove(); else if (!moveTimer) moveTimer = setTimeout(flushMove, wait);
  }
  function button(b, down) {
    flushMove();
    if (down) buttons |= 1 << b; else buttons &= ~(1 << b);
    send({ t: 'btn', b, down });
  }
  cv.addEventListener('mousemove', (e) => move(pos(e)));
  cv.addEventListener('mousedown', (e) => {
    e.preventDefault(); cv.focus();
    move(pos(e));
    if (e.button <= 2) button(e.button, true);
  });
  const onUp = (e) => { if (e.button <= 2 && buttons & (1 << e.button)) button(e.button, false); };
  window.addEventListener('mouseup', onUp);
  cv.addEventListener('contextmenu', (e) => e.preventDefault());
  let wheelAcc = 0;
  cv.addEventListener('wheel', (e) => {
    e.preventDefault();
    wheelAcc += e.deltaY * (e.deltaMode === 1 ? 33 : e.deltaMode === 2 ? 300 : 1);
    const n = Math.trunc(wheelAcc / 100);
    if (n) { wheelAcc -= n * 100; flushMove(); send({ t: 'wheel', n: -n }); }
  }, { passive: false });
  // A tap is a click; a finger moved is the pointer dragged.
  cv.addEventListener('touchstart', (e) => {
    e.preventDefault();
    const t = e.changedTouches[0];
    move(pos(t)); button(0, true);
  }, { passive: false });
  cv.addEventListener('touchmove', (e) => { e.preventDefault(); move(pos(e.changedTouches[0])); }, { passive: false });
  const touchEnd = (e) => { e.preventDefault(); move(pos(e.changedTouches[0])); button(0, false); };
  cv.addEventListener('touchend', touchEnd, { passive: false });
  cv.addEventListener('touchcancel', touchEnd, { passive: false });

  // ---- keyboard -----------------------------------------------------------------------------
  // Keys by their place (KeyboardEvent.code), as a USB keyboard at the
  // recorder sends them; the browser keeps none of them while the
  // picture has the focus.
  function key(code, v) { flushMove(); send({ t: 'key', code, v }); }
  cv.addEventListener('keydown', (e) => {
    if (!e.code) return;
    e.preventDefault();
    held.add(e.code);
    key(e.code, e.repeat ? 2 : 1);
  });
  cv.addEventListener('keyup', (e) => {
    if (!e.code) return;
    e.preventDefault();
    held.delete(e.code);
    key(e.code, 0);
  });
  function releaseAll() {
    for (const c of held) key(c, 0);
    held.clear();
    for (let b = 0; b < 3; ++b) if (buttons & (1 << b)) button(b, false);
  }
  cv.addEventListener('blur', releaseAll);
  for (const b of root.querySelectorAll('button[data-key]')) {
    b.addEventListener('click', () => { key(b.dataset.key, 1); key(b.dataset.key, 0); cv.focus(); });
  }

  fit();
  connect();
  return () => {
    stopped = true;
    clearInterval(tick);
    window.removeEventListener('resize', fit);
    window.removeEventListener('mouseup', onUp);
    if (ro) ro.disconnect();
    stopVideo();
    if (ws) { releaseAll(); ws.close(); }
  };
}

if (window.VG) {
  const { h } = VG;
  const K = (key, label, title) => h('button', { type: 'button', dataset: { key }, title }, label);
  VG.page({
    id: 'console', title: T('Console'), icon: 'desktop', order: 90, perm: 'remote',
    hidden: () => !VG.me.console,          // no screen on this platform
    render(el) {
      if (!VG.me.console) {
        el.appendChild(h('div.na-page', h('h2', T('Console')), h('p', T('This recorder has no screen to show (no display on this platform).'))));
        return null;
      }
      const sel = (id, opts) => h('select#k-' + id, opts.map(([v, t, on]) => h('option', { value: v, selected: !!on }, t)));
      const root = h('div.console',
        h('div.bar', h('span.kdot#k-dot'), h('span#k-state', T('connecting')),
          h('span.num#k-fps'), h('span.num#k-rtt'), h('span.num#k-rate'), h('span.sp'),
          K('Escape', T('Esc'), T('Esc: back')), K('F1', 'F1', T('F1: help')), K('ContextMenu', T('Menu'), T('Menu key: the menu')),
          sel('src', [['video', T('Video stream'), 1], ['pictures', T('Pictures')]]),
          sel('size', [['1', T('Full size')], ['2', T('Half size')]]),
          sel('quality', [['85', T('High')], ['70', T('Normal'), 1], ['45', T('Low')]]),
          h('span.num#k-user'), h('a', { href: '/console', target: '_blank', title: T('The console alone in a window') }, T('Own window'))),
        h('div.kwrap#k-wrap', h('canvas#k-screen', { tabindex: '0', width: '1280', height: '720' }), h('div.kmsg#k-msg', T('Connecting…'))));
      el.appendChild(root);
      return mount(root);
    },
  });
} else {
  T.page(document.body);
  mount(document);
}
})();
