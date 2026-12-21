// SPDX-License-Identifier: GPL-3.0-or-later
// playback.js: recordings played back (docs/web.md "Playback"): one
// camera, a day of the month that has video (GET /record/days), the day's
// recorded spans and events on a 24-hour bar (/record/spans), and a
// <video> fed with Media Source Extensions from /record/init and
// /record/fragments, the recording store's own fMP4, a few fragments at a
// time ahead of the playhead. Under the bar, the pictures the camera sent
// with its detections that day (/ai/images: a car and its plate, a
// person), each playing from a few seconds before it, then the day's
// segments (/record/segments, record.block: vendors' files), each with
// its start, end, size and kind, to play or download.
'use strict';
(function () {
  const { h, icon } = VG;
  const AHEAD = 20;            // s of video fetched ahead of the playhead
  const pad = (n) => String(n).padStart(2, '0');
  const ymd = (d) => d.getFullYear() + '-' + pad(d.getMonth() + 1) + '-' + pad(d.getDate());
  const hms = (d) => pad(d.getHours()) + ':' + pad(d.getMinutes()) + ':' + pad(d.getSeconds());
  // an event's mark on the timeline in the screen's track colour
  const TRACK = { motion: '--vg-color-track-motion', alarm_input: '--vg-color-track-alarm', human: '--vg-color-track-human',
    face: '--vg-color-track-human', vehicle: '--vg-color-track-vehicle', animal: '--vg-color-track-animal', loitering: '--vg-color-track-human',
    line_crossing: '--vg-color-track-alarm', intrusion: '--vg-color-track-alarm' };

  // ---- H.265 in software (live.js's SoftPlayer, OpenIPC's hevc-wasm) ----
  // The store's fragments are a GOP each (record.fragment_s), many
  // pictures in one moof+mdat. The decoder paints each picture as soon as
  // it has it, so the page splits the fragments into their pictures, each
  // a bare mdat (all the worker reads of a fragment), and hands them over
  // when the playback clock reaches them: the speed and pause are the
  // clock's.
  const be32 = (u, i) => ((u[i] << 24) | (u[i + 1] << 16) | (u[i + 2] << 8) | u[i + 3]) >>> 0;
  const four = (u, i) => String.fromCharCode(u[i], u[i + 1], u[i + 2], u[i + 3]);
  function boxes(u, from, end, fn) {
    for (let at = from; at + 8 <= end;) {
      const n = be32(u, at);
      if (n < 8 || at + n > end) return;
      if (fn(four(u, at + 4), at, at + n) === false) return;
      at += n;
    }
  }
  function child(u, from, end, type) {
    let r = null;
    boxes(u, from, end, (t, a, b) => { if (t === type) { r = [a, b]; return false; } return true; });
    return r;
  }
  // The video track of an init segment: its id and timescale.
  function initVideo(u) {
    const moov = child(u, 0, u.length, 'moov');
    let out = null;
    if (moov) {
      boxes(u, moov[0] + 8, moov[1], (t, a, b) => {
        if (t !== 'trak' || out) return true;
        const tkhd = child(u, a + 8, b, 'tkhd'), mdia = child(u, a + 8, b, 'mdia');
        const hdlr = mdia && child(u, mdia[0] + 8, mdia[1], 'hdlr'), mdhd = mdia && child(u, mdia[0] + 8, mdia[1], 'mdhd');
        if (!tkhd || !hdlr || !mdhd || four(u, hdlr[0] + 16) !== 'vide') return true;
        const id = be32(u, tkhd[0] + (u[tkhd[0] + 8] === 1 ? 28 : 20));
        const scale = be32(u, mdhd[0] + (u[mdhd[0] + 8] === 1 ? 28 : 20));
        out = { id, scale };
        return false;
      });
    }
    return out;
  }
  // Each picture of the video track in a run of moof+mdat: its time (s
  // since the fragments' base), whether a keyframe, and the picture as a
  // bare mdat box.
  function pictures(u, vid) {
    const out = [];
    let moof = null;
    boxes(u, 0, u.length, (t, a, b) => {
      if (t === 'moof') { moof = [a, b]; return true; }
      if (t !== 'mdat' || !moof) return true;
      boxes(u, moof[0] + 8, moof[1], (tt, ta, tb) => {
        if (tt !== 'traf') return true;
        const tfhd = child(u, ta + 8, tb, 'tfhd'), tfdt = child(u, ta + 8, tb, 'tfdt'), trun = child(u, ta + 8, tb, 'trun');
        if (!tfhd || !trun || be32(u, tfhd[0] + 12) !== vid.id) return true;
        const hf = be32(u, tfhd[0] + 8) & 0xffffff;
        let at = tfhd[0] + 16, base = moof[0], dDur = 0, dSize = 0, dFlags = 0;
        if (hf & 1) { base = be32(u, at + 4); at += 8; }                 /* a 64-bit offset: its low half */
        if (hf & 2) at += 4;
        if (hf & 8) { dDur = be32(u, at); at += 4; }
        if (hf & 0x10) { dSize = be32(u, at); at += 4; }
        if (hf & 0x20) dFlags = be32(u, at);
        let dts = 0;
        if (tfdt) dts = u[tfdt[0] + 8] === 1 ? be32(u, tfdt[0] + 12) * 4294967296 + be32(u, tfdt[0] + 16) : be32(u, tfdt[0] + 12);
        const rf = be32(u, trun[0] + 8) & 0xffffff, n = be32(u, trun[0] + 12);
        let p = trun[0] + 16, off = base;
        if (rf & 1) { off = base + (be32(u, p) | 0); p += 4; }
        let first = -1;
        if (rf & 4) { first = be32(u, p); p += 4; }
        for (let i = 0; i < n; ++i) {
          let dur = dDur, size = dSize, fl = i === 0 && first >= 0 ? first : dFlags;
          if (rf & 0x100) { dur = be32(u, p); p += 4; }
          if (rf & 0x200) { size = be32(u, p); p += 4; }
          if (rf & 0x400) { fl = be32(u, p); p += 4; }
          if (rf & 0x800) p += 4;
          if (off + size > u.length) break;
          const m = new Uint8Array(8 + size);
          m.set([(8 + size) >>> 24, ((8 + size) >> 16) & 255, ((8 + size) >> 8) & 255, (8 + size) & 255, 0x6d, 0x64, 0x61, 0x74]);
          m.set(u.subarray(off, off + size), 8);
          out.push({ t: dts / vid.scale, key: !(fl & 0x10000), buf: m.buffer });
          dts += dur;
          off += size;
        }
        return true;
      });
      moof = null;
      return true;
    });
    return out;
  }
  // The playback clock of the software player: seconds since the
  // fragments' base, moving at the speed unless paused.
  class SoftPlay {
    constructor(view, video, onState, onPlaying) {
      this.video = video;
      this.canvas = document.createElement('canvas');
      this.canvas.className = 'soft';
      view.insertBefore(this.canvas, video);
      video.classList.add('hidden');
      this.p = new VG.SoftPlayer(this.canvas, onState, onPlaying);
      this.q = []; this.end = 0; this.pos = 0; this.rate = 1; this.paused = false; this.wall = performance.now();
      this.timer = setInterval(() => this.feed(), 15);
    }
    init(buf, vid) { this.vid = vid; this.p.init(buf); }
    get currentTime() { return this.pos + (this.paused ? 0 : (performance.now() - this.wall) / 1000 * this.rate); }
    set currentTime(t) { this.pos = t; this.wall = performance.now(); }
    setRate(r) { this.currentTime = this.currentTime; this.rate = r; }
    pause() { if (!this.paused) { this.currentTime = this.currentTime; this.paused = true; } }
    play() { if (this.paused) { this.wall = performance.now(); this.paused = false; } }
    append(buf) {
      for (const x of pictures(new Uint8Array(buf), this.vid)) { this.q.push(x); this.end = Math.max(this.end, x.t); }
    }
    // What is due goes to the decoder; the pictures before the start
    // (from the keyframe) at once, so the start's picture comes quickly.
    feed() {
      const t = this.currentTime;
      while (this.q.length && this.q[0].t <= t) { const x = this.q.shift(); this.p.media(x.buf, x.key); }
    }
    destroy() {
      clearInterval(this.timer);
      this.p.destroy();
      this.canvas.remove();
      this.video.classList.remove('hidden');
    }
  }

  const MONTHS = ['January', 'February', 'March', 'April', 'May', 'June', 'July', 'August', 'September', 'October', 'November', 'December'];
  const SPEEDS = [1, 2, 4, 8, 16, 32, 64];
  // Smooth as far as it can be (docs/web.md "Fast"), always the stream
  // chosen: every picture while the decoder and the link keep up;
  // keyframes only (fragments keys=1, a picture a fragment held for its
  // length) once they alone come at KEYS_SMOOTH a second or more (a
  // timelapse), or when every picture does not keep up. Measured as it
  // plays: the stream's pictures and bytes a second from its fragments,
  // the link from the fetches, the decoder from how far the picture falls
  // behind the clock.
  const KEYS_SMOOTH = 16;     // keyframes a second that look like a timelapse, not a slideshow
  const MSE_RATE_MAX = 16;    // browsers' playbackRate stops about there: past it the fragments are re-timed
  const LAG_WIN = 2.0;        // s of wall time a lag is judged over

  // Fragments' times divided by k, in place (MSE past MSE_RATE_MAX).
  function retime(u, k) {
    if (k === 1) return;
    boxes(u, 0, u.length, (t, a, b) => {
      if (t !== 'moof') return true;
      boxes(u, a + 8, b, (tt, ta, tb) => {
        if (tt !== 'traf') return true;
        const tfhd = child(u, ta + 8, tb, 'tfhd'), tfdt = child(u, ta + 8, tb, 'tfdt'), trun = child(u, ta + 8, tb, 'trun');
        const put = (i, v) => { u[i] = v >>> 24; u[i + 1] = (v >>> 16) & 255; u[i + 2] = (v >>> 8) & 255; u[i + 3] = v & 255; };
        if (tfdt) {
          if (u[tfdt[0] + 8] === 1) {
            const v = Math.round((be32(u, tfdt[0] + 12) * 4294967296 + be32(u, tfdt[0] + 16)) / k);
            put(tfdt[0] + 12, Math.floor(v / 4294967296)); put(tfdt[0] + 16, v % 4294967296);
          } else put(tfdt[0] + 12, Math.round(be32(u, tfdt[0] + 12) / k));
        }
        if (tfhd) {
          const hf = be32(u, tfhd[0] + 8) & 0xffffff;
          let at = tfhd[0] + 16;
          if (hf & 1) at += 8;
          if (hf & 2) at += 4;
          if (hf & 8) put(at, Math.max(1, Math.round(be32(u, at) / k)));
        }
        if (trun) {
          const rf = be32(u, trun[0] + 8) & 0xffffff, c = be32(u, trun[0] + 12);
          let p = trun[0] + 16 + (rf & 1 ? 4 : 0) + (rf & 4 ? 4 : 0);
          for (let i = 0; i < c; ++i) {
            if (rf & 0x100) { put(p, Math.max(1, Math.round(be32(u, p) / k))); p += 4; }
            if (rf & 0x200) p += 4;
            if (rf & 0x400) p += 4;
            if (rf & 0x800) { put(p, Math.round((be32(u, p) | 0) / k)); p += 4; }
          }
        }
        return true;
      });
      return true;
    });
  }


  const fresh = () => ({ fps: 25, gop: 0, lastKey: -1, bps: 0, cap: Infinity });
  const playable = (codecs) => !!window.MediaSource && MediaSource.isTypeSupported('video/mp4; codecs="' + codecs + '"');
  const codecName = (codecs) => (codecs.startsWith('hvc1') || codecs.startsWith('hev1') ? 'H.265' : codecs);

  // One tile's player: a camera's recording into its <video> (MSE) or the
  // software decoder's canvas, from a time, at the page's speed. Its own
  // measures (pictures a second, GOP, bytes a second, what the decoder
  // keeps up with) choose every picture or keyframes, as one camera did.
  // o: { speed() -> S, stream() -> 'main' | 'sub' | 'auto', paused() -> the
  // page's Pause, mode(m), say(text) }. Auto is the recorder's (stream=auto,
  // docs/api.md): the sub-stream where it has video, else the main one; the
  // recorder says which (X-Vigil-Stream) and where the other takes over (a
  // format change there: a new init segment).
  function Tile(cam, holder, o) {
    const T = { cam, holder };
    const video = h('video', { muted: true, playsInline: true, controls: false });
    video.muted = true;
    const msg = h('div.msg.muted');
    holder.append(video, msg, h('span.tname', 'CAM' + cam));
    T.video = video;
    T.msg = msg;
    let soft = null;
    // What is playing: the stream, keyframes only or every picture, and
    // the re-timing k (MSE: the fragments' times divided by k so that the
    // browser's playbackRate stays within MSE_RATE_MAX; the clock is
    // base + currentTime * k).
    let cur = { pref: 'main', stream: 'main', keys: false, k: 1 };
    const meas = { main: fresh(), sub: fresh(), bw: Infinity };
    let lag = null, playGen = 0, ms = null, sb = null, base = 0, next = null, busyGen = -1, stop = false, startT = 0, vidT = null;
    // The camera's video starts after the time asked (it recorded later):
    // the tile shows that and waits, out of the clock, until the page's
    // clock comes to it (wake).
    let waitFrom = null, firstAt = 0;
    // A new init segment from this time (another format, or Auto's other
    // stream), taken when the picture gets there, not when the reading
    // ahead does.
    let pend = null;
    const say = (t) => { msg.textContent = t; };
    function reset() {
      ++playGen;
      stop = true;
      waitFrom = null;
      pend = null;
      if (soft) { soft.destroy(); soft = null; }
      if (ms && ms.readyState === 'open') { try { ms.endOfStream(); } catch (e) { /* closed */ } }
      ms = sb = null;
      base = 0;
      if (video.getAttribute('src')) { video.removeAttribute('src'); video.load(); }
    }
    function choose(S) {
      // Auto: measured on the stream it played last (the sub-stream at first)
      const pref = o.stream(), x = pref !== 'auto' ? pref : cur.pref === 'auto' ? cur.stream : 'sub', m = meas[x];
      const fit = S * m.fps <= m.cap && (!m.bps || S * m.bps <= meas.bw * 0.8);
      const keys = S > 2 && ((m.gop > 0 && S / m.gop >= KEYS_SMOOTH) || !fit);
      return { pref, stream: x, keys, k: 1 };
    }
    const sameMode = (a, b) => a.pref === b.pref && a.keys === b.keys;
    const player = () => soft || video;
    const recNow = () => base + (soft ? soft.currentTime : video.currentTime * cur.k);
    function learn(x, u, vid, ms_) {
      let n = 0, dur = 0, frags = 0, bytes = u.length;
      const keys = [];
      boxes(u, 0, u.length, (t, a, b) => {
        if (t !== 'moof') return true;
        boxes(u, a + 8, b, (tt, ta, tb) => {
          if (tt !== 'traf') return true;
          const tfhd = child(u, ta + 8, tb, 'tfhd'), trun = child(u, ta + 8, tb, 'trun');
          if (!tfhd || !trun || be32(u, tfhd[0] + 12) !== vid.id) return true;
          const hf = be32(u, tfhd[0] + 8) & 0xffffff, rf = be32(u, trun[0] + 8) & 0xffffff, c = be32(u, trun[0] + 12);
          let at = tfhd[0] + 16, dd = 0, dflags = 0;
          if (hf & 1) at += 8;
          if (hf & 2) at += 4;
          if (hf & 8) { dd = be32(u, at); at += 4; }
          if (hf & 0x10) at += 4;
          if (hf & 0x20) dflags = be32(u, at);
          // the first sample's flags: trun's first_sample_flags, its own, or tfhd's default
          const p0 = trun[0] + 16 + (rf & 1 ? 4 : 0);
          const f0 = rf & 4 ? be32(u, p0) : rf & 0x400 ? be32(u, p0 + ((rf & 0x100) ? 4 : 0) + ((rf & 0x200) ? 4 : 0)) : dflags;
          const tfdt = child(u, ta + 8, tb, 'tfdt');
          if (tfdt && c && !(f0 & 0x10000)) {
            const td = u[tfdt[0] + 8] === 1 ? be32(u, tfdt[0] + 12) * 4294967296 + be32(u, tfdt[0] + 16) : be32(u, tfdt[0] + 12);
            keys.push(td / vid.scale);
          }
          let p = trun[0] + 16 + (rf & 1 ? 4 : 0) + (rf & 4 ? 4 : 0), d = 0;
          const stride = ((rf & 0x100) ? 4 : 0) + ((rf & 0x200) ? 4 : 0) + ((rf & 0x400) ? 4 : 0) + ((rf & 0x800) ? 4 : 0);
          for (let i = 0; i < c; ++i, p += stride) d += rf & 0x100 ? be32(u, p) : dd;
          n += c; dur += d / vid.scale; ++frags;
          return true;
        });
        return true;
      });
      if (!frags || dur <= 0) return;
      const m = meas[x];
      // Two keyframes in a row (in this batch, or the last one before it)
      // a GOP apart; a gap in the recording (more than 30 s) is not one.
      let prev = m.lastKey, sum = 0, cnt = 0;
      for (const k of keys) {
        if (prev >= 0 && k > prev && k - prev < 30) { sum += k - prev; ++cnt; }
        prev = k;
      }
      if (keys.length) m.lastKey = keys[keys.length - 1];
      if (cnt) m.gop = sum / cnt;
      if (!cur.keys) { m.fps = n / dur; m.bps = bytes / dur; }
      if (ms_ > 50 && bytes > 100e3) meas.bw = bytes / (ms_ / 1000);
    }

    // The speed or the stream changed: the mode again, from where it is now
    // if it is another one, else only the rates.
    function replan() {
      const S = o.speed(), want = choose(S);
      const k = soft ? 1 : Math.max(1, S / MSE_RATE_MAX);
      if ((sb || soft) && base && (!sameMode(want, cur) || (!soft && k !== cur.k))) {
        const paused = player().paused, t = recNow();
        const p = play(t), g = playGen;
        p.then(() => { if (paused && playGen === g && (sb || soft)) player().pause(); });
        return;
      }
      o.mode(want);
      if (soft) soft.setRate(S);
      else if (sb) video.playbackRate = Math.min(MSE_RATE_MAX, S / cur.k);
    }
    function append(buf) {
      return new Promise((res, rej) => {
        if (!sb) { res(); return; }
        sb.addEventListener('updateend', res, { once: true });
        sb.addEventListener('error', rej, { once: true });
        try { sb.appendBuffer(buf); } catch (e) { rej(e); }
      });
    }
    async function play(t) {
      reset();
      const my = ++playGen;
      stop = false;
      startT = t;
      firstAt = 0;
      const S = o.speed();
      cur = choose(S);
      cur.k = Math.max(1, S / MSE_RATE_MAX);
      // The sound only where the pictures are neither keyframes only nor
      // re-timed: it would not go with them (it is never heard but at 1x).
      const noAudio = cur.keys || cur.k > 1;
      const r = await VG.raw('GET', '/record/init?camera=' + cam + '&stream=' + cur.pref + '&at=' + t + (noAudio ? '&audio=0' : ''));
      if (my !== playGen) return;
      if (!r || !r.ok) { say(r ? (r.status === 404 ? 'No recording from here' : 'No video there (' + r.status + ')') : 'The recorder does not answer'); return; }
      cur.stream = r.headers.get('X-Vigil-Stream') || cur.stream;     /* Auto: the one it plays from t */
      meas[cur.stream].lastKey = -1;            /* from elsewhere: no GOP across the seek */
      const codecs = r.headers.get('X-Vigil-Codecs') || '';
      // stretched, fitted or covering as the recorder's player (app.js,
      // VG.aspectFix): a sub-stream at its main stream's shape, the recorder
      // says which (X-Vigil-Shape), Playback's own (no live status needed)
      const shape = (r.headers.get('X-Vigil-Shape') || '').split(':').map(Number);
      VG.aspectFix(holder, r.headers.get('X-Vigil-Aspect') || 'stretch', shape[0] > 0 && shape[1] > 0 ? shape[0] / shape[1] : 0);
      const mime = 'video/mp4; codecs="' + codecs + '"';
      const softOk = !playable(codecs) && codecName(codecs) === 'H.265' && await VG.hevcAvailable();
      if (my !== playGen) return;
      if (!playable(codecs) && !softOk) { say('This browser cannot play ' + codecName(codecs) + ' (and has nothing to decode it in software).'); return; }
      const init = await r.arrayBuffer();
      if (my !== playGen) return;                // taken away or played elsewhere meanwhile
      vidT = initVideo(new Uint8Array(init));
      if (!vidT || !vidT.scale) { say('The recording\'s init segment has no video track.'); return; }
      o.mode(cur);
      if (softOk) {
        cur.k = 1;                     // the software player's clock takes any speed
        soft = new SoftPlay(holder, video, say, () => say(''));
        soft.init(init, vidT);
        soft.setRate(S);
        next = null;
        base = 0;
        say('H.265 decoded in software in this browser (uses its CPU)…');
        await more(true);
        if (!soft || my !== playGen) return;
        const at = later(t);
        soft.currentTime = Math.max(0, at - base);
        if (waitFrom != null || o.paused()) soft.pause();
        lag = null;
        return;
      }
      const mse = new MediaSource(), url = URL.createObjectURL(mse);
      ms = mse;
      video.src = url;
      await new Promise((res) => mse.addEventListener('sourceopen', res, { once: true }));
      URL.revokeObjectURL(url);
      if (my !== playGen) return;
      sb = mse.addSourceBuffer(mime);
      await append(init);
      if (my !== playGen) return;
      next = null;
      base = 0;
      say('');
      await more(true);
      if (!sb || my !== playGen) return;
      video.currentTime = Math.max(0, later(t) - base) / cur.k;
      video.playbackRate = S / cur.k;
      if (waitFrom == null && !o.paused()) start();
      lag = null;
    }
    // with sound where the browser lets a page start it so, else muted
    function start() {
      if (soft) { soft.play(); return; }
      video.play().catch(() => { video.muted = true; video.play().catch(() => {}); });
    }
    // Where the tile starts: t, or where its camera's video starts when
    // that is later (it then waits for the page's clock).
    function later(t) {
      if (firstAt > t + 1) {
        waitFrom = firstAt;
        say('No video here until ' + hms(new Date(firstAt * 1000)));
        return firstAt;
      }
      return t;
    }
    // The page's clock came to where this tile's video starts.
    function wake() {
      if (waitFrom == null) return;
      waitFrom = null;
      say('');
      lag = null;
      if (!o.paused()) start();
    }
    // A few more fragments: the first time from the keyframe before the
    // start, then on from where the last ones ended (X-Vigil-Next).
    async function more(first) {
      if (busyGen === playGen || !(sb || soft) || stop) return;
      const my = playGen;
      busyGen = my;
      try {
        const q = first ? '&from=' + startT : '&from=' + next + '&cont=1';
        const S = o.speed();
        const count = Math.min(64, Math.max(8, Math.ceil(S * (cur.keys ? 1 : 2) / (meas[cur.stream].gop || 2))));
        const t0 = performance.now();
        const r = await VG.raw('GET', '/record/fragments?camera=' + cam + '&stream=' + (cur.pref === 'auto' ? 'auto' : cur.stream) +
          (cur.keys ? '&keys=1' : '') + '&count=' + count + (cur.keys || cur.k > 1 ? '&audio=0' : '') + q + (base ? '&base=' + base : ''));
        if (my !== playGen) return;
        if (!r || !r.ok) { if (first) say('No recording'); next = null; return; }
        const xs = r.headers.get('X-Vigil-Stream');
        if (xs && xs !== cur.stream) {
          // Auto: the other stream's from here (recorded meanwhile): its init first
          const t = first ? startT : Number(next);
          next = null;
          setTimeout(() => { if (!stop && my === playGen) play(t); }, 0);
          return;
        }
        base = Number(r.headers.get('X-Vigil-Base')) || base;
        if (first) firstAt = Number(r.headers.get('X-Vigil-Start')) || 0;
        next = r.headers.get('X-Vigil-Next');
        const buf = await r.arrayBuffer();
        if (my !== playGen) return;
        if (buf.byteLength) {
          const u = new Uint8Array(buf);
          if (vidT) learn(cur.stream, u, vidT, performance.now() - t0);
          if (soft) soft.append(buf);
          else { retime(u, cur.k); await append(buf); }
        }
        if (r.headers.get('X-Vigil-Format-Change') === '1' && next) {
          // another size or codec from here (Auto: the other stream): a
          // new init segment, on from there (never where this one began)
          const t = Number(next);
          if (t > startT) pend = t;
          next = null;
        }
        const b = video.buffered;
        if (sb && b.length && video.currentTime - b.start(0) > 60 && !sb.updating) sb.remove(0, video.currentTime - 30);
      } catch (e) {
        say('The player stopped: ' + e.message);
      } finally {
        if (busyGen === my) busyGen = -1;
      }
    }
    // Behind: the picture moving at less than 60 % of the speed over
    // LAG_WIN with video to play, or the software decoder dropping
    // pictures: what it managed is the stream's cap; the mode again.
    function judge(end) {
      const S = o.speed(), now = performance.now() / 1000, t = recNow();
      const dropped = soft ? +(soft.canvas.dataset.dropped || 0) : 0;
      if (player().paused || waitFrom != null || S === 1 || !next) { lag = null; return; }
      if (!lag) { lag = { w: now, t, dropped }; return; }
      if (now - lag.w < LAG_WIN) return;
      const rate = (t - lag.t) / (now - lag.w);
      const behind = (rate < 0.6 * S && end - t > 1) || dropped - lag.dropped > 5;
      lag = { w: now, t, dropped };
      if (!behind) return;
      const m = meas[cur.stream];
      if (cur.keys) return;
      m.cap = Math.max(1, Math.min(m.cap, Math.min(rate, S) * m.fps * 0.8));
      replan();
    }
    // The page's tick: more fragments ahead, the speed kept up.
    function tick() {
      if (!(sb || soft) || !base) return;
      const t = recNow(), b = video.buffered, S = o.speed();
      // a gap in the recording (kept, as the recorder keeps it): the
      // browser stops at its start; on to the video after it
      if (sb && !video.paused && waitFrom == null)
        for (let i = 0; i + 1 < b.length; ++i)
          if (video.currentTime >= b.end(i) - 0.3 && video.currentTime < b.start(i + 1)) { video.currentTime = b.start(i + 1); break; }
      const end = base + (soft ? soft.end : b.length ? b.end(b.length - 1) * cur.k : 0);
      // the picture at the new format's time, or at the end of what came before it
      if (pend != null && (t >= pend - 0.05 || end - t < 0.25)) { const x = pend; pend = null; play(x); return; }
      if (next && end - t < (S === 1 ? AHEAD : Math.max(AHEAD, (cur.keys ? 10 : 4) * S))) more(false);
      judge(end);
    }
    Object.assign(T, {
      play, reset, replan, tick, recNow, player,
      active: () => !!(sb || soft) && !!base && waitFrom == null,
      waiting: () => (waitFrom != null && (sb || soft) ? waitFrom : null),
      wake,
      paused: () => player().paused,
      pause: () => { if (soft) soft.pause(); else video.pause(); },
      resume: () => { if (waitFrom == null) start(); },
      soft: () => soft,
      stream: () => cur.stream,
      destroy: () => { stop = true; reset(); VG.aspectForget(holder); },
    });
    return T;
  }

  // Laid out as the screen's (ui_play.c): as many cameras' recordings at
  // once as the Mode's budget plays (/record/status playback: from main
  // streams, from sub-streams; one, or the live view's square grids), the
  // month and the cameras at their right, the controls and four rows of
  // tracks under them (more cameras: All, then the chosen tile's and the
  // two after it); the chosen tile's pictures and files below. A click on
  // a camera's button adds it or takes it out; a click on a tile chooses
  // it: Stream, Snapshot, the sound and Save take it, and its clock is the
  // others'. #/playback/<camera>/<time> opens on that camera and day and
  // plays from then (AI's Play, Live's Quick playback).
  const TL_ROWS = 4;
  function render(el, args) {
    // what plays at once (the Mode's), known once /record/status answers
    const lim = { main: 4, sub: 4 };
    // a link's camera one there is, its time one a recording can have (2001 to 2100)
    const linkCam = Number(args && args[0]), linkT = Number(args && args[1]);
    const maxCh = Math.max(16, ((VG.status && VG.status.channels) || []).length);
    const want = args && /^\d+$/.test(args[0] || '') && /^\d+$/.test(args[1] || '') && linkCam >= 1 && linkCam <= maxCh &&
      linkT >= 978307200 && linkT < 4102444800 ? { cam: linkCam, t: linkT } : null;
    // the cameras with a name where the status says (a user with playback
    // but not live sees none: CAM1 to CAM16 then)
    const chans = ((VG.status && VG.status.channels) || []).filter((c) => c.status !== 'empty');
    const list = chans.length ? chans : Array.from({ length: 16 }, (_, i) => ({ camera: i + 1 }));
    // the cameras chosen, each with its stream preference
    let sel = [];
    if (want) sel = [{ cam: want.cam, pref: 'auto' }];
    else {
      const kept = VG.load('pb-cams', null);
      // the browser's copy: cameras there are, each once, a stream of the three
      if (Array.isArray(kept))
        for (const x of kept)
          if (x && list.some((c) => c.camera === x.cam) && !sel.some((y) => y.cam === x.cam) && sel.length < 64)
            sel.push({ cam: x.cam, pref: ['auto', 'main', 'sub'].includes(x.pref) ? x.pref : 'auto' });
      if (!sel.length) { const one = Number(VG.load('pb-cam', 1)); sel = [{ cam: list.some((c) => c.camera === one) ? one : (list[0] || { camera: 1 }).camera, pref: 'auto' }]; }
    }
    let curI = 0;
    // The page's transport: Pause as last asked (a tile started or rebuilt
    // takes it), and a count of the operator's commands (a play from a
    // camera or stream change, the link's, waits on loads: one a later
    // command or leaving the page has made stale is dropped).
    let pagePaused = false, cmd = 0, closed = false;
    const chBtns = list.map((c) => h('button', { type: 'button', title: 'CAM' + c.camera + (c.name ? ' ' + c.name : ''), 'aria-pressed': 'false',
      on: { click: () => toggleCam(c.camera) } }, String(c.camera)));
    const stream = h('select', { title: 'Stream (the chosen tile\'s)' }, h('option', { value: 'auto' }, 'Auto'), h('option', { value: 'main' }, 'Main stream'), h('option', { value: 'sub' }, 'Sub-stream'));
    let day = ymd(want ? new Date(want.t * 1000) : new Date()), month = new Date(day + 'T00:00');
    month.setDate(1);
    const calMon = h('span'), calDays = h('div.days');
    const cal = h('div.cal', h('div.mon',
      h('button', { type: 'button', title: 'Previous month', on: { click: () => { month.setMonth(month.getMonth() - 1); loadDays(); } } }, icon('back')),
      calMon,
      h('button', { type: 'button', title: 'Next month', on: { click: () => { month.setMonth(month.getMonth() + 1); loadDays(); } } }, icon('next'))), calDays);
    let speedI = 0;
    const speedL = h('span', { style: { minWidth: '2.5em', textAlign: 'center' } }, '1x');
    const modeL = h('span.muted', { style: { fontSize: '12px' } });
    const setSpeed = (d) => {
      speedI = Math.max(0, Math.min(SPEEDS.length - 1, speedI + d));
      speedL.textContent = SPEEDS[speedI] + 'x';
      for (const t of tiles) t.replan();
    };
    const clock = h('span.clock');
    const dl = h('a', { href: '#', title: 'The next 10 minutes as an MP4 file', class: 'muted' }, icon('download'), ' 10 min');
    const viewEl = h('div.view.pbgrid');
    const bar = h('div.pb-bar', { title: 'Click to play from there' });
    const hours = h('div.hours');
    const playBtn = h('button', { type: 'button', title: 'Play or pause' }, icon('play'));
    const stopBtn = h('button', { type: 'button', title: 'Stop', on: { click: () => { ++cmd; pagePaused = false; for (const t of tiles) { t.reset(); t.msg.textContent = ''; } cursor.style.display = 'none'; } } }, icon('stop'));
    const prevBtn = h('button', { type: 'button', title: 'Previous: the recording before' }, '|◀');
    const nextBtn = h('button', { type: 'button', title: 'Next: the recording after' }, '▶|');
    const vol = h('input', { type: 'range', min: 0, max: 100, value: VG.load('pb-vol', 80), title: 'Sound (at 1x, the chosen tile\'s)', style: { width: '80px' } });
    const clipBtn = h('button', { type: 'button', title: 'Clip: the start here, then the end; Save keeps it' }, '✂');
    const saveBtn = h('button.hidden', { type: 'button', title: 'Save the clip' }, icon('floppy'), ' Save');
    const filter = h('select', { title: 'What the timeline shows' }, [['all', 'All'], ['continuous', 'Continuous'], ['event', 'Event'], ['motion', 'Motion'],
      ['human', 'Human'], ['vehicle', 'Vehicle'], ['animal', 'Animal'], ['alarm_input', 'Alarm']].map(([v, t]) => h('option', { value: v }, t)));
    const zoomSel = h('select', { title: 'The timeline\'s span' }, [[86400, '24h'], [21600, '6h'], [3600, '1h'], [600, '10m']].map(([v, t]) => h('option', { value: String(v) }, t)));
    const goto = h('input', { placeholder: 'HH:MM[:SS]', size: 8, title: 'Go to a time of this day' });
    const snapBtn = h('button', { type: 'button', title: 'Snapshot: the chosen tile\'s picture now, as a file' }, icon('camera'));
    // Lost things (the screen's magnifier): AI > Lost things at the chosen tile's camera and clock
    const lostBtn = h('button', { type: 'button', title: 'Lost things: when did a thing go, from this picture' }, icon('lost'));
    const clip = { a: null, b: null, cam: 0, stream: '' };
    const clipDrop = () => { clip.a = clip.b = null; saveBtn.classList.add('hidden'); clipBtn.classList.remove('on'); };
    const pics = h('div.pics');
    const segs = h('div', { style: { marginTop: '8px' } });
    const pageMsg = h('div.pbmsg.muted');
    el.appendChild(h('div.pb',
      h('div.viewwrap', viewEl, pageMsg),
      h('div.side', cal, h('span.lbl', 'Channel:'), h('div.acts.chpick', { style: { margin: '0' } }, chBtns)),
      h('div.ctl', playBtn, stopBtn,
        h('button', { type: 'button', title: 'Slower', on: { click: () => setSpeed(-1) } }, icon('slower')), speedL,
        h('button', { type: 'button', title: 'Faster', on: { click: () => setSpeed(1) } }, icon('faster')), modeL, prevBtn, nextBtn,
        h('span.sep'), icon('volume'), vol, h('span.sep'), clipBtn, saveBtn, snapBtn, lostBtn,
        h('span.sep'), stream, filter, zoomSel, goto, h('span.sep'), dl, clock),
      h('div.tl', hours, bar),
      h('div.below', pics, segs)));

    // ---- the tiles ----
    let tiles = [];
    let solo = null;                          // a tile opened alone: { sel, curI } before it
    const curT = () => tiles[curI] || tiles[0];
    const curCam = () => (curT() ? curT().cam : (sel[0] || {}).cam);
    // As the screen's (ui_play.c stream_for): the Mode plays lim.main
    // cameras from their main streams, so Auto is the main stream while
    // they are no more, else the recorder's choice at each time (the
    // sub-stream where it has video, else the main one); Main chosen
    // counts against lim.main, the first ones chosen keeping it.
    const streamOf = (s) => {
      if (s.pref === 'sub') return 'sub';
      if (sel.length <= lim.main) return 'main';
      if (s.pref === 'main' && sel.slice(0, Math.max(0, sel.indexOf(s))).filter((x) => x.pref === 'main').length < lim.main) return 'main';
      return 'auto';
    };
    const mainsFit = (extra) => sel.length <= lim.main || sel.filter((x) => x.pref === 'main').length + extra <= lim.main;
    // The chosen tile's stream as it plays now (Auto: the one at the clock),
    // for the files, a download, the clip.
    const curStream = () => {
      const x = streamOf(sel[curI] || { pref: 'main' }), t = tiles[curI];
      return x !== 'auto' ? x : t ? t.stream() : 'main';
    };
    // The clock: the chosen tile's while its video moves, else another's
    // that does (the chosen one at its video's end, or at a gap); a tile
    // whose clock has not moved for 1.5 s while playing has stalled.
    const moved = new Map();            // tile -> { t, w }: its clock, when it last moved
    const stalled = (x) => { const m = moved.get(x); return !pagePaused && !!m && performance.now() - m.w > 1500; };
    const master = () => {
      const ok = tiles.filter((x) => x.active());
      const c = curT();
      return (c && ok.includes(c) && !stalled(c) ? c : ok.find((x) => !stalled(x))) || (c && c.active() ? c : ok[0]);
    };
    function buildTiles() {
      for (const t of tiles) t.destroy();
      tiles = [];
      moved.clear();
      viewEl.textContent = '';
      // the live view's grids (the screen's ui_play.c tiles_place): 2x2 up
      // to 4, 3x3 up to 9, 2+8 for 10 (two 2 x 2 across the top of a 4 x 4
      // grid, two rows of four under them), 4x4 up to 16, ...
      const n = Math.max(1, sel.length), ten = n === 10;
      const side = ten ? 4 : Math.ceil(Math.sqrt(n));
      const cellOf = (i) => (ten ? (i < 2 ? [i * 2, 0, 2, 2] : [(i - 2) % 4, 2 + Math.floor((i - 2) / 4), 1, 1]) : [i % side, Math.floor(i / side), 1, 1]);
      viewEl.classList.toggle('four', sel.length > 1);
      viewEl.style.gridTemplateColumns = 'repeat(' + side + ', 1fr)';
      viewEl.style.gridTemplateRows = 'repeat(' + side + ', 1fr)';
      viewEl.classList.toggle('many', side > 3);
      if (curI >= sel.length) curI = 0;
      sel.forEach((s, i) => {
        const holder = h('div.ptile' + (i === curI && sel.length > 1 ? '.cur' : ''), { dataset: { cam: String(s.cam) } });
        const [cx, cy, cw, chh] = cellOf(i);
        holder.style.gridColumn = (cx + 1) + ' / span ' + cw;
        holder.style.gridRow = (cy + 1) + ' / span ' + chh;
        if (cw > 1 && side > 3) holder.classList.add('big');
        holder.addEventListener('click', () => chooseTile(i));
        // as the screen's: a double-click plays that camera's main stream
        // alone from the same moment; again, or Esc, the cameras before
        holder.addEventListener('dblclick', (e) => { e.preventDefault(); if (solo) soloLeave(); else soloEnter(i); });
        viewEl.appendChild(holder);
        const t = Tile(s.cam, holder, { speed: () => SPEEDS[speedI], stream: () => streamOf(s), paused: () => pagePaused,
          mode: (m) => { if (i === curI) showMode(m); }, say: () => {} });
        tiles.push(t);
        VG.zoomable(holder, { allowed: () => sel.length < 2 || !matchMedia('(hover: none) and (pointer: coarse)').matches });
      });
      soundSync();
      chBtns.forEach((b, k) => { const on = sel.some((s) => s.cam === list[k].camera); b.classList.toggle('on', on); b.setAttribute('aria-pressed', String(on)); });
      // a Main over the Mode's count plays Auto, and says so (as the screen's)
      stream.value = sel[curI] && streamOf(sel[curI]) === 'auto' ? 'auto' : (sel[curI] || {}).pref || 'auto';
      if (!solo) {                            // the cameras chosen, not one opened alone
        VG.store('pb-cams', sel);
        VG.store('pb-cam', curCam());
      }
    }
    // A tile double-clicked: its camera's main stream alone, at the same
    // moment; the cameras before kept to come back to (solo).
    function soloAt() { const m = master(); return m ? m.recNow() : null; }
    function soloEnter(i) {
      if (solo || sel.length < 2 || !sel[i]) return;
      const at = soloAt();
      solo = { sel: sel.slice(), curI: i };
      sel = [{ cam: sel[i].cam, pref: 'main' }];
      curI = 0;
      clipDrop();
      buildTiles();
      loadDays();
      const g = cmd;
      loadDay().then((ok) => { if (ok && at != null && g === cmd && !closed) playAll(at, false); });
      VG.toast('CAM' + sel[0].cam + "'s main stream alone: double-click or Esc for the " + solo.sel.length + ' cameras');
    }
    function soloLeave() {
      if (!solo) return;
      const at = soloAt();
      sel = solo.sel;
      curI = solo.curI;
      solo = null;
      clipDrop();
      buildTiles();
      loadDays();
      const g = cmd;
      loadDay().then((ok) => { if (ok && at != null && g === cmd && !closed) playAll(at, false); });
    }
    const soloKey = (e) => {
      // not Esc meant for a field or a dialog
      if (e.key !== 'Escape' || !solo || e.defaultPrevented || (e.target.closest && e.target.closest('input,select,textarea,dialog,.modal'))) return;
      e.preventDefault();
      soloLeave();
    };
    document.addEventListener('keydown', soloKey);
    function chooseTile(i) {
      if (i === curI || i >= tiles.length) return;
      curI = i;
      clipDrop();                             // the clip was the other tile's
      [...viewEl.children].forEach((c, k) => c.classList.toggle('cur', k === curI && sel.length > 1));
      stream.value = streamOf(sel[curI]) === 'auto' ? 'auto' : sel[curI].pref;
      soundSync();
      loadPics();
      loadSegs();
      drawBar();
    }
    function toggleCam(cam) {
      const at = master() ? master().recNow() : null, i = sel.findIndex((s) => s.cam === cam);
      if (i >= 0) {
        if (sel.length === 1) return;         // one camera is always played
        solo = null;                          // cameras chosen again: no way back to before
        // the chosen camera stays chosen; when it is the one taken out, its neighbour
        const keep = (sel[curI] || {}).cam;
        sel.splice(i, 1);
        const k = sel.findIndex((s) => s.cam === keep);
        curI = k >= 0 ? k : Math.min(i, sel.length - 1);
      } else if (sel.length >= lim.sub) {
        VG.toast('At most ' + lim.sub + ' cameras at once (Operation > Mode)', 'bad');
        return;
      } else { solo = null; sel.push({ cam, pref: 'auto' }); }
      clipDrop();
      buildTiles();
      loadDays();
      const g = cmd;
      loadDay().then((ok) => { if (ok && at != null && g === cmd && !closed) playAll(at, false); });
    }
    function showMode(m) {
      const S = SPEEDS[speedI];
      modeL.textContent = S === 1 ? '' : m.keys ? 'keyframes' : 'every picture';
      modeL.title = m.keys ? 'Keyframes only' : 'Every picture';
    }
    // The sound follows the chosen tile (one at a time, as on the screen).
    function soundSync() {
      tiles.forEach((t, i) => {
        t.video.muted = i !== curI || Number(vol.value) === 0;
        t.video.volume = Number(vol.value) / 100;
      });
    }
    vol.oninput = () => { VG.store('pb-vol', Number(vol.value)); soundSync(); };
    // Every tile from t; a camera without video there says so in its tile.
    // The operator's (user): a command, playing; the page's own (a camera
    // or a stream changed) keeps Pause as it was.
    function playAll(t, user = true) {
      if (user) { ++cmd; pagePaused = false; }
      pageMsg.textContent = '';
      moved.clear();
      for (const x of tiles) x.play(t);
    }

    // ---- the month, the day, the tracks ----
    const cursor = h('div.cursor');
    let daysGen = 0, dayStart = 0, spansBy = {}, segsGen = 0, picsGen = 0;
    const allSpans = () => Object.values(spansBy).flat().sort((a, b) => a.from - b.from);
    // The days a tile can play: its stream's (Auto, with more than one
    // camera: the sub-stream's days too, which it plays there).
    async function loadDays() {
      const my = ++daysGen, m = new Date(month), ym = m.getFullYear() + '-' + pad(m.getMonth() + 1), cams = sel.map((s) => ({ ...s, st: streamOf(s) }));
      calMon.textContent = MONTHS[m.getMonth()] + ' ' + m.getFullYear();
      const has = new Set();
      let err = null;
      await Promise.all(cams.map(async (s) => {
        const [a, b] = await Promise.all([VG.api('GET', '/record/days?camera=' + s.cam + '&stream=main&month=' + ym),
          VG.api('GET', '/record/days?camera=' + s.cam + '&stream=sub&month=' + ym)]);
        if (!a.ok) err = a;
        const sub = new Set(b.ok ? b.data.days : []), st = s.st;
        if (st !== 'sub') for (const d of (a.ok ? a.data.days : [])) has.add(d);
        if (st !== 'main') for (const d of sub) has.add(d);
      }));
      if (my !== daysGen || closed) return;
      calDays.textContent = '';
      for (const w of ['Mo', 'Tu', 'We', 'Th', 'Fr', 'Sa', 'Su']) calDays.appendChild(h('span.wd', w));
      for (let i = (m.getDay() + 6) % 7; i > 0; --i) calDays.appendChild(h('span'));
      const n = new Date(m.getFullYear(), m.getMonth() + 1, 0).getDate();
      for (let d = 1; d <= n; ++d) {
        const v = ym + '-' + pad(d);
        const b = h('button', { type: 'button', title: v + (has.has(d) ? ': video' : ': no video'), 'aria-pressed': String(v === day) }, String(d));
        if (has.has(d)) b.classList.add('has');
        if (v === day) b.classList.add('sel');
        b.onclick = () => { day = v; ++cmd; for (const t of tiles) t.reset(); loadDays(); loadDay(); };
        calDays.appendChild(b);
      }
      if (err) calDays.appendChild(h('span.muted', { style: { gridColumn: '1 / -1' } }, VG.why(err)));
    }
    // The timeline as the screen's: a track a camera, a window of the day
    // (24h, 6h, 1h, 10m, around the playhead), the events the filter lets
    // through, the clip.
    const view = { v0: 0, len: 86400 };
    const pctOf = (t) => Math.max(0, Math.min(100, (t - view.v0) * 100 / view.len));
    const evShown = (e) => filter.value === 'all' || (filter.value === 'event' ? true : filter.value === 'continuous' ? false : e.type === filter.value);
    // a row's recording and events: one camera's spans, or All's merged
    function fillTrack(track, spans, p) {
      const last = {};
      for (const s of spans) {
        if (s.to < view.v0 || s.from > view.v0 + view.len) continue;
        // as the screen's filter: the recording for All and Continuous,
        // the events of the kinds chosen, nothing else
        if (filter.value === 'all' || filter.value === 'continuous')
          track.appendChild(h('div.sp-rec', { style: { left: p(s.from), width: 'calc(' + p(s.to) + ' - ' + p(s.from) + ' + 1px)' } }));
        if (filter.value === 'continuous') continue;
        for (const e of (s.events || []).filter(evShown)) {
          // many cameras' marks: one a kind a quarter of a percent (thousands
          // of divs otherwise), a longer event always
          const x = Math.round(pctOf(e.time) * 4);
          if (spans.merged && x === last[e.type] && (e.duration || 0) * 400 < view.len) continue;
          last[e.type] = x;
          track.appendChild(h('div.sp-ev', { title: e.type, style: { left: p(e.time), width: 'calc(' + Math.max(0.1, (e.duration || 1) * 100 / view.len) + '% + 2px)',
            background: 'var(' + (TRACK[e.type] || '--vg-color-track-motion') + ')' } }));
        }
      }
    }
    // the timeline's rows: a camera each up to TL_ROWS, else All, then the
    // chosen tile's and those after it (the screen's tl_row_track)
    const rowTrack = (row) => {
      if (sel.length <= TL_ROWS) return row < sel.length ? row : -1;
      if (row === 0) return 'all';
      return Math.min(curI, sel.length - (TL_ROWS - 1)) + row - 1;
    };
    function allMerged() {
      const sp = allSpans().map((x) => ({ from: x.from, to: x.to, events: x.events || [] }));
      const out = [];
      for (const x of sp) {
        const l = out[out.length - 1];
        if (l && x.from <= l.to) { l.to = Math.max(l.to, x.to); l.events = l.events.concat(x.events); } else out.push(x);
      }
      for (const x of out) x.events.sort((a, b) => a.time - b.time);
      out.merged = true;
      return out;
    }
    function drawBar() {
      bar.textContent = '';
      const p = (t) => pctOf(t) + '%';
      const n = Math.min(TL_ROWS, Math.max(1, sel.length));
      for (let row = 0; row < n; ++row) {
        const k = rowTrack(row);
        if (k === -1) continue;
        const all = k === 'all', sv = all ? null : sel[k];
        const track = h('div.track' + (!all && k === curI && sel.length > 1 ? '.cur' : ''), { style: { top: (row * 100 / n) + '%', height: (100 / n) + '%' },
          title: all ? 'All ' + sel.length + ' cameras' : 'CAM' + sv.cam });
        // its number chooses that tile, as the screen's
        if (sel.length > 1) track.appendChild(h('span.tnum', all ? {} : { style: { cursor: 'pointer', pointerEvents: 'auto' }, on: { click: (e) => { e.stopPropagation(); chooseTile(k); } } }, all ? 'All' : String(sv.cam)));
        fillTrack(track, all ? allMerged() : spansBy[sv.cam] || [], p);
        bar.appendChild(track);
      }
      if (clip.a != null) {
        const a = clip.a, b = clip.b != null ? clip.b : a;
        bar.appendChild(h('div.sp-clip', { style: { left: p(Math.min(a, b)), width: 'calc(' + p(Math.max(a, b)) + ' - ' + p(Math.min(a, b)) + ' + 2px)' } }));
      }
      bar.appendChild(cursor);
      hours.textContent = '';
      // a label every so often that they stay apart (about 56 px a label: a phone's narrow timeline has fewer)
      const px = bar.clientWidth || 800;
      const step = [60, 300, 600, 1800, 3600, 7200, 10800, 21600].find((x) => px * x / view.len >= 56) || 21600;
      for (let t = Math.ceil(view.v0 / step) * step; t < view.v0 + view.len; t += step) {
        const d = new Date(t * 1000);
        hours.appendChild(h('span', { style: { left: pctOf(t) + '%' } }, pad(d.getHours()) + ':' + pad(d.getMinutes())));
      }
    }
    function zoomTo(len) {
      const m = master(), at = m ? m.recNow() : view.v0 + view.len / 2;
      view.len = len;
      view.v0 = Math.max(dayStart, Math.min(dayStart + 86400 - len, at - len / 2));
      drawBar();
    }
    // The day's tracks; false when a later load (another day, cameras,
    // stream) or leaving the page made this one stale.
    let dayGen = 0;
    async function loadDay() {
      const my = ++dayGen, d0 = new Date(day + 'T00:00').getTime() / 1000, cams = sel.slice();
      dayStart = d0;
      const out = {};
      let err = null;
      await Promise.all(cams.map(async (s) => {
        const r = await VG.api('GET', '/record/spans?camera=' + s.cam + '&stream=' + streamOf(s) + '&from=' + d0 + '&to=' + (d0 + 86400));
        if (!r.ok) err = r;
        out[s.cam] = r.ok ? r.data.spans : [];
      }));
      if (my !== dayGen || closed) return false;
      spansBy = out;
      view.v0 = dayStart;
      view.len = Math.min(view.len, 86400);
      drawBar();
      const n = allSpans().length;
      pageMsg.textContent = err && !n ? VG.why(err) : n ? n + ' recorded span(s): click the timeline to play from there.' : 'No video on this day.';
      loadPics();
      loadSegs();
      return true;
    }
    // The chosen tile's camera's segments, as a recorder lists its files
    // (of the stream it plays: Auto's at the clock, again when that changes).
    let segsStream = '';
    async function loadSegs() {
      const my = ++segsGen, s = sel[curI];
      segs.textContent = '';
      if (!s) return;
      segsStream = curStream();
      const q = 'camera=' + s.cam + '&stream=' + segsStream;
      const r = await VG.api('GET', '/record/segments?' + q + '&from=' + dayStart + '&to=' + (dayStart + 86400));
      if (my !== segsGen || !r.ok || !r.data.segments.length) return;
      const len = (x0) => { const x = Math.round(x0); return Math.floor(x / 3600) + ':' + pad(Math.floor(x / 60) % 60) + ':' + pad(x % 60); };
      const mb = (b) => (b >= 1e9 ? (b / 1e9).toFixed(1) + ' GB' : Math.max(0.1, b / 1e6).toFixed(1) + ' MB');
      segs.appendChild(h('h4', 'Files: CAM' + s.cam));
      segs.appendChild(h('div.scroll', { style: { maxHeight: '40vh' } }, h('table.t', h('thead', h('tr', ['Start', 'End', 'Length', 'Size', 'Kind', ''].map((x) => h('th', x)))),
        h('tbody', r.data.segments.map((g) => {
          const kind = (g.kind === 'event' ? 'Event' : 'Continuous') + (g.events.length ? ': ' + g.events.join(', ') : '');
          const get = h('a', { href: '/api/v1/record/export.mp4?' + q + '&from=' + g.from + '&to=' + g.to, title: 'This segment as an MP4 file' }, 'Download');
          const tr = h('tr', { style: { cursor: 'pointer' } }, h('td', hms(new Date(g.from * 1000))), h('td', hms(new Date(g.to * 1000))),
            h('td', len(g.to - g.from)), h('td', mb(g.bytes)), h('td', kind), h('td', get));
          tr.onclick = (e) => { if (e.target !== get) playAll(Math.max(dayStart, g.from)); };
          return tr;
        })))));
    }
    // The chosen tile's camera's detections with pictures that day.
    async function loadPics() {
      const my = ++picsGen, s = sel[curI];
      pics.textContent = '';
      if (!s) return;
      const r = await VG.api('GET', '/ai/images?camera=' + s.cam + '&from=' + dayStart + '&to=' + (dayStart + 86400) + '&limit=60');
      if (my !== picsGen || !r.ok || !r.data.images.length) return;
      for (const im of r.data.images) {
        const t = new Date(im.time * 1000);
        const what = im.plate ? 'Plate ' + im.plate : im.kind === 'human' ? 'Person' : im.kind === 'face' ? 'Face' : 'Vehicle';
        const pic = im.pictures.target ? 'target' : 'full';
        const img = h('img', { src: '/api/v1/ai/images/' + im.id + '/image?kind=' + pic, alt: what, loading: 'lazy',
          style: { height: '64px', maxWidth: '120px', objectFit: 'contain', background: '#000', display: 'block' } });
        const card = h('a', { href: '#', title: hms(t) + '  ' + what + (im.confidence >= 0 ? '  ' + im.confidence + ' %' : ''),
          style: { flex: '0 0 auto', textAlign: 'center', fontSize: '11px', color: 'var(--vg-color-text2)', textDecoration: 'none' } },
          img, h('div', hms(t)));
        card.onclick = (e) => { e.preventDefault(); playAll(Math.max(dayStart, Math.floor(im.time) - 5)); };
        pics.appendChild(card);
      }
    }

    // ---- the clock: the chosen tile's, the others kept to it ----
    const resyncAt = new Map();
    const tick = setInterval(() => {
      const wall = performance.now();
      for (const t of tiles) {
        t.tick();
        const now = t.active() ? t.recNow() : null, was = moved.get(t);
        if (now == null) moved.delete(t);
        else if (!was || Math.abs(now - was.t) > 0.05 || t.paused()) moved.set(t, { t: now, w: wall });
        t.holder.dataset.t = now == null ? '' : now.toFixed(2);       // for a look, and the tests
      }
      if (curT() && sel[curI] && curStream() !== segsStream) loadSegs();
      const m = master();
      playBtn.textContent = '';
      playBtn.appendChild(icon(pagePaused || !m ? 'play' : 'pause'));
      if (!m) {
        // every tile waits for its camera's video: no clock comes to it;
        // the earliest starts (as one camera starts where its video does)
        const ws = tiles.filter((x) => x.waiting() != null).sort((a, b) => a.waiting() - b.waiting());
        if (ws.length) ws[0].wake();
        return;
      }
      const t = m.recNow(), S = SPEEDS[speedI];
      clock.textContent = day + '  ' + hms(new Date(t * 1000));
      if (view.len < 86400 && (t < view.v0 || t > view.v0 + view.len)) { view.v0 = Math.max(dayStart, Math.min(dayStart + 86400 - view.len, t - view.len / 10)); drawBar(); }
      cursor.style.display = t >= view.v0 && t < view.v0 + view.len ? '' : 'none';
      cursor.style.left = pctOf(t) + '%';
      // A tile waiting for its camera's video starts when the clock comes
      // to it; one drifted from the clock (a slower decoder, a gap, the end
      // of its video) is set to it again, not more than every few seconds;
      // each takes the page's Pause.
      for (const x of tiles) {
        const w = x.waiting();
        if (w != null) { if (t >= w) x.wake(); continue; }
        if (x === m || !x.active()) continue;
        const d = Math.abs(x.recNow() - t);
        if (d > Math.max(2, S) && wall - (resyncAt.get(x) || 0) > 5000) { resyncAt.set(x, wall); moved.delete(x); x.play(t); }
        else if (pagePaused !== x.paused()) { if (pagePaused) x.pause(); else x.resume(); }
      }
      if (pagePaused !== m.paused()) { if (pagePaused) m.pause(); else m.resume(); }
    }, 400);

    bar.addEventListener('click', (e) => {
      const r = bar.getBoundingClientRect();
      const t = view.v0 + Math.floor((e.clientX - r.left) / r.width * view.len);
      // A click between spans plays from the next one (of any camera), one
      // past the last from the last one, and never in a span's last
      // seconds, which the store may not have indexed yet.
      const sp = allSpans(), s = sp.find((x) => x.to > t) || sp[sp.length - 1];
      if (!s) { playAll(t); return; }
      playAll(Math.max(s.from, Math.min(t < s.from ? s.from : t, s.to - 3)));
    });
    playBtn.onclick = () => {
      if (!master()) return;
      ++cmd;
      pagePaused = !pagePaused;
      for (const t of tiles) if (t.active()) { if (pagePaused) t.pause(); else t.resume(); }
    };
    dl.onclick = (e) => {
      e.preventDefault();
      const m = curT(), sp = spansBy[curCam()] || [];
      const t = m && m.active() ? Math.floor(m.recNow()) : (sp[0] ? Math.floor(sp[0].from) : dayStart);
      location.href = '/api/v1/record/export.mp4?camera=' + curCam() + '&stream=' + curStream() + '&from=' + t + '&to=' + (t + 600);
    };
    stream.onchange = () => {
      const s = sel[curI];
      if (!s) return;
      if (stream.value === 'main' && s.pref !== 'main' && !mainsFit(1)) {
        VG.toast('Main streams: ' + lim.main + ' at once (Operation > Mode)', 'bad');
        stream.value = s.pref;
        return;
      }
      s.pref = stream.value;
      clipDrop();
      VG.store('pb-cams', sel);
      const t = curT(), m = master(), at = m ? m.recNow() : null, g = cmd;
      loadDays();
      loadDay().then((ok) => { if (ok && t && at != null && g === cmd && !closed && tiles.includes(t)) { moved.delete(t); t.play(at); } });
    };
    filter.onchange = drawBar;
    zoomSel.onchange = () => zoomTo(Number(zoomSel.value));
    // Previous and Next: the recorded span (of any camera playing) before or
    // after now, or the event of the filter, as the screen's |< and >|.
    const marks = () => {
      const l = [];
      for (const s of allSpans()) {
        if (filter.value === 'all' || filter.value === 'continuous') l.push(s.from);
        else for (const e of (s.events || []).filter(evShown)) l.push(Math.max(s.from, e.time - 5));
      }
      return l.sort((a, b) => a - b);
    };
    prevBtn.onclick = () => {
      const m = master(), now = m ? m.recNow() : dayStart + 86400;
      const l = marks().filter((t) => t < now - 2);
      if (!l.length) { pageMsg.textContent = 'Nothing before this day'; return; }
      playAll(l[l.length - 1]);
    };
    nextBtn.onclick = () => {
      const m = master(), now = m ? m.recNow() : dayStart - 1;
      const t = marks().find((x) => x > now + 1);
      if (t == null) { pageMsg.textContent = 'Nothing more this day'; return; }
      playAll(t);
    };
    goto.onkeydown = (e) => {
      if (e.key !== 'Enter') return;
      const m = /^(\d{1,2}):?(\d{2}):?(\d{2})?$/.exec(goto.value.trim());
      if (!m || Number(m[1]) > 23 || Number(m[2]) > 59 || Number(m[3] || 0) > 59) { VG.toast('A time is HH:MM:SS', 'bad'); return; }
      playAll(dayStart + Number(m[1]) * 3600 + Number(m[2]) * 60 + Number(m[3] || 0));
    };
    // The clip: its start, then its end (the clock's); Save backs up the
    // chosen tile's camera to a disk or a share (as the screen's), or
    // downloads it here.
    clipBtn.onclick = () => {
      const m = master(), t = m ? Math.floor(m.recNow()) : null;
      if (t == null) { VG.toast('Play first: the clip starts and ends where it plays', 'bad'); return; }
      const st = curStream();
      // the clip's stream its start's (a change of Stream drops the clip)
      if (clip.a == null || clip.b != null || clip.cam !== curCam()) { clip.a = t; clip.b = null; clip.cam = curCam(); clip.stream = st; } else clip.b = t;
      clipBtn.classList.toggle('on', clip.b == null);
      saveBtn.classList.toggle('hidden', clip.b == null);
      drawBar();
    };
    saveBtn.onclick = async () => {
      if (clip.a == null || clip.b == null) { VG.toast('Save: set the start and the end first', 'bad'); return; }
      const from = Math.min(clip.a, clip.b), to = Math.max(clip.a, clip.b) + 1, cam = clip.cam, st = clip.stream;
      const d = await VG.api('GET', '/backup/destinations');
      const dest = d.ok && (d.data.destinations || []).find((x) => x.usable);
      const href = '/api/v1/record/export.mp4?camera=' + cam + '&stream=' + st + '&from=' + from + '&to=' + to;
      const yes = dest && VG.can('backup') && await VG.ask({ title: 'Save the clip?', yes: 'Back up', body: h('div',
        h('p', 'CAM' + cam + ', ' + hms(new Date(from * 1000)) + ' to ' + hms(new Date(to * 1000)) + ', to ' + dest.label + '.'),
        h('p', 'Or ', h('a', { href }, 'download it to this computer'), '.')) });
      if (yes) {
        const r = await VG.api('POST', '/backup/jobs', { cameras: [cam], from, to, stream: st, dest: dest.id });
        VG.toast(r.ok ? 'Backing up a range from here: Backup > Jobs' : 'The backup cannot start: ' + VG.why(r), r.ok ? 'ok' : 'bad');
      } else if (!dest || !VG.can('backup')) location.href = href;
      clip.a = clip.b = null;
      saveBtn.classList.add('hidden');
      drawBar();
    };
    // Snapshot: the chosen tile's picture now, as a JPEG file.
    snapBtn.onclick = () => {
      const t = curT(), sf = t && t.soft(), src = sf && sf.canvas ? sf.canvas : t && t.video;
      const w = src && (src.videoWidth || src.width), hh = src && (src.videoHeight || src.height);
      if (!t || !w || !t.active()) { VG.toast('Snapshot: nothing playing', 'bad'); return; }
      const c = document.createElement('canvas');
      c.width = w; c.height = hh;
      c.getContext('2d').drawImage(src, 0, 0, w, hh);
      // its name the picture's time, read with it (the encoding comes later)
      const name = 'CAM' + t.cam + '_' + VG.stamp(new Date(t.recNow() * 1000)) + '.jpg';
      c.toBlob((b) => VG.save(b, name), 'image/jpeg', 0.92);
    };
    lostBtn.onclick = () => {
      const t = curT();
      if (!t) { VG.toast('Choose a camera first', 'bad'); return; }
      const at = t.active() ? Math.floor(t.recNow()) : Math.floor(Date.now() / 1000) - 300;
      VG.go('#/ai/lost/' + t.cam + '/' + at);
    };
    // Digital zoom: VG.zoomable (app.js), each tile its own, as Live's.
    // the hour labels' spacing follows the timeline's width (a phone turned, a window narrowed)
    let barW = 0;
    const ro = typeof ResizeObserver === 'function' ? new ResizeObserver(() => { if (bar.clientWidth !== barW) { barW = bar.clientWidth; drawBar(); } }) : null;
    if (ro) ro.observe(bar);
    // the Mode's limits first, then the cameras kept (as many as it plays)
    VG.api('GET', '/record/status').then((r) => {
      if (closed) return;
      const pb = r.ok && r.data.playback;
      if (pb && pb.sub >= 1) { lim.sub = pb.sub; lim.main = Math.max(1, Math.min(pb.main, pb.sub)); }
      if (sel.length > lim.sub) sel = sel.slice(0, lim.sub);
      buildTiles();
      loadDays();
      const g0 = cmd;
      loadDay().then((ok) => { if (ok && want && g0 === cmd && !closed) playAll(want.t); });
    });
    return () => { closed = true; document.removeEventListener('keydown', soloKey); clearInterval(tick); if (ro) ro.disconnect(); for (const t of tiles) t.destroy(); };
  }

  VG.page({ id: 'playback', title: 'Playback', icon: 'play', order: 20, perm: 'playback', probe: '/record/status', render });
})();
