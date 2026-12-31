// SPDX-License-Identifier: GPL-3.0-or-later
// playback.js: recordings played back (docs/web.md "Playback"), as the
// screen's Playback (src/ui/ui_play.c): the video, the month (GET
// /record/days), the channels, the controls and a timeline of the day
// (/record/spans, with their events), each tile a <video> fed with Media
// Source Extensions from /record/init and /record/fragments, the recording
// store's own fMP4, a few fragments at a time ahead of the playhead. The
// day's files (/record/segments, record.block) are a drop-down's.
'use strict';
(function () {
  const { h, icon } = VG;
  const AHEAD = 20;            // s of video fetched ahead of the playhead
  const REV_DAYS = 3;          // backwards: how far one start goes (their times are s since this long before it)
  const pad = (n) => String(n).padStart(2, '0');
  const ymd = (d) => d.getFullYear() + '-' + pad(d.getMonth() + 1) + '-' + pad(d.getDate());
  const F = VG.fmt, hms = (d) => F.time(d);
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

  const MONTHS = [T('January'), T('February'), T('March'), T('April'), T('May'), T('June'), T('July'), T('August'), T('September'), T('October'), T('November'), T('December')];
  // the screen's speeds (ui_play.c k_mag); backwards the same from 1x, keyframes
  const SPEEDS = [0.25, 0.5, 1, 2, 4, 8, 16, 32, 64, 128];
  const X1 = SPEEDS.indexOf(1);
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


  // Backwards: keyframe fragments (keys=1, a picture a fragment held for its
  // length) put in the opposite order. A run of them cut into its fragments,
  // each with its picture's time and length, s since the fragments' base.
  function pieces(u, vid) {
    const out = [];
    let at = -1, t0 = 0, d = 0;
    boxes(u, 0, u.length, (t, a, b) => {
      if (t === 'moof') {
        at = a;
        d = 0;
        boxes(u, a + 8, b, (tt, ta, tb) => {
          if (tt !== 'traf') return true;
          const tfhd = child(u, ta + 8, tb, 'tfhd'), tfdt = child(u, ta + 8, tb, 'tfdt'), trun = child(u, ta + 8, tb, 'trun');
          if (!tfhd || !tfdt || !trun || be32(u, tfhd[0] + 12) !== vid.id) return true;
          t0 = (u[tfdt[0] + 8] === 1 ? be32(u, tfdt[0] + 12) * 4294967296 + be32(u, tfdt[0] + 16) : be32(u, tfdt[0] + 12)) / vid.scale;
          const hf = be32(u, tfhd[0] + 8) & 0xffffff, rf = be32(u, trun[0] + 8) & 0xffffff, c = be32(u, trun[0] + 12);
          const dd = hf & 8 ? be32(u, tfhd[0] + 16 + (hf & 1 ? 8 : 0) + (hf & 2 ? 4 : 0)) : 0;
          const stride = (rf & 0x100 ? 4 : 0) + (rf & 0x200 ? 4 : 0) + (rf & 0x400 ? 4 : 0) + (rf & 0x800 ? 4 : 0);
          let q = trun[0] + 16 + (rf & 1 ? 4 : 0) + (rf & 4 ? 4 : 0);
          for (let i = 0; i < c; ++i, q += stride) d += (rf & 0x100 ? be32(u, q) : dd) / vid.scale;
          return true;
        });
      } else if (t === 'mdat' && at >= 0) {
        if (d > 0) out.push({ t: t0, d, u: u.slice(at, b) });
        at = -1;
      }
      return true;
    });
    return out;
  }
  // A piece's decode time set (64 bits, the recorder's), s.
  function settime(u, vid, t) {
    const moof = child(u, 0, u.length, 'moof');
    boxes(u, moof[0] + 8, moof[1], (tt, ta, tb) => {
      const tfdt = tt === 'traf' && child(u, ta + 8, tb, 'tfdt');
      if (!tfdt) return true;
      const v = Math.max(0, Math.round(t * vid.scale)), wide = u[tfdt[0] + 8] === 1;
      const put = (i, x) => { u[i] = x >>> 24; u[i + 1] = (x >>> 16) & 255; u[i + 2] = (x >>> 8) & 255; u[i + 3] = x & 255; };
      if (wide) { put(tfdt[0] + 12, Math.floor(v / 4294967296)); put(tfdt[0] + 16, v % 4294967296); } else put(tfdt[0] + 12, v);
      return true;
    });
  }
  const same = (a, b) => a.length === b.length && a.every((x, i) => x === b[i]);

  const fresh = () => ({ fps: 25, gop: 0, lastKey: -1, bps: 0, cap: Infinity });
  const playable = (codecs) => !!window.MediaSource && MediaSource.isTypeSupported('video/mp4; codecs="' + codecs + '"');
  const codecName = (codecs) => (codecs.startsWith('hvc1') || codecs.startsWith('hev1') ? 'H.265' : codecs);

  // One tile's player: a camera's recording into its <video> (MSE) or the
  // software decoder's canvas, from a time, at the page's speed. Its own
  // measures (pictures a second, GOP, bytes a second, what the decoder
  // keeps up with) choose every picture or keyframes, as one camera did.
  // o: { speed() -> S, rev() -> backwards, gap(t), stream() -> 'main' | 'sub' | 'auto', paused() -> the
  // page's Pause, mode(m) }. Auto is the recorder's (stream=auto,
  // docs/api.md): the sub-stream where it has video, else the main one; the
  // recorder says which (X-Vigil-Stream) and where the other takes over (a
  // format change there: a new init segment).
  function Tile(cam, holder, o) {
    const tl = { cam, holder };
    const video = h('video', { muted: true, playsInline: true, controls: false });
    video.muted = true;
    const msg = h('div.msg.muted');
    holder.append(video, msg);
    tl.video = video;
    tl.msg = msg;
    let soft = null;
    // What is playing: the stream, keyframes only or every picture, and
    // the re-timing k (MSE: the fragments' times divided by k so that the
    // browser's playbackRate stays within MSE_RATE_MAX; the clock is
    // base + currentTime * k; backwards, base + R - currentTime * k).
    let cur = { pref: 'main', stream: 'main', keys: false, k: 1, rev: false };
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
    // The clock is one only once the start is set: until then the player
    // stands at the fragments' base, the recorder's midnight, and the page's
    // playhead went there and back at every seek.
    let ready = false, loadGen = 0;
    let off = new AbortController();
    const raw = (path) => VG.raw('GET', path, undefined, undefined, off.signal);
    // backwards: the media's 0 (s since base), what is fetched down to, the
    // init segment they go with, the spans looked up for the next ones
    let R = 0, revEnd = 0, revInit = null, revSpans = null;
    const say = (t) => { msg.textContent = t; };
    function reset() {
      ++playGen;
      stop = true;
      waitFrom = null;
      pend = null;
      ready = false;
      revSpans = null;
      // what the last start still fetches: given up, the link is the next one's
      off.abort();
      off = new AbortController();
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
      const rev = o.rev();
      const keys = rev || (S > 2 && ((m.gop > 0 && S / m.gop >= KEYS_SMOOTH) || !fit));
      return { pref, stream: x, keys, k: 1, rev };
    }
    const sameMode = (a, b) => a.pref === b.pref && a.keys === b.keys && a.rev === b.rev;
    const player = () => soft || video;
    const mNow = () => (soft ? soft.currentTime : video.currentTime * cur.k);
    const recAt = (m) => (cur.rev ? base + R - m : base + m);
    const recNow = () => recAt(mNow());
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
      if ((sb || soft) && ready && (!sameMode(want, cur) || (!soft && k !== cur.k))) {
        const paused = player().paused, t = recNow();
        const p = play(t), g = playGen;
        p.then(() => { if (paused && playGen === g && (sb || soft)) player().pause(); });
        return;
      }
      // still loading: from the start asked for, when it is the other way
      // round now; the rest once it is loaded (loaded, below)
      if (!ready) { if (loadGen && loadGen === playGen && want.rev !== cur.rev) play(startT); return; }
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
    function play(t) {
      const l = load(t), my = playGen;
      return l.catch((e) => { if (my === playGen && e.name !== 'AbortError') say(T('The player stopped: {0}', e.message)); })
        .then(() => { if (loadGen === my) loadGen = 0; });
    }
    async function load(t) {
      reset();
      const my = ++playGen;
      loadGen = my;
      stop = false;
      startT = t;
      firstAt = 0;
      const S = o.speed();
      cur = choose(S);
      cur.k = Math.max(1, S / MSE_RATE_MAX);
      // The sound only where the pictures are neither keyframes only nor
      // re-timed: it would not go with them (it is never heard but at 1x).
      const noAudio = cur.keys || cur.k > 1;
      say(T('Loading...'));
      let w = null;                             // backwards: the first fragments, their init with them
      if (cur.rev) {
        base = Math.floor(t) - REV_DAYS * 86400;
        try { w = await before(t, my, true); } catch (e) { if (my === playGen) say(T('The player stopped: {0}', e.message)); return; }
        if (my !== playGen) return;
        if (!w) { say(T('No recording before here')); return; }
      }
      const r = w ? w.r : await raw('/record/init?camera=' + cam + '&stream=' + cur.pref + '&at=' + t + (noAudio ? '&audio=0' : ''));
      if (my !== playGen) return;
      if (!r || !r.ok) { say(r ? (r.status === 404 ? T('No recording from here') : T('No video there ({0})', r.status)) : T('The recorder does not answer')); return; }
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
      if (!playable(codecs) && !softOk) { say(T('This browser cannot play {0} (and has nothing to decode it in software).', codecName(codecs))); return; }
      const init = w ? w.init.slice().buffer : await r.arrayBuffer();
      if (my !== playGen) return;                // taken away or played elsewhere meanwhile
      vidT = initVideo(new Uint8Array(init));
      if (!vidT || !vidT.scale) { say(T('The recording\'s init segment has no video track.')); return; }
      o.mode(cur);
      if (softOk) {
        cur.k = 1;                     // the software player's clock takes any speed
        soft = new SoftPlay(holder, video, say, () => say(''));
        soft.init(init, vidT);
        soft.setRate(S);
        next = null;
        if (w) await backFirst(w); else { base = 0; await more(true); }
        if (!soft || my !== playGen) return;
        const at = later(t);
        soft.currentTime = Math.max(0, w ? base + R - at : at - base);
        if (waitFrom != null || o.paused()) soft.pause();
        lag = null;
        if (base) loaded(S);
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
      if (w) await backFirst(w); else { base = 0; await more(true); }
      if (!sb || my !== playGen || !base) return;
      say('');
      const at = later(t);
      video.currentTime = Math.max(0, w ? base + R - at : at - base) / cur.k;
      if (waitFrom == null && !o.paused()) start();
      lag = null;
      loaded(S);
    }
    // The start is set: the clock is one. The mode is chosen again only when
    // the operator changed something meanwhile: chosen again from what this
    // start measured, a link at the limit would go to and fro, a start each.
    function loaded(S) {
      ready = true;
      loadGen = 0;
      if (o.speed() !== S || o.rev() !== cur.rev || o.stream() !== cur.pref) replan();
      else if (!soft) video.playbackRate = S / cur.k;
    }
    // with sound where the browser lets a page start it so, else muted
    function start() {
      if (soft) { soft.play(); return; }
      video.play().catch(() => { video.muted = true; video.play().catch(() => {}); });
    }
    // Where the tile starts: t, or where its camera's video starts when
    // that is later (it then waits for the page's clock).
    function later(t) {
      if (cur.rev ? firstAt < t - 1 : firstAt > t + 1) {
        waitFrom = firstAt;
        say((cur.rev ? T('No video here before ') : T('No video here until ')) + hms(new Date(firstAt * 1000)));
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
    // Backwards: the keyframes of the video that ends at or before `end`, a
    // few seconds of playing of them, with the init segment they take
    // (r, init); null: none in the REV_DAYS before the start. A format
    // change (another size, Auto's other stream) ends them: what is before
    // it comes the next time, with its own init.
    async function before(end, my, first) {
      const S = o.speed(), stream = '?camera=' + cam + '&stream=' + cur.pref;
      for (let tries = 0; tries < 20; ++tries) {
        while (!revSpans || !revSpans.list.some((x) => x.from < end - 0.05)) {
          const hi = revSpans ? revSpans.from : Math.ceil(end), lo = Math.max(base, hi - 21600);
          if (hi <= base) return null;
          const q = await VG.api('GET', '/record/spans' + stream + '&from=' + lo + '&to=' + hi);
          if (my !== playGen) return null;
          revSpans = { from: lo, list: q.ok ? q.data.spans.map((x) => ({ from: x.from, to: x.to })) : [] };
        }
        const l = revSpans.list.filter((x) => x.from < end - 0.05), sp = l[l.length - 1], hi = Math.min(end, sp.to);
        // a start: a quarter of a second's playing, the picture sooner
        let a = Math.max(sp.from, hi - (first ? Math.max(6, S / 4) : Math.max(12, Math.min(S * 4, 60 * (meas[cur.stream].gop || 1)))));
        for (let cuts = 0; cuts < 8; ++cuts) {
          const r = await raw('/record/init' + stream + '&at=' + a + '&audio=0');
          if (my !== playGen || !r || !r.ok) return null;
          const init = new Uint8Array(await r.arrayBuffer()), vid = initVideo(init), list = [];
          if (!vid) return null;
          let from = a, cut = null;
          for (let first = true; from != null && from < hi; first = false) {
            const t0 = performance.now(), count = Math.min(64, Math.ceil((hi - from) / (meas[cur.stream].gop || 1)) + 1);
            const f = await raw('/record/fragments' + stream + '&keys=1&audio=0&count=' + count + '&from=' + from + (first ? '' : '&cont=1') + '&base=' + base);
            if (my !== playGen) return null;
            if (!f || !f.ok) break;
            const u = new Uint8Array(await f.arrayBuffer()), nx = f.headers.get('X-Vigil-Next');
            if (my !== playGen) return null;
            learn(r.headers.get('X-Vigil-Stream') || cur.stream, u, vid, performance.now() - t0);
            list.push(...pieces(u, vid).filter((x) => base + x.t < hi - 0.05));
            from = nx ? Number(nx) : null;
            if (f.headers.get('X-Vigil-Format-Change') === '1' && from != null && from < hi - 0.05) { cut = from; break; }
          }
          if (cut != null && cut > a) { a = cut; continue; }
          if (list.length) return { r, init, vid, list, from: base + list[0].t };
          break;
        }
        end = Math.min(a, end - 0.1);           // nothing that starts with a keyframe there: before it
      }
      return null;
    }
    // Those fragments into the player, the last one first.
    async function backwards(w) {
      revEnd = w.from;
      next = revEnd;
      for (const x of w.list.reverse()) {
        settime(x.u, w.vid, R - x.t - x.d);
        if (soft) soft.append(x.u.buffer);
      }
      if (soft) return;
      const all = new Uint8Array(w.list.reduce((n, x) => n + x.u.length, 0));
      let at = 0;
      for (const x of w.list) { all.set(x.u, at); at += x.u.length; }
      retime(all, cur.k);
      await append(all);
    }
    function backFirst(w) {
      const l = w.list[w.list.length - 1];
      revInit = w;
      R = l.t + l.d;
      firstAt = base + R;
      return backwards(w);
    }
    async function moreBack() {
      const my = playGen;
      busyGen = my;
      try {
        const w = await before(revEnd, my);
        if (my !== playGen) return;
        if (!w) next = null;
        else if (!same(w.init, revInit.init) || w.r.headers.get('X-Vigil-Stream') !== revInit.r.headers.get('X-Vigil-Stream')) { pend = revEnd; next = null; }
        else await backwards(w);
        const b = video.buffered;
        if (sb && b.length && video.currentTime - b.start(0) > 60 && !sb.updating) sb.remove(0, video.currentTime - 30);
      } catch (e) {
        if (my === playGen) say(T('The player stopped: {0}', e.message));
      } finally {
        if (busyGen === my) busyGen = -1;
      }
    }
    // A few more fragments: the first time from the keyframe before the
    // start, then on from where the last ones ended (X-Vigil-Next).
    async function more(first) {
      if (busyGen === playGen || !(sb || soft) || stop) return;
      if (cur.rev) { await moreBack(); return; }
      const my = playGen;
      busyGen = my;
      try {
        const q = first ? '&from=' + startT : '&from=' + next + '&cont=1';
        const S = o.speed();
        // a start: a few, the picture sooner over a slow link
        const one = S / (meas[cur.stream].gop || 2);         // fragments a second of playing takes
        const count = Math.min(64, first ? Math.max(3, Math.ceil(one / 4) + 1) : Math.max(8, Math.ceil(one * (cur.keys ? 1 : 2))));
        const t0 = performance.now();
        const r = await raw('/record/fragments?camera=' + cam + '&stream=' + (cur.pref === 'auto' ? 'auto' : cur.stream) +
          (cur.keys ? '&keys=1' : '') + '&count=' + count + (cur.keys || cur.k > 1 ? '&audio=0' : '') + q + (base ? '&base=' + base : ''));
        if (my !== playGen) return;
        if (!r || !r.ok) { if (first) say(T('No recording')); next = null; return; }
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
        if (my === playGen) say(T('The player stopped: {0}', e.message));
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
      if (player().paused || waitFrom != null || S <= 1 || !next || cur.rev) { lag = null; return; }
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
    // Video fetched and not played yet, s of recording.
    function left() {
      const b = video.buffered;
      return (soft ? soft.end : b.length ? b.end(b.length - 1) * cur.k : 0) - mNow();
    }
    // The page's tick: more fragments ahead, the speed kept up.
    function tick() {
      if (!(sb || soft) || !ready) return;
      const b = video.buffered, S = o.speed();
      // a gap in the recording (kept, as the recorder keeps it): the
      // browser stops at its start; on to the video after it
      if (sb && !video.paused && waitFrom == null)
        for (let i = 0; i + 1 < b.length; ++i)
          if (video.currentTime >= b.end(i) - 0.3 && video.currentTime < b.start(i + 1)) {
            const gap = (b.start(i + 1) - b.end(i)) * cur.k;
            video.currentTime = b.start(i + 1);
            if (gap > 2) o.gap(recNow());
            break;
          }
      if (soft && !soft.paused && waitFrom == null && soft.q.length && soft.q[0].t - soft.currentTime > Math.max(5, 3 * (meas[cur.stream].gop || 2))) {
        soft.currentTime = soft.q[0].t;
        o.gap(recNow());
      }
      const t = recNow(), l = left();
      // the picture at the new format's time, or at the end of what came before it
      if (pend != null && ((cur.rev ? t <= pend + 0.05 : t >= pend - 0.05) || l < 0.25)) { const x = pend; pend = null; play(x); return; }
      if (next && l < (S <= 1 ? AHEAD : Math.max(AHEAD, (cur.keys ? 10 : 4) * S))) more(false);
      judge(t + l);
    }
    // One picture on or back, paused.
    function step(d) {
      if (!ready || waitFrom != null) return;
      const dt = d / Math.max(1, Math.min(60, cur.keys ? 25 : meas[cur.stream].fps)), t = recNow() + dt;
      if (soft) { if (d > 0 && !cur.rev) soft.currentTime += dt; else play(t); return; }
      const x = video.currentTime + (cur.rev ? -dt : dt) / cur.k, b = video.buffered;
      for (let i = 0; i < b.length; ++i) if (x >= b.start(i) && x < b.end(i)) { video.currentTime = x; return; }
      play(t);
    }
    Object.assign(tl, {
      play, reset, replan, tick, recNow, player, step,
      active: () => !!(sb || soft) && ready && waitFrom == null,
      ended: () => ready && !next && pend == null && waitFrom == null && busyGen !== playGen && left() < 0.3,
      keys: () => cur.keys,
      waiting: () => (waitFrom != null && (sb || soft) ? waitFrom : null),
      wake,
      loading: () => !stop && !ready && waitFrom == null && !!loadGen && loadGen === playGen,
      paused: () => player().paused,
      pause: () => { if (soft) soft.pause(); else video.pause(); },
      resume: () => { if (waitFrom == null) start(); },
      soft: () => soft,
      stream: () => cur.stream,
      destroy: () => { stop = true; reset(); VG.aspectForget(holder); },
    });
    return tl;
  }

  // The screen's Playback (src/ui/ui_play.c), its functions, order and
  // rules: the video and, at its right, the month and the channels; under
  // them the controls and the timeline, four rows. As many cameras at once
  // as the Mode's budget plays (/record/status playback: from main streams,
  // from sub-streams) in the live view's grids. A click on a camera's button
  // adds it or takes it out; a click on a tile chooses it: Stream, Files,
  // Snapshot, the sound and Save take it, and its clock is the others'.
  // Opened it plays from 5 minutes ago, muted; #/playback/<camera>/<time>
  // opens on that camera and plays from then (AI's Play, Live's Playback).
  const TL_ROWS = 4;
  const ZOOMS = [[86400, T('24h')], [21600, T('6h')], [3600, T('1h')], [600, T('10m')]];
  // the tracks' kinds: ui_play.h UI_PLAY_K_*, ui_play_bridge.c kind_of
  const KINDS = [[T('Recording'), '--vg-color-rec'], [T('Alarm'), '--vg-color-track-alarm'], [T('Motion'), '--vg-color-track-motion'],
    [T('Vehicle'), '--vg-color-track-vehicle'], [T('Human'), '--vg-color-track-human'], [T('Animal'), '--vg-color-track-animal']];
  const KIND_OF = { motion: 2, line_crossing: 2, intrusion: 2, vehicle: 3, plate: 3, human: 4, face: 4, loitering: 4, animal: 5 };
  const kindOf = (type) => KIND_OF[type] || 1;
  const K_ALL = (1 << KINDS.length) - 1;
  // the kinds the cameras send pictures with, by their card's words
  const CARD = { human: T('Person'), face: T('Face'), vehicle: T('Vehicle'), plate: T('Plate') };
  const PREFS = [['auto', T('Auto')], ['main', T('Main')], ['sub', T('Sub')]];
  const BACK_S = 300;          // where it starts: this long ago
  const DAY_REFRESH = 60000;   // ms: today grows while it is recorded
  const NOTE_MS = 2500;
  const HOLD_MS = 10000;
  function render(el, args) {
    // what plays at once (the Mode's), known once /record/status answers
    const lim = { main: 4, sub: 4 };
    // a link's camera one there is, its time one a recording can have (2001 to 2100)
    const linkCam = Number(args && args[0]), linkT = Number(args && args[1]);
    const maxCh = Math.max(16, ((VG.status && VG.status.channels) || []).length);
    const want = args && /^\d+$/.test(args[0] || '') && /^\d+$/.test(args[1] || '') && linkCam >= 1 && linkCam <= maxCh &&
      linkT >= 978307200 && linkT < 4102444800 ? { cam: linkCam, t: linkT } : null;
    // every channel, those without a camera greyed (a user with playback
    // but not live sees no status: CAM1 to CAM16 then)
    const all = (VG.status && VG.status.channels) || [];
    const list = all.length ? all : Array.from({ length: 16 }, (_, i) => ({ camera: i + 1 }));
    const there = (cam) => list.some((c) => c.camera === cam && c.status !== 'empty');
    // the cameras chosen, each with its stream preference
    let sel = [];
    const kept = VG.load('pb-cams', null);
    const prefOf = (x) => (PREFS.some((p) => p[0] === x) ? x : 'auto');
    if (want) {
      const k = Array.isArray(kept) && kept.find((x) => x && x.cam === want.cam);
      sel = [{ cam: want.cam, pref: prefOf(k && k.pref) }];
    } else {
      // the browser's copy: cameras there are, each once, a stream of the three
      if (Array.isArray(kept))
        for (const x of kept)
          if (x && there(x.cam) && !sel.some((y) => y.cam === x.cam) && sel.length < 64) sel.push({ cam: x.cam, pref: prefOf(x.pref) });
      if (!sel.length) {
        const one = Number(VG.load('pb-cam', 1)), first = list.find((c) => c.status !== 'empty');
        if (there(one)) sel = [{ cam: one, pref: 'auto' }];
        else if (first) sel = [{ cam: first.camera, pref: 'auto' }];
      }
    }
    let curI = 0;
    // The page's transport: Pause as last asked (a tile started or rebuilt
    // takes it), the speed, and a count of the operator's commands (a play
    // from a camera or stream change, the link's, waits on loads: one a
    // later command or leaving the page has made stale is dropped).
    let pagePaused = false, speedI = X1, rev = false, cmd = 0, closed = false;
    // The playhead: the clock's while something plays, else where the last
    // command put it, so that it stands there while a seek loads.
    let pos = want ? want.t : Date.now() / 1000 - BACK_S;
    let heard = false;                          // muted at each opening
    let day = ymd(new Date(pos * 1000)), month = new Date(day + 'T00:00');
    month.setDate(1);

    // ---- the page ----
    // a control clicked keeps no focus: Space stays Play or pause
    const noFocus = { mousedown: (e) => e.preventDefault() };
    const ib = (ic, title, fn) => h('button.ib', { type: 'button', title, on: { ...noFocus, click: fn } }, icon(ic));
    const dd = (title, fn) => h('button.dd', { type: 'button', title, 'aria-haspopup': 'true', on: { ...noFocus, click: (e) => fn(e.currentTarget) } });
    const chBtns = list.map((c) => h('button', { type: 'button', title: VG.chanName(c.camera, c.name), 'aria-pressed': 'false',
      disabled: c.status === 'empty', on: { ...noFocus, click: () => toggleCam(c.camera) } }, String(c.camera)));
    const calMon = h('span'), calDays = h('div.days');
    const turn = (d) => { month.setMonth(month.getMonth() + d); loadDays(); };
    const cal = h('div.cal', h('div.mon',
      h('button', { type: 'button', title: T('Previous month'), on: { ...noFocus, click: () => turn(-1) } }, icon('back')),
      calMon,
      h('button', { type: 'button', title: T('Next month'), on: { ...noFocus, click: () => turn(1) } }, icon('next'))), calDays);
    const viewEl = h('div.view.pbgrid'), note = h('div.pbnote.hidden');
    const card = h('div.pbcard.hidden');
    const playBtn = ib('pause', T('Play or pause'), () => doPlay());
    playBtn.classList.add('on');
    const revBtn = ib('reverse', T('Backwards'), () => { rev = !rev; if (rev && speedI < X1) speedI = X1; speedTo(); });
    const speedL = h('span.speed', '1x');
    const muteBtn = ib('mute', T('Sound (at 1x, the chosen tile\'s)'), () => { heard = !heard; soundSync(); });
    const vol = h('input', { type: 'range', min: 0, max: 100, value: VG.load('pb-vol', 80), title: T('Volume') });
    const scisBtn = ib('scissors', T('Clip: a start and an end to save'), () => scisShow(scis.classList.contains('hidden')));
    const inF = h('input.tf', { placeholder: T('start'), title: T('Start: a click takes the clock; or type a time as {0}', F.hint(true)) });
    const outF = h('input.tf', { placeholder: T('end'), title: T('End: a click takes the clock; or type a time as {0}', F.hint(true)) });
    const scis = h('span.scis.hidden', inF, '-', outF, ib('floppy', T('Save the clip'), () => doSave()));
    const streamBtn = dd(T('Stream (the chosen tile\'s)'), streamDrop), filesBtn = dd(T('Files (the chosen tile\'s camera, this day)'), filesDrop);
    const filterBtn = dd(T('What the timeline shows'), filterDrop), zoomBtn = dd(T('The timeline\'s span (or the mouse wheel over it)'), zoomDrop);
    const clock = h('span.clock');
    const hours = h('div.hours'), bar = h('div.pb-bar'), tl = h('div.tl', hours, bar);
    const cursor = h('div.cursor'), dragL = h('div.pbdrag.hidden', h('span'));
    const sep = () => h('span.sep');
    // opened from a search's result: Back to it, and which page that is
    const crumb = VG.from ? h('h1', VG.from.crumbs.concat(T('Playback')).flatMap((c, i) => (i ? [icon('next')] : []).concat(h('span', { title: c }, c)))) : null;
    const page = h('div.pb' + (VG.from ? '.from' : ''),
      VG.from ? h('div.shead', h('a.back', { href: VG.from.hash }, icon('back'), T('Back')), crumb) : null,
      h('div.viewwrap', viewEl, note),
      h('div.side', cal, h('div.cardroom', card), h('span.lbl', T('Channel:')), h('div.chpick', chBtns)),
      h('div.ctl', playBtn, ib('stop', T('Stop'), () => doStop()), revBtn,
        ib('prev', T('Previous: the recording or event before'), () => fragment(-1)), ib('skip', T('Next: the recording or event after'), () => fragment(1)),
        ib('slower', T('Slower'), () => speedStep(-1)), ib('faster', T('Faster'), () => speedStep(1)), speedL,
        sep(), muteBtn, vol, sep(), scisBtn, scis, VG.can('backup') ? ib('timelapse', T('Timelapse'), () => doLapse()) : null, sep(), streamBtn, filesBtn, sep(), filterBtn, sep(),
        ib('camera', T('Snapshot: the chosen tile\'s picture now, as a file'), () => doSnapshot()), zoomBtn, clock),
      tl);
    el.appendChild(page);
    let noteT = 0;
    const say = (t, ms = NOTE_MS) => { note.textContent = t; note.classList.remove('hidden'); clearTimeout(noteT); noteT = setTimeout(() => note.classList.add('hidden'), ms); };

    // ---- the drop-downs, over the control bar ----
    let drop = null;
    function dropClose() {
      if (!drop) return;
      drop.box.remove();
      drop.btn.classList.remove('open');
      drop = null;
      document.removeEventListener('pointerdown', dropOut, true);
    }
    const dropOut = (e) => { if (drop && !drop.box.contains(e.target) && !drop.btn.contains(e.target)) dropClose(); };
    // `fill` puts its rows in; again (redraw) as what they show changes
    function dropOpen(btn, cls, fill) {
      const again = drop && drop.btn === btn;
      dropClose();
      if (again) return;
      const box = h('div.ctxmenu.pbdrop' + cls);
      drop = { btn, box };
      btn.classList.add('open');
      const r = btn.getBoundingClientRect();
      drop.place = () => { box.style.left = Math.max(4, Math.min(r.left, window.innerWidth - box.offsetWidth - 4)) + 'px'; };
      fill(box);
      document.body.appendChild(box);
      drop.place();
      box.style.bottom = (window.innerHeight - r.top + 4) + 'px';
      box.style.maxHeight = Math.min(380, Math.max(120, r.top - 12)) + 'px';
      const on = box.querySelector('button.on');
      if (on) on.scrollIntoView({ block: 'nearest' });
      document.addEventListener('pointerdown', dropOut, true);
    }
    const dropItem = (text, on, fn) => h('button' + (on ? '.on' : ''), { type: 'button', on: { click: fn } }, text);
    const ddText = (b, ...kids) => { b.textContent = ''; b.append(...kids, icon('down')); };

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
    // for the files, the clip.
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
      viewEl.style.gridTemplateColumns = 'repeat(' + side + ', minmax(0, 1fr))';
      viewEl.style.gridTemplateRows = 'repeat(' + side + ', minmax(0, 1fr))';
      viewEl.classList.toggle('many', side > 3);
      if (curI >= sel.length) curI = 0;
      if (!sel.length) viewEl.appendChild(h('div.pbempty', T('Choose the cameras to play')));
      sel.forEach((s, i) => {
        const holder = h('div.ptile' + (i === curI && sel.length > 1 ? '.cur' : ''), { title: sel.length > 1 ? 'CAM' + s.cam : '', dataset: { cam: String(s.cam) } });
        const [cx, cy, cw, chh] = cellOf(i);
        holder.style.gridColumn = `${cx + 1} / span ${cw}`;
        holder.style.gridRow = `${cy + 1} / span ${chh}`;
        if (cw > 1 && side > 3) holder.classList.add('big');
        holder.addEventListener('click', () => chooseTile(i));
        // as the screen's: a double-click plays that camera's main stream
        // alone from the same moment; again, or Esc, the cameras before
        holder.addEventListener('dblclick', (e) => { e.preventDefault(); if (solo) soloLeave(); else soloEnter(i); });
        viewEl.appendChild(holder);
        const t = Tile(s.cam, holder, { speed: () => SPEEDS[speedI], rev: () => rev, stream: () => streamOf(s), paused: () => pagePaused,
          mode: () => { if (i === curI) showSpeed(); },
          gap: (to) => { if (i === curI) say(T('No recording: on to {0}', hms(new Date(to * 1000)))); } });
        tiles.push(t);
        VG.zoomable(holder, { allowed: () => sel.length < 2 || !matchMedia('(hover: none) and (pointer: coarse)').matches });
      });
      soundSync();
      chSync();
      streamSync();
      if (!solo) {                            // the cameras chosen, not one opened alone
        VG.store('pb-cams', sel);
        if (sel.length) VG.store('pb-cam', curCam());
      }
    }
    function chSync() {
      chBtns.forEach((b, k) => { const on = sel.some((s) => s.cam === list[k].camera); b.classList.toggle('on', on); b.setAttribute('aria-pressed', String(on)); });
    }
    // The cameras changed: the tiles again, at the same moment.
    function again() {
      buildTiles();
      playAll(pos);
      loadDays();
      loadDay();
    }
    // A tile double-clicked: its camera's main stream alone, at the same
    // moment; the cameras before kept to come back to (solo).
    function soloEnter(i) {
      if (solo || sel.length < 2 || !sel[i]) return;
      solo = { sel: sel.slice(), curI: i };
      sel = [{ cam: sel[i].cam, pref: 'main' }];
      curI = 0;
      again();
      VG.toast(T('CAM{0}\'s main stream alone: double-click or Esc for the {1} cameras', sel[0].cam, solo.sel.length));
    }
    function soloLeave() {
      if (!solo) return;
      sel = solo.sel;
      curI = solo.curI;
      solo = null;
      again();
    }
    function chooseTile(i) {
      if (i === curI || i >= tiles.length) return;
      curI = i;
      [...viewEl.children].forEach((c, k) => c.classList.toggle('cur', k === curI && sel.length > 1));
      streamSync();
      soundSync();
      showSpeed();
      drawBar();
    }
    function toggleCam(cam) {
      const i = sel.findIndex((s) => s.cam === cam);
      if (i < 0 && sel.length >= lim.sub) {
        VG.toast(T('At most {0} cameras at once (Operation > Mode)', lim.sub), 'bad');
        return;
      }
      solo = null;                            // cameras chosen again: no way back to before
      if (i >= 0) {
        // the chosen camera stays chosen; when it is the one taken out, its neighbour
        const keep = (sel[curI] || {}).cam;
        sel.splice(i, 1);
        const k = sel.findIndex((s) => s.cam === keep);
        curI = k >= 0 ? k : Math.max(0, Math.min(i, sel.length - 1));
      } else sel.push({ cam, pref: 'auto' });
      again();
    }
    // what was chosen, and for Auto what it plays
    let streamT = '';
    function streamSync() {
      const s = sel[curI] || { pref: 'auto' }, a = s.pref === 'auto' || streamOf(s) === 'auto';
      const t = a ? T('Auto ({0})', T(curStream())) : PREFS.find((p) => p[0] === s.pref)[1];
      if (t !== streamT) { streamT = t; ddText(streamBtn, t); }
    }
    // The sound follows the chosen tile (one at a time, as on the screen).
    function soundSync() {
      tiles.forEach((t, i) => {
        t.video.muted = !heard || i !== curI || Number(vol.value) === 0;
        t.video.volume = Number(vol.value) / 100;
      });
      muteBtn.textContent = '';
      muteBtn.appendChild(icon(heard ? 'volume' : 'mute'));
    }
    // a volume chosen while muted is heard
    vol.oninput = () => { VG.store('pb-vol', Number(vol.value)); if (Number(vol.value) > 0) heard = true; soundSync(); };

    // ---- the transport ----
    // Every tile from t, paused or not as the page is; the playhead there
    // at once. A camera without video there says so in its tile.
    function playAll(t) {
      ++cmd;
      hold = false;
      pos = t;
      moved.clear();
      resyncAt.clear();
      for (const x of tiles) x.play(t);
      follow(false);
      place();
    }
    // To a time asked for: past the day's last video, its end; the video's
    // last seconds may not be indexed yet.
    function seek(t) {
      const sp = allSpans(), l = sp[sp.length - 1];
      if (l && t > l.to - 3 && t < dayStart + 86400) t = Math.max(l.from, l.to - 3);
      else if (!rev && l && !sp.some((x) => x.from <= t && x.to > t)) { const n = sp.find((x) => x.from > t); if (n && n.from < dayStart + 86400) t = n.from; }
      playAll(t);
    }
    function pause(on) {
      ++cmd;
      pagePaused = on;
      for (const t of tiles) if (t.active()) { if (on) t.pause(); else t.resume(); }
      place();
    }
    function doPlay() {
      if (tiles.some((t) => t.active() || t.waiting() != null)) pause(!pagePaused);
      else { pagePaused = false; playAll(pos); }
    }
    // Stop: paused at the scissors' start, else the day's first video
    function doStop() {
      const sp = allSpans();
      pagePaused = true;
      playAll(clip.a != null ? clip.a : sp.length ? Math.max(dayStart, sp[0].from) : dayStart);
    }
    const speedStep = (d) => { speedI = Math.max(rev ? X1 : 0, Math.min(SPEEDS.length - 1, speedI + d)); speedTo(); };
    function speedTo() {
      showSpeed();
      for (const t of tiles) t.replan();
      if (pagePaused) pause(false);
    }
    function showSpeed() {
      const S = SPEEDS[speedI], t = curT(), keys = rev || (t && t.keys() && !pagePaused);
      speedL.textContent = (rev ? '-' : '') + (S < 1 ? '1/' + 1 / S : S) + 'x' + (keys ? T(' keyframes') : '');
      speedL.classList.toggle('keys', !!keys);
      revBtn.classList.toggle('on', rev);
    }
    function doStep(d) {
      if (rev) { rev = false; showSpeed(); for (const t of tiles) t.replan(); }
      pause(true);
      for (const t of tiles) t.step(d);
    }
    // The previous or next start of a recorded span or of an event of the
    // kinds shown, of the cameras played, on the day shown.
    function fragment(dir) {
      let best = null;
      const see = (t) => { if (dir > 0 ? t > pos + 0.5 && (best == null || t < best) : t < pos - 2 && (best == null || t > best)) best = t; };
      for (const s of allSpans()) {
        if (filter & 1) see(Math.max(dayStart, s.from));
        for (const e of s.events || []) if (filter >> kindOf(e.type) & 1) see(e.time);
      }
      if (best == null) { VG.toast(dir > 0 ? T('Nothing more this day') : T('Nothing before this day'), 'bad'); return; }
      playAll(best);
    }
    // the chosen tile's picture now, as a JPEG file
    function doSnapshot() {
      const t = curT(), sf = t && t.soft(), src = sf && sf.canvas ? sf.canvas : t && t.video;
      const w = src && (src.videoWidth || src.width), hh = src && (src.videoHeight || src.height);
      if (!t || !w || !t.active()) { VG.toast(T('Snapshot: nothing playing'), 'bad'); return; }
      const c = document.createElement('canvas');
      c.width = w; c.height = hh;
      c.getContext('2d').drawImage(src, 0, 0, w, hh);
      // its name the picture's time, read with it (the encoding comes later)
      const name = `CAM${t.cam}_${VG.stamp(new Date(t.recNow() * 1000))}.jpg`;
      c.toBlob((b) => VG.save(b, name), 'image/jpeg', 0.92);
    }

    // ---- the scissors ----
    const clip = { a: null, b: null };
    function scisShow(on) { scis.classList.toggle('hidden', !on); scisBtn.classList.toggle('on', on); }
    function scisSync() {
      if (clip.a != null && clip.b != null && clip.b < clip.a) [clip.a, clip.b] = [clip.b, clip.a];
      inF.value = clip.a == null ? '' : hms(new Date(clip.a * 1000));
      outF.value = clip.b == null ? '' : hms(new Date(clip.b * 1000));
      drawBar();
    }
    function mark(end) { clip[end ? 'b' : 'a'] = pos; scisShow(true); scisSync(); }
    const parseTime = (s) => { const t = F.readTime(s); return t == null ? null : dayStart + t; };
    for (const [f, k] of [[inF, 'a'], [outF, 'b']]) {
      f.onclick = () => { mark(k === 'b'); f.select(); };
      f.onchange = () => {
        const t = parseTime(f.value);
        if (t != null) clip[k] = t;
        else if (f.value.trim()) VG.toast(T('Type a time as {0}', F.hint(true)), 'bad');
        scisSync();
      };
      f.onkeydown = (e) => { if (e.key === 'Enter') f.blur(); };
    }
    // Start..end of the chosen tile's camera, the stream it plays, downloaded
    // here; or, where the recorder has a disk or a share for it, there.
    async function doSave() {
      if (!sel.length || clip.a == null || clip.b == null || clip.b <= clip.a) { VG.toast(T('Save: set the start and the end first'), 'bad'); scisShow(true); return; }
      const from = Math.floor(clip.a), to = Math.ceil(clip.b), cam = curCam(), st = curStream();
      const d = VG.can('backup') ? await VG.api('GET', '/backup/destinations') : { ok: false };
      const dest = d.ok && (d.data.destinations || []).find((x) => x.usable);
      const how = dest ? await VG.ask({ title: T('Save the clip?'), safe: true, yes: T('Download'), alt: T('Back up to {0}', dest.label),
        body: h('p', T('CAM{0}, {1} to {2}', cam, hms(new Date(from * 1000)), hms(new Date(to * 1000)))) }) : true;
      if (!how) return;
      if (how === true) { VG.download([{ camera: cam, stream: st, from, to }]); return; }
      const r = await VG.api('POST', '/backup/jobs', { cameras: [cam], from, to, stream: st, dest: dest.id });
      VG.toast(r.ok ? T('Backing up a range from here: Backup > Jobs') : T('The backup cannot start: {0}', VG.why(r)), r.ok ? 'ok' : 'bad');
    }

    // The clip, or the day shown, as a time-lapse: Backup > Timelapse.
    function doLapse() {
      const set = clip.a != null && clip.b != null && clip.b > clip.a;
      VG.lapse = Object.assign({ from: Math.floor(set ? clip.a : dayStart), to: Math.ceil(set ? clip.b : dayStart + 86400) }, sel.length ? { camera: curCam(), stream: 'main' } : {});
      VG.go('#/settings/backup/timelapse');
    }

    // ---- the drop-downs' contents ----
    function streamDrop(btn) {
      const s = sel[curI];
      if (!s) { VG.toast(T('Choose a camera first'), 'bad'); return; }
      dropOpen(btn, '', (box) => box.append(h('span.dt', T('CAM{0}\'s stream', s.cam)), ...PREFS.map(([v, t]) => dropItem(t, s.pref === v, () => {
        dropClose();
        if (v === 'main' && s.pref !== 'main' && !mainsFit(1)) { VG.toast(T('Main streams: {0} at once (Operation > Mode)', lim.main), 'bad'); return; }
        s.pref = v;
        if (!solo) VG.store('pb-cams', sel);
        streamSync();
        const x = curT();
        ++cmd;
        moved.delete(x);
        x.play(pos);
        loadDays();
        loadDay();
      }))));
    }
    // The chosen tile's files: the day's segments of the stream it plays
    // (record.block), as a recorder lists them; a click plays one, its
    // arrow downloads it.
    function filesDrop(btn) {
      const s = sel[curI], my = cmd;
      if (!s) { VG.toast(T('Choose a camera first'), 'bad'); return; }
      const st = curStream(), q = 'camera=' + s.cam + '&stream=' + st;
      dropOpen(btn, '.files', (box) => {
        const head = h('span.dt', T('CAM{0}{1}: reading the day...', s.cam, st === 'sub' ? T(' (sub)') : ''));
        box.append(head);
        VG.api('GET', '/record/segments?' + q + '&from=' + dayStart + '&to=' + (dayStart + 86400)).then((r) => {
          if (!drop || drop.box !== box) return;
          if (!r.ok) { head.textContent = VG.why(r); return; }
          const l = r.data.segments, mb = (b) => (b >= 1e9 ? T('{0} GB', (b / 1e9).toFixed(1)) : b >= 1e7 ? T('{0} MB', Math.round(b / 1e6)) : T('{0} MB', Math.max(0.1, b / 1e6).toFixed(1)));
          head.textContent = T.n(l.length, 'CAM{0}{1}: {2} file', 'CAM{0}{1}: {2} files', s.cam, st === 'sub' ? T(' (sub)') : '', l.length);
          if (!l.length) box.append(h('span.muted', T('Nothing recorded this day.')));
          for (const g of l) {
            const ks = [...new Set((g.events || []).map(kindOf))].sort().map((k) => KINDS[k][0]);
            const on = pos >= g.from && pos < g.to;
            box.append(h('div.frow', dropItem(hms(new Date(g.from * 1000)) + ' - ' + hms(new Date(g.to * 1000)) + '   ' + mb(g.bytes) + '   ' +
              (g.kind === 'event' ? T('Event') : T('Continuous')) + (ks.length ? ': ' + ks.join(', ') : ''), on, () => { dropClose(); playAll(Math.max(dayStart, g.from)); }),
            h('a', { href: '/api/v1/record/export.mp4?' + q + '&from=' + g.from + '&to=' + g.to, title: T('This file as an MP4') }, icon('download'))));
          }
          drop.place();
          const cur = box.querySelector('button.on');
          if (cur && my === cmd) cur.scrollIntoView({ block: 'nearest' });
        });
      });
    }
    // The kinds shown: a box a kind with its colour, and All.
    let filter = Number(VG.load('pb-filter', K_ALL)) & K_ALL;
    function filterSync() {
      const n = KINDS.filter((_, k) => filter >> k & 1).length;
      ddText(filterBtn, icon('filter'), n === KINDS.length ? T('All') : T('{0} of {1}', n, KINDS.length));
    }
    function filterDrop(btn) {
      const fill = (box) => {
        box.textContent = '';
        const row = (t, on, color, fn) => h('label', h('input', { type: 'checkbox', checked: on, on: { change: () => { fn(); VG.store('pb-filter', filter); filterSync(); fill(box); drawBar(); } } }),
          color ? h('i', { style: { background: 'var(' + color + ')' } }) : null, t);
        box.append(row(T('All'), filter === K_ALL, null, () => { filter = filter === K_ALL ? 0 : K_ALL; }),
          ...KINDS.map(([t, c], k) => row(t, !!(filter >> k & 1), c, () => { filter ^= 1 << k; })));
      };
      dropOpen(btn, '.kinds', fill);
    }
    function zoomDrop(btn) {
      dropOpen(btn, '.narrow', (box) => box.append(...ZOOMS.map(([, t], i) => dropItem(t, i === zoom, () => { dropClose(); zoomSet(i); }))));
    }

    // ---- the month, the day, the tracks ----
    let daysGen = 0, dayStart = new Date(day + 'T00:00').getTime() / 1000, spansBy = {}, outBy = {}, sorted = [];
    const allSpans = () => sorted;
    // The days a tile can play: its stream's (Auto, with more than one
    // camera: the sub-stream's days too, which it plays there).
    async function loadDays() {
      const my = ++daysGen, m = new Date(month), ym = m.getFullYear() + '-' + pad(m.getMonth() + 1), cams = sel.map((s) => ({ ...s, st: streamOf(s) }));
      const has = new Set();
      let err = null;
      const draw = () => {
        calMon.textContent = MONTHS[m.getMonth()] + ' ' + m.getFullYear();
        calDays.textContent = '';
        for (const w of [T('Mo'), T('Tu'), T('We'), T('Th'), T('Fr'), T('Sa'), T('Su')]) calDays.appendChild(h('span.wd', w));
        for (let i = (m.getDay() + 6) % 7; i > 0; --i) calDays.appendChild(h('span'));
        const n = new Date(m.getFullYear(), m.getMonth() + 1, 0).getDate();
        for (let d = 1; d <= n; ++d) {
          const v = ym + '-' + pad(d);
          const b = h('button', { type: 'button', title: F.date(new Date(v + 'T00:00')) + (has.has(d) ? T(': video') : T(': no video')), 'aria-pressed': String(v === day), on: { ...noFocus, click: () => dayPick(v) } }, String(d));
          if (has.has(d)) b.classList.add('has');
          if (v === day) b.classList.add('sel');
          calDays.appendChild(b);
        }
        if (err) calDays.appendChild(h('span.muted', { style: { gridColumn: '1 / -1' } }, VG.why(err)));
      };
      await Promise.all(cams.map(async (s) => {
        for (const st of ['main', 'sub']) {
          if (s.st !== 'auto' && s.st !== st) continue;
          const r = await VG.api('GET', '/record/days?camera=' + s.cam + '&stream=' + st + '&month=' + ym);
          if (r.ok) for (const d of r.data.days) has.add(d); else if (st === 'main') err = r;
        }
      }));
      if (my === daysGen && !closed) draw();
    }
    // Another day shown; the month with it.
    function daySet(v) {
      if (v === day) return false;
      day = v;
      dayStart = new Date(day + 'T00:00').getTime() / 1000;
      month = new Date(day + 'T00:00');
      month.setDate(1);
      spansBy = {};
      outBy = {};
      sorted = [];
      loadDays();
      return true;
    }
    // A day of the calendar: from its first video.
    async function dayPick(v) {
      const g = ++cmd;
      daySet(v);
      for (const t of tiles) t.reset();
      moved.clear();
      pos = dayStart;
      follow(false);
      place();
      if (await loadDay() && g === cmd && !closed) playAll(sorted.length ? Math.max(dayStart, sorted[0].from) : dayStart);
    }
    // The timeline as the screen's: a window of the day (24h, 6h, 1h, 10m)
    // that follows the playhead, a track a camera, the kinds the filter
    // lets through, the scissors' marks.
    let zoom = Math.max(0, Math.min(ZOOMS.length - 1, Number(VG.load('pb-zoom', 0)) || 0));
    const view = { v0: dayStart, len: ZOOMS[zoom][0] };
    // Dragged or zoomed away from the playhead, the window stays there: until
    // something is played, the playhead comes into it, or HOLD_MS after the
    // pointer left the timeline.
    let hold = false, holdAt = 0, over = false;
    function follow(force) {
      if (hold && !force) {
        const mid = pos >= view.v0 + view.len / 10 && pos <= view.v0 + view.len * 0.9;
        if (view.len < 86400 && !mid && (over || performance.now() - holdAt < HOLD_MS) && view.v0 >= dayStart && view.v0 + view.len <= dayStart + 86400) return;
        hold = false;
      }
      const len = ZOOMS[zoom][0], was = view.v0 + ':' + view.len;
      if (len >= 86400) view.v0 = dayStart;
      else {
        if (force || pos < view.v0 + len / 10 || pos > view.v0 + len * 0.9) view.v0 = pos - len / 2;
        view.v0 = Math.max(dayStart, Math.min(dayStart + 86400 - len, view.v0));
      }
      view.len = len;
      if (force || was !== view.v0 + ':' + view.len) drawBar();
    }
    // The span: about the playhead, or (the wheel) about the time `at`,
    // which stays under the pointer.
    function zoomSet(i, at) {
      i = Math.max(0, Math.min(ZOOMS.length - 1, i));
      if (at != null && i === zoom) return;
      const f = at != null ? (at - view.v0) / view.len : 0;
      zoom = i;
      VG.store('pb-zoom', zoom);
      ddText(zoomBtn, ZOOMS[zoom][1]);
      if (at != null) { view.len = ZOOMS[zoom][0]; moveTo(at - f * view.len); } else { hold = false; follow(true); }
      place();
    }
    function moveTo(v0) {
      view.v0 = Math.max(dayStart, Math.min(dayStart + 86400 - view.len, v0));
      hold = true;
      holdAt = performance.now();
      drawBar();
    }
    const pctOf = (t) => Math.max(0, Math.min(100, (t - view.v0) * 100 / view.len));
    const span = (cls, from, to, title, color) => {
      const a = pctOf(from), e = h('div.' + cls, { style: { left: a + '%', width: 'max(2px, ' + (pctOf(to) - a) + '%)' } });
      if (title) e.title = title;
      if (color) e.style.background = 'var(' + color + ')';
      return e;
    };
    // a row's recording, then its events over it, those with nothing
    // recorded too, a kind after the other
    function fillTrack(track, spans, outside) {
      const end = view.v0 + view.len, px = view.len / (bar.clientWidth || 800), ev = KINDS.map(() => []);
      const put = (e) => { const k = kindOf(e.type); if (filter >> k & 1 && e.time <= end && e.time + (e.duration || 0) >= view.v0) ev[k].push(e); };
      for (const s of spans) {
        if (s.to < view.v0 || s.from > end) continue;
        if (filter & 1) track.appendChild(span('sp-rec', s.from, s.to));
        for (const e of s.events || []) put(e);
      }
      if (outside.length) { outside.forEach(put); ev.forEach((l) => l.sort((a, b) => a.time - b.time)); }
      // one mark a pixel column a kind (a day of 36 cameras' would be
      // thousands), a longer event always
      ev.forEach((l, k) => {
        let last = null;
        for (const e of l) {
          const x = Math.floor((e.time - view.v0) / px);
          if (x === last && (e.duration || 0) < px) continue;
          last = x;
          track.appendChild(span('sp-ev', e.time, e.time + (e.duration || 0), null, KINDS[k][1]));
        }
      });
    }
    // the timeline's rows: a camera each up to TL_ROWS, else All, then the
    // chosen tile's and those after it (the screen's tl_row_track)
    const rowTrack = (row) => {
      if (sel.length <= TL_ROWS) return row < sel.length ? row : -1;
      if (row === 0) return 'all';
      return Math.min(curI, sel.length - (TL_ROWS - 1)) + row - 1;
    };
    function allMerged() {
      const out = [];
      for (const x of sorted) {
        const l = out[out.length - 1];
        if (l && x.from <= l.to) { l.to = Math.max(l.to, x.to); l.events.push(...(x.events || [])); } else out.push({ from: x.from, to: x.to, events: (x.events || []).slice() });
      }
      for (const x of out) x.events.sort((a, b) => a.time - b.time);
      return out;
    }
    const rowOut = (k) => (k === 'all' ? sel.flatMap((s) => outBy[s.cam] || []) : k === -1 ? [] : outBy[sel[k].cam] || []);
    const rowSpans = (k) => (k === 'all' ? allMerged() : k === -1 ? [] : spansBy[sel[k].cam] || []);
    function drawBar() {
      bar.textContent = '';
      for (let row = 0; row < TL_ROWS; ++row) {
        const k = rowTrack(row), track = h('div.track');
        if (k !== -1) {
          const every = k === 'all', num = h('span.tnum', every ? T('All') : String(sel[k].cam));
          track.title = every ? T('All {0} cameras', sel.length) : 'CAM' + sel[k].cam;
          if (!every) { track.dataset.cam = sel[k].cam; num.classList.toggle('cur', k === curI && sel.length > 1); }
          track.appendChild(num);
          fillTrack(track, rowSpans(k), rowOut(k));
        } else track.classList.add('none');
        bar.appendChild(track);
      }
      const v1 = view.v0 + view.len;
      if (clip.a != null && clip.b != null && clip.b > view.v0 && clip.a < v1) bar.appendChild(span('sp-clip', clip.a, clip.b));
      for (const t of [clip.a, clip.b]) if (t != null && t >= view.v0 && t <= v1) bar.appendChild(h('div.sp-mark', { style: { left: pctOf(t) + '%' } }));
      bar.append(cursor, dragL);
      // the axis (the screen's axis_steps), its labels wider apart where
      // the timeline is narrow (a phone's)
      hours.textContent = '';
      const secs = view.len <= 1800, px = bar.clientWidth || 800, room = F.h12 ? (secs ? 90 : 70) : secs ? 66 : 48;
      let [lab, tick] = view.len > 43200 ? [7200, 3600] : view.len > 7200 ? [3600, 900] : view.len > 1800 ? [600, 300] : [60, 30];
      for (const k of [2, 2, 1.5, 2, 2]) if (px * lab / view.len < room) { lab *= k; tick *= k; }
      for (let t = Math.ceil((view.v0 - dayStart) / tick) * tick; t <= view.v0 - dayStart + view.len; t += tick) {
        const major = t % lab === 0, x = pctOf(dayStart + t) + '%';
        hours.appendChild(h('i' + (major ? '.major' : ''), { style: { left: x } }));
        if (major && t < view.v0 - dayStart + view.len) hours.appendChild(h('span', { style: { left: x } }, F.time(dayStart + t, secs)));
      }
    }
    // The playhead, the clock and the play button, as they are now.
    function place() {
      const on = pos >= view.v0 && pos <= view.v0 + view.len;
      cursor.style.display = on && sel.length ? 'block' : 'none';
      cursor.style.left = pctOf(pos) + '%';
      clock.textContent = F.dt(pos);
      const ic = pagePaused || !sel.length ? 'play' : 'pause';
      if (playBtn.dataset.ic !== ic) { playBtn.dataset.ic = ic; playBtn.textContent = ''; playBtn.appendChild(icon(ic)); }
    }
    // The day's tracks; false when a later load (another day, cameras,
    // stream) or leaving the page made this one stale.
    let dayGen = 0, dayAt = 0;
    async function loadDay() {
      const my = ++dayGen, d0 = dayStart, cams = sel.slice(), out = {}, none = {};
      dayAt = performance.now();
      let err = null;
      await Promise.all(cams.map(async (s) => {
        const r = await VG.api('GET', '/record/spans?camera=' + s.cam + '&stream=' + streamOf(s) + '&from=' + d0 + '&to=' + (d0 + 86400));
        if (!r.ok) err = r;
        out[s.cam] = r.ok ? r.data.spans : spansBy[s.cam] || [];       // failed: what was shown stays
        none[s.cam] = r.ok ? r.data.outside || [] : outBy[s.cam] || [];
      }));
      if (my !== dayGen || closed) return false;
      spansBy = out;
      outBy = none;
      sorted = Object.values(out).flat().sort((a, b) => a.from - b.from);
      dayAt = performance.now();
      drawBar();
      if (err && !sorted.length) say(VG.why(err), 3 * NOTE_MS);
      return true;
    }

    // ---- the pointer over the timeline ----
    const timeAt = (x) => { const r = bar.getBoundingClientRect(); return view.v0 + Math.max(0, Math.min(1, (x - r.left) / (r.width || 1))) * view.len; };
    // A click plays from there. A drag: of a zoomed timeline, the timeline
    // along with the pointer; of the whole day, the playhead, its time beside
    // it, played from where it is let go (the screen's).
    let drag = null, pan = null;
    function dragTo(e) {
      drag = timeAt(e.clientX);
      dragL.classList.remove('hidden');
      dragL.classList.toggle('left', pctOf(drag) > 85);
      dragL.style.left = pctOf(drag) + '%';
      dragL.firstChild.textContent = hms(new Date(drag * 1000));
    }
    const dragEnd = () => { drag = null; pan = null; tl.classList.remove('grab'); dragL.classList.add('hidden'); };
    tl.addEventListener('pointerdown', (e) => {
      if (e.button !== 0) return;
      const num = e.target.closest('.tnum');            // a track's number: that tile chosen
      if (num) { const i = sel.findIndex((s) => String(s.cam) === num.textContent); if (i >= 0) chooseTile(i); return; }
      e.preventDefault();
      try { tl.setPointerCapture(e.pointerId); } catch (x) { /* not a live pointer */ }
      if (view.len < 86400) pan = { x: e.clientX, v0: view.v0, moved: false }; else dragTo(e);
    });
    tl.addEventListener('pointermove', (e) => {
      over = true;
      if (drag != null) dragTo(e);
      if (pan && (pan.moved || Math.abs(e.clientX - pan.x) > 4)) {
        pan.moved = true;
        tl.classList.add('grab');
        cardHide();
        moveTo(pan.v0 - (e.clientX - pan.x) * view.len / (bar.clientWidth || 1));
        place();
        return;
      }
      hover(e);
    });
    tl.addEventListener('pointerup', (e) => {
      const t = timeAt(e.clientX), go = drag != null || (pan && !pan.moved);
      dragEnd();
      if (go) seek(t);
      if (e.pointerType !== 'mouse') { cardHide(); over = false; }
    });
    tl.addEventListener('pointercancel', () => { dragEnd(); cardHide(); });
    tl.addEventListener('pointerleave', () => { over = false; holdAt = performance.now(); cardHide(); });
    // The wheel: the span, a level a notch (a touchpad's small steps add up).
    let wheel = 0, wheelAt = 0;
    tl.addEventListener('wheel', (e) => {
      e.preventDefault();
      if (e.timeStamp - wheelAt > 400) wheel = 0;
      wheelAt = e.timeStamp;
      wheel += -e.deltaY * (e.deltaMode === 1 ? 33 : e.deltaMode === 2 ? 300 : 1);
      if (Math.abs(wheel) < 60) return;
      zoomSet(zoom + (wheel > 0 ? 1 : -1), timeAt(e.clientX));
      wheel = 0;
    }, { passive: false });
    // The event under the pointer that the camera sent pictures with: they
    // show between the calendar and the channels, with its time and kind.
    let cardKey = '', cardT = 0;
    const cardOf = new Map();             // an event -> its answer, asked for once
    function cardHide() { cardKey = ''; clearTimeout(cardT); card.classList.add('hidden'); }
    function hover(e) {
      const tr = document.elementsFromPoint(e.clientX, e.clientY).find((x) => x.classList && x.classList.contains('track'));
      const row = tr ? [...bar.querySelectorAll('.track')].indexOf(tr) : -1, k = row < 0 ? -1 : rowTrack(row);
      if (k === -1) { cardHide(); return; }
      const px = view.len / (bar.clientWidth || 800), t = timeAt(e.clientX);
      // the nearest first, a short one before the longer it is in (a plate
      // read while somebody walks by); one without a picture gives way
      const near = [];
      for (const cam of k === 'all' ? sel.map((s) => s.cam) : [sel[k].cam])
        for (const l of [outBy[cam] || [], ...(spansBy[cam] || []).map((s) => s.events || [])])
          for (const ev of l) {
            if (!CARD[ev.type] || !(filter >> kindOf(ev.type) & 1)) continue;
            const d = t < ev.time ? ev.time - t : Math.max(0, t - ev.time - (ev.duration || 0));
            if (d < 6 * px) near.push({ cam, ev, d: ev.duration > 2 * px ? d : Math.max(0, d - 2 * px), key: cam + ':' + ev.type + ':' + ev.time });
          }
      if (!near.length) { cardHide(); return; }
      near.sort((a, b) => a.d - b.d || (a.ev.duration || 0) - (b.ev.duration || 0));
      near.length = Math.min(near.length, 4);
      const key = near.map((x) => x.key).join();
      if (key === cardKey) return;
      cardHide();
      cardKey = key;
      cardT = setTimeout(async () => {
        let best = null, x = null;
        for (best of near) {
          if (!cardOf.has(best.key)) {
            if (cardOf.size > 200) cardOf.clear();
            const at = best.ev.time, k = best.key;
            cardOf.set(k, VG.api('GET', '/ai/events?camera=' + best.cam + '&type=' + best.ev.type + '&from=' + Math.floor(at) + '&to=' + (Math.floor(at) + 1) + '&limit=20')
              .then((r) => {
                if (!r.ok) { cardOf.delete(k); return null; }            // asked again the next time
                return r.data.events.filter((e) => e.image && (e.pictures || []).length).sort((a, b) => Math.abs(a.time - at) - Math.abs(b.time - at))[0];
              }));
          }
          x = await cardOf.get(best.key);
          if (key !== cardKey || closed) return;
          if (x) break;
        }
        if (!x) return;
        card.textContent = '';
        card.append(h('div', ['full', 'target'].filter((p) => x.pictures.includes(p)).map((p) =>
          h('img.' + p, { src: '/api/v1/ai/images/' + encodeURIComponent(x.image) + '/image?kind=' + p, alt: '' }))),
        h('span', hms(new Date(best.ev.time * 1000)) + '   ' + CARD[best.ev.type] + (best.ev.type === 'plate' && x.plate ? ' ' + x.plate : '')));
        card.classList.remove('hidden');
      }, 80);
    }

    // ---- the keys, the screen's (ui_play_key) ----
    const key = (e) => {
      if (e.defaultPrevented || e.ctrlKey || e.metaKey || e.altKey || document.querySelector('.veil')) return;
      if (e.key === 'Escape') { if (drop) dropClose(); else if (solo && !e.target.closest('input')) soloLeave(); else return; e.preventDefault(); return; }
      if (e.target.closest && e.target.closest('input, select, textarea, .pbdrop')) return;
      if ((e.key === ' ' || e.key === 'Enter') && e.target.closest && e.target.closest('button, a')) return;
      const day2 = (d) => { const x = new Date(dayStart * 1000); x.setDate(x.getDate() + d); dayPick(ymd(x)); };
      const sp = allSpans();
      const act = {
        ' ': () => doPlay(),
        ArrowLeft: () => playAll(pos - (e.shiftKey ? 60 : 10)), ArrowRight: () => playAll(pos + (e.shiftKey ? 60 : 10)),
        ArrowUp: () => zoomSet(zoom + 1), ArrowDown: () => zoomSet(zoom - 1), z: () => zoomSet((zoom + 1) % ZOOMS.length),
        '+': () => speedStep(1), '=': () => speedStep(1), '-': () => speedStep(-1), _: () => speedStep(-1),
        r: () => revBtn.click(), x: () => doStop(), '[': () => fragment(-1), ']': () => fragment(1),
        Home: () => seek(dayStart), End: () => playAll((sp.length ? Math.max(...sp.map((x) => x.to)) : dayStart + 86400) - 5),
        PageUp: () => day2(-1), PageDown: () => day2(1), ',': () => doStep(-1), '.': () => doStep(1),
        i: () => mark(false), o: () => mark(true), s: () => doSnapshot(), a: () => muteBtn.click(),
      }[e.key];
      if (!act) return;
      e.preventDefault();
      act();
    };
    document.addEventListener('keydown', key);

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
        if (t.ended() && !pagePaused) t.msg.textContent = T('End of the recordings');
      }
      streamSync();
      // today grows while it is recorded
      if (sel.length && !document.hidden && wall - dayAt > DAY_REFRESH && day === ymd(new Date())) loadDay();
      const m = master();
      if (!m) {
        // every tile waits for its camera's video: no clock comes to it;
        // the first to come starts (as one camera starts where its video does)
        const ws = tiles.filter((x) => x.waiting() != null).sort((a, b) => (rev ? -1 : 1) * (a.waiting() - b.waiting()));
        if (ws.length && !pagePaused && !tiles.some((x) => x.loading())) ws[0].wake();
        return;
      }
      const t = m.recNow(), S = SPEEDS[speedI];
      pos = t;
      // the day follows the clock (played past midnight)
      if (drag == null && (t < dayStart || t >= dayStart + 86400) && daySet(ymd(new Date(t * 1000)))) loadDay();
      if (drag == null && !pan) follow(false);
      place();
      // A tile waiting for its camera's video starts when the clock comes
      // to it; one drifted from the clock (a slower decoder, a gap, the end
      // of its video) is set to it again, not more than every few seconds;
      // each takes the page's Pause.
      for (const x of tiles) {
        const w = x.waiting();
        if (w != null) { if (rev ? t <= w : t >= w) x.wake(); continue; }
        if (x === m || !x.active()) continue;
        const d = Math.abs(x.recNow() - t);
        if (d > Math.max(2, S, x.keys() ? 6 : 0) && wall - (resyncAt.get(x) || 0) > 5000) { resyncAt.set(x, wall); moved.delete(x); x.play(t); }
        else if (pagePaused !== x.paused()) { if (pagePaused) x.pause(); else x.resume(); }
      }
      if (pagePaused !== m.paused()) { if (pagePaused) m.pause(); else m.resume(); }
    }, 250);

    chSync();                                 // before the first answer: a click then adds, or takes out, as it shows
    ddText(filesBtn, T('Files'));
    filterSync();
    zoomSet(zoom);
    showSpeed();
    // the axis' spacing follows the timeline's width (a phone turned, a window narrowed)
    let barW = 0;
    const ro = typeof ResizeObserver === 'function' ? new ResizeObserver(() => { if (bar.clientWidth !== barW) { barW = bar.clientWidth; drawBar(); } }) : null;
    if (ro) ro.observe(bar);
    // the Mode's limits first, then the cameras kept (as many as it plays)
    VG.api('GET', '/record/status').then((r) => {
      if (closed) return;
      const pb = r.ok && r.data.playback;
      if (pb && pb.sub >= 1) { lim.sub = pb.sub; lim.main = Math.max(1, Math.min(pb.main, pb.sub)); }
      if (sel.length > lim.sub) sel = sel.slice(0, lim.sub);
      again();
    });
    return () => { closed = true; dropClose(); clearTimeout(noteT); clearTimeout(cardT); document.removeEventListener('keydown', key); clearInterval(tick); if (ro) ro.disconnect(); for (const t of tiles) t.destroy(); };
  }

  VG.page({ id: 'playback', title: T('Playback'), icon: 'play', order: 20, perm: 'playback', probe: '/record/status', render });
})();
