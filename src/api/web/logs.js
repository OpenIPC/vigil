// SPDX-License-Identifier: GPL-3.0-or-later
// logs.js: the alarm, operation and system logs (docs/web.md "Logs";
// /api/v1/logs...): a table, filters, pages of 100, and the export as a
// file. The alarm log is the live permission's; the other two need
// system (a tab the user may not read is not shown). As on the screen,
// Operation > Logs, its three logs as tabs (ui_logs.c).
'use strict';
(function () {
  const { h, icon } = VG;
  const PAGE = 100;
  const TABS = [
    { id: 'system', title: T('System log'), perm: 'system', cols: [['time', T('Time')], ['level', T('Level')], ['tag', T('Tag')], ['text', T('Line')]] },
    { id: 'alarms', title: T('Alarm log'), perm: 'live', cols: [['time', T('Time')], ['channel', T('Channel')], ['type', T('Type')], ['state', T('State')], ['source', T('Source')], ['detail', T('Detail')]] },
    { id: 'operations', title: T('Operation log'), perm: 'system', cols: [['time', T('Time')], ['user', T('User')], ['source', T('Source')], ['action', T('Action')], ['detail', T('Detail')]] },
  ];
  // the log's own page before it was Operation's
  VG.aliases.push((parts) => (parts[0] === 'logs' ? '#/settings/operation/logs' + (parts[1] ? '/' + encodeURIComponent(parts[1]) : '') : null));
  // 2026-11-26  14:32:05, as the screen writes it
  const p2 = (n) => String(n).padStart(2, '0');
  const when = (t) => {
    if (typeof t !== 'number') return t || '';
    const d = new Date(t * 1000);
    return d.getFullYear() + '-' + p2(d.getMonth() + 1) + '-' + p2(d.getDate()) + '  ' + p2(d.getHours()) + ':' + p2(d.getMinutes()) + ':' + p2(d.getSeconds());
  };

  function render(pane, args) {
    const tabs = TABS.filter((t) => VG.can(t.perm));
    const tab = tabs.find((t) => t.id === args[0]) || tabs.find((t) => t.id === 'alarms') || tabs[0];
    let offset = 0, meta = null;
    const range = h('select', [['24h', T('Last 24 hours')], ['today', T('Today')], ['7d', T('Last 7 days')], ['all', T('Everything')]].map(([v, t]) => h('option', { value: v }, t)));
    const what = h('select', h('option', { value: '' }, tab.id === 'alarms' ? T('Every event') : tab.id === 'operations' ? T('Every action') : T('Syslog')));
    if (tab.id === 'system') { what.textContent = ''; for (const [v, t] of [['syslog', T('Syslog')], ['kernel', T('Kernel')]]) what.appendChild(h('option', { value: v }, t)); }
    const level = h('select', [['', T('Any level')], ['err', T('Errors')], ['warning', T('Warnings and worse')], ['info', T('Info and worse')]].map(([v, t]) => h('option', { value: v }, t)));
    const chan = h('input', { type: 'number', min: '1', max: '64', placeholder: T('camera'), style: { width: '6em' } });
    const q = h('input', { type: 'search', placeholder: T('text'), spellcheck: 'false' });
    const box = h('div.scroll'), more = h('div.acts'), state = h('span.muted');
    const exp = h('select', h('option', { value: 'csv' }, 'CSV'), h('option', { value: 'text' }, T('Text')));
    pane.appendChild(h('div', { class: 'tabs', role: 'tablist' }, tabs.map((t) => h('a', { href: '#/settings/operation/logs/' + t.id, role: 'tab',
      class: t === tab ? 'on' : '', 'aria-selected': String(t === tab) }, t.title))));
    pane.appendChild(h('div.acts', tab.id !== 'system' ? h('label.inl', T('Time '), range) : null, h('label.inl', tab.id === 'system' ? T('Source ') : T('Type '), what),
      tab.id === 'system' ? h('label.inl', T('Level '), level) : null, tab.id === 'alarms' ? h('label.inl', T('Channel '), chan) : null, h('label.inl', T('Search '), q),
      h('button', { type: 'button', on: { click: () => { offset = 0; load(); } } }, icon('search'), T(' Show')),
      h('span.sp'), state, exp, h('button', { type: 'button', on: { click: download } }, icon('floppy'), T(' Export'))));
    pane.appendChild(box);
    pane.appendChild(more);

    function query() {
      const p = new URLSearchParams();
      if (tab.id === 'system') {
        p.set('source', what.value);
        if (level.value) p.set('level', level.value);
        if (q.value) p.set('grep', q.value);
        p.set('lines', PAGE);
      } else {
        p.set('range', range.value);
        if (what.value) p.set(tab.id === 'alarms' ? 'type' : 'action', what.value);
        if (tab.id === 'alarms' && chan.value) p.set('channel', chan.value);
        if (q.value) p.set('q', q.value);
        p.set('limit', PAGE);
      }
      return p;
    }
    async function load() {
      if (!meta && tab.id !== 'system') {
        // the values the filters take: only an administrator may ask
        const m = await VG.api('GET', '/logs');
        meta = m.ok ? m.data : { alarm_types: ['motion', 'human', 'face', 'vehicle', 'line_crossing', 'intrusion', 'video_loss', 'tamper', 'alarm_input', 'offline', 'online'] };
        for (const v of (tab.id === 'alarms' ? meta.alarm_types : meta.actions) || []) what.appendChild(h('option', { value: v }, v));
      }
      const p = query();
      p.set('offset', offset);
      state.textContent = T('Reading…');
      const r = await VG.api('GET', '/logs/' + tab.id + '?' + p.toString());
      if (!r.ok) { state.textContent = VG.why(r); return; }
      const d = r.data, rows = d.entries || d.lines || [];
      if (!offset) box.textContent = '';
      let tb = box.querySelector('tbody');
      if (!tb) {
        tb = h('tbody');
        box.appendChild(h('table.t', h('thead', h('tr', tab.cols.map(([, t]) => h('th', t)))), tb));
      }
      for (const e of rows) {
        tb.appendChild(h('tr', tab.cols.map(([k]) => {
          let v = e[k];
          if (k === 'time') v = when(v);
          else if (k === 'channel') v = v ? 'CAM' + v : T('System');
          // start red, stop green, as the screen's State column
          const cls = k === 'state' ? (v === 'start' ? 'lv-failing' : v === 'stop' ? 'lv-good' : '') : k === 'time' ? 'muted' : '';
          return h('td', { class: cls, style: k === 'time' ? { whiteSpace: 'pre' } : k === 'detail' || k === 'text' ? { wordBreak: 'break-word' } : { whiteSpace: 'nowrap' } }, v == null ? '' : k === 'state' ? T.m(String(v)) : String(v));
        })));
      }
      offset += rows.length;
      state.textContent = T('{0} shown{1}', offset, d.disk === '' ? T(' (no disk: only what is in memory)') : '');
      more.textContent = '';
      if (d.more && tab.id !== 'system') more.appendChild(h('button', { type: 'button', on: { click: load } }, T('More')));
      if (!rows.length && offset === 0) box.appendChild(h('p.muted', T('Nothing.')));
    }
    async function download() {
      const p = query();
      p.delete('limit'); p.delete('lines');
      p.set('format', exp.value);
      const r = await VG.raw('GET', '/logs/' + tab.id + '/export?' + p.toString());
      if (!r || !r.ok) { VG.toast(r ? T('Export: HTTP {0}', r.status) : T('no answer'), 'bad'); return; }
      const cd = r.headers.get('Content-Disposition') || '';
      const m = /filename="?([^";]+)/.exec(cd);
      VG.save(await r.blob(), m ? m[1] : 'vigil-' + tab.id + '-' + VG.stamp() + (exp.value === 'csv' ? '.csv' : '.txt'));
    }
    q.addEventListener('keydown', (e) => { if (e.key === 'Enter') { offset = 0; load(); } });
    for (const x of [range, what, level]) x.onchange = () => { offset = 0; load(); };
    load();
    return null;
  }

  VG.subpage({ group: 'operation', id: 'logs', title: T('Logs'), icon: 'file', order: 100, perm: 'live', probe: '/logs/alarms?limit=1', render });
  // Alarm log in the menu bar: what the cameras and the recorder reported,
  // as Operation > Logs shows it (not "Events": that is the main menu's
  // card of the event rules).
  VG.page({ id: 'events', title: T('Alarm log'), icon: 'bellring', order: 30, perm: 'live', probe: '/logs/alarms?limit=1',
            render: (el) => render(el, ['alarms']) });
})();
