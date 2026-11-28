// SPDX-License-Identifier: GPL-3.0-or-later
// logs.js: the alarm, operation and system logs (docs/web.md "Logs";
// /api/v1/logs...): a table, filters, pages of 100, and the export as a
// file. The alarm log is the live permission's; the other two need
// system (a tab the user may not read is not shown).
'use strict';
(function () {
  const { h, icon } = VG;
  const PAGE = 100;
  const TABS = [
    { id: 'alarms', title: 'Alarms', perm: 'live', cols: [['time', 'Time'], ['channel', 'Camera'], ['type', 'Event'], ['state', ''], ['source', 'From'], ['detail', 'Detail']] },
    { id: 'operations', title: 'Operations', perm: 'system', cols: [['time', 'Time'], ['user', 'User'], ['source', 'From'], ['action', 'Action'], ['detail', 'Detail']] },
    { id: 'system', title: 'System', perm: 'system', cols: [['time', 'Time'], ['level', 'Level'], ['tag', 'Tag'], ['text', 'Line']] },
  ];
  const when = (t) => (typeof t === 'number' ? new Date(t * 1000).toLocaleString() : t || '');

  function render(el, args) {
    const tabs = TABS.filter((t) => VG.can(t.perm));
    const tab = tabs.find((t) => t.id === args[0]) || tabs[0];
    let offset = 0, meta = null;
    const range = h('select', [['24h', 'Last 24 hours'], ['today', 'Today'], ['7d', 'Last 7 days'], ['all', 'Everything']].map(([v, t]) => h('option', { value: v }, t)));
    const what = h('select', h('option', { value: '' }, tab.id === 'alarms' ? 'Every event' : tab.id === 'operations' ? 'Every action' : 'Syslog'));
    if (tab.id === 'system') { what.textContent = ''; for (const [v, t] of [['syslog', 'Syslog'], ['kernel', 'Kernel']]) what.appendChild(h('option', { value: v }, t)); }
    const level = h('select', [['', 'Any level'], ['err', 'Errors'], ['warning', 'Warnings and worse'], ['info', 'Info and worse']].map(([v, t]) => h('option', { value: v }, t)));
    const chan = h('input', { type: 'number', min: '1', max: '64', placeholder: 'camera', style: { width: '6em' } });
    const q = h('input', { type: 'search', placeholder: 'text', spellcheck: 'false' });
    const box = h('div.scroll'), more = h('div.acts'), state = h('span.muted');
    const exp = h('select', h('option', { value: 'csv' }, 'CSV'), h('option', { value: 'text' }, 'Text'));
    el.appendChild(h('div.pane', { style: { padding: '12px 16px' } },
      h('div.acts', { style: { margin: '0 0 8px' } }, tabs.map((t) => h('a', { href: '#/logs/' + t.id, class: t === tab ? 'cur' : '', style: { padding: '4px 10px', textDecoration: 'none', fontWeight: t === tab ? '700' : '400', borderBottom: t === tab ? '2px solid var(--vg-color-accent)' : '' } }, t.title))),
      h('div.acts', tab.id !== 'system' ? range : null, what, tab.id === 'system' ? level : null, tab.id === 'alarms' ? chan : null, q,
        h('button', { type: 'button', on: { click: () => { offset = 0; load(); } } }, icon('search'), ' Show'),
        h('span.sp'), state, exp, h('button', { type: 'button', on: { click: download } }, icon('download'), ' Export')),
      box, more));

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
      state.textContent = 'Reading…';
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
          else if (k === 'channel') v = v ? 'CAM' + v : '';
          return h('td', { style: k === 'detail' || k === 'text' ? { wordBreak: 'break-word' } : { whiteSpace: 'nowrap' } }, v == null ? '' : String(v));
        })));
      }
      offset += rows.length;
      state.textContent = offset + ' shown' + (d.disk === '' ? ' (no disk: only what is in memory)' : '');
      more.textContent = '';
      if (d.more && tab.id !== 'system') more.appendChild(h('button', { type: 'button', on: { click: load } }, 'More'));
      if (!rows.length && offset === 0) box.appendChild(h('p.muted', 'Nothing.'));
    }
    async function download() {
      const p = query();
      p.delete('limit'); p.delete('lines');
      p.set('format', exp.value);
      const r = await VG.raw('GET', '/logs/' + tab.id + '/export?' + p.toString());
      if (!r || !r.ok) { VG.toast(r ? 'Export: HTTP ' + r.status : 'no answer', 'bad'); return; }
      const cd = r.headers.get('Content-Disposition') || '';
      const m = /filename="?([^";]+)/.exec(cd);
      VG.save(await r.blob(), m ? m[1] : 'vigil-' + tab.id + '-' + VG.stamp() + (exp.value === 'csv' ? '.csv' : '.txt'));
    }
    q.addEventListener('keydown', (e) => { if (e.key === 'Enter') { offset = 0; load(); } });
    for (const x of [range, what, level]) x.onchange = () => { offset = 0; load(); };
    load();
    return null;
  }

  VG.page({ id: 'logs', title: 'Logs', icon: 'logs', order: 40, perm: 'live', probe: '/logs/alarms?limit=1', render });
})();
