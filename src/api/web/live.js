// SPDX-License-Identifier: GPL-3.0-or-later
// live.js: the live view (docs/web.md "Live video"). A grid of 1, 4, 9 or
// 16 tiles, the cameras' sub-streams in it and the main stream of the one
// enlarged; each tile a <video> fed with Media Source Extensions from one
// WebSocket (/live) that carries every tile's fMP4 as the camera sends it.
// Names, state, recording and the cameras' events come from the status
// and event messages of /api/v1/ws (app.js).
'use strict';
(function () {
  const { h, icon } = VG;
  const EVENTS = {
    motion: 'Motion', human: 'Person', face: 'Face', vehicle: 'Vehicle', line_crossing: 'Line crossed',
    intrusion: 'Intrusion', video_loss: 'Video loss', tamper: 'Tampering', alarm_input: 'Alarm input', other: 'Event',
  };
  const STATES = {
    empty: 'No camera', disabled: 'Disabled', connecting: 'Connecting…', offline: 'Offline', no_video: 'No video',
    auth: 'The camera refused the user or the password', codec: 'Neither H.264 nor H.265', live: '',
  };
  const LAYOUTS = [1, 4, 9, 16];
  const LAG_MAX = 1.0;        // s behind the newest picture before jumping to it
  const LAG_AIM = 0.15;       // where it jumps to
  const KEEP = 6;             // s of video kept behind the playhead

  function mseOk(codecs) {
    const MS = window.MediaSource || window.ManagedMediaSource;
    return !!MS && MS.isTypeSupported('video/mp4; codecs="' + codecs + '"');
  }
  // What the server may send this browser: H.265 only where it decodes it.
  function playable() {
    const l = [];
    if (mseOk('avc1.42E01E') || mseOk('avc1.640028')) l.push('h264');
    if (mseOk('hvc1.1.6.L93.B0') || mseOk('hev1.1.6.L93.B0')) l.push('h265');
    return l;
  }
  VG.playable = playable;

  // One tile's player: an init segment, then fragments, appended in order.
  class Player {
    constructor(video, onState) { this.v = video; this.onState = onState; this.q = []; this.bytes = 0; this.ms = null; }
    track(m) {
      this.reset();
      this.mime = 'video/mp4; codecs="' + m.codecs + '"';
      const MS = window.MediaSource || window.ManagedMediaSource;
      if (!MS || !MS.isTypeSupported(this.mime)) {
        this.onState('This browser cannot play ' + (m.codec === 'h265' ? 'H.265' : m.codecs) + '.');
        return;
      }
      this.ms = new MS();
      const url = URL.createObjectURL(this.ms);
      this.v.disableRemotePlayback = true;
      this.v.src = url;
      this.ms.addEventListener('sourceopen', () => {
        URL.revokeObjectURL(url);
        try {
          this.sb = this.ms.addSourceBuffer(this.mime);
          this.sb.mode = 'segments';
          this.sb.addEventListener('updateend', () => { this.edge(); this.pump(); });
        } catch (e) { this.onState('The player refused this stream: ' + e.message); return; }
        this.pump();
      }, { once: true });
    }
    init(buf) { this.initBuf = buf; this.q = []; this.bytes = 0; this.wantKey = false; this.pump(); }
    media(buf, key) {
      if (!this.ms) return;
      // Too much waiting (a tab in the background, a slow decoder): drop
      // it all and start again at a keyframe; the server does the same
      // for a slow link.
      if (this.wantKey && !key) return;
      if (this.bytes > 8e6 || this.q.length > 400) { this.q = []; this.bytes = 0; if (!key) { this.wantKey = true; return; } }
      this.wantKey = false;
      this.q.push(buf);
      this.bytes += buf.byteLength;
      this.pump();
    }
    pump() {
      const sb = this.sb;
      if (!sb || sb.updating || !this.ms || this.ms.readyState !== 'open') return;
      let b = null;
      if (this.initBuf) { b = this.initBuf; this.initBuf = null; } else if (this.q.length) { b = this.q.shift(); this.bytes -= b.byteLength; }
      if (!b) return;
      try { sb.appendBuffer(b); } catch (e) {
        if (e.name === 'QuotaExceededError') { this.q = []; this.bytes = 0; this.wantKey = true; this.trim(0); } else this.onState('The player stopped: ' + e.message);
      }
    }
    // Live: close to the newest picture, a little faster when behind, a
    // jump when far behind; old video dropped.
    edge() {
      const v = this.v, b = v.buffered;
      if (!b.length) return;
      const end = b.end(b.length - 1), start = b.start(b.length - 1), lag = end - v.currentTime;
      if (v.currentTime < start || lag > LAG_MAX) v.currentTime = Math.max(start, end - LAG_AIM);
      else v.playbackRate = lag > 0.5 ? 1.1 : 1;
      if (v.paused) v.play().catch(() => { /* autoplay muted is allowed */ });
      this.trim(KEEP);
    }
    trim(keep) {
      const v = this.v, b = v.buffered, sb = this.sb;
      if (!sb || sb.updating || !b.length) return;
      const until = v.currentTime - keep;
      if (b.start(0) < until - 2) { try { sb.remove(0, until); } catch (e) { /* busy */ } }
    }
    reset() {
      this.q = []; this.bytes = 0; this.initBuf = null; this.sb = null;
      if (this.ms && this.ms.readyState === 'open') { try { this.ms.endOfStream(); } catch (e) { /* closed */ } }
      this.ms = null;
      if (this.v.getAttribute('src')) { this.v.removeAttribute('src'); this.v.load(); }
    }
  }

  function render(el) {
    let layout = VG.load('layout', 4), page = VG.load('page', 0), big = null;
    if (LAYOUTS.indexOf(layout) < 0) layout = 4;
    const codecs = playable();
    const ev = {};             // camera -> Set of events held now
    const tiles = [];          // shown: {el, video, player, cam, ...}
    let ws = null, retry = 0, closed = false, liveMsg = 'Connecting…', builtCount = 0, ptzStop = null;

    const grid = h('div.grid');
    const lbtn = LAYOUTS.map((n) => h('button', { title: n === 1 ? 'One camera' : n + ' cameras', on: { click: () => setLayout(n) } }, String(n)));
    const prev = h('button', { title: 'Previous cameras', on: { click: () => setPage(page - 1) } }, icon('back'));
    const next = h('button', { title: 'Next cameras', on: { click: () => setPage(page + 1) } }, icon('next'));
    const which = h('span.muted');
    const backBtn = h('button.hidden', { on: { click: () => enlarge(null) } }, icon('back'), ' All cameras');
    const note = h('span.muted', codecs.indexOf('h265') < 0 ? 'H.265: not in this browser (H.264 sub-streams shown where there are)' : '');
    const tools = h('div.tools', backBtn, lbtn, prev, which, next, h('span.sp'), note);
    const root = h('div.live', tools, grid);
    el.appendChild(root);

    function channels() { return (VG.status && VG.status.channels) || []; }
    function count() {
      const s = VG.status;
      return Math.max(channels().length, s && s.platform ? Math.min(s.platform.max_channels || 0, 16) : 0, 1);
    }
    function pages() { return Math.max(1, Math.ceil(count() / layout)); }
    function setLayout(n) { layout = n; page = 0; VG.store('layout', n); big = null; build(); }
    function setPage(p) { page = (p + pages()) % pages(); VG.store('page', page); build(); }
    function enlarge(cam) {
      big = cam;
      build();
    }

    function chan(cam) { return channels()[cam - 1] || { camera: cam, status: 'empty', name: '' }; }
    function wanted(c) { return c.status !== 'empty' && c.status !== 'disabled'; }

    function makeTile(cam) {
      const video = h('video', { muted: true, autoplay: true, playsInline: true });
      video.muted = true;
      const t = {
        cam, video, name: h('div.name'), icons: h('div.icons'), msg: h('div.msg'), info: h('div.info'),
        stream: big ? 'main' : 'sub', playing: false, why: '',
      };
      const fs = h('button', { title: 'Full screen', on: { click: (e) => { e.stopPropagation(); fullscreen(cam); } } }, icon('full'));
      const en = h('button', { title: big ? 'All cameras' : 'Enlarge (main stream)', on: { click: (e) => { e.stopPropagation(); enlarge(big ? null : cam); } } }, icon(big ? 'back' : 'expand'));
      const sn = h('button', { title: 'Snapshot (a JPEG from the camera, or the recorder\'s picture)', on: { click: (e) => { e.stopPropagation(); snapshot(cam); } } }, icon('camera'));
      t.el = h('div.tile', { tabindex: '0', dataset: { cam: String(cam) } }, video, t.msg, t.name, t.icons, t.info, h('div.btns', sn, en, fs));
      t.el.addEventListener('dblclick', () => enlarge(big ? null : cam));
      t.player = new Player(video, (why) => { t.why = why; paint(t); });
      video.addEventListener('playing', () => { t.playing = true; t.why = ''; paint(t); });
      video.addEventListener('waiting', () => { /* a late picture: the next one comes */ });
      return t;
    }

    function paint(t) {
      const c = chan(t.cam);
      t.name.textContent = c.name || c.title || ('CAM' + t.cam);
      t.icons.textContent = '';
      if (c.recording) t.icons.appendChild(h('span.rec', icon('rec', 'Recording')));
      const held = ev[t.cam] || new Set(c.events || []);
      for (const e of held) t.icons.appendChild(h('span.ev', icon(e in EVENTS ? e : 'other', EVENTS[e] || e)));
      t.el.classList.toggle('alarm', held.size > 0);
      t.el.classList.toggle('empty', c.status === 'empty');
      let m = '';
      if (!wanted(c)) m = STATES[c.status];
      else if (t.why) m = t.why;
      else if (c.status !== 'live' && !t.playing) m = c.status === 'error' ? c.state : (STATES[c.status] || c.state || '');
      else if (!t.playing) m = liveMsg;
      t.msg.textContent = m;
      t.msg.classList.toggle('hidden', !m);
      t.video.classList.toggle('hidden', !wanted(c));
    }

    function build() {
      if (ptzStop) { ptzStop(); ptzStop = null; }
      for (const t of tiles) t.player.reset();
      tiles.length = 0;
      grid.textContent = '';
      builtCount = count();
      const n = big ? 1 : layout, cols = Math.sqrt(n);
      grid.style.gridTemplateColumns = 'repeat(' + cols + ', minmax(0, 1fr))';
      grid.style.gridTemplateRows = 'repeat(' + cols + ', minmax(0, 1fr))';
      if (page >= pages()) page = 0;
      const first = big ? big : page * layout + 1;
      for (let i = 0; i < n; ++i) {
        const cam = first + i;
        const t = makeTile(cam);
        if (cam > count()) { t.el.classList.add('empty'); t.cam = 0; t.el.textContent = ''; }
        tiles.push(t);
        grid.appendChild(t.el);
        if (t.cam) paint(t);
      }
      lbtn.forEach((b, i) => b.classList.toggle('on', !big && LAYOUTS[i] === layout));
      backBtn.classList.toggle('hidden', !big);
      const last = Math.min(count(), first + n - 1);
      which.textContent = big ? 'CAM' + big + ', main stream' : 'Cameras ' + first + (last > first ? '–' + last : '');
      prev.disabled = next.disabled = !!big || pages() < 2;
      play();
      if (big && VG.can('ptz')) ptzPanel(tiles[0]);
    }

    // A still of the camera, saved by the browser: the camera's own JPEG
    // when it has one, else the recorder's decoded picture.
    async function snapshot(cam) {
      const r = await VG.raw('GET', '/channels/' + cam + '/snapshot.jpg');
      if (!r || !r.ok) {
        let why = r ? 'HTTP ' + r.status : 'no answer';
        try { why = (await r.json()).error || why; } catch (e) { /* not JSON */ }
        VG.toast('CAM' + cam + ': no snapshot: ' + why, 'bad');
        return;
      }
      VG.save(await r.blob(), 'CAM' + cam + '_' + VG.stamp() + '.jpg');
      VG.toast('CAM' + cam + ' snapshot (' + (r.headers.get('X-Vigil-Source') || 'saved') + ')', 'ok');
    }

    // PTZ on the enlarged tile, for a camera that has it: hold a button to
    // move (the move is sent again while held: vigild stops one that is
    // not, after its timeout), let go to stop.
    async function ptzPanel(t) {
      const cam = t.cam;
      const r = await VG.api('GET', '/channels/' + cam + '/ptz?wait=3000');
      if (!r.ok || r.data.state !== 'ready' || big !== cam || !t.el.isConnected) return;
      const caps = r.data.capabilities || [];
      const send = (body) => VG.api('POST', '/channels/' + cam + '/ptz', body).then((x) => {
        if (!x.ok) VG.toast('PTZ: ' + VG.why(x), 'bad');
      });
      let held = null;
      const release = () => { if (held) { clearInterval(held); held = null; send({ stop: true }); } };
      ptzStop = release;
      const hold = (label, title, body) => {
        const b = h('button', { type: 'button', title }, label);
        b.addEventListener('pointerdown', (e) => {
          e.preventDefault(); e.stopPropagation();
          release();
          send(Object.assign({ timeout: 1000 }, body));
          held = setInterval(() => send(Object.assign({ timeout: 1000 }, body)), 400);
        });
        for (const ev of ['pointerup', 'pointerleave', 'pointercancel']) b.addEventListener(ev, release);
        return b;
      };
      const S = 0.6;
      const pad = h('div.ptz', { style: { position: 'absolute', left: '8px', top: '36px', zIndex: '4', display: 'grid',
        gridTemplateColumns: 'repeat(3, 34px)', gap: '3px', background: 'rgba(0,0,0,.5)', padding: '6px', borderRadius: '6px' } });
      if (caps.indexOf('pan_tilt') >= 0) {
        const dirs = [['\u2196', -S, S], ['\u2191', 0, S], ['\u2197', S, S], ['\u2190', -S, 0], null, ['\u2192', S, 0], ['\u2199', -S, -S], ['\u2193', 0, -S], ['\u2198', S, -S]];
        for (const d of dirs) pad.appendChild(d ? hold(d[0], 'Pan and tilt', { move: { pan: d[1], tilt: d[2] } })
          : (caps.indexOf('home') >= 0 ? h('button', { type: 'button', title: 'Home position', on: { click: () => send({ home: true }) } }, '\u2302') : h('span')));
      }
      const row = (label, a, b) => [h('span', { style: { alignSelf: 'center', fontSize: '11px' } }, label), a, b];
      if (caps.indexOf('zoom') >= 0) row('Zoom', hold('\u2212', 'Zoom out', { move: { zoom: -S } }), hold('+', 'Zoom in', { move: { zoom: S } })).forEach((x) => pad.appendChild(x));
      if (caps.indexOf('focus') >= 0) row('Focus', hold('\u2212', 'Focus near', { focus: -S }), hold('+', 'Focus far', { focus: S })).forEach((x) => pad.appendChild(x));
      if (caps.indexOf('iris') >= 0) row('Iris', hold('\u2212', 'Close the iris', { iris: -S }), hold('+', 'Open the iris', { iris: S })).forEach((x) => pad.appendChild(x));
      if (caps.indexOf('presets') >= 0 && (r.data.presets || []).length) {
        const sel = h('select', { style: { gridColumn: 'span 2', minWidth: '0' } }, r.data.presets.map((p) => h('option', { value: p.id }, p.name || 'Preset ' + p.id)));
        pad.appendChild(sel);
        pad.appendChild(h('button', { type: 'button', title: 'Go to the preset', on: { click: () => send({ preset: { goto: sel.value } }) } }, 'Go'));
      }
      pad.addEventListener('dblclick', (e) => e.stopPropagation());
      t.el.appendChild(pad);
    }

    // Which camera and stream each tile shows; the server keeps a tile
    // that stays the same and opens or closes the others.
    function play() {
      if (!ws || ws.readyState !== 1) return;
      const list = [];
      tiles.forEach((t, i) => { if (t.cam && wanted(chan(t.cam))) list.push({ id: i, camera: t.cam, stream: t.stream }); });
      ws.send(JSON.stringify({ t: 'play', codecs, tiles: list }));
    }

    function fullscreen(cam) {
      if (big !== cam) enlarge(cam);
      const f = grid.requestFullscreen || grid.webkitRequestFullscreen;
      if (f) Promise.resolve(f.call(grid)).catch(() => { /* refused */ });
      else if (tiles[0] && tiles[0].video.webkitEnterFullscreen) tiles[0].video.webkitEnterFullscreen();
    }

    function connect() {
      ws = new WebSocket((location.protocol === 'https:' ? 'wss://' : 'ws://') + location.host + '/live');
      ws.binaryType = 'arraybuffer';
      let hello = false;
      ws.onmessage = (e) => {
        if (typeof e.data !== 'string') {
          const d = new Uint8Array(e.data, 0, 8), t = tiles[d[1]];
          if (!t || !t.cam) return;
          const body = e.data.slice(8);
          if (d[0] === 0x49) t.player.init(body); else t.player.media(body, d[2] & 1);
          return;
        }
        let m;
        try { m = JSON.parse(e.data); } catch (err) { return; }
        const t = m.id != null ? tiles[m.id] : null;
        if (m.type === 'hello') { hello = true; retry = 0; liveMsg = 'Starting…'; play(); tiles.forEach((x) => x.cam && paint(x)); }
        else if (m.type === 'track' && t) {
          t.why = ''; t.playing = false;
          t.info.textContent = m.width + '×' + m.height + ' ' + (m.codec === 'h265' ? 'H.265' : 'H.264') + (m.stream === 'sub' ? ', sub-stream' : '') + (t.note ? ' \u2014 ' + t.note : '');
          t.player.track(m);
          paint(t);
        } else if (m.type === 'error' && t) { t.why = m.message; t.playing = false; t.player.reset(); paint(t); }
        else if (m.type === 'note' && t) { t.note = m.message; t.info.textContent = m.message; }
        else if (m.type === 'stats') {
          for (const s of m.tiles) {
            const x = tiles[s.id];
            if (x) x.el.classList.toggle('slow', s.keys_only), x.el.dataset.fps = s.fps, x.el.dataset.kbps = s.kbps;
            if (x && s.keys_only && !/keyframes/.test(x.info.textContent)) x.info.textContent += ' — keyframes only (slow link)';
          }
        } else if (m.type === 'error') { liveMsg = m.message; tiles.forEach((x) => x.cam && paint(x)); }
      };
      ws.onclose = (e) => {
        ws = null;
        if (closed) return;
        for (const t of tiles) { t.player.reset(); t.playing = false; }
        if (!hello) liveMsg = e.code === 1006 ? 'The recorder refused the video (too many browsers, or no live permission)' : 'No video connection';
        else liveMsg = 'Reconnecting…';
        tiles.forEach((x) => x.cam && paint(x));
        const s = Math.min(15, 1 << Math.min(retry++, 4));
        setTimeout(() => { if (!closed) connect(); }, s * 1000);
      };
    }

    const offStatus = VG.on('status', () => {
      let changed = false;
      for (const t of tiles) {
        if (!t.cam) continue;
        const c = chan(t.cam);
        ev[t.cam] = new Set(c.events || []);
        if (t.wanted !== wanted(c)) { changed = t.wanted !== undefined; t.wanted = wanted(c); }
        paint(t);
      }
      if (count() !== builtCount) { build(); return; }
      if (changed) play();
    });
    const offEvent = VG.on('event', (d) => {
      if (!d.event || !d.camera) return;
      const s = ev[d.camera] = ev[d.camera] || new Set();
      if (d.state === 'stop') s.delete(d.event); else s.add(d.event);
      for (const t of tiles) if (t.cam === d.camera) paint(t);
    });
    const onKey = (e) => { if (e.key === 'Escape' && big && !document.fullscreenElement) enlarge(null); };
    document.addEventListener('keydown', onKey);

    build();
    connect();
    return () => {
      closed = true;
      if (ptzStop) ptzStop();
      offStatus(); offEvent();
      document.removeEventListener('keydown', onKey);
      if (ws) ws.close();
      for (const t of tiles) t.player.reset();
    };
  }

  VG.page({ id: 'live', title: 'Live', icon: 'cctv', order: 10, perm: 'live', render });
})();
