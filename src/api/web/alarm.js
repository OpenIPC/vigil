// SPDX-License-Identifier: GPL-3.0-or-later
// alarm.js: Alarm (docs/web.md "Settings"), the screen's Alarm screen
// (ui_alarm.c) page for page:
//
//   Live alarms     what is going off now (Acknowledge one or all: the
//                   buzzer stops) and the latest of the history
//   Camera events   per camera or for every camera: where its events come
//                   from (cameras[].events) and, per event type, whether it
//                   is armed and what it does (alarm_rules)
//   Recorder events on a board with a neural-network engine, the recorder
//                   looking at the cameras itself: the engine's load, the
//                   person, vehicle, animal events it reports, the same way
//                   (a kind's classes in its editor: cameras[].rec_ignore),
//                   and per camera which it looks for (the rules' switches,
//                   which turn its looking on and off), how often and how
//                   sure it must be (cameras[].rec_detect, rec_sensitivity)
//   System alarms   the recorder's own, the same way
//   Actions         alarm_actions and the snapshots' settings, the buzzer's
//                   test
//
// A rule's editor opens in place of the list; Done keeps its changes on
// the page, Save writes alarm_rules (and cameras, for an event source).
// Seeing the pages needs live; saving the rules system, a source cameras.
'use strict';
(function () {
  const { h, icon } = VG;
  const F = VG.set;
  const SLOTS = 48;
  const CAM_SOURCES = ['motion', 'human', 'face', 'vehicle', 'line_crossing', 'intrusion', 'video_loss', 'tamper', 'alarm_input', 'other', 'animal'];
  // The storage's alarms together (the disks', RAID's, the shares'), then the rest.
  const SYS_SOURCES = ['camera_offline', 'disk_full', 'disk_error', 'disk_warning', 'no_disk', 'raid_degraded', 'nas_lost',
    'rec_failed', 'net_down', 'ip_conflict', 'login_lockout'];
  // What the recorder finds itself (plates only where the engine reads them).
  // what the recorder finds itself (faces and plates only where the board has them), as the screen's k_rec_sources
  const REC_SOURCES = ['rec_human', 'rec_vehicle', 'rec_animal', 'rec_face', 'rec_plate'];
  const REC_KINDS = ['person', 'vehicle', 'animal'];      // REC_SOURCES' first three: made of the network's classes
  const REC_RATES = [['low', 'Low (1/s)'], ['normal', 'Normal (4/s)'], ['high', 'High (8/s)'], ['motion', 'With motion']];
  const REC_SENS = [['low', 'Low'], ['normal', 'Normal'], ['high', 'High']];
  const EV_MODES = [['auto', 'Auto'], ['netip', 'NETIP'], ['onvif', 'ONVIF'], ['off', 'Off'], ['majestic', 'majestic']];
  const ACT_NAMES = { popup: 'full screen', toast: 'message', buzzer: 'buzzer', record: 'record', snapshot: 'snapshot', mail: 'mail',
    center: 'alarm center', ptz: 'PTZ', telegram: 'Telegram', hook: 'webhook' };
  const DAYS = ['mon', 'tue', 'wed', 'thu', 'fri', 'sat', 'sun'];
  const DAY_NAMES = ['Monday', 'Tuesday', 'Wednesday', 'Thursday', 'Friday', 'Saturday', 'Sunday'];

  const hms = (t) => new Date(t * 1000).toLocaleTimeString([], { hour12: false });
  const who = (cam) => (cam > 0 ? 'CAM' + cam : 'Recorder');
  let labels = {};
  const label = (key) => labels[key] || key;
  async function loadLabels() {
    const r = await VG.api('GET', '/alarms?recent=0');
    if (r.ok) for (const s of r.data.sources || []) labels[s.key] = s.label;
    return r;
  }

  // ---- Live alarms ----------------------------------------------------------------------
  function stateOf(a) {
    if (!a.armed) return [a.active ? 'on, not armed' : 'over', ''];
    if (a.active) return [a.acknowledged ? 'on, acknowledged' : a.cooldown ? 'on (cooldown)' : 'on', a.acknowledged ? 'warn' : 'bad'];
    return ['over, waiting', 'warn'];
  }
  const acts = (l) => (l && l.length ? l.map((x) => ACT_NAMES[x] || x).join(', ') : '-');

  async function livePage(pane) {
    const top = h('div.acts'), sum = h('span'), now = h('div'), recent = h('div');
    const ackAll = h('button.primary', { type: 'button' }, icon('alarm'), ' Acknowledge all');
    top.appendChild(ackAll);
    top.appendChild(sum);
    pane.appendChild(top);
    pane.appendChild(h('h4', 'Now'));
    pane.appendChild(now);
    pane.appendChild(h('h4', 'Recent'));
    pane.appendChild(recent);
    pane.appendChild(h('p.muted', 'Acknowledging stops the buzzer and clears alarms that are over. What each alarm does is set on the next pages.'));
    const ack = async (id) => {
      const r = await VG.api('POST', '/alarms/ack', id ? { id } : {});
      if (!r.ok) VG.toast(VG.why(r), 'bad');
      else if (!id) VG.toast(r.data.acknowledged ? r.data.acknowledged + ' alarm' + (r.data.acknowledged === 1 ? '' : 's') + ' acknowledged' : 'Nothing to acknowledge', 'ok');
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
      sum.textContent = d.active.length ? ' ' + d.active.length + ' listed, ' + unacked + ' to acknowledge' + (d.buzzer ? '; the buzzer sounds' : '') : ' No alarm now.';
      sum.className = unacked ? 'st-bad' : 'muted';
      now.textContent = '';
      if (!d.active.length) now.appendChild(h('p.muted', 'Nothing is going off.'));
      else now.appendChild(h('div.scroll', h('table.t', h('thead', h('tr', ['Since', 'Camera', 'Alarm', 'State', 'Done', ''].map((x) => h('th', x)))),
        h('tbody', d.active.slice().reverse().map((a) => {
          const [st, lv] = stateOf(a);
          return h('tr', h('td', hms(a.start)), h('td', who(a.camera)), h('td', a.label + (a.detail ? ': ' + a.detail : '')),
            h('td' + (lv ? '.st-' + lv : '.muted'), st), h('td.muted', acts(a.actions)),
            h('td', a.acknowledged ? null : h('button', { type: 'button', on: { click: () => ack(a.id) } }, 'OK')));
        })))));
      recent.textContent = '';
      if (!d.recent.length) recent.appendChild(h('p.muted', 'No alarm since vigild started.'));
      else recent.appendChild(h('div.scroll', h('table.t', h('thead', h('tr', ['Time', 'Camera', 'Alarm', ''].map((x) => h('th', x)))),
        h('tbody', d.recent.map((x) => {
          const what = x.state === 'ack' ? 'acknowledged' + (x.by ? ' by ' + x.by : '') : x.state === 'stop' ? 'ended'
            : !x.armed ? 'began, not armed' : x.cooldown ? 'began (cooldown)' : 'began: ' + acts(x.actions);
          return h('tr', h('td.muted', hms(x.time)), h('td', who(x.camera)), h('td', x.label),
            h('td' + (x.state === 'start' && x.armed ? '.st-warn' : '.muted'), what));
        })))));
    }
    await draw();
    const t = setInterval(draw, 1000);
    return () => clearInterval(t);
  }

  // ---- the rules' pages -------------------------------------------------------------------
  const allOf = (r, c) => DAYS.every((d) => (r[d] || '') === c.repeat(SLOTS));

  function actionsText(r, withPopup) {
    const o = [];
    if (r.popup && withPopup) o.push('Full screen');
    if (r.toast) o.push('Message');
    if (r.buzzer) o.push('Buzzer');
    if (r.record || r.record_cameras) o.push('Record' + (r.record_cameras ? ' (+' + r.record_cameras + ')' : ''));
    if (r.snapshot) o.push('Snapshot');
    if (r.mail) o.push('Mail');
    if (r.telegram) o.push('Telegram');
    if (r.hook) o.push('Webhook ' + (r.hook === 'all' ? '(all)' : r.hook));
    if (r.center) o.push('Alarm center');
    if (r.ptz_camera > 0 && r.ptz_preset) o.push('PTZ CAM' + r.ptz_camera + ' → ' + r.ptz_preset);
    return o.length ? o.join(', ') : 'listed only';
  }

  // The armed week: a row a day, 48 half hours, red armed; drawn with the
  // brush (Armed or Off) by a click or a drag. A day's name picks the day
  // Copy the day to all days copies.
  function weekGrid(rule, state) {
    const tb = h('tbody');
    const paint = (d, s) => {
      const v = rule[DAYS[d]].split('');
      v[s] = state.brush;
      rule[DAYS[d]] = v.join('');
    };
    let down = false;
    const draw = () => {
      tb.textContent = '';
      DAYS.forEach((day, d) => {
        const tr = h('tr', h('th' + (d === state.day ? '.on' : ''), { on: { click: () => { state.day = d; draw(); } }, title: 'Copy picks this day' }, DAY_NAMES[d].slice(0, 3)));
        for (let s = 0; s < SLOTS; ++s) {
          const td = h('td' + (rule[day][s] === 'A' ? '.arm' : ''), { title: DAY_NAMES[d] + ' ' + String(Math.floor(s / 2)).padStart(2, '0') + ':' + (s % 2 ? '30' : '00') });
          td.onmousedown = (e) => { e.preventDefault(); down = true; paint(d, s); td.className = state.brush === 'A' ? 'arm' : ''; };
          td.onmouseenter = () => { if (down) { paint(d, s); td.className = state.brush === 'A' ? 'arm' : ''; } };
          tr.appendChild(td);
        }
        tb.appendChild(tr);
      });
    };
    const up = () => { down = false; };
    document.addEventListener('mouseup', up);
    draw();
    const hours = h('tr', h('th'), Array.from({ length: 24 }, (_, i) => h('td.hr', { colSpan: 2 }, i % 3 ? '' : String(i))));
    const el = h('div.scroll', h('table.wk', h('thead', hours), tb));
    return { el, draw, done: () => document.removeEventListener('mouseup', up) };
  }

  // mode: 'camera' (Camera events), 'system' (System alarms), 'recorder' (Recorder events)
  function rulesPage(mode) {
    const system = mode === 'system', rec = mode === 'recorder';
    return async function (pane) {
      const secs = await F.sections();
      const sec = secs.alarm_rules;
      if (!sec) { pane.appendChild(h('p.muted', 'This vigild has no alarm rules.')); return; }
      let recSt = null;
      if (rec) {
        const r = await VG.api('GET', '/ai/recorder');
        if (r.status === 403) { pane.appendChild(h('p.st-warn', '⚠ Seeing the recorder\'s detection needs the live permission.')); return; }
        recSt = r.ok ? r.data : null;
        if (!recSt || !(recSt.kinds || []).length) {
          pane.appendChild(h('p.muted', 'This recorder has no neural-network engine (or no detection model): it cannot look at the ' +
            'cameras itself. What the cameras detect on their own is in Camera events.'));
          return;
        }
      }
      await loadLabels();
      const ch = await F.channelList();
      let rules = await VG.get('/config/alarm_rules'), stored = JSON.stringify(rules);
      let cams = ch.cams, evStored = JSON.stringify(cams.map((c) => c.events || 'auto'));
      let ev = cams.map((c) => c.events || 'auto');
      const recOf = (cs) => cs.map((c) => [c.rec_detect || 'off', c.rec_sensitivity || 'normal', c.rec_ignore || '']);
      // the network's classes by kind (GET /ai/recorder): a kind with several has classes to tick
      const classesOf = (kind) => ((recSt && recSt.classes) || []).filter((x) => x.kind === kind).map((x) => x.name);
      let rd = recOf(cams), rdStored = JSON.stringify(rd);
      let rateKept = {};        // a camera's rate while its last kind is off, not saved yet
      let hooks = [];
      try { hooks = (await VG.get('/config/hooks')).map((x) => x.name).filter(Boolean); } catch (e) { /* not this user's */ }
      const def = {};
      for (const f of sec.fields) def[f.key] = f.default;
      const fresh = (src, camera) => Object.assign({}, def, { source: src, camera });
      const srcs = system ? SYS_SOURCES
        : rec ? REC_SOURCES.filter((x) => (x !== 'rec_plate' || (recSt.kinds || []).includes('plate')) &&
          (x !== 'rec_face' || (recSt.kinds || []).includes('face'))) : CAM_SOURCES;
      // a camera's switches in the Cameras table: person, vehicle, animal, and face where the board looks for faces
      // a camera's switches: person, vehicle, animal, and face and plates where the engine looks for them
      const recKinds = rec ? (recSt.kinds || []) : [];
      const recSwitches = rec ? REC_SOURCES.filter((x) => (x !== 'rec_face' || recKinds.includes('face')) &&
        (x !== 'rec_plate' || recKinds.includes('plate'))) : [];
      let cam = 0, edit = -1, made = false, from = null;
      const camsOn = ch.cams.map((c, k) => (c.protocol ? k : -1)).filter((k) => k >= 0);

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

      if (!VG.can('system')) pane.appendChild(h('p.st-warn', '⚠ Changing what alarms do needs the system permission.'));
      const head = h('div.acts');
      const list = h('div'), editor = h('div');
      const camsList = h('div'), nowCells = {};       // Recorder events: the cameras' table, its Now cells
      // the engine: its use now (the bar), where the settings put it (the mark)
      let barFill = null, barMark = null, barText = null, timer = 0;
      if (rec) {
        barFill = h('div', { style: { height: '100%', width: '0', borderRadius: '4px' } });
        barMark = h('div', { style: { position: 'absolute', top: '0', height: '100%', width: '2px', background: 'var(--vg-color-text)' } });
        barText = h('p');
        pane.appendChild(h('div.card', h('div', { style: { position: 'relative', height: '14px', borderRadius: '4px',
          background: 'var(--vg-color-panel2)', overflow: 'hidden' } },
          barFill, barMark), barText));
      }
      pane.appendChild(head);
      pane.appendChild(editor);
      pane.appendChild(list);
      if (rec) {
        pane.appendChild(camsList);
        pane.appendChild(h('p.muted', 'The recorder looks at each camera itself, on its own engine, and reports people, vehicles and animals ' +
          'as that camera\'s events: recorded, searched and shown like the camera\'s own. A camera is looked at for the kinds switched on ' +
          'for it, and only while one is: switching one on makes it look (at Normal), the last one off stops it. Each kind\'s rule (Edit) ' +
          'says what its events do. The engine is shared: when the cameras ask for more than it has, each gets its share.'));
        if ((recSt.kinds || []).includes('face'))
          pane.appendChild(h('p.muted', 'Face: the top of each person found is looked at again for a face, so a camera with Face on is ' +
            'looked at for people even with Person off (people are then not reported). Each face event keeps the frame and the face\'s ' +
            'crop in the event images (AI). Faces cost engine time only while there are people in view.'));
      } else pane.appendChild(h('p.muted', system
        ? 'The recorder\'s own alarms. Video loss is a camera\'s (Camera events): the camera\'s report, or a stream with no picture for 3 s. ' +
          'Disk health warning: SMART\'s early signs of a failing disk (Storage > Disk Maintenance), one alarm per disk. Network storage lost: ' +
          'a share that recordings or pictures go to, not mounted or not answering, one per share.'
        : 'Every camera\'s rule applies to a camera without one of its own. An alarm without a rule (or with its rule off, or outside its ' +
          'armed hours) is still shown on its tile and listed in Live alarms.'));

      let evSel = null, evBox = null;
      if (!system) {
        const pick = h('select', h('option', { value: '0' }, 'All'), VG.chanOptions(ch.n, 'camera_events'));
        pick.onchange = () => { closeEditor(); cam = Number(pick.value); evShow(); tick(); drawList(); };
        head.appendChild(h('label', 'Camera '));
        head.appendChild(pick);
        if (!rec) {
          evSel = h('select', EV_MODES.map(([v, t]) => h('option', { value: v }, t)));
          evSel.onchange = () => { if (cam > 0 && cam <= ev.length) ev[cam - 1] = evSel.value; };
          evBox = h('span', ' Its events from ', evSel);
          head.appendChild(evBox);
        }
      }
      function evShow() {
        if (!evBox) return;
        const on = cam > 0 && cam <= ev.length;
        evBox.style.display = on ? '' : 'none';
        if (on) evSel.value = ev[cam - 1];
      }
      // ---- Recorder events: the cameras, as the screen's (ui_alarm.c) ----
      // What camera k (0-based) is looked for: the kinds whose rule in force is on.
      // Face and Plate count even where their switch is not shown (the model not there now): a face- or plate-only
      // camera keeps its rate, as rec_kinds_of on the screen.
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
      // A kind's classes reported, after its name, when some are left out (the camera picked, or every camera alike).
      function classesLabel(src, name) {
        const all = classesOf(REC_KINDS[REC_SOURCES.indexOf(src)]);
        if (all.length < 2) return name;
        let m = null;
        for (const k of camsOn) {
          if (cam && k !== cam - 1) continue;
          const off = all.filter((x) => ignOf(k).includes(x)).join(',');
          if (m !== null && off !== m) return name + ': classes per camera';
          m = off;
        }
        if (!m) return name;
        return name + ': ' + all.filter((x) => !m.split(',').includes(x)).join(', ');
      }
      function drawCams() {
        if (!rec) return;
        rateFollow();
        camsList.textContent = '';
        for (const k in nowCells) delete nowCells[k];
        const kindNames = recSwitches.map((src) => label(src).replace(' (recorder)', ''));
        camsList.appendChild(h('h4', 'Cameras'));
        camsList.appendChild(h('div.scroll', h('table.t.cams', h('thead', h('tr', ['Camera'].concat(kindNames, ['Looks', 'Sensitivity', 'Now']).map((x) => h('th', x)))),
          h('tbody', camsOn.filter((k) => k < rd.length).map((k) => {
            const on = kindsOf(k);
            const sws = recSwitches.map((src) => {
              const sw = h('input', { type: 'checkbox' });
              sw.checked = on.includes(src);
              sw.onchange = () => {
                if (!VG.can('system')) { VG.toast('Changing what alarms do needs the system permission', 'bad'); drawList(); return; }
                rules[make(src, k + 1)].enabled = sw.checked;
                drawList();
              };
              return h('td', sw);
            });
            let looks;
            if (!on.length) looks = h('td.muted', 'Off');
            else {
              const sel = h('select', REC_RATES.map(([v, t]) => h('option', { value: v }, t)));
              sel.value = rd[k][0];
              sel.onchange = () => { rd[k][0] = sel.value; };
              looks = h('td', sel);
            }
            const sens = h('select', REC_SENS.map(([v, t]) => h('option', { value: v }, t)));
            sens.value = rd[k][1];
            sens.onchange = () => { rd[k][1] = sens.value; };
            nowCells[k] = h('td.muted');
            return h('tr', { dataset: { cam: String(k + 1) } }, h('td' + (cam === k + 1 ? '.st-ok' : ''), 'CAM' + (k + 1)), sws, looks, h('td', sens), nowCells[k]);
          })))));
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
        const planT = st.planned_min_pct < st.planned_pct ? st.planned_min_pct + '-' + st.planned_pct + ' %' : st.planned_pct + ' %';
        barText.textContent = st.planned_pct > 100
          ? 'Engine: ' + st.actual_pct + ' % used now. The settings ask for ' + planT + ': each camera gets its share, fewer looks than set.'
          : 'Engine: ' + st.actual_pct + ' % used now; the settings ask for ' + planT + '. Room left: ' + st.room_normal + ' more camera' +
            (st.room_normal === 1 ? '' : 's') + ' at Normal.';
        // what each camera gets now, by the settings saved (what runs)
        const was = JSON.parse(rdStored);
        for (const k in nowCells) {
          const c = (st.channels || []).find((x) => x.channel === Number(k) + 1), cell = nowCells[k];
          let t = '';
          if (c && was[k] && was[k][0] !== 'off') {
            if (!c.looking) t = 'Not looking: ' + (c.why || 'starting');
            else if (!c.want_per_s) t = 'Waiting for motion';
            else t = c.got_per_s.toFixed(1) + ' of ' + c.want_per_s + ' a second';
          }
          cell.className = c && c.looking && c.want_per_s && c.got_per_s < c.want_per_s * 0.8 ? 'st-warn' : 'muted';
          cell.textContent = t;
        }
      }
      if (rec) {
        tick();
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
        list.appendChild(h('div.scroll', h('table.t', h('thead', h('tr', ['Alarm', rec ? 'Detect' : 'Armed', 'Rule', 'What it does', ''].map((x) => h('th', x)))),
          h('tbody', srcs.map((src) => {
            const [i, own] = inForce(src, cam), r = i >= 0 ? rules[i] : null;
            const sw = h('input', { type: 'checkbox' });
            sw.checked = !!(r && r.enabled);
            sw.onchange = () => {
              if (!VG.can('system')) { VG.toast('Changing what alarms do needs the system permission', 'bad'); drawList(); return; }
              rules[make(src, cam)].enabled = sw.checked;
              drawList();
            };
            let what = 'shown and listed, nothing else';
            if (r) {
              what = actionsText(r, !system);
              if (!allOf(r, 'A')) what += '; ' + (allOf(r, '-') ? 'never armed' : 'armed part of the week');
            }
            const name = rec ? label(src).replace(' (recorder)', '') : label(src);
            return h('tr', h('td', rec && REC_SOURCES.indexOf(src) < 3 ? classesLabel(src, name) : name), h('td', sw),
              h('td' + (r ? '' : '.muted'), !r ? 'none' : cam ? (own ? 'this camera\'s' : 'every camera\'s') : system ? 'set' : 'every camera'),
              h('td' + (r && r.enabled ? '' : '.muted'), what),
              h('td', h('button', { type: 'button', on: { click: () => openEditor(src) } }, icon('pencil'), ' Edit')));
          })))));
        drawCams();
      }

      let grid = null;
      function closeEditor() {
        if (edit < 0) return;
        if (made) {
          // Opened, left as it was: no rule of its own after all.
          const a = Object.assign({}, rules[edit], { camera: 0 }), b = Object.assign({}, from, { camera: 0 });
          if (JSON.stringify(a) === JSON.stringify(b)) rules.splice(edit, 1);
        }
        if (grid) grid.done();
        grid = null;
        edit = -1;
        made = false;
        editor.textContent = '';
        list.style.display = head.style.display = camsList.style.display = '';
        drawList();
      }
      // This camera's own rule dropped: every camera's applies again.
      function inherit() {
        rules.splice(edit, 1);
        made = false;
        edit = -1;
        if (grid) grid.done();
        grid = null;
        editor.textContent = '';
        list.style.display = head.style.display = camsList.style.display = '';
        drawList();
      }
      function openEditor(src) {
        closeEditor();
        const [i, own] = inForce(src, cam);
        from = Object.assign({}, i >= 0 ? rules[i] : fresh(src, cam));
        // Recorder events: a kind with no rule is not looked for, and editing what it does does not start looking for it
        if (i < 0 && rec) from.enabled = false;
        made = !own;
        edit = made ? make(src, cam) : i;
        if (i < 0 && rec) rules[edit].enabled = false;
        const r = rules[edit];
        for (const d of DAYS) if (!r[d] || r[d].length !== SLOTS) r[d] = (r[d] || '').padEnd(SLOTS, '-').slice(0, SLOTS);
        list.style.display = head.style.display = camsList.style.display = 'none';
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
        editor.appendChild(h('h4', label(src) + ': ' + (cam ? 'CAM' + cam : system ? 'the recorder' : 'every camera')));
        const p1 = h('div.panel');
        if (made && cam) p1.appendChild(h('p.muted', 'Changed here, this camera gets a rule of its own; left as it is, it keeps every camera\'s.'));
        p1.appendChild(rec ? sw('enabled', 'Detect', 'The recorder looks for it on this camera (on every camera, for All), and the camera ' +
          'looks while one kind is on. Off: not looked for.') : sw('enabled', 'Enabled', 'Off: this alarm is shown and listed, nothing more.'));
        p1.appendChild(sw('latch', 'Until acknowledged', 'Listed (and the buzzer on) after it ends, until somebody acknowledges it.'));
        p1.appendChild(F.row('Cooldown (s)', cool, 'A new start this soon after the actions ran runs none.', 'alarm_rules.cooldown'));
        editor.appendChild(p1);
        // Recorder events: the classes a kind is made of, each ticked when reported (the camera picked, or every camera)
        const kind = rec ? REC_KINDS[REC_SOURCES.indexOf(src)] : null, cls = kind ? classesOf(kind) : [];
        if (cls.length > 1) {
          const targets = camsOn.filter((k) => k < rd.length && (!cam || k === cam - 1));
          const box = h('div.acts');
          for (const name of cls) {
            const cb = h('input', { type: 'checkbox' });
            cb.checked = targets.every((k) => !ignOf(k).includes(name));
            cb.onchange = () => {
              if (!cb.checked && targets.some((k) => cls.every((x) => x === name || ignOf(k).includes(x)))) {
                VG.toast('One class at least: to report none, switch the kind off', 'bad');
                cb.checked = true;
                return;
              }
              for (const k of targets) {
                const l = ignOf(k).filter((x) => x !== name);
                if (!cb.checked) l.push(name);
                // in the network's order, as vigild writes them
                rd[k][2] = ((recSt && recSt.classes) || []).map((x) => x.name).filter((x) => l.includes(x)).join(',');
              }
            };
            box.appendChild(h('label', cb, ' ' + name));
          }
          editor.appendChild(h('h4', 'Classes'));
          editor.appendChild(h('div.panel', F.row('Reported', box, cam
            ? 'What this camera reports; a class not ticked it leaves out (its finds are no event).'
            : 'What every camera reports; a class not ticked they leave out. Ticked here, it is ticked for every camera.', 'cameras.rec_ignore')));
        }
        editor.appendChild(h('h4', 'What it does'));
        const p2 = h('div.panel');
        if (!system) p2.appendChild(sw('popup', 'Show full screen', 'The camera full screen for a while (Actions), then the view before; not while a menu is open.'));
        p2.appendChild(sw('toast', 'Message on screen'));
        p2.appendChild(sw('buzzer', 'Buzzer', 'While the alarm lasts, at most the time set in Actions.'));
        if (!system || src === 'camera_offline') p2.appendChild(sw('record', 'Record', 'The camera records in the schedule\'s motion hours while the alarm lasts, and a while after.'));
        p2.appendChild(text('record_cameras', 'Also record cameras', 'Channels, separated by commas: 1,3.'));
        if (!system) p2.appendChild(sw('snapshot', 'Snapshot'));
        p2.appendChild(sw('mail', 'Mail', 'Through Network > SMTP, to the addresses in Actions; alarms together go in one mail.'));
        p2.appendChild(sw('telegram', 'Telegram', 'Through Network > Telegram\'s bot: the alarm, a picture of the camera and a clip, as set there.'));
        p2.appendChild(sw('center', 'Alarm center', 'Its start and stop, to Network > Alarm center.'));
        // None, All, then each webhook; a name no hook has any more is kept, listed last.
        const names = hooks.slice();
        if (r.hook && r.hook !== 'all' && !names.includes(r.hook)) names.push(r.hook);
        const hk = h('select', h('option', { value: '' }, 'None'), h('option', { value: 'all' }, 'All'), names.map((n) => h('option', { value: n }, n)));
        hk.value = r.hook || '';
        hk.onchange = () => { r.hook = hk.value; };
        p2.appendChild(F.row('Webhook', hk, 'Its start, and its end where the hook says so, to a webhook of Network > Webhooks, or to all.', 'alarm_rules.hook'));
        const ptz = h('select', h('option', { value: '0' }, 'None'), VG.chanOptions(ch.n, 'ptz', r.ptz_camera));
        ptz.value = String(r.ptz_camera || 0);
        const preset = h('input', { value: r.ptz_preset || '', maxlength: 31, spellcheck: 'false', style: { width: '8em' } });
        const hint = h('div.help');
        const presets = async () => {
          hint.textContent = '';
          if (!r.ptz_camera) return;
          const pr = await VG.api('GET', '/channels/' + r.ptz_camera + '/ptz');
          const l = pr.ok ? (pr.data.presets || []).slice(0, 8) : [];
          if (l.length) hint.textContent = 'Its presets: ' + l.map((x) => x.id + (x.name ? ' (' + x.name + ')' : '')).join(' ');
        };
        ptz.onchange = () => { r.ptz_camera = Number(ptz.value); presets(); };
        preset.oninput = () => { r.ptz_preset = preset.value; };
        p2.appendChild(F.row('PTZ camera', h('div', h('div.acts', ptz, h('span.muted', 'preset'), preset), hint), 'Goes to the preset when the alarm starts.', 'alarm_rules.ptz_camera'));
        presets();
        editor.appendChild(p2);
        editor.appendChild(h('h4', 'Armed'));
        const state = { brush: 'A', day: 0 };
        grid = weekGrid(r, state);
        const bA = h('button.on', { type: 'button' }, 'Armed'), bO = h('button', { type: 'button' }, 'Off');
        const brush = (b) => { state.brush = b; bA.classList.toggle('on', b === 'A'); bO.classList.toggle('on', b === '-'); };
        bA.onclick = () => brush('A');
        bO.onclick = () => brush('-');
        const fill = (c) => () => { for (const d of DAYS) r[d] = c.repeat(SLOTS); grid.draw(); };
        editor.appendChild(h('div.acts', bA, bO, h('button', { type: 'button', on: { click: fill('A') } }, 'Always'),
          h('button', { type: 'button', on: { click: fill('-') } }, 'Never'),
          h('button', { type: 'button', on: { click: () => {
            for (const d of DAYS) r[d] = r[DAYS[state.day]];
            grid.draw();
            VG.toast(DAY_NAMES[state.day] + ' copied to every day', 'ok');
          } } }, 'Copy the day to all days')));
        editor.appendChild(grid.el);
        editor.appendChild(h('p.muted', 'Red half hours are armed: the alarm does what is set above. In the others it is only shown and listed.'));
        const btns = h('div.acts');
        if (cam && !made) btns.appendChild(h('button', { type: 'button', on: { click: inherit } }, 'Use every camera\'s rule'));
        btns.appendChild(h('button.primary', { type: 'button', on: { click: closeEditor } }, 'Done'));
        editor.appendChild(btns);
        editor.appendChild(h('p.muted', 'Done keeps the changes on this page; Save writes them.'));
      }

      pane.appendChild(F.saveBar(async () => {
        closeEditor();
        const rulesChanged = JSON.stringify(rules) !== stored, evChanged = JSON.stringify(ev) !== evStored;
        // a rate that only followed the switches is vigild's to set with the rules (recdet_sync)
        const rdWas0 = JSON.parse(rdStored);
        const rdChanged = rec && rd.some((x, k) => {
          const w = rdWas0[k] || ['off', 'normal', ''], on = kindsOf(k).length > 0;
          const follow = (w[0] === 'off' && x[0] === 'normal' && on) || (x[0] === 'off' && !on);
          return x[1] !== w[1] || x[2] !== w[2] || (x[0] !== w[0] && !follow);
        });
        if (rulesChanged && !VG.can('system')) { VG.toast('Changing what alarms do needs the system permission', 'bad'); return; }
        if (evChanged && !VG.can('cameras')) { VG.toast('Changing where a camera\'s events come from needs the cameras permission', 'bad'); return; }
        if (rdChanged && !VG.can('cameras')) { VG.toast('Changing how the recorder looks at a camera needs the cameras permission', 'bad'); return; }
        if (rulesChanged) {
          const r = await VG.api('PUT', '/config/alarm_rules', rules);
          if (!r.ok) { F.showErrors(pane, r); VG.toast('Not saved: ' + VG.why(r), 'bad'); return; }
        }
        if (evChanged || rdChanged) {
          // cameras[] again with each one's events (or the recorder's
          // looking at it): every other field as read (passwords come back
          // *** and are kept).
          const now = await VG.get('/config/cameras');
          // only the cameras changed here: another's edit since the page opened stays
          const evWas = JSON.parse(evStored), rdWas = JSON.parse(rdStored);
          now.forEach((c, k) => {
            if (evChanged && k < ev.length && ev[k] !== evWas[k]) c.events = ev[k];
            if (rdChanged && k < rd.length && JSON.stringify(rd[k]) !== JSON.stringify(rdWas[k])) {
              c.rec_detect = rd[k][0]; c.rec_sensitivity = rd[k][1]; c.rec_ignore = rd[k][2];
            }
          });
          const r = await VG.api('PUT', '/config/cameras', now);
          if (!r.ok) { VG.toast('Not saved: ' + VG.why(r), 'bad'); return; }
        }
        VG.toast('Saved', 'ok');
        rules = await VG.get('/config/alarm_rules');
        stored = JSON.stringify(rules);
        cams = await VG.get('/config/cameras');
        ev = cams.map((c) => c.events || 'auto');
        evStored = JSON.stringify(ev);
        rd = recOf(cams);
        rdStored = JSON.stringify(rd);
        rateKept = {};
        evShow();
        drawList();
      }, () => VG.route()));
      evShow();
      drawList();
      return () => { if (grid) grid.done(); if (timer) clearInterval(timer); if (models) models(); };
    };
  }

  // ---- Actions --------------------------------------------------------------------------------
  async function actionsPage(pane) {
    const secs = await F.sections();
    if (!secs.alarm_actions) { pane.appendChild(h('p.muted', 'This vigild has no alarm rules.')); return; }
    const state = h('span.muted');
    pane.appendChild(h('div.acts', h('button', { type: 'button', on: { click: async () => {
      if (dirty()) { VG.toast('Save the settings first: the test uses the saved ones', 'bad'); return; }
      state.textContent = ' Sounding for a second';
      state.className = 'st-ok';
      const r = await VG.api('POST', '/alarms/buzzer_test');
      state.textContent = r.ok ? '' : ' ' + (r.status === 409 && /GPIO|buzzer/.test(VG.why(r)) ? 'No buzzer: set the GPIO it is on' : VG.why(r));
      state.className = r.ok ? 'muted' : 'st-warn';
    } } }, icon('volume'), ' Test the buzzer'), state));
    let adoc = await VG.get('/config/alarm_actions');
    const af = F.objForm(secs.alarm_actions, adoc);
    pane.appendChild(af.el);
    let sdoc = null, sf = null;
    if (secs.snapshot) {
      sdoc = await VG.get('/config/snapshot');
      pane.appendChild(h('h4', 'Snapshots'));
      sf = F.objForm(secs.snapshot, sdoc);
      pane.appendChild(sf.el);
    }
    pane.appendChild(h('p.muted', 'Mails go through Network > SMTP and posts to Network > Alarm center; each rule says whether it sends them.'));
    const same = (a, b) => JSON.stringify(a) === JSON.stringify(b);
    function dirty() { return !same(af.collect(), adoc) || (sf && !same(sf.collect(), sdoc)); }
    pane.appendChild(F.saveBar(async () => {
      if (!VG.can('system')) { VG.toast('Changing what alarms do needs the system permission', 'bad'); return; }
      if (!same(af.collect(), adoc)) {
        const r = await VG.api('PUT', '/config/alarm_actions', af.collect());
        if (!r.ok) { F.showErrors(pane, r); return; }
        adoc = Object.assign(adoc, r.data);
      }
      if (sf && !same(sf.collect(), sdoc)) {
        if (!VG.can('storage')) { VG.toast('Changing the snapshots needs the storage permission', 'bad'); return; }
        const r = await VG.api('PUT', '/config/snapshot', sf.collect());
        if (!r.ok) { F.showErrors(pane, r); return; }
        sdoc = Object.assign(sdoc, r.data);
      }
      af.clear();
      if (sf) sf.clear();
      VG.toast('Saved', 'ok');
    }, () => VG.route()));
  }

  // Live alarms is whoever watches (live); the rules and actions are read
  // and written with system, as the API keeps them (alarm_rules,
  // alarm_actions), so only a user with it is shown those pages.
  const P = (id, t, perm, render, order, ic) => VG.subpage({ group: 'alarm', id, title: t, perm, render, order, icon: ic });
  P('live', 'Live alarms', 'live', livePage, 10, 'alarm');
  P('camera', 'Camera events', 'system', rulesPage('camera'), 20, 'cctv');
  P('recorder', 'Recorder events', 'system', rulesPage('recorder'), 25, 'cctv');
  P('system', 'System alarms', 'system', rulesPage('system'), 30, 'server');
  P('actions', 'Actions', 'system', actionsPage, 40, 'bellbolt');
}());
