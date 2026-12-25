// SPDX-License-Identifier: GPL-3.0-or-later
// alarm.js: Events (docs/web.md "Settings"), the screen's Events screen
// (ui_alarm.c) page for page:
//
//   Live alarms     what is going off now (Acknowledge one or all: the
//                   buzzer stops) and the latest of the history
//   Camera events   the camera picked at the top (every channel): a row
//                   per event it sends, its switch (arms its actions), its
//                   Schedule and its Actions; Copy to... other cameras
//                   (where its events come from is the camera's own:
//                   Channels, its Events from)
//   Recorder events on a board with a neural-network engine, the recorder
//                   looking at the cameras itself, the same way: the switch
//                   turns its detection of that kind on; under the rows how
//                   often it looks at the camera and how sure it must be
//                   (cameras[].rec_detect, rec_sensitivity), the engine's load
//   System alarms   the recorder's own, the same rows, no camera
//   Actions         alarm_actions and the snapshots' settings, the buzzer's
//                   test
//
// A row's Schedule or Actions opens its editor in place of the rows; OK
// keeps its changes on the page, Save writes alarm_rules (and cameras).
// Seeing the pages needs live; saving the rules system, a source cameras.
'use strict';
(function () {
  const { h, icon } = VG;
  const F = VG.set;
  const SLOTS = 48;
  // a camera's events, and the plates listed in Actions that a camera or the recorder read
  const CAM_SOURCES = ['motion', 'human', 'face', 'vehicle', 'line_crossing', 'intrusion', 'video_loss', 'tamper', 'alarm_input', 'other', 'animal',
    'plate_read', 'plate'];
  const CAM_KINDS = 11;     // CAM_SOURCES' first: the camera's event types (what it says it reports names them)
  // The storage's alarms together (the disks', RAID's, the shares'), then the rest.
  const SYS_SOURCES = ['camera_offline', 'disk_full', 'disk_error', 'disk_warning', 'no_disk', 'raid_degraded', 'nas_lost',
    'rec_failed', 'rec_slow', 'net_down', 'ip_conflict', 'login_lockout'];
  // what the recorder finds itself (faces and plates greyed where the board has no model), as the screen's k_rec_sources
  const REC_SOURCES = ['rec_human', 'rec_vehicle', 'rec_animal', 'rec_face', 'rec_plate', 'rec_loiter'];
  const LOIT_WHO = [['both', T('People and vehicles')], ['people', T('People')], ['vehicles', T('Vehicles')]];
  const REC_KINDS = ['person', 'vehicle', 'animal'];      // REC_SOURCES' first three: made of the network's classes
  const REC_RATES = [['low', T('Low (1/s)')], ['normal', T('Normal (4/s)')], ['high', T('High (8/s)')]];
  const REC_SENS = [['low', T('Low')], ['normal', T('Normal')], ['high', T('High')]];
  const ACT_NAMES = { popup: T('full screen'), toast: 'message', buzzer: 'buzzer', record: 'record', snapshot: 'snapshot', mail: 'mail',
    center: T('alarm center'), ptz: 'PTZ', telegram: T('Telegram'), hook: 'webhook', alarm_out: T('alarm output'),
    camera_out: T('camera\'s output'), ftp: 'FTP', tour: 'tour' };
  const VIA = { netip: 'NETIP', onvif: 'ONVIF', dahua: T('Dahua\'s protocol'), hikvision: 'ISAPI' };
  const DAYS = ['mon', 'tue', 'wed', 'thu', 'fri', 'sat', 'sun'];
  const DAY_NAMES = [T('Monday'), T('Tuesday'), T('Wednesday'), T('Thursday'), T('Friday'), T('Saturday'), T('Sunday')];

  const hms = (t) => new Date(t * 1000).toLocaleTimeString(T.loc, { hour12: false });
  const who = (cam) => (cam > 0 ? 'CAM' + cam : T('Recorder'));
  let labels = {}, outputs = 0;
  const label = (key) => T(labels[key] || key);
  // The recorder's own, on its page: without the word that tells them apart in a list.
  const recLabel = (key) => T((labels[key] || key).replace(' (recorder)', ''));
  async function loadLabels() {
    const r = await VG.api('GET', '/alarms?recent=0');
    if (r.ok) for (const s of r.data.sources || []) labels[s.key] = s.label;
    if (r.ok) outputs = r.data.outputs || 0;
    return r;
  }

  // ---- Live alarms ----------------------------------------------------------------------
  function stateOf(a) {
    if (!a.armed) return [a.active ? T('active, not armed') : T('ended'), ''];
    if (a.active) return [a.acknowledged ? T('active, acknowledged') : a.cooldown ? T('active (cooldown)') : T('active now'), a.acknowledged ? 'warn' : 'bad'];
    return [T('ended, waiting'), 'warn'];
  }
  const acts = (l) => (l && l.length ? l.map((x) => ACT_NAMES[x] || x).join(', ') : '-');

  async function livePage(pane) {
    const top = h('div.acts'), sum = h('span'), now = h('div'), recent = h('div');
    const ackAll = h('button.primary', { type: 'button' }, icon('alarm'), T(' Acknowledge all'));
    top.appendChild(ackAll);
    top.appendChild(sum);
    pane.appendChild(top);
    pane.appendChild(h('h4', T('Now')));
    pane.appendChild(now);
    pane.appendChild(h('h4', T('Recent')));
    pane.appendChild(recent);
    pane.appendChild(h('p.muted', T('Acknowledging stops the buzzer and clears alarms that are over. What each alarm does is set on the next pages.')));
    const ack = async (id) => {
      const r = await VG.api('POST', '/alarms/ack', id ? { id } : {});
      if (!r.ok) VG.toast(VG.why(r), 'bad');
      else if (!id) VG.toast(r.data.acknowledged ? T.n(r.data.acknowledged, '{0} alarm acknowledged', '{0} alarms acknowledged', r.data.acknowledged) : T('Nothing to acknowledge'), 'ok');
      draw();
    };
    ackAll.onclick = () => ack(0);
    let sig = '';
    async function draw() {
      const r = await VG.api('GET', '/alarms?recent=14');
      if (!r.ok) { now.textContent = VG.why(r); return; }
      const d = r.data, s = JSON.stringify([d.active, d.recent, d.buzzer]);
      if (s === sig) return;
      sig = s;
      for (const x of d.sources || []) labels[x.key] = x.label;
      const unacked = d.active.filter((a) => a.armed && !a.acknowledged).length;
      sum.textContent = d.active.length ? T(' {0} listed, {1} to acknowledge{2}', d.active.length, unacked, d.buzzer ? T('; the buzzer sounds') : '') : T(' No alarm now.');
      sum.className = unacked ? 'st-bad' : 'muted';
      now.textContent = '';
      if (!d.active.length) now.appendChild(h('p.muted', T('Nothing is going off.')));
      else now.appendChild(h('div.scroll', h('table.t', h('thead', h('tr', [T('Since'), T('Camera'), T('Alarm'), T('State'), T('Actions'), ''].map((x) => h('th', x)))),
        h('tbody', d.active.slice().reverse().map((a) => {
          const [st, lv] = stateOf(a);
          return h('tr', h('td', hms(a.start)), h('td', who(a.camera)), h('td', T(a.label) + (a.detail ? ': ' + a.detail : '')),
            h('td' + (lv ? '.st-' + lv : '.muted'), st), h('td.muted', acts(a.actions)),
            h('td', a.acknowledged ? null : h('button', { type: 'button', on: { click: () => ack(a.id) } }, 'OK')));
        })))));
      recent.textContent = '';
      if (!d.recent.length) recent.appendChild(h('p.muted', T('No alarm since vigild started.')));
      else recent.appendChild(h('div.scroll', h('table.t', h('thead', h('tr', [T('Time'), T('Camera'), T('Alarm'), ''].map((x) => h('th', x)))),
        h('tbody', d.recent.map((x) => {
          const what = x.state === 'ack' ? T('acknowledged') + (x.by ? T(' by {0}', x.by) : '') : x.state === 'stop' ? T('ended')
            : !x.armed ? T('began, not armed') : x.cooldown ? T('began (cooldown)') : T('began: {0}', acts(x.actions));
          return h('tr', h('td.muted', hms(x.time)), h('td', who(x.camera)), h('td', T(x.label)),
            h('td' + (x.state === 'start' && x.armed ? '.st-warn' : '.muted'), what));
        })))));
    }
    await draw();
    const t = setInterval(draw, 1000);
    return () => clearInterval(t);
  }

  // ---- the rules' pages -------------------------------------------------------------------
  // As the screen's (ui_alarm.c): a row per source, its switch, its
  // Schedule and its Actions, each opening its editor in place of the rows.
  // Camera events and Recorder events: the rows are the camera's picked at
  // the top (every channel), and Copy to... gives them to others.
  const allOf = (r, c) => DAYS.every((d) => (r[d] || '') === c.repeat(SLOTS));
  const EN_DASH = '–';

  function actionsText(r, withPopup) {
    const o = [];
    if (r.popup && withPopup) o.push(T('Full screen'));
    if (r.toast) o.push(T('Message'));
    if (r.buzzer) o.push(T('Buzzer'));
    if (r.record || r.record_cameras) o.push(T('Record{0}', r.record_cameras ? ' (+' + r.record_cameras + ')' : ''));
    if (r.snapshot) o.push(T('Snapshot'));
    if (r.mail) o.push(T('Mail'));
    if (r.telegram) o.push(T('Telegram'));
    if (r.hook) o.push(T('Webhook {0}', r.hook === 'all' ? T('(all)') : r.hook));
    if (r.center) o.push(T('Alarm center'));
    if (r.ptz_camera > 0 && r.ptz_preset) o.push(T('PTZ CAM{0} › {1}', r.ptz_camera, r.ptz_preset));
    if (r.alarm_out) o.push(T('Alarm out {0}', r.alarm_out));
    if (r.camera_out && withPopup) o.push(T('Camera\'s out {0}', r.camera_out));
    if (r.ftp && withPopup) o.push('FTP');
    if (r.tour) o.push(T('Tour {0}', r.tour));
    return o.length ? o.join(', ') : T('listed only');
  }

  // "Always", "Never", "22:00–06:00" (every day the same, one stretch), "Custom".
  function schedText(r) {
    if (allOf(r, 'A')) return T('Always');
    if (allOf(r, '-')) return T('Never');
    if (DAYS.some((d) => r[d] !== r.mon)) return T('Custom');
    const w = r.mon;
    let starts = 0, from = 0, to = 0;
    for (let s = 0; s < SLOTS; ++s) {
      const on = w[s] === 'A', prev = w[(s + SLOTS - 1) % SLOTS] === 'A';
      if (on && !prev) { ++starts; from = s; }
      if (!on && prev) to = s;
    }
    if (starts !== 1) return T('Custom');
    const hm = (s) => String(Math.floor(s / 2)).padStart(2, '0') + ':' + (s % 2 ? '30' : '00');
    return hm(from) + EN_DASH + hm(to);
  }
  // The schedule's presets, their half hours from-to (over midnight when from > to); Custom draws.
  const PRESETS = [[T('Always'), 0, SLOTS], [T('Night 22{0}06', EN_DASH), 44, 12], [T('Day 06{0}22', EN_DASH), 12, 44]];
  const presetWeek = (k) => {
    const [, f, t] = PRESETS[k];
    let d = '';
    for (let s = 0; s < SLOTS; ++s) d += (f < t ? s >= f && s < t : s >= f || s < t) ? 'A' : '-';
    return d;
  };
  const presetOf = (r) => {
    for (let k = 0; k < PRESETS.length; ++k) if (DAYS.every((d) => r[d] === presetWeek(k))) return k;
    return PRESETS.length;
  };

  // The armed week: a row a day, 48 half hours, blue armed; drawn with the
  // brush (Armed or Off) by a click or a drag. A day's name picks the day
  // Copy the day to all days copies.
  function weekGrid(rule, state, changed, ro) {
    const tb = h('tbody');
    const paint = (d, s) => {
      if (ro) return;
      const v = rule[DAYS[d]].split('');
      v[s] = state.brush;
      rule[DAYS[d]] = v.join('');
      if (changed) changed();
    };
    let down = false;
    const draw = () => {
      tb.textContent = '';
      DAYS.forEach((day, d) => {
        const tr = h('tr', h('th' + (d === state.day ? '.on' : ''), { on: { click: () => { state.day = d; draw(); } }, title: T('Copy picks this day') }, DAY_NAMES[d].slice(0, 3)));
        for (let s = 0; s < SLOTS; ++s) {
          const td = h('td' + (rule[day][s] === 'A' ? '.arm' : ''), { title: DAY_NAMES[d] + ' ' + String(Math.floor(s / 2)).padStart(2, '0') + ':' + (s % 2 ? '30' : '00') });
          td.onmousedown = (e) => { e.preventDefault(); if (ro) return; down = true; paint(d, s); td.className = state.brush === 'A' ? 'arm' : ''; };
          td.onmouseenter = () => { if (down && !ro) { paint(d, s); td.className = state.brush === 'A' ? 'arm' : ''; } };
          tr.appendChild(td);
        }
        tb.appendChild(tr);
      });
    };
    const up = () => { down = false; };
    document.addEventListener('mouseup', up);
    draw();
    const hours = h('tr', h('th'), Array.from({ length: 24 }, (_, i) => h('td.hr', { colSpan: 2 }, i % 3 ? '' : String(i))));
    const el = h('div.scroll', h('table.wk.ev', h('thead', hours), tb));
    return { el, draw, done: () => document.removeEventListener('mouseup', up) };
  }

  // A window over the page (Copy to...): Escape or Cancel closes it.
  function win(title) {
    const body = h('div.wbody');
    const box = h('div.ask.win', { role: 'dialog', 'aria-modal': 'true' }, h('h3', title), body);
    const veil = h('div.veil', box);
    const close = () => { veil.remove(); document.removeEventListener('keydown', key); };
    const key = (e) => { if (e.key === 'Escape') close(); };
    document.addEventListener('keydown', key);
    document.body.appendChild(veil);
    return { body, close };
  }

  // mode: 'camera' (Camera events), 'system' (System alarms), 'recorder' (Recorder events)
  function rulesPage(mode) {
    const system = mode === 'system', rec = mode === 'recorder';
    return async function (pane) {
      const secs = await F.sections();
      const sec = secs.alarm_rules;
      if (!sec) { pane.appendChild(h('p.muted', T('This vigild has no alarm rules.'))); return; }
      let recSt = null;
      {
        const r = await VG.api('GET', '/ai/recorder');
        if (rec && r.status === 403) { pane.appendChild(h('p.st-warn', T('⚠ Seeing the recorder\'s detection needs the live permission.'))); return; }
        recSt = r.ok ? r.data : null;
        if (rec && (!recSt || !(recSt.kinds || []).length)) {
          pane.appendChild(h('p.muted', T('This recorder has no neural-network engine (or no detection model): it cannot look at the cameras itself. What the cameras detect on their own is in Camera events.')));
          return;
        }
      }
      const kinds = (recSt && recSt.kinds) || [];
      await loadLabels();
      // a user who may not read the cameras' settings sees the channels as the status has them
      let ch;
      try { ch = await F.channelList(); } catch (e) {
        const sc = (VG.status && VG.status.channels) || [];
        const cs = sc.map((c) => ({ protocol: c.url ? c.url.split(':')[0] : '', name: c.name || '', events: 'auto', noread: true }));
        ch = { cams: cs, n: Math.max(cs.length, 1), has: (i) => !!(cs[i] && cs[i].protocol) };
      }
      let rules = await VG.get('/config/alarm_rules'), stored = JSON.stringify(rules);
      let cams = ch.cams;
      let ev = cams.map((c) => c.events || 'auto');
      // "motion", from before the motion gate: normal (recdet_rate_of)
      // ... and Loitering's: how long, who, where (cameras[].loiter_s, loiter_kinds, loiter_area)
      const recOf = (cs) => cs.map((c) => [c.rec_detect === 'motion' ? 'normal' : (c.rec_detect || 'off'), c.rec_sensitivity || 'normal', c.rec_ignore || '',
        c.loiter_s || 30, c.loiter_kinds || 'both', c.loiter_area || '']);
      // the network's classes by kind (GET /ai/recorder): a kind with several has classes to tick
      const classesOf = (kind) => ((recSt && recSt.classes) || []).filter((x) => x.kind === kind).map((x) => x.name);
      let rd = recOf(cams), rdStored = JSON.stringify(rd);
      let rateKept = {};        // a camera's rate while its last kind is off, not saved yet
      let hooks = [], ftpShare = '';
      try { hooks = (await VG.get('/config/hooks')).map((x) => x.name).filter(Boolean); } catch (e) { /* not this user's */ }
      try { ftpShare = (await VG.get('/config/alarm_actions')).ftp_share || ''; } catch (e) { /* not this user's */ }
      const def = {};
      for (const f of sec.fields) def[f.key] = f.default;
      const fresh = (src, camera) => Object.assign({}, def, { source: src, camera });
      const srcs = system ? SYS_SOURCES : rec ? REC_SOURCES : CAM_SOURCES;
      const camsOn = ch.cams.map((c, k) => (c.protocol ? k : -1)).filter((k) => k >= 0);
      const stCh = (k) => ((VG.status && VG.status.channels) || [])[k] || {};
      const analog = (k) => stCh(k).kind === 'analog';
      // the first channel with a camera
      let cam = system ? -1 : Math.max(0, Array.from({ length: ch.n }, (_, k) => k).findIndex((k) => ch.has(k)));
      let edit = -1, editKind = '', made = false, from = null, ignFrom = '', loitFrom = null;
      const rcam = () => (cam < 0 ? 0 : cam + 1);

      const find = (src, c) => rules.findIndex((r) => r.camera === c && r.source === src);
      const inForce = (src, c) => {
        let i = find(src, c);
        const own = i >= 0;
        if (i < 0 && c) i = find(src, 0);
        return [i, own];
      };
      const make = (src, c) => {
        const [i, own] = inForce(src, c);
        if (i >= 0 && own) return i;
        rules.push(Object.assign({}, i >= 0 ? rules[i] : fresh(src, c), { camera: c }));
        return rules.length - 1;
      };
      const same = (a, b) => JSON.stringify(Object.assign({}, a, { camera: 0 })) === JSON.stringify(Object.assign({}, b, { camera: 0 }));
      // A camera's own rule that is every camera's again goes: it follows every camera's.
      const fold = (src, c) => {
        const i = find(src, c), a = find(src, 0);
        if (c && i >= 0 && a >= 0 && same(rules[i], rules[a])) rules.splice(i, 1);
      };
      // Can channel k (0-based) have src on this page? '' yes, else why not.
      function avail(src, k) {
        if (rec) {
          const un = (recSt && recSt.unavailable) || {};
          if (src === 'rec_face' && !kinds.includes('face')) return T.m(un.face) || T('No face model on this recorder');
          if (src === 'rec_plate' && !kinds.includes('plate')) return T.m(un.plate) || T('No plate model: see Plate models below');
          if (src === 'rec_loiter' && !kinds.includes('person') && !kinds.includes('vehicle')) return T('No person or vehicle model on this recorder');
          return '';
        }
        if (system || k < 0 || src === 'video_loss') return '';
        if (src === 'plate_read' && analog(k)) return T('An analog input reads no plates');
        if (src === 'plate') return !analog(k) || kinds.includes('plate') ? '' : T('An analog input reads no plates; the recorder\'s plates are off');
        if (analog(k)) return T('An analog input reports its video loss only');
        if (k < ev.length && ev[k] === 'off') return T('Its events are off (Channels, the camera\'s Events from)');
        // what the camera says it reports, where it was asked and said so
        const c = caps[k];
        if (c && c.state === 'known' && CAM_SOURCES.indexOf(src) < CAM_KINDS && (c.said || []).includes(src)) {
          if (!(c.events || []).includes(src)) return T('Not supported by this camera (it says so{0})', c.via ? T(' over {0}', VIA[c.via] || c.via) : '');
          return '';
        }
        const p = (cams[k] || {}).protocol;
        if (src === 'animal' && (p === 'dahua' || p === 'hikvision')) return T('{0} cameras do not report animals', p === 'dahua' ? T('Dahua') : T('Hikvision'));
        return '';
      }
      const chanName = (k) => 'CAM' + (k + 1) + ((cams[k] && cams[k].name) ? ' · ' + cams[k].name : '');
      // What each camera says it reports (GET /alarms/caps), by channel (0-based)
      const caps = {};
      if (mode === 'camera') {
        const r = await VG.api('GET', '/alarms/caps');
        if (r.ok) for (const c of r.data.channels || []) caps[c.channel - 1] = c;
      }

      if (!VG.can('system')) pane.appendChild(h('p.st-warn', T('⚠ Changing what alarms do needs the system permission.')));
      const head = h('div.acts.evtop'), list = h('div.panel.evrows'), editor = h('div'), foot = h('div');
      const notes = h('div.evnotes'), capsLine = h('div.acts.evcaps');
      pane.appendChild(head);
      pane.appendChild(editor);
      pane.appendChild(capsLine);
      pane.appendChild(list);
      pane.appendChild(foot);
      // the engine: its use now (the bar), where the settings put it (the mark)
      let barFill = null, barMark = null, barText = null, nowCell = null, timer = 0;
      // and the analytics' video memory (an NVR's Mode): a segment per part
      const MEM_PARTS = [['detection', '#4caf50'], ['plates', '#ffc107'], ['faces', '#00bcd4'], ['face_search', '#9c27b0']];
      let memBox = null, memSegs = [], memText = null;
      if (rec) {
        barFill = h('div', { style: { height: '100%', width: '0', borderRadius: '4px' } });
        barMark = h('div', { style: { position: 'absolute', top: '0', height: '100%', width: '2px', background: 'var(--vg-color-text)' } });
        barText = h('p');
        memSegs = MEM_PARTS.map(([, c]) => h('div', { style: { height: '100%', width: '0', background: c } }));
        memText = h('p');
        memBox = h('div.mem.hidden', h('div', { style: { display: 'flex', height: '14px', borderRadius: '4px',
          background: 'var(--vg-color-panel2)', overflow: 'hidden' } }, memSegs), memText);
        pane.appendChild(h('div.card', h('div', { style: { position: 'relative', height: '14px', borderRadius: '4px',
          background: 'var(--vg-color-panel2)', overflow: 'hidden' } },
          barFill, barMark), barText, memBox));
      }
      pane.appendChild(notes);
      if (rec) {
        notes.appendChild(h('p.muted', T('The switch turns the recorder\'s own detection of that kind on for this camera: it looks at the camera on its own engine and reports what it finds as the camera\'s events, recorded, searched and shown like the camera\'s own. Off, it does not look for it. Switching a kind on makes the camera looked at (Normal); the last one off stops it. The engine is shared: when the cameras ask for more than it has, each gets its share.')));
        if (kinds.includes('face'))
          notes.appendChild(h('p.muted', T('Face: the top of each person found is looked at again for a face, so a camera with Face on is looked at for people even with Person off (people are then not reported). Each face event keeps the frame and the face\'s crop in the event images (AI). Faces cost engine time only while there are people in view.')));
      } else notes.appendChild(h('p.muted', system
        ? T('The recorder\'s own alarms. The switch arms an alarm\'s actions; off, it is only listed. Video loss is a camera\'s (Camera events): the camera\'s report, or a stream with no picture for 3 s. Disk health warning: SMART\'s early signs of a failing disk (Storage > Disk Maintenance), one alarm per disk. Network storage lost: a share that recordings or pictures go to, not mounted or not answering, one per share.')
        : T('The switch arms the event\'s actions: on, it does what Actions says in its Schedule\'s hours; off, it is only shown on its tile and listed in Live alarms. What the camera itself detects, and where, is set in its camera settings\' Detection (Area); Listed plate is a plate of Actions\' list, read by the camera or the recorder.')));

      // ---- Camera events: what the camera picked says it reports ----
      let capsTimer = 0, closed = false;
      function capsText() {
        capsLine.textContent = '';
        if (mode !== 'camera' || cam < 0 || !ch.has(cam)) return;
        const c = caps[cam] || { state: 'busy' };
        const hm = c.when ? hms(c.when).slice(0, 5) : '';
        let t;
        if (c.state === 'known') {
          t = T('Rows as the camera says over {0} (asked {1}); kinds it did not mention as its protocol can send them.', VIA[c.via] || c.via, hm);
          if (c.outputs >= 0) t += T.n(c.outputs, ' It has {0} alarm output.', ' It has {0} alarm outputs.', c.outputs);
        } else if (c.state === 'error') t = T('The camera could not be asked what it reports ({0}): rows as its protocol can send them.', c.error);
        else if (c.state === 'none') t = T('Rows as the camera\'s events can come.');
        else t = T('Asking the camera what it reports...');
        const again = h('button', { type: 'button', on: { click: async () => {
          await VG.api('POST', '/alarms/caps', { channel: cam + 1 });
          caps[cam] = { state: 'busy' };
          capsText();
          capsPoll();
        } } }, T('Ask again'));
        again.disabled = !['known', 'error'].includes(c.state);
        capsLine.appendChild(h('span.muted', { style: { flex: '1' } }, t));
        capsLine.appendChild(again);
      }
      // the camera picked's answer, asked when not known, followed until it comes
      async function capsPoll() {
        if (mode !== 'camera' || cam < 0 || !ch.has(cam)) { capsText(); return; }
        const k = cam;
        const r = await VG.api('GET', '/alarms/caps?channel=' + (k + 1));
        if (closed || !r.ok || k !== cam) return;      // the page left meanwhile, or another camera picked
        const c = (r.data.channels || [])[0];
        const was = JSON.stringify(caps[k] || null);
        if (c) caps[k] = c;
        capsText();
        if (JSON.stringify(caps[k] || null) !== was && edit < 0) drawList();
        clearTimeout(capsTimer);
        if (c && (c.state === 'busy' || c.state === 'unknown')) capsTimer = setTimeout(capsPoll, 1000);
      }

      // ---- the camera picked, Copy to... ----
      let pick = null;
      if (!system) {
        pick = h('select.evcam');
        const ipK = [], anK = [];
        for (let k = 0; k < ch.n; ++k) (analog(k) ? anK : ipK).push(k);
        const opt = (k) => {
          const o = h('option', { value: String(k), title: ch.has(k) ? '' : T('No camera yet') }, chanName(k));
          if (!ch.has(k)) o.className = 'nocam';
          return o;
        };
        if (ipK.length && anK.length) {
          pick.appendChild(h('optgroup', { label: T('IP cameras') }, ipK.map(opt)));
          pick.appendChild(h('optgroup', { label: T('Analog inputs') }, anK.map(opt)));
        } else for (let k = 0; k < ch.n; ++k) pick.appendChild(opt(k));
        pick.value = String(cam);
        pick.onchange = () => { closeEditor(); cam = Number(pick.value); drawList(); drawFoot(); tick(); capsPoll(); };
        head.appendChild(h('label', T('Camera ')));
        head.appendChild(pick);
        head.appendChild(h('span', { style: { flex: '1' } }));
        head.appendChild(h('button', { type: 'button', on: { click: copyTo } }, T('Copy to...')));
      }
      // The page's events of channel `fromK` to the channels in `to`, or to
      // every camera (`all`): its switch, schedule and actions. Every
      // camera's is every camera's rule; the others' own rules that would
      // be the same as it go. A kind the target cannot have is left as it
      // is there. (The screen's copy_events.)
      function copyEvents(fromK, to, all) {
        for (const src of srcs) {
          if (avail(src, fromK)) continue;
          const [i] = inForce(src, fromK + 1);
          const fr = i >= 0 ? Object.assign({}, rules[i]) : null;
          if (all) {
            // a camera that cannot have the kind keeps its own rule
            rules = rules.filter((r) => r.source !== src || (r.camera > 0 && avail(src, r.camera - 1)));
            if (fr) rules.push(Object.assign(fr, { camera: 0 }));
            continue;
          }
          for (const t of to) {
            if (t === fromK || avail(src, t)) continue;
            const ti = find(src, t + 1);
            if (!fr) { if (ti >= 0) rules.splice(ti, 1); continue; }
            const nr = Object.assign({}, fr, { camera: t + 1 });
            if (ti >= 0) rules[ti] = nr; else rules.push(nr);
            fold(src, t + 1);
          }
        }
      }
      function copyTo() {
        if (!VG.can('system')) { VG.toast(T('Changing what alarms do needs the system permission'), 'bad'); return; }
        const w = win(T('Copy CAM{0}\'s {1} to...', cam + 1, rec ? T('recorder events') : T('events')));
        // All, then a box per channel (the one copied from left out), one without a camera dimmed
        const others = Array.from({ length: ch.n }, (_, k) => k).filter((k) => k !== cam);
        const boxes = {}, every = () => others.length > 0 && others.every((k) => boxes[k].checked);
        const allBox = h('input', { type: 'checkbox' });
        allBox.onchange = () => { for (const k of others) boxes[k].checked = allBox.checked; };
        const grid = h('div.evcopy');
        for (const k of others) {
          boxes[k] = h('input', { type: 'checkbox' });
          boxes[k].onchange = () => { allBox.checked = every(); };
          grid.appendChild(h('label' + (ch.has(k) ? '' : '.muted'), { title: ch.has(k) ? '' : T('No camera yet') }, boxes[k], ' ' + chanName(k)));
        }
        w.body.appendChild(h('label.evall', allBox, T(' All')));
        w.body.appendChild(grid);
        w.body.appendChild(h('p.muted', T('Copies the switches, schedules and actions. A kind the target camera cannot have is left as it is there. With every camera ticked they become every camera\'s.')));
        w.body.appendChild(h('div.acts', h('button', { type: 'button', on: { click: w.close } }, T('Cancel')),
          h('button.primary', { type: 'button', on: { click: () => {
            const on = others.filter((k) => boxes[k].checked), all = every();
            w.close();
            if (!on.length) return;
            copyEvents(cam, on, all);
            drawList();
            drawFoot();
            VG.toast(all ? T('CAM{0}\'s events are every camera\'s now; Save writes them', cam + 1)
              : T.n(on.length, 'CAM{0}\'s events copied to {1} camera; Save writes them', 'CAM{0}\'s events copied to {1} cameras; Save writes them', cam + 1, on.length), 'ok');
          } } }, T('Copy'))));
      }

      // ---- Recorder events: the camera's looking, as the screen's ----
      // What camera k (0-based) is switched on for: the kinds whose rule in
      // force is on, those whose model is not here too, as vigild counts
      // them for the rate it keeps in step (it does not look for those).
      const kindsOf = (k) => REC_SOURCES.filter((src) => { const [i] = inForce(src, k + 1); return i >= 0 && rules[i].enabled; });
      // Looking follows the switches, as vigild keeps it (recdet_sync). A
      // camera whose last kind goes off and on again before Save gets back
      // the rate it had, or the one saved: not Normal over a rate chosen.
      function rateFollow() {
        const was = JSON.parse(rdStored);
        for (const k of camsOn) {
          if (k >= rd.length) continue;
          const on = kindsOf(k).length > 0;
          if (on && rd[k][0] === 'off') {
            rd[k][0] = rateKept[k] || (was[k] && was[k][0] !== 'off' ? was[k][0] : 'normal');
            delete rateKept[k];
          } else if (!on && rd[k][0] !== 'off') {
            rateKept[k] = rd[k][0];
            rd[k][0] = 'off';
          }
        }
      }
      const ignOf = (k) => (rd[k] && rd[k][2] ? rd[k][2].split(',').filter(Boolean) : []);
      // A kind's classes reported, after its name, when some are left out for the camera picked.
      function classesLabel(src, name) {
        const all = classesOf(REC_KINDS[REC_SOURCES.indexOf(src)]);
        if (all.length < 2 || cam < 0 || cam >= rd.length) return name;
        const off = all.filter((x) => ignOf(cam).includes(x));
        return off.length ? name + ': ' + all.filter((x) => !off.includes(x)).join(', ') : name;
      }
      // Under the rows, the camera's own: Camera events, where its events
      // come from; Recorder events, how often it is looked at and how sure.
      function drawFoot() {
        foot.textContent = '';
        nowCell = null;
        if (system) return;
        if (!rec) {
          // where its events come from is the camera's own setting (Channels, its Events from)
          if (cam >= 0 && analog(cam)) foot.appendChild(h('p.muted.card', T('An analog input: vigil reports its video loss. The recorder\'s own detection of it is in Recorder events.')));
          else if (cam < 0 || !ch.has(cam)) foot.appendChild(h('p.muted.card', T('No camera on this channel yet: its rules apply once one is added.')));
          return;
        }
        if (cams[cam] && cams[cam].noread) { foot.appendChild(h('p.muted.card', T('How often the recorder looks at this camera is seen with the cameras permission.'))); return; }
        rateFollow();
        if (cam < 0 || cam >= rd.length) { foot.appendChild(h('p.muted.card', T('No camera on this channel yet: its switches apply once one is added.'))); return; }
        let looks;
        if (rd[cam][0] === 'off') looks = h('span.muted', T('Off: no kind switched on'));
        else {
          looks = h('select', REC_RATES.map(([v, t]) => h('option', { value: v }, t)));
          looks.value = rd[cam][0];
          looks.onchange = () => { rd[cam][0] = looks.value; };
        }
        const sens = h('select', REC_SENS.map(([v, t]) => h('option', { value: v }, t)));
        sens.value = rd[cam][1];
        sens.onchange = () => { rd[cam][1] = sens.value; };
        nowCell = h('span.muted');
        foot.appendChild(h('div.panel',
          F.row(T('Looks'), looks, T('How often the recorder looks at this camera while a kind is on; each look waits for something to move.'), 'cameras.rec_detect'),
          F.row(T('Sensitivity'), sens, T('How sure it must be: Low, fewer false reports; High, finds more.'), 'cameras.rec_sensitivity'),
          F.row(T('Now'), nowCell)));
        tick();
      }
      // the engine's figures, as the screen's (once a second)
      let tickAsked = 0, tickShown = 0;
      async function tick() {
        if (!rec) return;
        // numbered: an older answer (the timer's, overtaken by the camera
        // picker's) does not overwrite a newer one's cells
        const n = ++tickAsked;
        const r = await VG.api('GET', '/ai/recorder');
        if (!r.ok || n < tickShown) return;
        tickShown = n;
        const st = r.data, used = Math.max(0, Math.min(100, st.actual_pct)), plan = Math.min(100, st.planned_pct);
        barFill.style.width = used + '%';
        barFill.style.background = st.planned_pct > 100 ? 'var(--vg-color-bad)' : used >= 80 ? 'var(--vg-color-warn)' : 'var(--vg-color-ok)';
        barMark.style.left = 'calc(' + plan + '% - 1px)';
        barText.textContent = st.planned_pct > 100
          ? T('Engine: {0} % used now. The settings ask for up to {1} %: each camera gets its share, fewer looks than set.', st.actual_pct, st.planned_pct)
          : T.n(st.room_normal, 'Engine: {0} % used now; the settings ask for up to {1} % (less while nothing moves). Room left: {2} more camera at Normal.', 'Engine: {0} % used now; the settings ask for up to {1} % (less while nothing moves). Room left: {2} more cameras at Normal.', st.actual_pct, st.planned_pct, st.room_normal);
        const mm = st.memory;
        memBox.classList.toggle('hidden', !mm);
        if (mm) {
          let sum = 0;
          MEM_PARTS.forEach(([k], i) => { const u = Math.min(mm[k] || 0, Math.max(0, mm.total_mb - sum)); sum += u; memSegs[i].style.width = (100 * u / mm.total_mb) + '%'; });
          memText.textContent = T('Video memory for the analytics: {0} MB of {1} MB held now (detection {2}, plates {3}, faces {4}, face search {5} MB). Operation > Mode trades channels and picture size for more.', sum, mm.total_mb, mm.detection, mm.plates, mm.faces, mm.face_search);
        }
        // what the camera picked gets now, by the settings saved (what runs)
        if (!nowCell) return;
        const was = JSON.parse(rdStored);
        const c = (st.channels || []).find((x) => x.channel === cam + 1);
        if (!was[cam] || was[cam][0] === 'off') nowCell.textContent = T('Not looked at');
        else if (!c || !c.looking) nowCell.textContent = T('Not looking: {0}', (c && c.why) || T('starting'));
        else nowCell.textContent = T('{0} looks a second (at most {1}; none while nothing moves)', c.got_per_s.toFixed(1), c.want_per_s);
      }
      if (rec) {
        let polling = false;
        timer = setInterval(async () => {
          if (polling) return;
          polling = true;
          try { await tick(); } finally { polling = false; }
        }, 1000);
      }
      // Plate models, under the rules as on the screen (models.js)
      const models = rec && VG.models ? VG.models(pane) : null;

      function drawList() {
        list.textContent = '';
        for (const src of srcs) {
          const [i] = inForce(src, rcam()), r = i >= 0 ? rules[i] : null;
          const why = avail(src, cam), on = !!(r && r.enabled);
          const sw = h('input', { type: 'checkbox' });
          sw.checked = on;
          sw.disabled = !!why && !on;           // one that cannot happen here can still be switched off
          sw.onchange = () => {
            if (!VG.can('system')) { VG.toast(T('Changing what alarms do needs the system permission'), 'bad'); drawList(); return; }
            rules[make(src, rcam())].enabled = sw.checked;
            fold(src, rcam());
            drawList();
            if (rec) drawFoot();
          };
          let name = rec ? recLabel(src) : label(src);
          if (rec && REC_SOURCES.indexOf(src) < 3) name = classesLabel(src, name);
          // where the camera looks for it: its Detection page, in its camera form
          // as the screen's: on a row that is available, for a camera with its analytics and settings
          const area = !rec && !system && !why && cam >= 0 && ch.has(cam) && !analog(cam) && ['motion', 'line_crossing', 'intrusion'].includes(src) &&
            !VG.lacks(cam + 1, 'analytics') && !VG.lacks(cam + 1, 'camset')
            ? h('a.ev-area', { href: '#/camset/' + (cam + 1) + '/detection', title: T('Where CAM{0} looks for it (its Detection)', cam + 1) }, T('Area ›')) : null;
          const row = h('div.evrow' + (why ? '.na' : ''), { dataset: { src } }, sw, h('span.evname', name, area));
          if (why) row.appendChild(h('span.muted', why));
          else if (!on) row.appendChild(h('span.muted', rec ? T('Off: not looked for') : T('Off: shown and listed only')));
          else {
            const field = (k, v, fn) => h('button.evfield', { type: 'button', on: { click: fn } }, h('span.k', k), h('span.v', v), h('span.go', '›'));
            if (src === 'rec_loiter' && cam >= 0 && cam < rd.length) row.appendChild(field(T('Stay'), loitText(cam), () => openEditor(src, 'loiter')));
            row.appendChild(field(T('Schedule'), schedText(r), () => openEditor(src, 'sched')));
            row.appendChild(field(T('Actions'), actionsText(r, !system), () => openEditor(src, 'acts')));
          }
          list.appendChild(row);
        }
      }

      // Loitering's for camera k: "30 s, people, an area"
      function loitText(k) {
        const s = Number(rd[k][3]) || 30;
        return (s % 60 ? T('{0} s', s) : T('{0} min', s / 60)) + ', ' + (rd[k][4] === 'people' ? T('people') : rd[k][4] === 'vehicles' ? T('vehicles') : T('anyone')) +
          (rd[k][5] ? T(', an area') : '');
      }
      let grid = null;
      const shown = (v) => { for (const e of [list, head, foot, capsLine]) e.style.display = v ? '' : 'none'; };
      function shut() {
        if (grid) grid.done();
        grid = null;
        edit = -1;
        made = false;
        editor.textContent = '';
        shown(true);
        drawList();
        drawFoot();
      }
      // OK: kept on the page (a camera's rule made on opening and left as it was goes again); Save writes it.
      function closeEditor() {
        if (edit < 0) return;
        if (!rules[edit]) { shut(); return; }   // the rules read again by a Save meanwhile
        const src = rules[edit].source;
        if (made && same(rules[edit], from)) rules.splice(edit, 1);
        else fold(src, rcam());
        shut();
      }
      function cancelEditor() {
        if (edit < 0) return;
        if (!rules[edit]) { shut(); return; }
        if (made) rules.splice(edit, 1);
        else rules[edit] = from;
        if (cam >= 0 && cam < rd.length) {
          rd[cam][2] = ignFrom;
          if (editKind === 'loiter' && loitFrom) [rd[cam][3], rd[cam][4], rd[cam][5]] = loitFrom;
        }
        shut();
      }
      function openEditor(src, kind) {
        closeEditor();
        const [i, own] = inForce(src, rcam());
        from = Object.assign({}, i >= 0 ? rules[i] : fresh(src, rcam()), { camera: rcam() });
        made = !own;
        edit = made ? make(src, rcam()) : i;
        editKind = kind;
        ignFrom = cam >= 0 && cam < rd.length ? rd[cam][2] : '';
        loitFrom = cam >= 0 && cam < rd.length ? [rd[cam][3], rd[cam][4], rd[cam][5]] : null;
        const r = rules[edit];
        for (const d of DAYS) if (!r[d] || r[d].length !== SLOTS) r[d] = (r[d] || '').padEnd(SLOTS, '-').slice(0, SLOTS);
        shown(false);
        // without the permission to change it, it is shown, not edited (as the screen's)
        const ro = !VG.can('system');
        editor.appendChild(h('h4', (rec ? recLabel(src) : label(src)) + ' · ' +
          (cam >= 0 ? 'CAM' + (cam + 1) : T('the recorder')) + ' — ' + (kind === 'sched' ? T('schedule') : kind === 'loiter' ? T('how long, who, where') : T('actions'))));
        if (ro) editor.appendChild(h('p.st-warn', T('⚠ Read only: changing what events do needs the system permission.')));
        if (kind === 'sched') schedEditor(r, ro); else if (kind === 'loiter') loitEditor(); else actsEditor(r, src);
        if (ro) for (const e of editor.querySelectorAll('input, select, button, textarea')) e.disabled = true;
        if (ro) editor.appendChild(h('div.acts', h('button', { type: 'button', on: { click: cancelEditor } }, T('Close'))));
        else {
          editor.appendChild(h('div.acts', h('button', { type: 'button', on: { click: cancelEditor } }, T('Cancel')),
            h('button.primary', { type: 'button', on: { click: closeEditor } }, 'OK')));
          editor.appendChild(h('p.muted', T('OK keeps the changes on this page; Save writes them.')));
        }
      }
      function schedEditor(r, ro) {
        const state = { brush: 'A', day: 0 };
        const pb = PRESETS.map(([t], k) => h('button', { type: 'button', on: { click: () => {
          for (const d of DAYS) r[d] = presetWeek(k);
          grid.draw();
          lit(false);
        } } }, t));
        const custom = h('button', { type: 'button', on: { click: () => lit(true) } }, T('Custom'));
        const bA = h('button.on', { type: 'button' }, T('Armed')), bO = h('button', { type: 'button' }, T('Off'));
        const brush = (b) => { state.brush = b; bA.classList.toggle('on', b === 'A'); bO.classList.toggle('on', b === '-'); };
        bA.onclick = () => brush('A');
        bO.onclick = () => brush('-');
        const brushes = h('div.acts', bA, bO, h('button', { type: 'button', on: { click: () => {
          for (const d of DAYS) r[d] = r[DAYS[state.day]];
          grid.draw();
          VG.toast(T('{0} copied to every day', DAY_NAMES[state.day]), 'ok');
        } } }, T('Copy the day to all days')));
        // the preset lit: the one the week is, else Custom (with its brushes)
        function lit(cust) {
          const k = cust ? PRESETS.length : presetOf(r);
          pb.forEach((b, j) => b.classList.toggle('on', j === k));
          custom.classList.toggle('on', k === PRESETS.length);
          brushes.style.display = k === PRESETS.length ? '' : 'none';
        }
        grid = weekGrid(r, state, () => lit(true), ro);
        editor.appendChild(h('div.acts', pb, custom));
        editor.appendChild(brushes);
        editor.appendChild(grid.el);
        editor.appendChild(h('p.muted', rec
          ? T('Blue half hours are armed: the actions run. Outside them it is still looked for, recorded by the Record schedule and listed; the actions stay quiet.')
          : T('Blue half hours are armed: the actions run. Outside them it is still shown, recorded by the Record schedule and listed; the actions stay quiet.')));
        lit(false);
      }
      // Loitering: how long, who, where (the screen's loit_editor)
      function loitEditor() {
        if (cam < 0 || cam >= rd.length) return;
        const x = rd[cam];
        const secs = h('input', { type: 'number', min: 5, max: 3600, value: x[3] });
        secs.oninput = () => { x[3] = Math.max(5, Math.min(3600, Number(secs.value) || 30)); };
        const who = h('select', LOIT_WHO.map(([v, t]) => h('option', { value: v }, t)));
        who.value = x[4];
        who.onchange = () => { x[4] = who.value; };
        const what = h('span');
        const show = () => {
          if (!x[5]) { what.textContent = T('The whole picture'); return; }
          const b = x[5].split(',').map(Number);
          what.textContent = T('A box: {0} % across from {1} %, {2} % down from {3} %', Math.round(b[2] * 100), Math.round(b[0] * 100), Math.round(b[3] * 100), Math.round(b[1] * 100));
        };
        const q3 = (v) => Math.round(v * 1000) / 1000;
        const drawB = h('button', { type: 'button', on: { click: async () => {
          if (!VG.aiDrawArea) return;
          const cur = x[5] ? x[5].split(',').map(Number) : null;
          const v = await VG.aiDrawArea(cam + 1, cur, T('Where loitering counts on CAM{0}', cam + 1),
            T('Drag across the picture: a person counts by where their feet are, a vehicle by its middle.'));
          if (v !== undefined) { x[5] = v.map(q3).join(','); show(); }
        } } }, icon('adjust'), T(' Draw on the picture'));
        const whole = h('button', { type: 'button', on: { click: () => { x[5] = ''; show(); } } }, T('Whole picture'));
        show();
        editor.appendChild(h('div.panel',
          F.row(T('Staying at least (s)'), secs, T('How long a person or vehicle stays in the area before it is loitering: 5 s to an hour.'), 'cameras.loiter_s'),
          F.row(T('Who'), who, T('What is watched: people, vehicles, or both.'), 'cameras.loiter_kinds'),
          F.row(T('Area'), h('div.acts', what, drawB, whole), T('Where in the picture it counts.'), 'cameras.loiter_area')));
        editor.appendChild(h('p.muted', T('The recorder follows each person and vehicle it finds from one look to the next; one that stays in the area this long is loitering: the camera\'s Loitering event, for as long as it stays, with this row\'s actions in its schedule. It is recorded, found in Event search and counted in Activity.')));
      }
      function actsEditor(r, src) {
        const sw = (key, lab, help) => {
          const c = h('input', { type: 'checkbox' });
          c.checked = !!r[key];
          c.onchange = () => { r[key] = c.checked; };
          return F.row(lab, c, help, 'alarm_rules.' + key);
        };
        const text = (key, lab, help, max) => {
          const t = h('input', { value: r[key] || '', maxlength: max || 127, spellcheck: 'false' });
          t.oninput = () => { r[key] = t.value; };
          return F.row(lab, t, help, 'alarm_rules.' + key);
        };
        const cool = h('input', { type: 'number', min: 0, max: 86400, value: r.cooldown || 0 });
        cool.oninput = () => { r.cooldown = Math.max(0, Math.min(86400, Number(cool.value) || 0)); };
        editor.appendChild(h('div.panel', sw('latch', T('Until acknowledged'), T('Listed (and the buzzer on) after it ends, until somebody acknowledges it.')),
          F.row(T('Cooldown (s)'), cool, T('A new start this soon after the actions ran runs none.'), 'alarm_rules.cooldown')));
        // Recorder events: the classes a kind is made of, each ticked when reported (the camera picked)
        const kind = rec ? REC_KINDS[REC_SOURCES.indexOf(src)] : null, cls = kind ? classesOf(kind) : [];
        if (cls.length > 1 && cam >= 0 && cam < rd.length) {
          const box = h('div.acts');
          for (const name of cls) {
            const cb = h('input', { type: 'checkbox' });
            cb.checked = !ignOf(cam).includes(name);
            cb.onchange = () => {
              if (!cb.checked && cls.every((x) => x === name || ignOf(cam).includes(x))) {
                VG.toast(T('One class at least: to report none, switch the kind off'), 'bad');
                cb.checked = true;
                return;
              }
              const l = ignOf(cam).filter((x) => x !== name);
              if (!cb.checked) l.push(name);
              // in the network's order, as vigild writes them
              rd[cam][2] = ((recSt && recSt.classes) || []).map((x) => x.name).filter((x) => l.includes(x)).join(',');
            };
            box.appendChild(h('label', cb, ' ' + name));
          }
          editor.appendChild(h('h4', T('Classes')));
          editor.appendChild(h('div.panel', F.row(T('Reported'), box, T('What this camera reports; a class not ticked it leaves out (its finds are no event).'), 'cameras.rec_ignore')));
        }
        editor.appendChild(h('h4', T('What it does')));
        const p2 = h('div.panel');
        if (!system) p2.appendChild(sw('popup', T('Show full screen'), T('The camera full screen for a while (Actions), then the view before; not while a menu is open.')));
        p2.appendChild(sw('toast', T('Message on screen')));
        p2.appendChild(sw('buzzer', T('Buzzer'), T('While the alarm lasts, at most the time set in Actions.')));
        if (!system || src === 'camera_offline') p2.appendChild(sw('record', T('Record'), T('The camera records while the alarm lasts and a while after (Actions), whatever its Record schedule says; not when its Record Mode is Stop.')));
        p2.appendChild(text('record_cameras', T('Also record cameras'), T('Channels, separated by commas: 1,3.')));
        if (!system) p2.appendChild(sw('snapshot', T('Snapshot'), secs.snapshot ? undefined : T('Kept for when this vigild has snapshots: none are taken now.')));
        p2.appendChild(sw('mail', T('Mail'), T('Through Network > SMTP, to the addresses in Actions; alarms together go in one mail.')));
        p2.appendChild(sw('telegram', T('Telegram'), T('Through Network > Telegram\'s bot: the alarm, a picture of the camera and a clip, as set there.')));
        p2.appendChild(sw('center', T('Alarm center'), T('Its start and stop, to Network > Alarm center.')));
        p2.appendChild(text('alarm_out', T('Alarm output'), outputs
          ? T('The recorder\'s alarm outputs (relays) switched on, separated by commas: 1,2 (this one has {0}). For the time set in Actions; acknowledging switches them off.', outputs)
          : T('The recorder\'s alarm outputs, separated by commas: 1,2. This one has none vigil knows: set their GPIOs in Actions.'), 15));
        if (!system) {
          const c = caps[cam];
          p2.appendChild(text('camera_out', T('Camera\'s alarm output'), T('The camera\'s own alarm outputs (relays), switched over its protocol the same way: 1.{0}', c && c.state === 'known' && c.outputs >= 0 ? T(' This camera says it has {0}.', c.outputs) : ''), 15));
          p2.appendChild(sw('ftp', T('FTP upload'), ftpShare
            ? T('The alarm\'s snapshot and clip to the FTP share {0} (Actions); the clip of what the camera recorded.', ftpShare)
            : T('No FTP share is chosen in Actions: nothing is sent until one is.')));
        }
        p2.appendChild(text('tour', T('Tour cameras'), T('Shown full screen in turn on the recorder\'s screen, each for the time set in Actions, then the view before: 1,2,5. One camera: that one.')));
        // None, All, then each webhook; a name no hook has any more is kept, listed last.
        const names = hooks.slice();
        if (r.hook && r.hook !== 'all' && !names.includes(r.hook)) names.push(r.hook);
        const hk = h('select', h('option', { value: '' }, T('None')), h('option', { value: 'all' }, T('All')), names.map((n) => h('option', { value: n }, n)));
        hk.value = r.hook || '';
        hk.onchange = () => { r.hook = hk.value; };
        p2.appendChild(F.row(T('Webhook'), hk, T('Its start, and its end where the hook says so, to a webhook of Network > Webhooks, or to all.'), 'alarm_rules.hook'));
        const ptz = h('select', h('option', { value: '0' }, T('None')), VG.chanOptions(ch.n, 'ptz', r.ptz_camera).filter((o) => ch.has(Number(o.value) - 1)));
        ptz.value = String(r.ptz_camera || 0);
        const preset = h('input', { value: r.ptz_preset || '', maxlength: 31, spellcheck: 'false', style: { width: '8em' } });
        const hint = h('div.help');
        const presets = async () => {
          hint.textContent = '';
          if (!r.ptz_camera) return;
          const pr = await VG.api('GET', '/channels/' + r.ptz_camera + '/ptz');
          const l = pr.ok ? (pr.data.presets || []).slice(0, 8) : [];
          if (l.length) hint.textContent = T('Its presets: {0}', l.map((x) => x.id + (x.name ? ' (' + x.name + ')' : '')).join(' '));
        };
        ptz.onchange = () => { r.ptz_camera = Number(ptz.value); presets(); };
        preset.oninput = () => { r.ptz_preset = preset.value; };
        p2.appendChild(F.row(T('PTZ camera'), h('div', h('div.acts', ptz, h('span.muted', T('preset')), preset), hint), T('Goes to the preset when the alarm starts.'), 'alarm_rules.ptz_camera'));
        presets();
        editor.appendChild(p2);
      }

      // A rule as sent: only what is not its default (vigild fills those
      // in), so that a table of many rows stays a small request.
      const sparse = (r) => {
        const o = { source: r.source };
        for (const k in r) if (k !== 'source' && JSON.stringify(r[k]) !== JSON.stringify(def[k])) o[k] = r[k];
        return o;
      };
      pane.appendChild(F.saveBar(async () => {
        closeEditor();
        // what this Save sends: the page may be changed further while it is on its way
        const sent = JSON.stringify(rules), rdSent = JSON.parse(JSON.stringify(rd));
        const rulesChanged = sent !== stored;
        // a rate that only followed the switches is vigild's to set with the rules (recdet_sync)
        const rdWas0 = JSON.parse(rdStored);
        const rdChanged = rec && rd.some((x, k) => {
          const w = rdWas0[k] || ['off', 'normal', '', 30, 'both', ''], on = kindsOf(k).length > 0;
          const follow = (w[0] === 'off' && x[0] === 'normal' && on) || (x[0] === 'off' && !on);
          return x[1] !== w[1] || x[2] !== w[2] || x[3] !== w[3] || x[4] !== w[4] || x[5] !== w[5] || (x[0] !== w[0] && !follow);
        });
        if (rulesChanged && !VG.can('system')) { VG.toast(T('Changing what alarms do needs the system permission'), 'bad'); return; }
        if (rdChanged && !VG.can('cameras')) { VG.toast(T('Changing how the recorder looks at a camera needs the cameras permission'), 'bad'); return; }
        if (rulesChanged) {
          const r = await VG.api('PUT', '/config/alarm_rules', rules.map(sparse));
          if (!r.ok) { F.showErrors(pane, r); VG.toast(T('Not saved: {0}', VG.why(r)), 'bad'); return; }
        }
        if (rdChanged) {
          // cameras[] again with the recorder's looking at each: every
          // other field as read (passwords come back *** and are kept).
          const now = await VG.get('/config/cameras');
          // only the cameras changed here: another's edit since the page opened stays
          const rdWas = JSON.parse(rdStored);
          now.forEach((c, k) => {
            if (k < rdSent.length && JSON.stringify(rdSent[k]) !== JSON.stringify(rdWas[k])) {
              const x = rdSent[k];
              c.rec_detect = x[0]; c.rec_sensitivity = x[1]; c.rec_ignore = x[2];
              c.loiter_s = Number(x[3]); c.loiter_kinds = x[4]; c.loiter_area = x[5];
            }
          });
          const r = await VG.api('PUT', '/config/cameras', now);
          if (!r.ok) { VG.toast(T('Not saved: {0}', VG.why(r)), 'bad'); return; }
        }
        VG.toast(T('Saved'), 'ok');
        const gotRules = await VG.get('/config/alarm_rules'), gotCams = await VG.get('/config/cameras');
        // Changed since it was sent, or an editor open on it: the page's
        // stays, for the next Save to compare with what is stored now.
        // (Read again over it, a change made while a slow Save ran was
        // lost, and the next Save said Saved with nothing to send.)
        stored = JSON.stringify(gotRules);
        if (edit < 0 && JSON.stringify(rules) === sent) rules = gotRules;
        cams = gotCams;
        ev = cams.map((c) => c.events || 'auto');
        const gotRd = recOf(cams);
        rdStored = JSON.stringify(gotRd);
        rd = gotRd.map((g, k) => {
          if (k < rd.length && JSON.stringify(rd[k]) !== JSON.stringify(rdSent[k])) return rd[k];
          delete rateKept[k];
          return k < rd.length ? Object.assign(rd[k], g) : g;     // in place: an open editor holds it
        });
        if (edit < 0) { drawList(); drawFoot(); }
      }, () => VG.route()));
      drawList();
      drawFoot();
      capsPoll();
      return () => { closed = true; if (grid) grid.done(); if (timer) clearInterval(timer); clearTimeout(capsTimer); if (models) models(); };
    };
  }

  // ---- Actions --------------------------------------------------------------------------------
  async function actionsPage(pane) {
    const secs = await F.sections();
    if (!secs.alarm_actions) { pane.appendChild(h('p.muted', T('This vigild has no alarm rules.'))); return; }
    const state = h('span.muted');
    pane.appendChild(h('div.acts', h('button', { type: 'button', on: { click: async () => {
      if (dirty()) { VG.toast(T('Save the settings first: the test uses the saved ones'), 'bad'); return; }
      state.textContent = T(' Sounding for a second');
      state.className = 'st-ok';
      const r = await VG.api('POST', '/alarms/buzzer_test');
      // as the screen's: the line stays the second it sounds
      if (r.ok) { setTimeout(() => { state.textContent = ''; state.className = 'muted'; }, 1000); return; }
      state.textContent = ' ' + (r.status === 409 && /GPIO|buzzer/.test(VG.whyEn(r)) ? T('No buzzer: set the GPIO it is on') : VG.why(r));
      state.className = 'st-warn';
    } } }, icon('volume'), T(' Test the buzzer')), state));
    let adoc = await VG.get('/config/alarm_actions');
    const af = F.objForm(secs.alarm_actions, adoc);
    pane.appendChild(af.el);
    let sdoc = null, sf = null;
    if (secs.snapshot) {
      sdoc = await VG.get('/config/snapshot');
      pane.appendChild(h('h4', T('Snapshots')));
      sf = F.objForm(secs.snapshot, sdoc);
      pane.appendChild(sf.el);
    } else pane.appendChild(h('p.muted', T('Snapshots on an alarm come with vigild\'s snapshots; this one has none.')));
    pane.appendChild(h('p.muted', T('Mails go through Network > SMTP and posts to Network > Alarm center; each rule says whether it sends them.')));
    // the shares FTP upload can name, as the screen's note
    let ftps = [];
    try { ftps = ((await VG.get('/config/nas')) || []).filter((x) => x.type === 'ftp').map((x) => x.name); } catch (e) { /* not this user's to read */ }
    pane.appendChild(h('p.muted', ftps.length ? T('FTP upload to: one of the FTP shares of Storage > Network shares: {0}.', ftps.join(', '))
      : T('FTP upload to: no FTP share in Storage > Network shares yet.')));
    const same = (a, b) => JSON.stringify(a) === JSON.stringify(b);
    function dirty() { return !same(af.collect(), adoc) || (sf && !same(sf.collect(), sdoc)); }
    pane.appendChild(F.saveBar(async () => {
      if (!VG.can('system')) { VG.toast(T('Changing what alarms do needs the system permission'), 'bad'); return; }
      if (!same(af.collect(), adoc)) {
        const r = await VG.api('PUT', '/config/alarm_actions', af.collect());
        if (!r.ok) { F.showErrors(pane, r); return; }
        adoc = Object.assign(adoc, r.data);
      }
      if (sf && !same(sf.collect(), sdoc)) {
        if (!VG.can('storage')) { VG.toast(T('Changing the snapshots needs the storage permission'), 'bad'); return; }
        const r = await VG.api('PUT', '/config/snapshot', sf.collect());
        if (!r.ok) { F.showErrors(pane, r); return; }
        sdoc = Object.assign(sdoc, r.data);
      }
      af.clear();
      if (sf) sf.clear();
      VG.toast(T('Saved'), 'ok');
    }, () => VG.route()));
  }

  // Live alarms and the rules' pages are whoever watches (live), as the
  // screen shows them: the rules are read with live and written with system
  // (the API's alarm_rules), their editors read only without it; Actions
  // (alarm_actions: its addresses, its plates) is read and written with
  // system, so only a user with it is shown that page.
  const P = (id, t, perm, render, order, ic) => VG.subpage({ group: 'alarm', id, title: t, perm, render, order, icon: ic });
  P('live', T('Live alarms'), 'live', livePage, 10, 'alarm');
  P('camera', T('Camera events'), 'live', rulesPage('camera'), 20, 'cctv');
  P('recorder', T('Recorder events'), 'live', rulesPage('recorder'), 25, 'cctv');
  P('system', T('System alarms'), 'live', rulesPage('system'), 30, 'server');
  P('actions', T('Actions'), 'system', actionsPage, 40, 'bellbolt');
}());
