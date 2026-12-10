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
    face: '--vg-color-track-human', vehicle: '--vg-color-track-vehicle', animal: '--vg-color-track-animal',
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

  // Laid out as the screen's (ui_play.c): the picture with the month and
  // the channels at its right, the controls and the day's timeline under
  // them; the camera's pictures and the day's files below, as a page.
  // #/playback/<camera>/<time> opens on that camera and day and plays from
  // then (AI's Play, a detection a few seconds before).
  function render(el, args) {
    const want = args && /^\d+$/.test(args[0] || '') && /^\d+$/.test(args[1] || '') ? { cam: Number(args[0]), t: Number(args[1]) } : null;
    // the cameras with a name where the status says (a user with playback
    // but not live sees none: CAM1 to CAM16 then)
    const chans = ((VG.status && VG.status.channels) || []).filter((c) => c.status !== 'empty');
    const list = chans.length ? chans : Array.from({ length: 16 }, (_, i) => ({ camera: i + 1 }));
    let camNo = Number(VG.load('pb-cam', 1));
    if (want) camNo = want.cam;
    else if (!list.some((c) => c.camera === camNo)) camNo = list.length ? list[0].camera : 1;
    const cam = { get value() { return String(camNo); } };
    const chBtns = list.map((c) => h('button', { type: 'button', title: 'CAM' + c.camera + (c.name ? ' ' + c.name : ''), 'aria-pressed': 'false',
      on: { click: () => { camNo = c.camera; reload(); } } }, String(c.camera)));
    const stream = h('select', { title: 'Stream' }, h('option', { value: 'main' }, 'Main stream'), h('option', { value: 'sub' }, 'Sub-stream'));
    const shown = () => stream.value;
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
      speedI = Math.max(0, Math.min(SPEEDS.length - 1, speedI + d)); speedL.textContent = SPEEDS[speedI] + 'x';
      lag = null;
      replan();
    };
    const clock = h('span.clock');
    const dl = h('a', { href: '#', title: 'The next 10 minutes as an MP4 file', class: 'muted' }, icon('download'), ' 10 min');
    const video = h('video', { muted: true, playsInline: true, controls: false });
    video.muted = true;
    const msg = h('div.msg.muted');
    const bar = h('div.pb-bar', { title: 'Click to play from there' });
    const hours = h('div.hours', [0, 2, 4, 6, 8, 10, 12, 14, 16, 18, 20, 22].map((x) => h('span', { style: { left: (x / 24 * 100) + '%' } }, pad(x) + ':00')));
    const playBtn = h('button', { type: 'button', title: 'Play or pause' }, icon('play'));
    const stopBtn = h('button', { type: 'button', title: 'Stop', on: { click: () => { reset(); msg.textContent = ''; cursor.style.display = 'none'; } } }, icon('stop'));
    const pics = h('div.pics');
    const segs = h('div', { style: { marginTop: '8px' } });
    el.appendChild(h('div.pb',
      h('div.view', video, msg),
      h('div.side', cal, h('span.lbl', 'Channel:'), h('div.acts.chpick', { style: { margin: '0' } }, chBtns)),
      h('div.ctl', playBtn, stopBtn,
        h('button', { type: 'button', title: 'Slower', on: { click: () => setSpeed(-1) } }, icon('slower')), speedL,
        h('button', { type: 'button', title: 'Faster', on: { click: () => setSpeed(1) } }, icon('faster')), modeL,
        h('span.sep'), stream, h('span.sep'), dl, clock),
      h('div.tl', hours, bar),
      h('div.below', pics, segs)));

    let soft = null;           // the software H.265 player, when the browser has none
    // What is playing: the stream, keyframes only or every picture, and
    // the re-timing k (MSE: the fragments' times divided by k so that the
    // browser's playbackRate stays within MSE_RATE_MAX; the clock is
    // base + currentTime * k).
    let cur = { stream: 'main', keys: false, k: 1 };
    // Per stream: pictures a second, GOP length (s), bytes a second of the
    // recording, the pictures a second the decoder was seen to keep up
    // with (cap).
    // gop 0: not known yet (keyframes are not taken as smooth until it is); lastKey: the last keyframe seen (s).
    const fresh = () => ({ fps: 25, gop: 0, lastKey: -1, bps: 0, cap: Infinity });
    let meas = { main: fresh(), sub: fresh(), bw: Infinity };
    let lag = null;            // the wall time and the clock a lag is measured from
    let playGen = 0;           // +1 at every play() and reset()
    let ms = null, sb = null, base = 0, next = null, busyGen = -1, stop = false, dayStart = 0, spans = [], startT = 0, segsGen = 0, picsGen = 0;

    // The month as the screen's calendar: Monday first, the days with
    // video in the accent colour, the day shown outlined.
    let daysGen = 0;
    async function loadDays() {
      const my = ++daysGen, m = new Date(month);
      calMon.textContent = MONTHS[m.getMonth()] + ' ' + m.getFullYear();
      const r = await VG.api('GET', '/record/days?camera=' + cam.value + '&stream=' + shown() + '&month=' + m.getFullYear() + '-' + pad(m.getMonth() + 1));
      if (my !== daysGen) return;
      const has = new Set(r.ok ? r.data.days : []);
      calDays.textContent = '';
      for (const w of ['Mo', 'Tu', 'We', 'Th', 'Fr', 'Sa', 'Su']) calDays.appendChild(h('span.wd', w));
      for (let i = (m.getDay() + 6) % 7; i > 0; --i) calDays.appendChild(h('span'));
      const n = new Date(m.getFullYear(), m.getMonth() + 1, 0).getDate();
      for (let d = 1; d <= n; ++d) {
        const v = m.getFullYear() + '-' + pad(m.getMonth() + 1) + '-' + pad(d);
        const b = h('button', { type: 'button', title: v + (has.has(d) ? ': video' : ': no video'), 'aria-pressed': String(v === day) }, String(d));
        if (has.has(d)) b.classList.add('has');
        if (v === day) b.classList.add('sel');
        b.onclick = () => { day = v; reset(); loadDays(); loadDay(); };
        calDays.appendChild(b);
      }
      if (!r.ok) calDays.appendChild(h('span.muted', { style: { gridColumn: '1 / -1' } }, VG.why(r)));
    }
    async function loadDay() {
      dayStart = new Date(day + 'T00:00').getTime() / 1000;
      const r = await VG.api('GET', '/record/spans?camera=' + cam.value + '&stream=' + shown() + '&from=' + dayStart + '&to=' + (dayStart + 86400));
      bar.textContent = '';
      spans = r.ok ? r.data.spans : [];
      if (!r.ok) { msg.textContent = VG.why(r); return; }
      const pct = (t) => Math.max(0, Math.min(100, (t - dayStart) / 864)) + '%';
      for (const s of spans) {
        bar.appendChild(h('div.sp-rec', { style: { left: pct(s.from), width: 'calc(' + pct(s.to) + ' - ' + pct(s.from) + ' + 1px)' } }));
        for (const e of s.events || []) {
          bar.appendChild(h('div.sp-ev', { title: e.type, style: { left: pct(e.time), width: 'calc(' + Math.max(0.1, (e.duration || 1) / 864) + '% + 2px)',
            background: 'var(' + (TRACK[e.type] || '--vg-color-track-motion') + ')' } }));
        }
      }
      bar.appendChild(cursor);
      msg.textContent = spans.length ? spans.length + ' recorded span(s): click the timeline to play from there.' : 'No video on this day.';
      loadPics();
      loadSegs();
    }
    // The day's segments, as a recorder lists its files: a click plays
    // one, the link downloads it as an MP4 file.
    // A list asked for and overtaken by a newer choice (another day,
    // camera or stream) while on its way is dropped, not shown over it
    // (segsGen, picsGen).
    async function loadSegs() {
      const my = ++segsGen;
      segs.textContent = '';
      const q = 'camera=' + cam.value + '&stream=' + shown();
      const r = await VG.api('GET', '/record/segments?' + q + '&from=' + dayStart + '&to=' + (dayStart + 86400));
      if (my !== segsGen || !r.ok || !r.data.segments.length) return;
      const len = (s) => { const x = Math.round(s); return Math.floor(x / 3600) + ':' + pad(Math.floor(x / 60) % 60) + ':' + pad(x % 60); };
      const mb = (b) => (b >= 1e9 ? (b / 1e9).toFixed(1) + ' GB' : Math.max(0.1, b / 1e6).toFixed(1) + ' MB');
      segs.appendChild(h('h4', 'Files'));
      segs.appendChild(h('div.scroll', { style: { maxHeight: '40vh' } }, h('table.t', h('thead', h('tr', ['Start', 'End', 'Length', 'Size', 'Kind', ''].map((x) => h('th', x)))),
        h('tbody', r.data.segments.map((s) => {
          const kind = (s.kind === 'event' ? 'Event' : 'Continuous') + (s.events.length ? ': ' + s.events.join(', ') : '');
          const get = h('a', { href: '/api/v1/record/export.mp4?' + q + '&from=' + s.from + '&to=' + s.to, title: 'This segment as an MP4 file' }, 'Download');
          const tr = h('tr', { style: { cursor: 'pointer' } }, h('td', hms(new Date(s.from * 1000))), h('td', hms(new Date(s.to * 1000))),
            h('td', len(s.to - s.from)), h('td', mb(s.bytes)), h('td', kind), h('td', get));
          tr.onclick = (e) => { if (e.target !== get) play(Math.max(dayStart, s.from)); };
          return tr;
        })))));
    }
    // The day's detections the camera sent pictures with: the target (the
    // plate, the person) else the frame; a click plays from 5 s before.
    async function loadPics() {
      const my = ++picsGen;
      pics.textContent = '';
      const r = await VG.api('GET', '/ai/images?camera=' + cam.value + '&from=' + dayStart + '&to=' + (dayStart + 86400) + '&limit=60');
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
        card.onclick = (e) => { e.preventDefault(); play(Math.max(dayStart, Math.floor(im.time) - 5)); };
        pics.appendChild(card);
      }
    }
    const cursor = h('div.cursor');

    // A new generation: a play() still on its way (waiting for the init,
    // the decoder, the first fragments) sees it is not wanted any more.
    function reset() {
      ++playGen;
      stop = true;
      if (soft) { soft.destroy(); soft = null; }
      if (ms && ms.readyState === 'open') { try { ms.endOfStream(); } catch (e) { /* closed */ } }
      ms = sb = null;
      if (video.getAttribute('src')) { video.removeAttribute('src'); video.load(); }
    }

    // The way to play the chosen stream at speed S.
    function choose(S) {
      const x = stream.value, m = meas[x];
      const fit = S * m.fps <= m.cap && (!m.bps || S * m.bps <= meas.bw * 0.8);
      const keys = S > 2 && ((m.gop > 0 && S / m.gop >= KEYS_SMOOTH) || !fit);
      return { stream: x, keys, k: 1 };
    }
    const sameMode = (a, b) => a.stream === b.stream && a.keys === b.keys;
    // The speed or what was measured changed: the mode again, from where
    // it is now if it is another one, else only the rates.
    function replan() {
      const S = SPEEDS[speedI], want = choose(S);
      const k = soft ? 1 : Math.max(1, S / MSE_RATE_MAX);
      showMode(want);
      if ((sb || soft) && base && (!sameMode(want, cur) || (!soft && k !== cur.k))) {
        const paused = player().paused, t = recNow();
        const p = play(t), g = playGen;
        // Paused again only if that play is still the one playing.
        p.then(() => { if (paused && playGen === g && (sb || soft)) player().pause(); });
        return;
      }
      if (soft) soft.setRate(S);
      else if (sb) video.playbackRate = Math.min(MSE_RATE_MAX, S / cur.k);
    }
    function showMode(m) {
      const S = SPEEDS[speedI];
      modeL.textContent = S === 1 ? '' : m.keys ? 'keyframes' : 'every picture';
      modeL.title = m.keys ? 'Keyframes only' + (meas[m.stream].gop > 0 ? ': a picture each ' + meas[m.stream].gop.toFixed(1) + ' s of recording' : '')
        : 'Every picture';
    }
    // What a batch of fragments says about its stream: pictures a second,
    // the GOP, bytes a second.
    // The GOP is the time between keyframes, from the fragments that start
    // with one (the recorder also cuts a fragment without one, every
    // record.fragment_s): not a fragment's length.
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
    // The clock: the recording's time now.
    const recNow = () => base + (soft ? soft.currentTime : video.currentTime * cur.k);

    const playable = (codecs) => !!window.MediaSource && MediaSource.isTypeSupported('video/mp4; codecs="' + codecs + '"');
    const codecName = (codecs) => (codecs.startsWith('hvc1') || codecs.startsWith('hev1') ? 'H.265' : codecs);

    let vidT = null;           // the playing init's video track (id, timescale)
    async function play(t) {
      reset();
      const my = ++playGen;
      stop = false;
      startT = t;
      const S = SPEEDS[speedI];
      cur = choose(S);
      cur.k = Math.max(1, S / MSE_RATE_MAX);
      meas[cur.stream].lastKey = -1;            /* from elsewhere: no GOP across the seek */
      // The sound only where the pictures are neither keyframes only nor
      // re-timed: it would not go with them (it is never heard but at 1x).
      const noAudio = cur.keys || cur.k > 1;
      const r = await VG.raw('GET', '/record/init?camera=' + cam.value + '&stream=' + cur.stream + '&at=' + t + (noAudio ? '&audio=0' : ''));
      if (my !== playGen) return;
      if (!r || !r.ok) { msg.textContent = r ? 'No video there (' + r.status + ')' : 'The recorder does not answer'; return; }
      const codecs = r.headers.get('X-Vigil-Codecs') || '';
      const mime = 'video/mp4; codecs="' + codecs + '"';
      const softOk = !playable(codecs) && codecName(codecs) === 'H.265' && await VG.hevcAvailable();
      if (my !== playGen) return;
      if (!playable(codecs) && !softOk) {
        msg.textContent = 'This browser cannot play ' + codecName(codecs) + ' (and has nothing to decode it in software).';
        return;
      }
      const init = await r.arrayBuffer();
      vidT = initVideo(new Uint8Array(init));
      if (!vidT || !vidT.scale) { msg.textContent = 'The recording\'s init segment has no video track.'; return; }
      showMode(cur);
      if (softOk) {
        cur.k = 1;                     // the software player's clock takes any speed
        soft = new SoftPlay(video.parentNode, video, (why) => { msg.textContent = why; }, () => { msg.textContent = ''; });
        soft.init(init, vidT);
        soft.setRate(S);
        next = null;
        base = 0;
        msg.textContent = 'H.265 decoded in software in this browser (uses its CPU)…';
        await more(true);
        if (!soft || my !== playGen) return;
        soft.currentTime = Math.max(0, t - base);
        lag = null;
        return;
      }
      ms = new MediaSource();
      video.src = URL.createObjectURL(ms);
      await new Promise((res) => ms.addEventListener('sourceopen', res, { once: true }));
      URL.revokeObjectURL(video.src);
      sb = ms.addSourceBuffer(mime);
      await append(init);
      next = null;
      base = 0;
      msg.textContent = '';
      await more(true);
      if (!sb || my !== playGen) return;
      video.currentTime = Math.max(0, t - base) / cur.k;
      video.playbackRate = S / cur.k;
      video.play().catch(() => { /* muted: allowed */ });
      lag = null;
    }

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

    function append(buf) {
      return new Promise((res, rej) => {
        if (!sb) { res(); return; }
        sb.addEventListener('updateend', res, { once: true });
        sb.addEventListener('error', rej, { once: true });
        try { sb.appendBuffer(buf); } catch (e) { rej(e); }
      });
    }

    // A few more fragments: the first time from the keyframe before the
    // start, then on from where the last ones ended (X-Vigil-Next).
    async function more(first) {
      // One request at a time per playback: an older one still on its way
      // neither holds up this one's nor clears its flag.
      if (busyGen === playGen || !(sb || soft) || stop) return;
      const my = playGen;
      busyGen = my;
      try {
        const q = first ? '&from=' + startT : '&from=' + next + '&cont=1';
        const S = SPEEDS[speedI];
        // Enough a request for a second or two of playing at this speed.
        const count = Math.min(64, Math.max(8, Math.ceil(S * (cur.keys ? 1 : 2) / (meas[cur.stream].gop || 2))));
        const t0 = performance.now();
        const r = await VG.raw('GET', '/record/fragments?camera=' + cam.value + '&stream=' + cur.stream +
          (cur.keys ? '&keys=1' : '') + '&count=' + count + (cur.keys || cur.k > 1 ? '&audio=0' : '') + q +
          (base ? '&base=' + base : ''));
        if (my !== playGen) return;
        if (!r || !r.ok) { if (first) msg.textContent = 'No video there'; next = null; return; }
        base = Number(r.headers.get('X-Vigil-Base')) || base;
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
          // another size or codec from here: a new init segment
          const t = Number(next);
          setTimeout(() => { if (!stop) play(t); }, 0);
          next = null;
        }
        // drop what is far behind
        const b = video.buffered;
        if (sb && b.length && video.currentTime - b.start(0) > 60 && !sb.updating) sb.remove(0, video.currentTime - 30);
      } catch (e) {
        msg.textContent = 'The player stopped: ' + e.message;
      } finally {
        if (busyGen === my) busyGen = -1;
      }
    }

    const player = () => soft || video;     // the clock: the software player's, else the <video>'s
    // Behind: the picture moving at less than 60 % of the speed over
    // LAG_WIN with video to play (the decoder or the link cannot keep up),
    // or the software decoder dropping pictures. What it managed is the
    // stream's cap; the mode is chosen again.
    function judge(end) {
      const S = SPEEDS[speedI], now = performance.now() / 1000, t = recNow();
      const dropped = soft ? +(soft.canvas.dataset.dropped || 0) : 0;
      if (player().paused || S === 1 || !next) { lag = null; return; }
      if (!lag) { lag = { w: now, t, dropped }; return; }
      if (now - lag.w < LAG_WIN) return;
      const rate = (t - lag.t) / (now - lag.w);
      const behind = (rate < 0.6 * S && end - t > 1) || dropped - lag.dropped > 5;
      lag = { w: now, t, dropped };
      if (!behind) return;
      const m = meas[cur.stream];
      if (cur.keys) return;            // nothing cheaper than keyframes
      m.cap = Math.max(1, Math.min(m.cap, Math.min(rate, S) * m.fps * 0.8));
      replan();
    }
    const tick = setInterval(() => {
      if (!(sb || soft) || !base) return;
      const t = recNow();
      clock.textContent = day + '  ' + hms(new Date(t * 1000));
      cursor.style.display = t >= dayStart && t < dayStart + 86400 ? '' : 'none';
      cursor.style.left = ((t - dayStart) / 864) + '%';
      const b = video.buffered;
      const end = base + (soft ? soft.end : b.length ? b.end(b.length - 1) * cur.k : 0);
      // Ahead: AHEAD s of recording at 1x, a few seconds of playing faster
      // (every picture at 16x is a lot of bytes; keyframes few).
      const S = SPEEDS[speedI];
      if (next && end - t < (S === 1 ? AHEAD : Math.max(AHEAD, (cur.keys ? 10 : 4) * S))) more(false);
      judge(end);
      playBtn.textContent = '';
      playBtn.appendChild(icon(player().paused ? 'play' : 'pause'));
    }, 400);

    bar.addEventListener('click', (e) => {
      const r = bar.getBoundingClientRect();
      const t = dayStart + Math.floor((e.clientX - r.left) / r.width * 86400);
      // A pixel of the bar is 86 s, wider than a short span: a click
      // between spans plays from the next one, one past the last from the
      // last one, and never in a span's last seconds, which the store may
      // not have indexed yet (the span being recorded now).
      const s = spans.find((x) => x.to > t) || spans[spans.length - 1];
      if (!s) { play(t); return; }
      play(Math.max(s.from, Math.min(t < s.from ? s.from : t, s.to - 3)));
    });
    playBtn.onclick = () => {
      if (soft) { if (soft.paused) soft.play(); else soft.pause(); return; }
      if (video.paused) video.play().catch(() => {}); else video.pause();
    };
    dl.onclick = (e) => {
      e.preventDefault();
      const t = (sb || soft) && base ? Math.floor(recNow()) : (spans[0] ? Math.floor(spans[0].from) : dayStart);
      location.href = '/api/v1/record/export.mp4?camera=' + cam.value + '&stream=' + (sb || soft ? cur.stream : shown()) + '&from=' + t + '&to=' + (t + 600);
    };
    const reload = () => {
      VG.store('pb-cam', camNo);
      meas = { main: fresh(), sub: fresh(), bw: Infinity };
      chBtns.forEach((b, i) => { const on = list[i].camera === camNo; b.classList.toggle('on', on); b.setAttribute('aria-pressed', String(on)); });
      reset(); loadDays(); loadDay();
    };
    stream.onchange = reload;
    reload();
    if (want) setTimeout(() => play(want.t), 0);
    return () => { stop = true; clearInterval(tick); reset(); };
  }

  VG.page({ id: 'playback', title: 'Playback', icon: 'play', order: 20, perm: 'playback', probe: '/record/status', render });
})();
