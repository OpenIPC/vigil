// SPDX-License-Identifier: GPL-3.0-or-later
// live.js: the live view (docs/web.md "Live video"). A grid of 1, 4, 9 or
// 16, 25 or 36 tiles, the cameras' sub-streams in it and the main stream of the one
// enlarged; each tile a <video> fed with Media Source Extensions from one
// WebSocket (/live) that carries every tile's fMP4 as the camera sends it.
// Names, state, recording and the cameras' events come from the status
// and event messages of /api/v1/ws (app.js). Talking to a camera: the
// microphone through an AudioWorklet (talk-worklet.js) to the channel's
// talk WebSocket (docs/web.md "Talk").
'use strict';
(function () {
  const { h, icon } = VG;
  const EVENTS = {
    motion: T('Motion'), human: T('Person'), face: T('Face'), vehicle: T('Vehicle'), line_crossing: T('Line crossed'),
    intrusion: T('Intrusion'), video_loss: T('Video loss'), tamper: T('Tampering'), alarm_input: T('Alarm input'), other: T('Event'),
    animal: T('Animal'), loitering: T('Loitering'),
  };
  const STATES = {
    empty: T('No camera'), disabled: T('Disabled'), connecting: T('Connecting…'), offline: T('Offline'), no_video: T('No video'),
    auth: T('The camera refused the user or the password'), codec: T('Neither H.264 nor H.265'), live: '',
  };
  const LAYOUTS = [1, 4, 9, 10, 16, 25, 36];
  // The user's own views (views[], VG.views) are layouts too, by name:
  // 'view:Front'.
  const VIEW = 'view:';
  const isView = (l) => typeof l === 'string';
  // An analog input's format, a moment in the middle of its tile when its
  // signal comes or its format changes (the status' signal_seq moves), as
  // on the recorder's screen; per camera, kept across visits to the page.
  const FMT_SHOW_MS = 3000;
  const fmtSeen = {};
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

  // H.265 in software, for a browser whose own decoder will not take it
  // (Chrome on Linux, Firefox): OpenIPC's hevc-wasm (libde265 built for
  // WebAssembly, third_party/hevc-wasm), built into vigild and served from
  // the recorder, so it works on a network with no way out. Its worker
  // decodes the same fMP4 this page gets and paints a <canvas> through
  // WebGL; nothing frame-sized crosses a thread. It needs no secure page
  // (an OffscreenCanvas, not WebCodecs), but costs the viewer's CPU: a
  // 1080p main stream is a few ms a picture, 4K much more.
  let hevcProbe = null;
  function hevcAvailable() {
    if (hevcProbe) return hevcProbe;
    const can = typeof Worker === 'function' && typeof WebAssembly === 'object' && typeof OffscreenCanvas === 'function' &&
      typeof HTMLCanvasElement.prototype.transferControlToOffscreen === 'function';
    hevcProbe = !can ? Promise.resolve(false)
      : fetch('/decoder-worker.js', { method: 'HEAD', cache: 'no-store', credentials: 'same-origin' }).then((r) => r.ok).catch(() => false);
    return hevcProbe;
  }
  VG.hevcAvailable = hevcAvailable;

  // One tile's software player: the worker in its feed mode, this page
  // handing it the init segment and the fragments as they come.
  const PENDING_MAX = 4 << 20;          // bytes a tile holds while its decoder loads
  class SoftPlayer {
    constructor(canvas, onState, onPlaying, onFail) {
      this.ready = false; this.pending = [];
      const fail = (why) => { onState(why); if (onFail) onFail(why); };
      this.w = new Worker('/decoder-worker.js', { type: 'module' });
      this.w.onmessage = (e) => {
        const m = e.data || {};
        if (m.type === 'feed') {
          this.ready = true;
          for (const [msg, tr] of this.pending) this.w.postMessage(msg, tr);
          this.pending = [];
        } else if (m.type === 'state' && m.state === 'playing') onPlaying();
        else if (m.type === 'state' && m.state === 'mjpeg') fail(T('The software H.265 decoder stopped ({0}).', m.detail || T('unknown')));
        else if (m.type === 'stats' && m.stats) {
          // on the canvas, for a look in the browser's tools (and the tests)
          canvas.dataset.frames = m.stats.frames;
          canvas.dataset.decodeMs = Math.round(m.stats.decodeMs || 0);
          canvas.dataset.dropped = m.stats.dropped;
        }
      };
      this.timer = setInterval(() => { if (this.ready) this.w.postMessage({ type: 'stats' }); }, 2000);
      this.w.onerror = () => fail(T('The software H.265 decoder did not start.'));
      const off = canvas.transferControlToOffscreen();
      this.w.postMessage({ type: 'start', feed: true, url: '', canvas: off }, [off]);
    }
    // The worker drops what comes before it said it takes the feed (it is
    // still loading the decoder): held here until then, PENDING_MAX bytes
    // at most a tile; past that the pictures held go (the init stays) and
    // the next keyframe starts again.
    send(msg, tr, bytes) {
      if (this.ready) { this.w.postMessage(msg, tr || []); return; }
      if (bytes && this.pendingBytes + bytes > PENDING_MAX) {
        this.pending = this.pending.filter(([m]) => m.kind !== 3);
        this.pendingBytes = 0;
        this.wantKey = true;
        return;
      }
      this.pending.push([msg, tr || []]);
      this.pendingBytes = (this.pendingBytes || 0) + (bytes || 0);
    }
    init(buf) { this.send({ type: 'reset' }); this.send({ type: 'msg', data: buf, kind: 2 }, [buf]); }
    media(buf, key) {
      if (this.wantKey && !key) return;
      this.wantKey = false;
      this.send({ type: 'msg', data: buf, kind: 3 }, [buf], buf.byteLength);
    }
    destroy() {
      clearInterval(this.timer);
      try { this.w.postMessage({ type: 'destroy' }); } catch (e) { /* gone */ }
      this.w.terminate();
    }
  }

  // One tile's player: an init segment, then fragments, appended in order.
  class Player {
    constructor(video, onState, onPlaying) {
      this.v = video; this.onState = onState; this.onPlaying = onPlaying || (() => {});
      this.q = []; this.bytes = 0; this.ms = null; this.soft = null; this.canvas = null;
    }
    track(m) {
      this.reset();
      this.mime = 'video/mp4; codecs="' + m.codecs + '"';
      const MS = window.MediaSource || window.ManagedMediaSource;
      if (m.codec === 'h265' && this.softOk && !(MS && MS.isTypeSupported(this.mime))) {
        // A canvas each time: one handed to a worker cannot be taken back.
        this.canvas = document.createElement('canvas');
        this.canvas.className = 'soft';
        this.v.parentNode.insertBefore(this.canvas, this.v);
        this.v.classList.add('hidden');
        this.soft = new SoftPlayer(this.canvas, this.onState, this.onPlaying, this.onSoftFail);
        return;
      }
      if (!MS || !MS.isTypeSupported(this.mime)) {
        this.onState(T('This browser cannot play {0}.', m.codec === 'h265' ? 'H.265' : m.codecs));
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
        } catch (e) { this.onState(T('The player refused this stream: {0}', e.message)); return; }
        this.pump();
      }, { once: true });
    }
    init(buf) {
      if (this.soft) { this.soft.init(buf); return; }
      this.initBuf = buf; this.q = []; this.bytes = 0; this.wantKey = false; this.pump();
    }
    media(buf, key) {
      if (this.soft) { this.soft.media(buf, key); return; }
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
        if (e.name === 'QuotaExceededError') { this.q = []; this.bytes = 0; this.wantKey = true; this.trim(0); } else this.onState(T('The player stopped: {0}', e.message));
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
      if (this.soft) { this.soft.destroy(); this.soft = null; }
      if (this.canvas) { this.canvas.remove(); this.canvas = null; this.v.classList.remove('hidden'); }
      this.q = []; this.bytes = 0; this.initBuf = null; this.sb = null;
      if (this.ms && this.ms.readyState === 'open') { try { this.ms.endOfStream(); } catch (e) { /* closed */ } }
      this.ms = null;
      if (this.v.getAttribute('src')) { this.v.removeAttribute('src'); this.v.load(); }
    }
  }

  VG.SoftPlayer = SoftPlayer;     // playback.js plays recordings with it too

  // One camera's sub-stream (its main one where it has none) in `box`, for
  // a page that is about that camera; what is wrong said over it. Returns
  // how to stop.
  VG.liveOne = function (box, cam) {
    const video = h('video', { muted: true, autoplay: true, playsInline: true }), why = h('span.why', T('Connecting…'));
    video.muted = true;
    box.appendChild(video);
    box.appendChild(why);
    let ws = null, over = false, timer = null, retry = 0;
    // The shape its tile has in Live.
    const shape = () => VG.aspectCam(box, ((VG.status && VG.status.channels) || []).find((c) => c.camera === cam) || {});
    const unstatus = VG.on('status', shape);
    shape();
    const say = (t) => { why.textContent = t || ''; why.classList.toggle('hidden', !t); };
    const codecs = playable(), player = new Player(video, say, () => say(''));
    const play = () => { if (ws && ws.readyState === 1) ws.send(JSON.stringify({ t: 'play', codecs, tiles: [{ id: 0, camera: cam, stream: 'sub' }] })); };
    video.addEventListener('playing', () => say(''));
    const h265 = (on) => {
      const i = codecs.indexOf('h265');
      if (on === (i >= 0)) return;
      if (on) codecs.push('h265'); else codecs.splice(i, 1);
      player.softOk = on;
      play();
    };
    player.onSoftFail = () => { player.reset(); h265(false); };
    if (codecs.indexOf('h265') < 0) hevcAvailable().then((yes) => { if (yes && !over) h265(true); });
    function connect() {
      let hello = false;
      ws = new WebSocket((location.protocol === 'https:' ? 'wss://' : 'ws://') + location.host + '/live');
      ws.binaryType = 'arraybuffer';
      ws.onmessage = (e) => {
        if (typeof e.data !== 'string') {
          const d = new Uint8Array(e.data, 0, 8), body = e.data.slice(8);
          if (d[0] === 0x49) player.init(body); else player.media(body, d[2] & 1);
          return;
        }
        let m;
        try { m = T.data(JSON.parse(e.data)); } catch (err) { return; }
        if (m.type === 'hello') { hello = true; retry = 0; play(); }
        else if (m.type === 'track') player.track(m);
        else if (m.type === 'error') { player.reset(); say(m.message); }
      };
      ws.onclose = () => {
        ws = null;
        if (over) return;
        player.reset();
        say(hello ? T('Reconnecting…') : T('No video connection'));
        timer = setTimeout(connect, 1000 * Math.min(15, 1 << Math.min(retry++, 4)));
      };
    }
    connect();
    return () => {
      over = true;
      clearTimeout(timer);
      if (ws) ws.close();
      unstatus();
      VG.aspectForget(box);
      player.reset();
      video.remove();
      why.remove();
    };
  };

  // ---- talking to a camera --------------------------------------------------------------
  // One talk at a time from this page: the microphone (getUserMedia, which
  // browsers give only to a secure page: https, or http on localhost), 20 ms
  // blocks of 16-bit PCM at the AudioContext's rate (16 kHz where the
  // browser resamples the microphone for us, else its own) to
  // /api/v1/channels/N/talk, each with a 4-byte header (rate, 0). The
  // server says connecting, talking, ended or refused (busy: who talks).
  const TALK_RATE = 16000;
  function micWhy(e) {
    if (!window.isSecureContext) {
      return T('The browser gives the microphone only to a secure page: this one is {0}. Open the recorder over https, or as http://localhost (an SSH tunnel), to talk.', location.origin);
    }
    if (!navigator.mediaDevices || !navigator.mediaDevices.getUserMedia) return T('This browser has no microphone access.');
    if (!e) return '';
    if (e.name === 'NotAllowedError' || e.name === 'SecurityError') return T('The microphone was refused: allow it in the browser\'s settings for this site.');
    if (e.name === 'NotFoundError' || e.name === 'OverconstrainedError') return T('No microphone found.');
    if (e.name === 'NotReadableError') return T('The microphone is in use or not working.');
    return T('The microphone: {0}', e.message || e.name);
  }
  VG.micWhy = micWhy;

  class Talk {
    constructor(cam, onState) { this.cam = cam; this.onState = onState; this.state = 'starting'; this.level = 0; }
    async start() {
      const why = micWhy();
      if (why) return this.fail(why);
      this.ws = new WebSocket((location.protocol === 'https:' ? 'wss://' : 'ws://') + location.host + '/api/v1/channels/' + this.cam + '/talk');
      this.ws.binaryType = 'arraybuffer';
      this.ws.onmessage = (e) => {
        let m;
        try { m = T.data(JSON.parse(e.data)); } catch (err) { return; }
        if (m.state === 'refused' || m.state === 'ended') {
          const busy = m.owner ? T('CAM{0}: {1} is talking to this camera.', this.cam, m.owner) : '';
          this.fail(busy || ('CAM' + this.cam + ': ' + (m.error || m.state)), m.state === 'ended' && !m.error);
        } else {
          this.state = m.state;
          this.codec = m.codec || '';
          this.backend = m.backend || '';
          this.onState(this);
        }
      };
      this.ws.onclose = (e) => {
        if (this.state === 'done' || this.state === 'failed') return;
        this.fail(e.code === 1006 && this.state === 'starting'
          ? T('CAM{0}: the recorder refused the talk (no talk permission?)', this.cam) : T('CAM{0}: the talk connection closed', this.cam));
      };
      try {
        this.stream = await navigator.mediaDevices.getUserMedia({ audio: { channelCount: 1, echoCancellation: true, noiseSuppression: true, autoGainControl: true } });
      } catch (e) { return this.fail(micWhy(e)); }
      if (this.state === 'done' || this.state === 'failed') return this.stop();
      try {
        // Firefox will not connect a microphone to a context at another
        // rate than the device's: then the device's, resampled by vigild.
        try {
          this.ctx = new AudioContext({ sampleRate: TALK_RATE });
          this.src = this.ctx.createMediaStreamSource(this.stream);
        } catch (e) {
          if (this.ctx) this.ctx.close();
          this.ctx = new AudioContext();
          this.src = this.ctx.createMediaStreamSource(this.stream);
        }
        await this.ctx.audioWorklet.addModule('/talk-worklet.js');
        if (this.state === 'done' || this.state === 'failed') return this.stop();
        this.node = new AudioWorkletNode(this.ctx, 'vigil-talk');
        const rate = this.ctx.sampleRate;
        this.node.port.onmessage = (e) => {
          this.level = e.data.level;
          if (!this.ws || this.ws.readyState !== 1) return;
          const pcm = new Uint8Array(e.data.pcm), msg = new Uint8Array(4 + pcm.length);
          new DataView(msg.buffer).setUint16(0, rate, true);
          msg.set(pcm, 4);
          this.ws.send(msg.buffer);
          this.onState(this);
        };
        this.src.connect(this.node);
        if (this.ctx.state === 'suspended') await this.ctx.resume();
      } catch (e) { return this.fail(T('The microphone could not start: {0}', e.message || e.name)); }
      return true;
    }
    fail(why, quiet) {
      if (this.state === 'failed' || this.state === 'done') return false;
      this.state = 'failed';
      this.error = quiet ? '' : why;
      this.stop();
      return false;
    }
    // Let go: the microphone off; the WebSocket closes once what was
    // said has gone, and vigild sends the camera what it queued.
    stop() {
      if (this.state !== 'failed') this.state = 'done';
      if (this.node) { this.node.port.onmessage = null; try { this.src.disconnect(); } catch (e) { /* gone */ } }
      if (this.stream) this.stream.getTracks().forEach((t) => t.stop());
      if (this.ctx) this.ctx.close().catch(() => {});
      this.node = this.src = this.stream = this.ctx = null;
      const ws = this.ws;
      this.ws = null;
      if (ws) {
        const close = () => { if (ws.readyState <= 1 && ws.bufferedAmount) setTimeout(close, 50); else ws.close(); };
        if (ws.readyState === 0) ws.onopen = () => ws.close(); else close();
      }
      this.onState(this);
    }
  }


  // ---- a camera's sound (WebSocket /api/v1/channels/N/audio) -----------------------------
  // G.711 decoded here; AAC and Opus by the browser's WebCodecs where it has
  // them (a secure context only: over plain HTTP the browser withholds it).
  // Played as it comes (live, not lined up with the pictures). The G.711
  // tables are ITU-T G.711's expansion of A-law and mu-law (its reference
  // decoder's alaw2linear and ulaw2linear), scaled to [-1, 1).
  const G711 = (() => {
    const a = new Float32Array(256), u = new Float32Array(256);
    for (let i = 0; i < 256; ++i) {
      let x = i ^ 0x55, t = (x & 0x0f) << 4, seg = (x & 0x70) >> 4;   // A-law
      t = seg === 0 ? t + 8 : seg === 1 ? t + 0x108 : (t + 0x108) << (seg - 1);
      a[i] = ((x & 0x80) ? t : -t) / 32768;
      x = ~i & 0xff;                                                       // mu-law
      let v = (((x & 0x0f) << 3) + 0x84) << ((x & 0x70) >> 4);
      u[i] = ((x & 0x80) ? 0x84 - v : v - 0x84) / 32768;
    }
    return { pcma: a, pcmu: u };
  })();

  class Listener {
    constructor(cam, onState) { this.cam = cam; this.onState = onState; this.next = 0; this.n = 0; this.queued = new Set(); }
    start() {
      this.ctx = new (window.AudioContext || window.webkitAudioContext)();
      this.ws = new WebSocket((location.protocol === 'https:' ? 'wss://' : 'ws://') + location.host + '/api/v1/channels/' + this.cam + '/audio');
      this.ws.binaryType = 'arraybuffer';
      this.ws.onmessage = (e) => {
        this.heard = true;
        if (typeof e.data === 'string') this.said(T.data(JSON.parse(e.data)));
        else this.frame(new Uint8Array(e.data));
      };
      // closed before a word: refused (no permission, busy); after: ended
      this.ws.onclose = () => { if (this.ws) this.onState(this.heard ? 'ended' : 'refused'); };
    }
    said(m) {
      if (m.state === 'none') { this.onState('none'); return; }
      if (m.state === 'busy') { this.onState('busy'); return; }
      if (m.state === 'gap') {                                  // frames dropped: what is queued is stale
        this.restart();
        if (this.dec && this.fmt) this.said(this.fmt);          // the decoder's pending work too
        return;
      }
      if (m.state !== 'audio') return;
      this.fmt = m;
      if (this.dec) { try { this.dec.close(); } catch (e) { /* closed */ } this.dec = null; }
      if (m.codec === 'aac' || m.codec === 'opus') {
        if (!window.AudioDecoder) { this.onState(window.isSecureContext ? 'codec' : 'insecure'); return; }
        const cfg = { codec: m.codec === 'opus' ? 'opus' : 'mp4a.40.' + (m.config ? (parseInt(m.config.slice(0, 2), 16) >> 3) : 2),
                      sampleRate: m.rate, numberOfChannels: m.channels };
        if (m.config) cfg.description = new Uint8Array(m.config.match(/../g).map((x) => parseInt(x, 16)));
        this.dec = new AudioDecoder({ output: (d) => this.pcm(d), error: () => this.onState('codec') });
        try { this.dec.configure(cfg); } catch (e) { this.onState('codec'); return; }
      }
      this.onState('playing');
    }
    frame(b) {
      const f = this.fmt;
      if (!f) return;
      if (f.codec === 'pcma' || f.codec === 'pcmu') {
        const t = G711[f.codec], ch = f.channels || 1, n = Math.floor(b.length / ch);
        const buf = this.ctx.createBuffer(ch, n, f.rate);
        for (let c = 0; c < ch; ++c) {
          const o = buf.getChannelData(c);
          for (let i = 0; i < n; ++i) o[i] = t[b[i * ch + c]];
        }
        this.play(buf);
      } else if (this.dec && this.dec.state === 'configured') {
        this.dec.decode(new EncodedAudioChunk({ type: 'key', timestamp: this.n++ * 1000, data: b }));
      }
    }
    pcm(d) {
      const buf = this.ctx.createBuffer(d.numberOfChannels, d.numberOfFrames, d.sampleRate);
      for (let c = 0; c < d.numberOfChannels; ++c) d.copyTo(buf.getChannelData(c), { planeIndex: c, format: 'f32-planar' });
      d.close();
      this.play(buf);
    }
    // What is scheduled and not yet played, dropped: the next frame starts
    // the sound again a little ahead of now.
    restart() {
      for (const s of this.queued) { try { s.stop(); } catch (e) { /* not started */ } }
      this.queued.clear();
      this.next = 0;
    }
    play(buf) {
      const now = this.ctx.currentTime;
      // a little ahead; too far behind (a stall) or ahead (a burst after
      // one): start again, the stale sound not played over the new
      if (this.next > now + 0.6) this.restart();
      if (this.next < now + 0.02) this.next = now + 0.12;
      const s = this.ctx.createBufferSource();
      s.buffer = buf;
      s.connect(this.ctx.destination);
      s.onended = () => this.queued.delete(s);
      this.queued.add(s);
      s.start(this.next);
      this.next += buf.duration;
    }
    stop() {
      const ws = this.ws;
      this.ws = null;
      if (ws) ws.close();
      if (this.dec) { try { this.dec.close(); } catch (e) { /* closed */ } }
      this.queued.clear();
      if (this.ctx) this.ctx.close().catch(() => {});
    }
  }

  // A layout's windows on its grid (the screen's ui_layout.c): [column,
  // row, columns, rows] each; 10 is 2+8, two 2 x 2 across the top of a
  // 4 x 4 grid and two rows of four under them, the others n x n.
  function cellsOf(layout) {
    if (isView(layout)) {
      const v = VG.views.find(layout.slice(VIEW.length));
      return { side: VG.views.GRID, cells: v.t.map((t) => t.slice(0, 4)) };
    }
    if (layout === 10) {
      const c = [[0, 0, 2, 2], [2, 0, 2, 2]];
      for (let i = 0; i < 8; ++i) c.push([i % 4, 2 + Math.floor(i / 4), 1, 1]);
      return { side: 4, cells: c };
    }
    const n = Math.round(Math.sqrt(layout)), c = [];
    for (let i = 0; i < layout; ++i) c.push([i % n, Math.floor(i / n), 1, 1]);
    return { side: n, cells: c };
  }
  // A layout's button: its windows drawn on its grid.
  function splitIcon(layout) {
    const NS = 'http://www.w3.org/2000/svg', s = document.createElementNS(NS, 'svg');
    s.setAttribute('viewBox', '0 0 24 24');
    s.setAttribute('class', 'icon');
    if (isView(layout)) return VG.views.icon(VG.views.find(layout.slice(VIEW.length)));
    const { side, cells } = cellsOf(layout), gap = 1.5, w = (20 - gap * (side - 1)) / side;
    for (const [x, y, cw, ch] of cells) {
      const r = document.createElementNS(NS, 'rect');
      r.setAttribute('x', 2 + x * (w + gap));
      r.setAttribute('y', 2 + y * (w + gap));
      r.setAttribute('width', cw * w + (cw - 1) * gap);
      r.setAttribute('height', ch * w + (ch - 1) * gap);
      r.setAttribute('rx', side > 3 ? 0.5 : 1);
      r.setAttribute('fill', 'currentColor');
      r.setAttribute('stroke', 'none');
      s.appendChild(r);
    }
    return s;
  }

  function render(el) {
    let layout = VG.load('layout', 4), page = VG.load('page', 0), big = null;
    if (LAYOUTS.indexOf(layout) < 0 && !(isView(layout) && VG.views.find(layout.slice(VIEW.length)))) {
      if (!isView(layout)) layout = 4;
    }
    // a view chosen before is read anew first: it may have changed
    const later = isView(layout) ? layout : null;
    if (later) layout = 4;
    const codecs = playable();
    let soft = false;          // H.265 decoded in software here (hevcAvailable)
    const ev = {};             // camera -> Set of events held now
    const tiles = [];          // shown: {el, video, player, cam, ...}
    let ws = null, retry = 0, closed = false, liveMsg = T('Connecting…'), builtCount = 0, ptzStop = null;
    let talk = null;           // the one talk going on from this page
    let listen = null;         // the one tile heard from this page ({t, l})
    const talkCaps = {};       // camera -> GET .../talk's answer
    const noPtz = new Set();   // the cameras that said they have no PTZ (GET .../ptz)

    const grid = h('div.grid');
    // the screen's bar (ui_live.c): the layouts, each drawn as its grid, the pages
    const lbtn = LAYOUTS.map((n) => h('button.split', { title: n === 1 ? T('One camera') : T('{0} cameras', n), dataset: { layout: String(n) }, on: { click: () => setLayout(n) } },
      splitIcon(n)));
    const vbtn = h('span.views');
    function viewButtons() {
      vbtn.textContent = '';
      for (const v of VG.views.list) {
        const l = VIEW + v.name;
        vbtn.appendChild(h('button.split', { title: v.name, dataset: { layout: l }, on: { click: () => setLayout(l) } }, splitIcon(l)));
      }
      mark();
    }
    // 5x5 and 6x6 only where the recorder has the cameras for them
    const fits = (n) => n <= 16 || count() > LAYOUTS[LAYOUTS.indexOf(n) - 1] || n === layout;
    function mark() {
      for (const b of tools.querySelectorAll('button.split')) {
        b.classList.toggle('on', !big && b.dataset.layout === String(layout));
        const n = Number(b.dataset.layout);     // a view's is not a number
        b.classList.toggle('hidden', n > 0 && !fits(n));
      }
    }
    const prev = h('button', { title: T('Previous cameras'), on: { click: () => setPage(page - 1) } }, icon('back'));
    const next = h('button', { title: T('Next cameras'), on: { click: () => setPage(page + 1) } }, icon('next'));
    const which = h('span.which');
    const backBtn = h('button.hidden', { on: { click: () => enlarge(null) } }, icon('back'), T(' All cameras'));
    // H.265 here: the browser's own decoder (HW), the software one (SW), or none
    // HW only where the browser says its decoding is power-efficient (its
    // hardware); its own software decoder is SW too
    const note = h('span.muted', { title: T('How this browser decodes H.265') }, codecs.indexOf('h265') < 0 ? T('H.265 off') : 'H.265');
    if (codecs.indexOf('h265') >= 0) {
      const mc = navigator.mediaCapabilities;
      const ask = mc && mc.decodingInfo ? mc.decodingInfo({ type: 'media-source', video: { contentType: 'video/mp4; codecs="hvc1.1.6.L120.B0"',
        width: 1920, height: 1080, bitrate: 4000000, framerate: 25 } }) : Promise.resolve(null);
      ask.then((r) => {
        note.textContent = r && r.powerEfficient ? T('H.265 HW') : T('H.265 SW');
        note.title = r && r.powerEfficient ? T('H.265 decoded by this computer\'s hardware') : T('H.265 decoded by the browser in software (uses its CPU)');
      }).catch(() => { note.textContent = T('H.265 SW'); });
    }
    const tools = h('div.tools', backBtn, lbtn, vbtn, h('span.sep'), prev, which, next, h('span.sp'), note);
    const body = h('div.lbody', grid);
    const root = h('div.live', tools, body);
    el.appendChild(root);
    // The AI events beside the tiles (ai.js), as this browser had them.
    let feed = null;
    function feedShow(on) {
      if (feed) { feed.stop(); feed = null; }
      if (on && VG.can('playback')) { feed = VG.aiFeed(() => feedSet(false)); body.appendChild(feed.el); }
    }
    function feedSet(on) { VG.store('ai_events', on); feedShow(on); }
    feedShow(VG.load('ai_events', false));

    function channels() { return (VG.status && VG.status.channels) || []; }
    function count() {
      const s = VG.status;
      return Math.max(channels().length, s && s.platform ? s.platform.max_channels || 0 : 0, 1);
    }
    // The cameras on page p, a window's own on every one (ui_view_channels).
    function onPage(p) {
      if (big) return [big];
      if (isView(layout)) return VG.views.cameras(VG.views.find(layout.slice(VIEW.length)), p, count());
      return Array.from({ length: layout }, (x, i) => (p * layout + i < count() ? p * layout + i + 1 : 0));
    }
    function pages() {
      return isView(layout) ? VG.views.pages(VG.views.find(layout.slice(VIEW.length)), count()) : Math.max(1, Math.ceil(count() / layout));
    }
    function setLayout(n) { layout = n; page = 0; VG.store('layout', n); big = null; build(); }
    function setPage(p) { page = (p + pages()) % pages(); VG.store('page', page); build(); }
    function enlarge(cam) {
      big = cam;
      build();
    }

    function chan(cam) { return channels()[cam - 1] || { camera: cam, status: 'empty', name: '' }; }
    function wanted(c) { return c.status !== 'empty' && c.status !== 'disabled'; }
    // An analog input never connects (the screen's analog_state, ui_live.c):
    // a camera's signal on it, nothing over its picture (1: 'No video', 0:
    // nothing); where the platform cannot tell, its video arriving says.
    // -1: not for this rule (an IP camera; disabled, an error).
    function analogState(c) {
      if (c.kind !== 'analog' || ['connecting', 'no_video', 'live'].indexOf(c.status) < 0) return -1;
      return VG.sigStatus(c, c.status) === 'no_video' ? 1 : 0;
    }

    const TOUCH_SHOW_MS = 4000;
    const coarse = matchMedia('(hover: none) and (pointer: coarse)');
    function makeTile(cam) {
      const video = h('video', { muted: true, autoplay: true, playsInline: true });
      video.muted = true;
      const t = {
        cam, video, name: h('div.name'), icons: h('div.icons'), msg: h('div.msg'), fmt: h('div.fmt.hidden'), info: h('div.info'),
        stream: big ? 'main' : 'sub', playing: false, why: '',
      };
      const fs = h('button', { title: T('Full screen'), on: { click: (e) => { e.stopPropagation(); fullscreen(cam); } } }, icon('full'));
      const en = h('button', { title: big ? T('All cameras') : T('Enlarge (main stream)'), on: { click: (e) => { e.stopPropagation(); enlarge(big ? null : cam); } } }, icon(big ? 'back' : 'expand'));
      const sn = h('button', { title: T('Snapshot (a JPEG from the camera, or the recorder\'s picture)'), on: { click: (e) => { e.stopPropagation(); snapshot(cam); } } }, icon('camera'));
      t.mic = VG.can('talk') ? micButton(t) : null;
      // PTZ on the enlarged (or full-screen) tile, its pad only when asked.
      // its sound, one tile at a time, as on the recorder's screen
      const au = h('button.au', { title: T('Sound'), on: { click: (e) => { e.stopPropagation(); listenToggle(t); } } }, icon('volume'));
      const pz = t.pz = big && VG.can('ptz') && !VG.lacks(cam, 'ptz')
        ? h('button', { title: T('PTZ: pan, tilt, zoom'), on: { click: (e) => { e.stopPropagation(); ptzToggle(t); } } }, icon('ptz'))
        : null;
      // Quick playback, as the tile toolbar's: the camera's last five
      // minutes, here in Playback (the browser's player is the page's).
      const qp = VG.can('playback') ? h('button', { title: T('Quick playback: the last five minutes'), on: { click: (e) => {
        e.stopPropagation(); VG.go('#/playback/' + cam + '/' + (Math.floor(Date.now() / 1000) - 300)); } } }, icon('play')) : null;
      t.talkBar = h('div.talkbar.hidden', h('span.lbl'), h('span.meter', h('i')));
      t.sig = h('select.sig.hidden', { title: T('The kind of signal this input takes') });
      t.add = VG.can('cameras') ? h('button.add.hidden', { type: 'button', title: T('Add camera'), on: { click: (e) => {
        e.stopPropagation(); VG.go('#/settings/camera/channels/add/' + cam); } } }, icon('plus'), T(' Add camera')) : null;
      t.el = h('div.tile', { tabindex: '0', dataset: { cam: String(cam) } }, video, t.msg, t.fmt, h('div.nameline', t.name, t.sig), t.icons, t.info, t.talkBar, t.add,
        h('div.btns', au, t.mic, pz, qp, sn, en, fs));
      t.el.addEventListener('contextmenu', (e) => { e.preventDefault(); ctxMenu(e, t); });
      t.au = au;
      t.el.addEventListener('dblclick', () => enlarge(big ? null : cam));
      // digital zoom, as the screen's; on a touch screen one camera only
      // (in a split a pinch is neither the tile's nor the page's)
      t.zoom = VG.zoomable(t.el, { allowed: () => !!t.cam && (!coarse.matches || grid.classList.contains('one')) });
      // A touch screen has no pointer resting on a tile: a tap shows the
      // toolbar for a few seconds, and only on one camera (in a split it
      // stays hidden: a double tap enlarges the camera first).
      t.el.addEventListener('pointerdown', (e) => {
        if (e.pointerType !== 'touch' || !grid.classList.contains('one')) return;
        t.el.classList.add('touched');
        clearTimeout(t.touchT);
        t.touchT = setTimeout(() => t.el.classList.remove('touched'), TOUCH_SHOW_MS);
      });
      t.player = new Player(video, (why) => { t.why = why; paint(t); }, () => { t.playing = true; t.why = ''; paint(t); });
      t.player.softOk = soft;
      t.player.onSoftFail = softFailed;
      video.addEventListener('playing', () => { t.playing = true; t.why = ''; paint(t); });
      video.addEventListener('waiting', () => { /* a late picture: the next one comes */ });
      return t;
    }

    function paint(t) {
      const c = chan(t.cam);
      VG.aspectCam(t.el, c);
      t.name.textContent = c.name || c.title || ('CAM' + t.cam);
      t.name.classList.toggle('hidden', !!c.own_name);      // Display > OSD's Auto: the camera draws its own
      t.icons.textContent = '';
      // Its pictures keep coming late (the status' slow_link), or this
      // browser keeps falling behind (the stats' keys_only): an icon, no text.
      if (c.status === 'live' && (c.slow_link || t.behind)) t.icons.appendChild(h('span.ev', icon('slow_link', c.slow_link ? T('Slow camera link') : T('Slow connection to this browser'))));
      if (c.recording) t.icons.appendChild(h('span.rec', icon('rec', T('Recording'))));
      const held = ev[t.cam] || new Set(c.events || []);
      for (const e of held) t.icons.appendChild(h('span.ev', icon(e in EVENTS ? e : 'other', EVENTS[e] || e)));
      t.el.classList.toggle('alarm', held.size > 0);
      t.el.classList.toggle('empty', c.status === 'empty');
      if (t.add) t.add.classList.toggle('hidden', c.status !== 'empty' || c.kind === 'analog');
      sigPlate(t, c);
      let m = '';
      const an = analogState(c);
      if (!wanted(c)) m = STATES[c.status];
      else if (t.why) m = t.why;
      else if (an >= 0) m = an ? STATES.no_video : '';
      else if (c.status !== 'live' && !t.playing) m = c.status === 'error' ? c.state : (STATES[c.status] || c.state || '');
      else if (!t.playing) m = liveMsg;
      t.msg.textContent = m;
      t.msg.classList.toggle('hidden', !m);
      // as the screen colours it: on the way orange, lost red
      t.msg.classList.toggle('warn', !t.why && an < 0 && c.status === 'connecting');
      t.msg.classList.toggle('bad', !t.why && (an === 1 || (an < 0 && (c.status === 'error' || c.status === 'offline' ||
        c.status === 'no_video' || c.status === 'auth'))));
      fmtPaint(t, c, !!m);
      // the software decoder's canvas, when it plays, in the video's place
      t.video.classList.toggle('hidden', !wanted(c) || !!t.player.soft);
      if (t.player.canvas) t.player.canvas.classList.toggle('hidden', !wanted(c));
    }

    // The format's moment (FMT_SHOW_MS), while the tile says nothing else.
    function fmtPaint(t, c, said) {
      const f = fmtSeen[t.cam] || (fmtSeen[t.cam] = { seq: 0, on: false, at: 0 });
      const seq = c.signal_seq || 0;
      if (seq !== f.seq) {
        f.seq = seq;
        f.on = c.kind === 'analog' && c.signal === true && !!c.signal_label;
        f.at = Date.now();
      }
      const left = FMT_SHOW_MS - (Date.now() - f.at);
      const on = f.on && c.signal === true && left > 0 && !said;
      t.fmt.textContent = on ? c.signal_label : '';
      t.fmt.classList.toggle('hidden', !on);
      clearTimeout(t.fmtT);
      if (on) t.fmtT = setTimeout(() => paint(t), left + 20);
    }

    // The tile's microphone: held, it talks while held; a short click
    // talks until the next click (or Esc, or leaving the view).
    function micButton(t) {
      const b = h('button.mic.hidden', { type: 'button', title: T('Talk to the camera: hold, or click to start and click again to stop') }, icon('mic'));
      let downAt = 0, latched = false;
      b.addEventListener('pointerdown', (e) => {
        if (e.button) return;
        e.preventDefault(); e.stopPropagation();
        if (talk && talk.cam === t.cam && latched) { latched = false; talkStop(); downAt = 0; return; }
        downAt = Date.now();
        talkStart(t);
        try { b.setPointerCapture(e.pointerId); } catch (err) { /* old browser */ }
      });
      const up = (e) => {
        if (!downAt) return;
        e.stopPropagation();
        const held = Date.now() - downAt;
        downAt = 0;
        if (held < 300 && e.type === 'pointerup' && talk && talk.cam === t.cam) { latched = true; return; }
        latched = false;
        talkStop();
      };
      for (const ev of ['pointerup', 'pointercancel', 'lostpointercapture']) b.addEventListener(ev, up);
      b.addEventListener('click', (e) => e.stopPropagation());
      b.addEventListener('dblclick', (e) => e.stopPropagation());
      b.addEventListener('contextmenu', (e) => e.preventDefault());
      return b;
    }
    function talkStart(t) {
      if (talk) talk.stop();
      const c = talkCaps[t.cam];
      if (c && c.supported === false) { VG.toast('CAM' + t.cam + ': ' + (c.error || T('this camera has no talk')), 'bad'); return; }
      if (c && c.busy) { VG.toast(T('CAM{0}: {1} is talking to this camera.', t.cam, c.owner), 'bad'); return; }
      talk = new Talk(t.cam, (x) => talkPaint(x));
      talk.start();
    }
    function talkStop() { if (talk) { const x = talk; talk = null; x.stop(); } }
    function talkPaint(x) {
      const t = tiles.find((y) => y.cam === x.cam);
      if (x.state === 'failed' && x.error && !x.told) { x.told = true; VG.toast(x.error, 'bad'); }
      if (x.state === 'failed' || x.state === 'done') { if (talk === x) talk = null; }
      if (!t) return;
      const on = talk === x && x.state !== 'failed' && x.state !== 'done';
      t.el.classList.toggle('talking', on);
      if (t.mic) t.mic.classList.toggle('on', on);
      t.talkBar.classList.toggle('hidden', !on);
      t.talkBar.firstChild.textContent = x.state === 'talking' ? T('Talking to CAM{0}{1}', x.cam, x.codec ? ' (' + x.codec + ')' : '')
        : T('Connecting to CAM{0}…', x.cam);
      t.talkBar.lastChild.firstChild.style.width = Math.min(100, Math.round(Math.sqrt(x.level || 0) * 140)) + '%';
    }
    // The PTZ button goes when the camera says it has none.
    function ptzProbe(t) {
      if (!t.pz) return;
      t.pz.classList.toggle('hidden', noPtz.has(t.cam));
      VG.api('GET', '/channels/' + t.cam + '/ptz?wait=3000').then((r) => { if (r.ok) ptzSeen(t, r.data); });
    }
    function ptzSeen(t, d) {
      const none = d.state === 'none' || d.state === 'off';
      noPtz[none ? 'add' : 'delete'](t.cam);
      if (t.pz) t.pz.classList.toggle('hidden', none);
    }

    // Which cameras take talk: the button shows where they may.
    function talkProbe(t) {
      if (!t.mic) return;
      // An analog input has no talk (Operation > Mode): not asked.
      if (VG.lacks(t.cam, 'talk')) { t.mic.classList.add('hidden'); return; }
      VG.api('GET', '/channels/' + t.cam + '/talk?wait=4000').then((r) => {
        if (!r.ok) return;
        talkCaps[t.cam] = r.data;
        const s = r.data.state;
        t.mic.classList.toggle('hidden', s === 'off' || s === 'none');
        if (s === 'ready' || s === 'error' || s === 'unknown' || s === 'probing')
          t.mic.title = T('Talk to CAM{0}{1}: hold, or click to start and click again to stop{2}', t.cam, r.data.codec ? ' (' + r.data.backend.toUpperCase() + ', ' + r.data.codec + ')' : '', micWhy() ? ' \u2014 ' + micWhy() : '');
      });
    }

    function build() {
      if (ptzStop) { ptzStop(); ptzStop = null; }
      talkStop();
      for (const t of tiles) { t.player.reset(); if (t.panelClose) t.panelClose(); VG.aspectForget(t.el); }
      tiles.length = 0;
      grid.textContent = '';
      builtCount = count();
      if (page >= pages()) page = 0;
      const cams = onPage(page), n = cams.length, lay = cellsOf(big ? 1 : layout);
      grid.classList.toggle('view', !big && isView(layout));        // what no window covers is black
      grid.classList.toggle('one', n === 1);        // one camera: a touch shows its tools (app.css)
      grid.style.gridTemplateColumns = 'repeat(' + lay.side + ', minmax(0, 1fr))';
      grid.style.gridTemplateRows = 'repeat(' + lay.side + ', minmax(0, 1fr))';
      for (let i = 0; i < n; ++i) {
        const cam = cams[i];
        const t = makeTile(cam);
        if (!cam) { t.el.classList.add('empty'); t.cam = 0; t.el.textContent = ''; }
        tiles.push(t);
        const [cx, cy, cw, chh] = lay.cells[i];
        t.el.style.gridColumn = `${cx + 1} / span ${cw}`;
        t.el.style.gridRow = `${cy + 1} / span ${chh}`;
        t.el.style.setProperty('--shape', `${cw * 16} / ${chh * 9}`);        // a phone's column of tiles (app.css)
        grid.appendChild(t.el);
        if (t.cam) { paint(t); if (wanted(chan(t.cam))) { talkProbe(t); ptzProbe(t); } }
      }
      mark();
      backBtn.classList.toggle('hidden', !big);
      const shown = cams.filter(Boolean), first = shown[0] || 1, last = shown[shown.length - 1] || 1;
      which.textContent = big ? T('CAM{0}, main stream', big) : (page + 1) + ' / ' + pages();
      which.title = big ? '' : T('Cameras {0}{1}', isView(layout) ? shown.join(', ') : first, !isView(layout) && last > first ? '–' + last : '');
      prev.disabled = next.disabled = !!big || pages() < 2;
      // the sound goes on in its camera's new tile, if it is still shown
      if (listen) {
        const nt = tiles.find((x) => x.cam === listen.t.cam);
        if (nt) { listen.t = nt; nt.au.classList.add('on'); } else listenStop();
      }
      play(true);
    }

    // A still of the camera, saved by the browser: the camera's own JPEG
    // when it has one, else the recorder's decoded picture.
    async function snapshot(cam) {
      const r = await VG.raw('GET', '/channels/' + cam + '/snapshot.jpg');
      if (!r || !r.ok) {
        let why = r ? T('HTTP {0}', r.status) : T('no answer');
        try { why = (await r.json()).error || why; } catch (e) { /* not JSON */ }
        VG.toast(T('CAM{0}: no snapshot: {1}', cam, why), 'bad');
        return;
      }
      VG.save(await r.blob(), `CAM${cam}_${VG.stamp()}.jpg`);
      VG.toast(T('CAM{0} snapshot ({1})', cam, r.headers.get('X-Vigil-Source') || T('saved')), 'ok');
    }

    // PTZ on the enlarged tile, for a camera that has it: hold a button to
    // move (the move is sent again while held: vigild stops one that is
    // not, after its timeout), let go to stop.
    function listenStop() {
      if (!listen) return;
      listen.l.stop();
      listen.t.au.classList.remove('on');
      listen = null;
    }
    function listenToggle(t) {
      const same = listen && listen.t === t;
      listenStop();
      if (same) return;
      const l = new Listener(t.cam, (s) => {
        if (!listen || listen.l !== l) return;
        const who = 'CAM' + t.cam + ': ';
        // no sound now: said once, still listening (it may come)
        if (s === 'none') { if (!l.toldNone) VG.toast(T('{0}no sound from the camera now', who), 'warn'); l.toldNone = true; }
        else if (s === 'playing') l.toldNone = false;
        else if (s === 'codec') { VG.toast(T('{0}this browser cannot play its sound ({1})', who, l.fmt ? l.fmt.codec : '?'), 'bad'); listenStop(); }
        else if (s === 'insecure') { VG.toast(T('{0}its sound ({1}) plays only over HTTPS in this browser', who, l.fmt.codec.toUpperCase()), 'bad'); listenStop(); }
        else if (s === 'refused') { VG.toast(T('{0}no sound: not allowed, or too many listening', who), 'bad'); listenStop(); }
        else if (s === 'busy') { VG.toast(T('{0}no sound: too many listening', who), 'bad'); listenStop(); }
        else if (s === 'ended') { VG.toast(T('{0}sound ended', who), 'warn'); listenStop(); }
      });
      listen = { t, l };
      t.au.classList.add('on');
      l.start();
    }

    // ---- the screen's context menu (ui_live.c), on a tile's right button ----
    let menuEl = null;
    const menuClose = () => { if (menuEl) { menuEl.remove(); menuEl = null; document.removeEventListener('mousedown', menuOut, true); } };
    const menuOut = (e) => { if (menuEl && !menuEl.contains(e.target)) menuClose(); };
    function ctxMenu(e, t) {
      menuClose();
      const cam = t.cam, c = cam ? chan(cam) : {};
      const item = (ic, label, fn, off) => h('button' + (off ? '.dim' : ''), { type: 'button', disabled: !!off, title: off || '', on: { click: () => { menuClose(); fn(); } } }, icon(ic), ' ' + label);
      const need = (p) => (VG.can(p) ? '' : T('Your group has no {0} permission', p));
      const items = [item('menu', T('Main menu'), () => VG.go('#/menu')),
        item('cctv', T('Channels'), () => VG.go('#/settings/camera/channels'), need('cameras')),
        item('play', T('Playback'), () => VG.go(cam && c.status !== 'empty' ? '#/playback/' + cam + '/' + (Math.floor(Date.now() / 1000) - 300) : '#/playback'), need('playback')),
        item('floppy', T('Record'), () => VG.go('#/settings/storage/basic'), need('storage'))];
      if (cam && c.status !== 'empty' && !VG.lacks(cam, 'ptz') && !noPtz.has(cam)) items.push(item('ptz', 'PTZ', () => { if (big !== cam) enlarge(cam); setTimeout(() => { const x = tiles.find((y) => y.cam === cam); if (x && !x.ptzPad) ptzToggle(x); }, 300); }, need('ptz')));
      if (cam && c.kind === 'analog' && !VG.lacks(cam, 'coax')) items.push(item('keyboard', T('UTC Control'), () => utcPanel(t), need('ptz')));
      if (cam && c.kind === 'analog' && !VG.lacks(cam, 'picture')) items.push(item('adjust', T('Color'), () => colorPanel(t), need('cameras')));
      const fe = item(feed ? 'check' : 'eye', T('AI events'), () => feedSet(!feed), need('playback'));
      fe.classList.toggle('on', !!feed);
      items.push(fe);
      items.push(item('display', T('Display'), () => VG.go('#/settings/display/output'), need('system')));
      const split = h('div.sub', LAYOUTS.filter(fits).map((n) => h('button', { type: 'button', on: { click: () => { menuClose(); setLayout(n); } } }, splitIcon(n), ' ' + (n === 1 ? T('One camera') : n === 10 ? T('10 cameras (2+8)') : T('{0} cameras', n)))),
        VG.views.list.map((v) => h('button', { type: 'button', on: { click: () => { menuClose(); setLayout(VIEW + v.name); } } }, splitIcon(VIEW + v.name), ' ' + v.name)),
        VG.can('system') ? h('button', { type: 'button', on: { click: () => { menuClose(); VG.go('#/settings/display/views/new'); } } }, icon('plus'), ' ' + T('New view...')) : null);
      items.push(h('div.split', h('button', { type: 'button' }, splitIcon(4), T(' Split ▸')), split));
      items.push(item('x', T('Exit'), () => VG.exit()));
      menuEl = h('div.ctxmenu', items);
      menuEl.style.left = Math.min(e.clientX, window.innerWidth - 240) + 'px';
      menuEl.style.top = Math.min(e.clientY, window.innerHeight - 380) + 'px';
      document.body.appendChild(menuEl);
      setTimeout(() => document.addEventListener('mousedown', menuOut, true), 0);
    }

    // The signal kind's plate beside an analog tile's name (AUTO, CVBS,
    // AHD, TVI, CVI): where its decoder chip can choose.
    function sigPlate(t, c) {
      if (!t.sig) return;
      const on = c.kind === 'analog' && c.status !== 'empty' && !VG.lacks(t.cam, 'signal');
      t.sig.classList.toggle('hidden', !on);
      if (!on || t.sigAsked) return;
      t.sigAsked = true;
      VG.api('GET', '/channels/' + t.cam + '/signal').then((r) => {
        if (!r.ok) { t.sig.classList.add('hidden'); return; }
        const d = r.data, kinds = ['auto'].concat(['cvbs', 'ahd', 'tvi', 'cvi'].filter((k) => (d.offered || []).includes(k) || d.signal === k));
        t.sig.textContent = '';
        for (const k of kinds) t.sig.appendChild(h('option', { value: k }, k.toUpperCase()));
        t.sig.value = d.signal || 'auto';
        t.sig.disabled = !VG.can('cameras');
        t.sig.onclick = (e) => e.stopPropagation();
        t.sig.onchange = async () => {
          const q = await VG.api('PUT', '/channels/' + t.cam + '/signal', { signal: t.sig.value });
          if (!q.ok) { VG.toast(T('Signal not saved: {0}', VG.why(q)), 'bad'); t.sig.value = d.signal || 'auto'; return; }
          d.signal = t.sig.value;
          if (t.sig.value !== 'auto' && !(d.offered || []).includes(t.sig.value)) VG.toast(t.sig.value === 'cvbs' ? T('CVBS needs D1 or 960H') : T('HD needs 720P or 1080'), 'bad');
        };
      });
    }

    // A panel over a tile (UTC Control, Color), closed by its Close or Esc.
    function tilePanel(t, title) {
      if (t.panelClose) t.panelClose();       // the one before, its Escape listener with it
      const body = h('div');
      const close = () => { if (t.panel === p) { t.panel = null; t.panelClose = null; } p.remove(); document.removeEventListener('keydown', key); };
      const key = (e) => { if (e.key === 'Escape') close(); };
      const p = h('div.tpanel', { on: { dblclick: (e) => e.stopPropagation(), click: (e) => e.stopPropagation(), contextmenu: (e) => e.stopPropagation() } },
        h('div.acts', h('b', title + ': CAM' + t.cam), h('span.sp'), h('button', { type: 'button', on: { click: close } }, T('Close'))), body);
      document.addEventListener('keydown', key);
      t.panel = p;
      t.panelClose = close;
      t.el.appendChild(p);
      return { body, close };
    }
    // UTC Control: the camera's own menu, lens and presets up the coax.
    async function utcPanel(t) {
      const cam = t.cam;
      const { body } = tilePanel(t, 'UTC');
      body.appendChild(h('p.muted', T('Up the coax to the camera: its own menu, lens and presets')));
      const st = h('p.muted');
      const r = await VG.api('GET', '/channels/' + cam + '/coax');
      if (!r.ok) { body.appendChild(h('p.st-warn', VG.why(r))); return; }
      const have = new Set(r.data.commands || []);
      if (!have.size) { body.appendChild(h('p.st-warn', T('No UTC control now: no camera signal, or its format has none'))); return; }
      const send = async (cmd) => {
        const q = await VG.api('POST', '/channels/' + cam + '/coax', { cmd });
        st.textContent = q.ok ? cmd + T(': sent') : 'UTC: ' + (q.status === 503 ? T('busy, try again') : VG.why(q));
      };
      const b = (cmd, label) => (have.has(cmd) ? h('button', { type: 'button', on: { click: () => send(cmd) } }, label) : null);
      body.append(h('div.utc', h('span'), b('up', T('Up')), h('span'), b('left', T('Left')), b('enter', T('Set')), b('right', T('Right')), h('span'), b('down', T('Down')), h('span')),
        h('div.acts', b('menu', T('Menu')), b('menu_close', T('Close')), b('stop', T('Stop'))),
        h('div.acts', b('zoom_tele', T('Zoom in')), b('zoom_wide', T('Zoom out')), b('focus_near', T('Focus near')), b('focus_far', T('Focus far')), b('iris_open', T('Iris open')), b('iris_close', T('Iris close'))),
        h('div.acts', b('preset1', T('Preset 1')), b('preset2', T('Preset 2')), b('preset3', T('Preset 3'))), st);
    }
    // Color: the picture in the recorder's decoder chip, for this input.
    async function colorPanel(t) {
      const cam = t.cam;
      const { body } = tilePanel(t, T('Color'));
      body.appendChild(h('p.muted', T('The picture in the recorder\'s decoder, for this input')));
      const r = await VG.api('GET', '/channels/' + cam + '/picture');
      if (!r.ok) { body.appendChild(h('p.st-warn', r.status === 404 ? T('Color: no adjustments for this channel') : VG.why(r))); return; }
      const d = r.data, F = [['brightness', T('Brightness')], ['contrast', T('Contrast')], ['saturation', T('Saturation')], ['hue', T('Hue')], ['sharpness', T('Sharpness')], ['u_gain', T('U gain')], ['v_gain', T('V gain')]];
      let timer = null, pending = {};
      const flush = async () => {
        const body2 = pending;
        pending = {};
        const q = await VG.api('PUT', '/channels/' + cam + '/picture', body2);
        if (!q.ok) VG.toast(T('Color: not saved: {0}', VG.why(q)), 'bad');
      };
      const sliders = {};
      for (const [k, label] of F) {
        if (d[k] == null) continue;
        const v = h('span.muted', String(d[k]));
        const sl = h('input', { type: 'range', min: 0, max: 100, value: d[k], disabled: !VG.can('cameras') });
        sl.oninput = () => { v.textContent = sl.value; pending[k] = Number(sl.value); clearTimeout(timer); timer = setTimeout(flush, 250); };
        sliders[k] = [sl, v];
        body.appendChild(h('div.row', h('label', label), h('div.ctl', sl, ' ', v)));
      }
      body.appendChild(h('div.acts', h('button', { type: 'button', disabled: !VG.can('cameras'), on: { click: () => {
        for (const k of Object.keys(sliders)) { sliders[k][0].value = d.default || 50; sliders[k][1].textContent = String(d.default || 50); pending[k] = d.default || 50; }
        clearTimeout(timer); flush();
      } } }, T('Default'))));
    }

    function ptzToggle(t) {
      if (t.ptzPad) {
        if (ptzStop) { ptzStop(); ptzStop = null; }
        t.ptzPad.remove();
        t.ptzPad = null;
        return;
      }
      if (t.ptzAsking) return;              // one question at a time: one pad
      t.ptzAsking = true;
      ptzPanel(t).finally(() => { t.ptzAsking = false; });
    }

    async function ptzPanel(t) {
      const cam = t.cam;
      if (VG.lacks(cam, 'ptz')) return;      // an analog input: no PTZ over a protocol
      const r = await VG.api('GET', '/channels/' + cam + '/ptz?wait=3000');
      if (big !== cam || !t.el.isConnected) return;
      if (r.ok) ptzSeen(t, r.data);
      if (!r.ok || r.data.state !== 'ready') {
        VG.toast('CAM' + cam + ': PTZ ' + (r.ok ? T('not ready ({0}{1})', r.data.state || '?', r.data.error ? ': ' + r.data.error : '')
                                                : VG.why(r)), 'warn');
        return;
      }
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
        for (const d of dirs) pad.appendChild(d ? hold(d[0], T('Pan and tilt'), { move: { pan: d[1], tilt: d[2] } })
          : (caps.indexOf('home') >= 0 ? h('button', { type: 'button', title: T('Home position'), on: { click: () => send({ home: true }) } }, '\u2302') : h('span')));
      }
      const row = (label, a, b) => [h('span', { style: { alignSelf: 'center', fontSize: '11px' } }, label), a, b];
      if (caps.indexOf('zoom') >= 0) row(T('Zoom'), hold('\u2212', T('Zoom out'), { move: { zoom: -S } }), hold('+', T('Zoom in'), { move: { zoom: S } })).forEach((x) => pad.appendChild(x));
      if (caps.indexOf('focus') >= 0) row(T('Focus'), hold('\u2212', T('Focus near'), { focus: -S }), hold('+', T('Focus far'), { focus: S })).forEach((x) => pad.appendChild(x));
      if (caps.indexOf('iris') >= 0) row(T('Iris'), hold('\u2212', T('Close the iris'), { iris: -S }), hold('+', T('Open the iris'), { iris: S })).forEach((x) => pad.appendChild(x));
      if (caps.indexOf('presets') >= 0 && (r.data.presets || []).length) {
        const sel = h('select', { style: { gridColumn: 'span 2', minWidth: '0' } }, r.data.presets.map((p) => h('option', { value: p.id }, p.name || T('Preset {0}', p.id))));
        pad.appendChild(sel);
        pad.appendChild(h('button', { type: 'button', title: T('Go to the preset'), on: { click: () => send({ preset: { goto: sel.value } }) } }, T('Go')));
      }
      pad.addEventListener('dblclick', (e) => e.stopPropagation());
      t.el.appendChild(pad);
      t.ptzPad = pad;
    }

    // Which camera and stream each tile shows; the server keeps a tile
    // that stays the same and opens or closes the others. `anew`: the
    // players are new ones, and a stream kept would never give them its
    // init segment: every tile is closed first, then opened.
    function play(anew) {
      if (!ws || ws.readyState !== 1) return;
      if (anew) ws.send(JSON.stringify({ t: 'play', codecs, tiles: [] }));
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
        try { m = T.data(JSON.parse(e.data)); } catch (err) { return; }
        const t = m.id != null ? tiles[m.id] : null;
        if (m.type === 'hello') { hello = true; retry = 0; liveMsg = T('Connecting…'); play(); tiles.forEach((x) => x.cam && paint(x)); }
        else if (m.type === 'track' && t) {
          t.why = ''; t.playing = false;
          t.info.textContent = m.width + '×' + m.height + ' ' + (m.codec === 'h265' ? 'H.265' : 'H.264') + (m.stream === 'sub' ? T(', sub-stream') : '') + (t.note ? ' \u2014 ' + t.note : '');
          t.player.track(m);
          paint(t);
        } else if (m.type === 'error' && t) { t.why = m.message; t.playing = false; t.player.reset(); paint(t); }
        else if (m.type === 'note' && t) { t.note = m.message; t.info.textContent = m.message; }
        else if (m.type === 'stats') {
          for (const s of m.tiles) {
            const x = tiles[s.id];
            if (!x) continue;
            x.el.dataset.fps = s.fps; x.el.dataset.kbps = s.kbps;
            // behind three times within a minute, until a minute without:
            // the icon does not come and go with each hiccup
            const now = Date.now(), late = (x.late || []).filter((at) => now - at < 60000);
            if (s.keys_only) late.push(now);
            x.late = late;
            const behind = late.length > 2 || (x.behind && late.length > 0);
            if (behind !== !!x.behind) { x.behind = behind; paint(x); }
          }
        } else if (m.type === 'error') { liveMsg = m.message; tiles.forEach((x) => x.cam && paint(x)); }
      };
      ws.onclose = (e) => {
        ws = null;
        if (closed) return;
        for (const t of tiles) { t.player.reset(); t.playing = false; }
        if (!hello) liveMsg = e.code === 1006 ? T('The recorder refused the video (too many browsers, or no live permission)') : T('No video connection');
        else liveMsg = T('Reconnecting…');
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
      if (builtCount && count() !== builtCount) { build(); return; }
      if (changed) play();
    });
    const offEvent = VG.on('event', (d) => {
      if (feed) feed.event(d);
      // A licence plate read: a moment, said in a toast, not held on the tile.
      if (d.plate && d.camera) { VG.toast('CAM' + d.camera + ': ' + d.plate, 'ok'); return; }
      if (!d.event || !d.camera) return;
      const s = ev[d.camera] = ev[d.camera] || new Set();
      if (d.state === 'stop') s.delete(d.event); else s.add(d.event);
      for (const t of tiles) if (t.cam === d.camera) paint(t);
    });
    // The enlarged camera: T held talks to it (a tap keeps talking until
    // the next one), Esc stops.
    let tDown = 0;
    const onKey = (e) => {
      if (e.target && /^(INPUT|SELECT|TEXTAREA)$/.test(e.target.tagName)) return;
      if (e.key === 'Escape' && talk) { talkStop(); return; }
      if (e.key === 'Escape' && big && !document.fullscreenElement) enlarge(null);
      if ((e.key === 't' || e.key === 'T') && big && tiles[0] && tiles[0].mic && !e.repeat && !e.ctrlKey && !e.metaKey && !e.altKey) {
        if (talk) { talkStop(); tDown = 0; } else { tDown = Date.now(); talkStart(tiles[0]); }
      }
    };
    const onKeyUp = (e) => {
      if ((e.key === 't' || e.key === 'T') && tDown) { if (Date.now() - tDown >= 300) talkStop(); tDown = 0; }
    };
    document.addEventListener('keydown', onKey);
    document.addEventListener('keyup', onKeyUp);

    const start = () => { build(); connect(); };
    // the views: their buttons, and the one this browser showed before
    const views = VG.views.load().catch(() => []).then(() => { if (!closed) viewButtons(); });
    if (later) views.then(() => {
      if (closed) return;
      if (VG.views.find(later.slice(VIEW.length))) layout = later;
      start();
    });
    else start();
    // The software decoder failed (it would not start, or stopped): not
    // offered again on this page; the tiles are asked for again without
    // H.265, so the server gives the other stream where there is one.
    function softFailed() {
      if (!soft) return;
      soft = false;
      const i = codecs.indexOf('h265');
      if (i >= 0) codecs.splice(i, 1);
      for (const t of tiles) {
        t.player.softOk = false;
        if (t.player.soft) t.player.reset();
      }
      note.textContent = T('H.265 off');
      note.title = T('The software H.265 decoder failed in this browser: H.264 sub-streams where there are');
      play();
    }
    // No H.265 in the browser: the software decoder, if this browser can
    // run it; the server is then asked for the H.265 streams again.
    if (codecs.indexOf('h265') < 0) {
      hevcAvailable().then((yes) => {
        if (!yes || closed) return;
        soft = true;
        codecs.push('h265');
        for (const t of tiles) t.player.softOk = true;
        note.textContent = T('H.265 SW');
        note.title = T('H.265 decoded in software in this browser (uses its CPU)');
        play();
      });
    }
    return () => {
      menuClose();
      if (feed) feed.stop();
      for (const t of tiles) if (t.panelClose) t.panelClose();
      closed = true;
      if (ptzStop) ptzStop();
      talkStop();
      listenStop();
      offStatus(); offEvent();
      document.removeEventListener('keydown', onKey);
      document.removeEventListener('keyup', onKeyUp);
      if (ws) ws.close();
      for (const t of tiles) { t.player.reset(); VG.aspectForget(t.el); }
    };
  }

  VG.page({ id: 'live', title: T('Live'), icon: 'cctv', order: 10, perm: 'live', render });
})();
