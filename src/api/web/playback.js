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

  function render(el) {
    // the cameras with a name where the status says (a user with playback
    // but not live sees none: CAM1 to CAM16 then)
    const chans = ((VG.status && VG.status.channels) || []).filter((c) => c.status !== 'empty');
    const list = chans.length ? chans : Array.from({ length: 16 }, (_, i) => ({ camera: i + 1 }));
    const cam = h('select', list.map((c) => h('option', { value: c.camera }, 'CAM' + c.camera + (c.name ? ' ' + c.name : ''))));
    cam.value = String(VG.load('pb-cam', 1));
    if (!cam.value && cam.options.length) cam.value = cam.options[0].value;
    const stream = h('select', h('option', { value: 'main' }, 'Main stream'), h('option', { value: 'sub' }, 'Sub-stream'));
    const day = h('input', { type: 'date', value: ymd(new Date()) });
    const days = h('span.muted');
    const speed = h('select', [1, 2, 4, 8].map((x) => h('option', { value: x }, x + '×')));
    const clock = h('span', { style: { fontVariantNumeric: 'tabular-nums', minWidth: '6em' } });
    const dl = h('a', { href: '#', title: 'The next 10 minutes as an MP4 file' }, 'Download 10 min');
    const video = h('video', { muted: true, playsInline: true, controls: false, style: { width: '100%', maxHeight: '62vh', background: '#000' } });
    video.muted = true;
    const msg = h('div.muted', { style: { padding: '8px 0' } });
    const bar = h('div', { style: { position: 'relative', height: '42px', background: 'var(--vg-color-panel2)', borderRadius: '4px', cursor: 'pointer', margin: '8px 0 4px' } });
    const hours = h('div', { style: { display: 'flex', justifyContent: 'space-between', fontSize: '11px', color: 'var(--vg-color-text2)' } },
      [0, 3, 6, 9, 12, 15, 18, 21, 24].map((x) => h('span', pad(x) + ':00')));
    const playBtn = h('button', { type: 'button', title: 'Play or pause' }, icon('play'));
    const pics = h('div', { style: { display: 'flex', gap: '6px', overflowX: 'auto', padding: '8px 0 2px' } });
    const segs = h('div.scroll', { style: { maxHeight: '40vh', marginTop: '8px' } });
    el.appendChild(h('div.pane', { style: { padding: '12px 16px' } },
      h('div.acts', { style: { margin: '0 0 8px' } }, cam, stream, day, days, h('span.sp'), playBtn, speed, clock, dl),
      video, msg, bar, hours, pics, segs));

    let ms = null, sb = null, base = 0, next = null, busy = false, stop = false, dayStart = 0, spans = [], startT = 0, segsGen = 0, picsGen = 0;

    async function loadDays() {
      const d = new Date(day.value + 'T00:00');
      const r = await VG.api('GET', '/record/days?camera=' + cam.value + '&stream=' + stream.value + '&month=' + d.getFullYear() + '-' + pad(d.getMonth() + 1));
      days.textContent = r.ok ? (r.data.days.length ? 'Video on ' + r.data.days.join(', ') : 'No video this month') : VG.why(r);
    }
    async function loadDay() {
      dayStart = new Date(day.value + 'T00:00').getTime() / 1000;
      const r = await VG.api('GET', '/record/spans?camera=' + cam.value + '&stream=' + stream.value + '&from=' + dayStart + '&to=' + (dayStart + 86400));
      bar.textContent = '';
      spans = r.ok ? r.data.spans : [];
      if (!r.ok) { msg.textContent = VG.why(r); return; }
      const pct = (t) => Math.max(0, Math.min(100, (t - dayStart) / 864)) + '%';
      for (const s of spans) {
        bar.appendChild(h('div', { style: { position: 'absolute', top: '6px', bottom: '6px', left: pct(s.from), width: 'calc(' + pct(s.to) + ' - ' + pct(s.from) + ' + 1px)', background: 'var(--vg-color-ok)' } }));
        for (const e of s.events || []) {
          bar.appendChild(h('div', { title: e.type, style: { position: 'absolute', top: '0', height: '8px', left: pct(e.time), width: 'calc(' + Math.max(0.1, (e.duration || 1) / 864) + '% + 2px)', background: 'var(--vg-color-warn)' } }));
        }
      }
      bar.appendChild(cursor);
      msg.textContent = spans.length ? spans.length + ' recorded span(s); click the bar to play from there.' : 'No video on this day.';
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
      const q = 'camera=' + cam.value + '&stream=' + stream.value;
      const r = await VG.api('GET', '/record/segments?' + q + '&from=' + dayStart + '&to=' + (dayStart + 86400));
      if (my !== segsGen || !r.ok || !r.data.segments.length) return;
      const len = (s) => { const x = Math.round(s); return Math.floor(x / 3600) + ':' + pad(Math.floor(x / 60) % 60) + ':' + pad(x % 60); };
      const mb = (b) => (b >= 1e9 ? (b / 1e9).toFixed(1) + ' GB' : Math.max(0.1, b / 1e6).toFixed(1) + ' MB');
      segs.appendChild(h('table.t', h('thead', h('tr', ['Start', 'End', 'Length', 'Size', 'Kind', ''].map((x) => h('th', x)))),
        h('tbody', r.data.segments.map((s) => {
          const kind = (s.kind === 'event' ? 'Event' : 'Continuous') + (s.events.length ? ': ' + s.events.join(', ') : '');
          const get = h('a', { href: '/api/v1/record/export.mp4?' + q + '&from=' + s.from + '&to=' + s.to, title: 'This segment as an MP4 file' }, 'Download');
          const tr = h('tr', { style: { cursor: 'pointer' } }, h('td', hms(new Date(s.from * 1000))), h('td', hms(new Date(s.to * 1000))),
            h('td', len(s.to - s.from)), h('td', mb(s.bytes)), h('td', kind), h('td', get));
          tr.onclick = (e) => { if (e.target !== get) play(Math.max(dayStart, s.from)); };
          return tr;
        }))));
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
    const cursor = h('div', { style: { position: 'absolute', top: '0', bottom: '0', width: '2px', background: 'var(--vg-color-text)', display: 'none' } });

    function reset() {
      stop = true;
      if (ms && ms.readyState === 'open') { try { ms.endOfStream(); } catch (e) { /* closed */ } }
      ms = sb = null;
      if (video.getAttribute('src')) { video.removeAttribute('src'); video.load(); }
    }

    const playable = (codecs) => !!window.MediaSource && MediaSource.isTypeSupported('video/mp4; codecs="' + codecs + '"');
    const codecName = (codecs) => (codecs.startsWith('hvc1') || codecs.startsWith('hev1') ? 'H.265' : codecs);

    async function play(t) {
      reset();
      stop = false;
      startT = t;
      const r = await VG.raw('GET', '/record/init?camera=' + cam.value + '&stream=' + stream.value + '&at=' + t);
      if (!r || !r.ok) { msg.textContent = r ? 'No video there (' + r.status + ')' : 'The recorder does not answer'; return; }
      const codecs = r.headers.get('X-Vigil-Codecs') || '';
      const mime = 'video/mp4; codecs="' + codecs + '"';
      if (!playable(codecs)) {
        // The main stream in a codec this browser lacks (H.265, mostly):
        // the camera's recorded sub-stream (cameras[].record_sub), often
        // H.264, when it has one there.
        if (stream.value === 'main') {
          const s = await VG.raw('GET', '/record/init?camera=' + cam.value + '&stream=sub&at=' + t);
          const sc = s && s.ok ? s.headers.get('X-Vigil-Codecs') || '' : '';
          if (sc && playable(sc)) {
            stream.value = 'sub';
            loadDays();
            await loadDay();
            await play(t);
            msg.textContent = 'This browser cannot play ' + codecName(codecs) + ': playing the sub-stream (' + codecName(sc) + ').';
            return;
          }
        }
        msg.textContent = 'This browser cannot play ' + codecName(codecs) +
          (stream.value === 'main' ? ', and the camera has no recorded sub-stream it can play there.' : '.');
        return;
      }
      const init = await r.arrayBuffer();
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
      if (!sb) return;
      video.currentTime = Math.max(0, t - base);
      video.playbackRate = Number(speed.value);
      video.play().catch(() => { /* muted: allowed */ });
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
      if (busy || !sb || stop) return;
      busy = true;
      try {
        const q = first ? '&from=' + startT : '&from=' + next + '&cont=1';
        const r = await VG.raw('GET', '/record/fragments?camera=' + cam.value + '&stream=' + stream.value + '&count=8' + q +
          (base ? '&base=' + base : ''));
        if (!r || !r.ok) { if (first) msg.textContent = 'No video there'; next = null; return; }
        base = Number(r.headers.get('X-Vigil-Base')) || base;
        next = r.headers.get('X-Vigil-Next');
        const buf = await r.arrayBuffer();
        if (buf.byteLength) await append(buf);
        if (r.headers.get('X-Vigil-Format-Change') === '1' && next) {
          // another size or codec from here: a new init segment
          const t = Number(next);
          setTimeout(() => { if (!stop) play(t); }, 0);
          next = null;
        }
        // drop what is far behind
        const b = video.buffered;
        if (b.length && video.currentTime - b.start(0) > 60 && !sb.updating) sb.remove(0, video.currentTime - 30);
      } catch (e) {
        msg.textContent = 'The player stopped: ' + e.message;
      } finally {
        busy = false;
      }
    }

    const tick = setInterval(() => {
      if (!sb || !base) return;
      const t = base + video.currentTime;
      clock.textContent = hms(new Date(t * 1000));
      cursor.style.display = t >= dayStart && t < dayStart + 86400 ? '' : 'none';
      cursor.style.left = ((t - dayStart) / 864) + '%';
      const b = video.buffered;
      const end = b.length ? b.end(b.length - 1) : 0;
      if (next && end - video.currentTime < AHEAD) more(false);
      playBtn.textContent = '';
      playBtn.appendChild(icon(video.paused ? 'play' : 'pause'));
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
    playBtn.onclick = () => { if (video.paused) video.play().catch(() => {}); else video.pause(); };
    speed.onchange = () => { video.playbackRate = Number(speed.value); };
    dl.onclick = (e) => {
      e.preventDefault();
      const t = sb && base ? Math.floor(base + video.currentTime) : (spans[0] ? Math.floor(spans[0].from) : dayStart);
      location.href = '/api/v1/record/export.mp4?camera=' + cam.value + '&stream=' + stream.value + '&from=' + t + '&to=' + (t + 600);
    };
    const reload = () => { VG.store('pb-cam', Number(cam.value)); reset(); loadDays(); loadDay(); };
    cam.onchange = stream.onchange = day.onchange = reload;
    reload();
    return () => { stop = true; clearInterval(tick); reset(); };
  }

  VG.page({ id: 'playback', title: 'Playback', icon: 'play', order: 20, perm: 'playback', probe: '/record/status', render });
})();
