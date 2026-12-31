// SPDX-License-Identifier: GPL-3.0-or-later
// network.js: the Network screen's pages (docs/web.md "Settings"), as
// the screen's (ui_set_network.c): Ethernet, Wi-Fi, LTE, Ports, the
// services (DDNS, UPnP, SMTP, Telegram, Webhooks, Alarm center), QoS,
// LLDP, P2P, RTMP.
'use strict';
(function () {
  const { h, icon } = VG;
  // settings.js's helpers
  const { S, fmtTime, kv, objForm, row, saveBar, sectionPage, sections, serviceAction, showErrors, title } = VG.set;

  // ---- Network -----------------------------------------------------------------------
  // The change under way: where the recorder is going, a link there, and
  // (`within`) the seconds left until it is undone unless someone opens it
  // there. Nothing to confirm: the link's token, or a login at the new
  // address, keeps it (mgmt_net_reached). While the old address still
  // answers, this page says how it ended.
  let moveOpen = false;
  function moveShow(o, after) {
    if (moveOpen) return;
    moveOpen = true;
    const until = o.within ? Date.now() + o.within * 1000 : 0;
    const left = h('p'), url = o.to && VG.netUrl(o.to, o.port, o.token);
    const veil = h('div.veil');
    let t = null, asking = false, applied = !o.job;
    const end = (msg, kind) => { clearInterval(t); veil.remove(); moveOpen = false; if (msg) VG.toast(msg, kind); if (after) after(); };
    veil.appendChild(h('div.ask.win.netmove', h('h3', T('Changing the network')),
      url ? h('p', T('The recorder moves to {0}. Open it there and log in.', o.to)) : o.dhcp ? h('p', T('The new address comes from DHCP: see it on the recorder\'s screen or in the router.')) : null,
      left, h('div.acts', h('button', { type: 'button', on: { click: () => end() } }, T('Close')),
        url ? h('a.btn.primary', { href: url, target: '_blank', rel: 'noopener' }, T('Open {0}', o.to)) : null)));
    document.body.appendChild(veil);
    const look = async () => {
      if (asking) return;
      asking = true;
      try {
        if (!applied) {
          const j = await VG.api('GET', '/jobs/' + o.job);
          if (j.ok && j.data.state === 'failed') { end(T('Not applied: {0}', T.m(j.data.message || j.data.state)), 'bad'); return; }
          applied = j.ok && j.data.state === 'done';
          if (!applied) return;
        }
        const r = await VG.api('GET', '/network/interfaces');
        if (!r.ok || r.data.pending || !moveOpen) return;
        // What was left empty the recorder may have filled in (a netmask).
        const c = (r.data.interfaces.find((f) => f.interface === (o.ifname || 'eth0')) || {}).config || {}, w = o.want || {}, kept = !until || Object.keys(w).every((k) => w[k] === '' || String(c[k]) === String(w[k]));
        end(kept ? T('Network settings changed') : T('Not reached at the new address: the previous settings are back'), kept ? 'ok' : 'bad');
      } finally { asking = false; }
    };
    const tick = () => {
      const s = Math.max(0, Math.round((until - Date.now()) / 1000));
      // At 0 it is undone and answers here again, which look() says, or
      // it was opened there and this page has nobody to ask.
      left.textContent = s ? T('Undone in {0} s unless the recorder is opened at its new address.', s) : '';
      look();
    };
    tick();
    t = setInterval(tick, 1000);
  }
  // The web's address on `ip`; `token` keeps the change that waits.
  VG.netUrl = (ip, port, token) => location.protocol + '//' + ip + (port && port !== 80 ? ':' + port : '') + '/' + (token ? '?net=' + token : '');

  // Network > Ethernet, as the screen's: every interface in one tree (the
  // wired ports, each with its aliases and its VLANs, then Wi-Fi's and
  // LTE's, set on their own pages) and under it the selected row's
  // settings, only what applies to it. Add VLAN and Add alias open the
  // form empty.
  const MASK = '255.255.255.0', ADDR = ['address', 'netmask', 'gateway', 'dns1', 'dns2'], ALIASES_MAX = 16;
  let ifSel = '';                           // the row as it was left: 'eth0', 'eth0 10.10.0.250/24'
  const prefixOf = (m) => String(m || MASK).split('.').reduce((n, o) => n + Number(o).toString(2).replace(/0/g, '').length, 0);
  const maskOf = (p) => [0, 1, 2, 3].map((i) => 256 - Math.pow(2, 8 - Math.min(8, Math.max(0, p - 8 * i)))).join('.');
  const wired = (f) => !!f && (f.kind === 'ethernet' || f.kind === 'vlan');
  // [the state, whether it is good]
  function linkText(f) {
    const st = f.status || {};
    // The speed is a real port's; of the others only what is wrong is
    // said, and a VLAN without a link is its port's to say.
    const port = f.kind === 'ethernet';
    if (!st.present || !st.up || (st.link === false && !wired(f))) return [T('down'), false];
    if (st.link === false) return [port ? T('no cable') : '', false];
    if (f.config && f.config.dhcp && !st.address) return [T('no lease'), false];
    if (!port) return ['', true];
    return [st.speed ? T('{0} Mbit/s', st.speed) + (st.duplex === 'half' ? ', ' + T.m('half') : '') : T('up'), true];
  }
  function ifCells(x) {
    if (x.al) return [x.f ? T('Alias') : x.al.interface + ', ' + T('Alias'), x.al.address, x.al.auto ? 'VNIC' : T('Static'),
      h('span.muted', x.al.applied ? '' : T('not in force yet'))];
    const f = x.f, st = f.status || {}, c = f.config, ip = st.address || (c && !c.dhcp && c.address), l = linkText(f);
    return [f.kind === 'vlan' ? 'VLAN ' + f.vlan : f.interface + (f.kind === 'wifi' ? '  Wi-Fi' : f.kind === 'lte' ? '  LTE' : ''),
      ip ? ip + '/' + prefixOf(st.address ? st.netmask : c.netmask) : '-', !c ? '-' : c.dhcp ? 'DHCP' : T('Static'),
      h('span', { class: l[1] ? 'st-ok' : 'muted' }, l[0])];
  }
  // The tree's rows, { key, f, al, depth }; an alias of an interface that
  // is not there last, so that it can still be removed.
  function ifRows(d) {
    const out = [], row1 = (f, al) => out.push({ key: (f ? f.interface : al.interface) + (al ? ' ' + al.address : ''), f, al,
      depth: f ? (f.kind === 'vlan' ? 1 : 0) + (al ? 1 : 0) : 0 });
    for (const f of d.interfaces) {
      row1(f, null);
      for (const a of d.aliases) if (a.interface === f.interface) row1(f, a);
    }
    for (const a of d.aliases) if (!d.interfaces.some((f) => f.interface === a.interface)) row1(null, a);
    return out;
  }
  async function ifGet() {
    const [d, a] = await Promise.all([VG.get('/network/interfaces'), VG.get('/network/aliases')]);
    d.aliases = a.aliases;
    d.vnic = a.vnic;
    return d;
  }
  // The aliases saved: `drop` out, `add` in (either may be null). True, or false (said why).
  async function aliasesPut(d, drop, add, vnic) {
    const list = d.aliases.filter((a) => a !== drop && !a.auto).concat(add ? [add] : []).map((a) => ({ interface: a.interface, address: a.address }));
    const r = await VG.api('PUT', '/network/aliases', { vnic, aliases: list });
    if (r.ok) { VG.toast(T('Network settings changed'), 'ok'); return true; }
    const e = ((r.data && r.data.errors) || [])[0];
    VG.toast(T('Not applied: {0}', e ? T.m(e.message) : VG.why(r)), 'bad');
    return false;
  }

  async function ethernet(pane) {
    let d = await ifGet(), rows = ifRows(d);
    title(pane, T('Ethernet'));
    if (!d.managed) pane.appendChild(h('p.st-warn', T('⚠ vigild does not manage this system\'s network: shown, not changed.')));
    const body = h('tbody'), form = h('div');
    const addV = h('button', { type: 'button', on: { click: () => go(null, 'vlan') } }, icon('plus'), T('Add VLAN'));
    const addA = h('button', { type: 'button', on: { click: () => go(null, 'alias') } }, icon('plus'), T('Add alias'));
    const del = h('button', { type: 'button', on: { click: remove } }, icon('trash'), T('Remove'));
    pane.appendChild(h('div.panel.iflist', h('div.scroll', h('table.t', h('thead', h('tr', [T('Interface'), T('Address'), T('Mode'), T('Speed')].map((x) => h('th', x)))), body)),
      h('div.acts', addV, addA, del, d.vlans_supported ? null : h('span.muted', T('This firmware\'s kernel has no VLANs.')))));
    pane.appendChild(form);
    let sel = rows.find((x) => x.key === ifSel) || rows.find((x) => x.key === ifSel.split(' ')[0]) || rows[0];
    let cur = null;                         // the form's { add, dirty }
    const again = () => { if (pane.isConnected) VG.route(); };
    const done = (key) => { ifSel = key; again(); };
    function list() {
      body.textContent = '';
      for (const x of rows) {
        const open = () => go(x);
        body.appendChild(h('tr', { tabindex: 0, dataset: { if: x.key }, class: !cur.add && sel === x ? 'on' : '',
          on: { click: open, keydown: (e) => { if (e.key === 'Enter' || e.key === ' ') { e.preventDefault(); open(); } } } },
          ifCells(x).map((c, i) => h('td', { class: i === 0 && x.depth ? 'in' + x.depth : '' }, c))));
      }
    }
    // Another row, or one to add on the selected: asked about first when the form has changes.
    async function go(x, add) {
      if (add ? cur.add === add : !cur.add && sel === x) return;
      if (cur.dirty() && !await VG.ask({ title: T('Discard the changes on this page?'), yes: T('Discard') })) return;
      if (x) sel = x;
      show(add);
    }
    function show(add) {
      const f = sel.f, up = add === 'vlan' && f.kind === 'vlan' ? d.interfaces.find((x) => x.interface === f.parent) : f;
      form.textContent = '';
      cur = Object.assign(add === 'alias' || (!add && sel.al) ? aliasForm(form, d, add ? null : sel.al, add ? f : sel.f, done, again)
        : ifForm(form, d, add ? null : f, up, done, again), { add });
      ifSel = sel.key;
      const vlans = d.interfaces.filter((x) => x.kind === 'vlan').length;
      addV.disabled = !d.managed || !d.vlans_supported || !wired(f) || vlans >= d.vlans_max;
      addA.disabled = !d.managed || !f || f.kind === 'lte' || d.aliases.length >= ALIASES_MAX;
      del.disabled = !d.managed || !!add || !(sel.al ? !sel.al.auto : f.kind === 'vlan');
      list();
    }
    async function remove() {
      const { f, al } = sel;
      if (!await VG.ask({ title: al ? T('Remove alias {0}?', al.address) : T('Remove VLAN {0}?', f.vlan), yes: T('Remove') })) return;
      if (al) { if (await aliasesPut(d, al, null, d.vnic)) done(al.interface); return; }
      const r = await VG.api('DELETE', '/network/interfaces/' + f.interface);
      if (!r.ok && r.status !== 202) { VG.toast(VG.why(r), 'bad'); return; }
      const j = await VG.job(r.data.job);
      if (j.state !== 'done') { VG.toast(T('Not applied: {0}', T.m(j.message || j.state || '')), 'bad'); return; }
      VG.toast(T('Network settings changed'), 'ok');
      done(f.parent);
    }
    show();
    if (d.pending) {
      const p = d.interfaces.find((f) => f.interface === d.pending.interface);
      moveShow({ within: d.pending.seconds, ifname: d.pending.interface, dhcp: !!(p && p.config && p.config.dhcp) }, again);
    }
    // The list follows what the interfaces do; a row coming or going draws the page again.
    const t = setInterval(async () => {
      if (!pane.isConnected) { clearInterval(t); return; }
      let n;
      try { n = ifRows(await ifGet()); } catch (e) { return; }
      if (!pane.isConnected) return;
      if (n.map((x) => x.key).join() !== rows.map((x) => x.key).join()) { if (!cur.add && !cur.dirty() && !moveOpen) again(); return; }
      n.forEach((x, i) => ifCells(x).forEach((c, k) => { const td = body.children[i].children[k]; td.textContent = ''; td.append(c); }));
    }, 5000);
  }

  // The address, netmask and gateway under one another, the DNS servers
  // the same beside them.
  const fcells = (names, F, keys) => h('div.fcells', [/^(address|netmask|gateway)$/, /^dns/].map((re) => {
    const col = keys.filter((k) => re.test(k));
    return col.length ? h('div.fcol', col.map((k) => h('label.fcell', { dataset: { path: k } }, h('small', names[k]), F[k]))) : null;
  }));
  const addrNames = () => ({ address: T('IP address'), netmask: T('Netmask'), gateway: T('Gateway'), dns1: 'DNS 1', dns2: 'DNS 2' });
  const ifName = (f) => (f.kind === 'vlan' ? f.parent + ', VLAN ' + f.vlan : f.interface);

  // The form's own buttons, beside what they are of: as the page's Save,
  // which reads as saving all of the page. Enter in a field does it too.
  function nowRow(panel, bar, text, again) {
    const go = () => bar.querySelector('button.primary').click();
    panel.appendChild(row('', h('div.acts.now', h('button.primary', { type: 'button', on: { click: go } }, icon('check'), text),
      h('button', { type: 'button', on: { click: again } }, icon('x'), T('Cancel')))));
    panel.addEventListener('keydown', (e) => { if (e.key === 'Enter' && e.target.matches('input:not([type=checkbox])')) { e.preventDefault(); go(); } });
  }

  // Alias `al`, or a new one (null) of interface `f`, into `el`.
  function aliasForm(el, d, al, f, done, again) {
    const ifname = f ? f.interface : al.interface, name = f ? ifName(f) : ifname;
    const [ip, p] = al ? al.address.split('/') : ['', 24], F = {};
    F.address = h('input', { value: ip, inputmode: 'decimal', spellcheck: 'false', maxlength: 15, disabled: !!(al && al.auto) });
    F.netmask = h('input', { value: maskOf(Number(p)), inputmode: 'decimal', spellcheck: 'false', maxlength: 15, disabled: !!(al && al.auto) });
    el.appendChild(h('h4', al ? name + ', ' + T('Alias') : T('New alias on {0}', name)));
    const panel = h('div.panel', row(T('Address'), fcells(addrNames(), F, ['address', 'netmask']),
      al && al.auto ? T('VNIC\'s: it goes with the last camera in this subnet.') : null, 'addr'));
    el.appendChild(panel);
    const value = () => F.address.value.trim() + '/' + F.netmask.value.trim(), was = value();
    const bad = (k, on) => el.querySelector('.fcell[data-path=' + k + ']').classList.toggle('bad', on);
    async function save() {
      if (al && value() === was) return;
      const m = F.netmask.value.trim(), q = prefixOf(m), okMask = q > 0 && maskOf(q) === m;
      bad('address', false);
      bad('netmask', !okMask);
      if (!okMask) { VG.toast(T('Not applied: {0}', T('not a netmask (255.255.255.0, ...)')), 'bad'); return; }
      const a = { interface: ifname, address: F.address.value.trim() + '/' + q };
      if (await aliasesPut(d, al, a, d.vnic)) done(ifname + ' ' + a.address);
      else bad('address', true);
    }
    const bar = saveBar(save, again);
    el.appendChild(bar);
    if (!al || !al.auto) nowRow(panel, bar, al ? T('Apply') : T('Add'), again);
    if (!al) F.address.focus();
    return { dirty: () => (al ? value() !== was : !!F.address.value) };
  }

  // The settings of `f`, or of a new VLAN (null) on port `up`, into `el`.
  function ifForm(el, d, f, up, done, again) {
    if (f && !wired(f)) {                   // Wi-Fi, LTE: on their own pages
      const n = f.kind === 'wifi' ? 'Wi-Fi' : 'LTE';
      el.appendChild(h('h4', f.interface));
      el.appendChild(h('div.panel', row(T('Settings'), h('button', { type: 'button', on: { click: () => { location.hash = '#/settings/network/' + f.kind; } } }, n + ' ›')),
        row(T('MAC address'), h('span', f.status.mac || '-'))));
      return { dirty: () => false };
    }
    const isPort = !!f && f.kind === 'ethernet', st = (f && f.status) || {}, first = isPort && f.interface === 'eth0';
    const c = f ? f.config : { dhcp: false }, F = {};
    const dhcp = h('input', { type: 'checkbox' });
    dhcp.checked = c.dhcp;
    el.appendChild(h('h4', f ? ifName(f) : T('New VLAN on {0}', up.interface)));
    const panel = h('div.panel');
    const id = h('input', { type: 'number', min: 1, max: 4094 });
    if (!f) panel.appendChild(row(T('VLAN number'), id, T('1 to 4094: the tag the switch sends on this port.'), 'vlan'));
    panel.appendChild(row('DHCP', dhcp, null, 'dhcp'));
    // resolv.conf is one for all: a VLAN gives it nothing.
    const shown = ADDR.filter((k) => isPort || !/^dns/.test(k));
    for (const k of shown) F[k] = h('input', { inputmode: 'decimal', spellcheck: 'false', maxlength: 15 });
    panel.appendChild(row(T('Address'), fcells(addrNames(), F, shown), first ? null : T('Usually no gateway here: eth0\'s is used first.'), 'addr'));
    // DHCP on: the fields greyed, showing what the lease gave; off, it
    // stays in them to be changed.
    const lease = { address: st.address, netmask: st.netmask, gateway: st.gateway, dns1: (st.dns || [])[0], dns2: (st.dns || [])[1] };
    const typed = {};
    for (const k of shown) {
      typed[k] = c[k] || (c.dhcp && lease[k]) || (k === 'netmask' ? MASK : '');
      F[k].addEventListener('input', () => { if (!dhcp.checked) typed[k] = F[k].value; });
    }
    const sync = () => { for (const k of shown) { F[k].disabled = dhcp.checked; F[k].value = dhcp.checked ? lease[k] || '' : typed[k]; } };
    dhcp.onchange = sync;
    sync();
    const speeds = (f && f.speeds) || [];
    const speed = h('select', [0].concat(speeds, c.speed && !speeds.includes(c.speed) ? [c.speed] : [])
      .map((v) => h('option', { value: v }, v ? T('{0} Mbit/s', v) : T('Auto'))));
    speed.value = String(c.speed || 0);
    speed.disabled = !speeds.length;
    if (isPort) panel.appendChild(row(T('Link speed'), speed, speeds.length ? null : T('This port\'s driver does not let it be set.'), 'speed'));
    F.mtu = h('input', { type: 'number', min: 0, max: 9000, value: c.mtu || 0 });
    panel.appendChild(row('MTU', F.mtu, T('0: the interface\'s default.'), 'mtu'));
    if (f) panel.appendChild(row(T('MAC address'), h('span', st.mac || '-')));
    const vnic = h('input', { type: 'checkbox' });
    vnic.checked = d.vnic;
    if (first) panel.appendChild(row('VNIC', vnic, T('Automatically adds an alias for cameras in a different subnet.'), 'vnic'));
    el.appendChild(panel);
    const value = () => {
      const b = { dhcp: dhcp.checked, mtu: Number(F.mtu.value || 0) };
      if (isPort) b.speed = Number(speed.value);
      if (!dhcp.checked) for (const k of shown) b[k] = F[k].value.trim();
      return b;
    };
    const was = JSON.stringify(value()), ifDirty = () => JSON.stringify(value()) !== was || (!f && !!id.value);
    const vnicDirty = () => first && vnic.checked !== d.vnic;
    async function save() {
      const n = Number(id.value);
      if (f && !ifDirty() && !vnicDirty()) return;
      if (!f && (!Number.isInteger(n) || n < 1 || n > 4094)) { panel.querySelector('.row[data-path=vlan]').err(T('1 to 4094')); return; }
      const name = f ? f.interface : up.interface + '.' + n;
      if (!f && d.interfaces.some((x) => x.interface === name)) { panel.querySelector('.row[data-path=vlan]').err(T('Listed already')); return; }
      // A port's change may cut this page off: how it is made is asked.
      let how = 'force';
      if (isPort && ifDirty() && d.managed && !(how = await askApply(name))) return;
      // VNIC first, while this address still answers.
      if (vnicDirty()) {
        if (!await aliasesPut(d, null, null, vnic.checked)) return;
        d.vnic = vnic.checked;
        if (!ifDirty()) { again(); return; }
      }
      if (!d.managed) { VG.toast(T('Not changed: vigild does not manage this system'), 'bad'); return; }
      const b = value();
      const r = await VG.api('PUT', '/network/interfaces/' + name, Object.assign(isPort ? { confirm: how === 'check' } : {}, b));
      if (!r.ok && r.status !== 202) { showErrors(el, r); return; }
      if (!isPort) {
        const j = await VG.job(r.data.job);
        if (j.state !== 'done') { VG.toast(T('Not applied: {0}', T.m(j.message || j.state || '')), 'bad'); return; }
        VG.toast(T('Network settings changed'), 'ok');
        done(name);
        return;
      }
      // The web's port there: this page's own, else (a router's forward
      // in between) what the server listens on.
      let web = Number(location.port) || 80;
      if (location.hostname !== st.address) {
        const p = await VG.api('GET', '/network/ports');
        const m = p.ok && p.data.web && /:(\d+)$/.exec(p.data.web.listen || '');
        if (m) web = Number(m[1]);
      }
      moveShow({ job: r.data.job, within: r.data.confirm_within, token: r.data.token, want: b, ifname: name, dhcp: b.dhcp && !c.dhcp, port: web,
        to: !b.dhcp && b.address !== st.address ? b.address : null }, again);
    }
    const bar = saveBar(save, again);
    el.appendChild(bar);
    if (!f) nowRow(panel, bar, T('Add'), again);
    if (!f) id.focus();
    return { dirty: () => ifDirty() || vnicDirty() };
  }

  // Apply (undone unless the recorder is opened again): 'check'; without
  // checking: 'force'; Cancel: ''.
  function askApply(name) {
    return new Promise((res) => {
      const veil = h('div.veil');
      const end = (v) => { veil.remove(); document.removeEventListener('keydown', key); res(v); };
      const key = (e) => { if (e.key === 'Escape') end(''); };
      const btn = (cls, text, v) => h('button' + cls, { type: 'button', on: { click: () => end(v) } }, text);
      const ok = btn('.primary', T('Apply'), 'check');
      veil.appendChild(h('div.ask.win.netapply', { role: 'dialog', 'aria-modal': 'true' }, h('h3', T('Change {0}?', name)),
        h('p', T('Apply: the old settings come back after {0} s unless you open the recorder at its new address.', 120)),
        h('p', T('Apply without checking: the change stays, even if the recorder cannot be reached.')),
        h('div.acts', btn('', T('Cancel'), ''), btn('', T('Apply without checking'), 'force'), ok)));
      document.addEventListener('keydown', key);
      document.body.appendChild(veil);
      ok.focus();
    });
  }

  // Every IPv4 address ip listed at vigild's last look, the aliases marked.
  function addrsText(list) {
    if (!list) return null;
    return list.map((a) => a.address + (a.auto ? T(' (alias, auto: VNIC)') : a.alias ? ' (alias)' : '')).join(', ');
  }

  // An interface's state as the screen's Status section (ui_set_network.c).
  function netStatus(st) {
    if (!st) return null;
    const link = !st.present ? T('no such interface') : !st.up ? T('down') : st.link === false ? T('no cable')
      : st.speed ? T('up, {0} Mb/s {1}', st.speed, T.m(st.duplex || '')) : T('up');
    return kv([[T('Link'), link], [T('MAC address'), st.mac], [T('Address'), st.address ? st.address + (st.netmask ? ' / ' + st.netmask : '') : ''],
      st.addresses ? [T('Addresses in force'), addrsText(st.addresses)] : null, [T('Gateway'), st.gateway], ['DNS', (st.dns || []).join(', ')]]);
  }
  // Network > Wi-Fi, as the screen's: the adapter (its driver and the
  // firmware's profile), the interface's state, the network to join with
  // Scan.
  async function wifi(pane) {
    const d = await VG.get('/network/wifi');
    title(pane, T('Wi-Fi'), T('A USB Wi-Fi adapter: the network to join.'));
    const ads = d.adapters || [];
    if (!d.interface && !ads.length) {
      pane.appendChild(h('h4', T('No Wi-Fi adapter')));
      pane.appendChild(h('p.muted', T('No wireless interface and no USB Wi-Fi adapter this firmware has a driver for. Plug one in: it shows up here.')));
      return;
    }
    const ad = ads[0];
    if (ad) {
      pane.appendChild(h('h4', T('Adapter')));
      pane.appendChild(kv([[T('Device'), (ad.name || T('unnamed')) + ' (USB ' + ad.usb_id + ')'],
        [T('Driver'), ad.driver ? ad.driver + (ad.bound ? T(', loaded') : T(', not loaded yet')) : T('none in this firmware')],
        [T('Firmware profile'), ad.profile || T('none for it')], ['wlandev', d.profile || T('not set')]]));
      if (!ad.driver || !ad.profile) {
        pane.appendChild(h('p.st-warn', T('⚠ This firmware has no driver profile for this adapter (/etc/wireless/usb), so it cannot be used.')));
        return;
      }
      if (!d.interface) pane.appendChild(h('p.muted', T('No wireless interface yet: Save sets wlandev to the profile above, loads the driver the firmware\'s way and joins the network; the firmware starts it by itself at every boot from then on.')));
    }
    if (d.interface) { pane.appendChild(h('h4', T('Status'))); pane.appendChild(netStatus(d.status)); }
    pane.appendChild(h('h4', T('Network to join')));
    const ssid = h('input', { value: d.ssid || '', spellcheck: 'false', maxlength: 32 });
    const pw = h('input', { type: 'password', autocomplete: 'new-password', maxlength: 64 });
    const list = h('div.netlist');
    const scan = h('button', { type: 'button', disabled: !d.can_scan }, icon('search'), T(' Scan'));
    scan.onclick = async () => {
      list.textContent = '';
      list.appendChild(h('p.muted', T('Scanning...')));
      const r = await VG.api('GET', '/network/wifi/scan');
      list.textContent = '';
      if (!r.ok) { list.appendChild(h('p.st-bad', VG.why(r))); return; }
      const nets = r.data.networks || [];
      if (!nets.length) list.appendChild(h('p.muted', T('No networks found.')));
      for (const n of nets) list.appendChild(h('button', { type: 'button', on: { click: () => { ssid.value = n.ssid; } } },
        (n.secured ? '🔒 ' : '') + n.signal + ' dBm  ', h('b', n.ssid)));
    };
    const form = h('div.panel', row('SSID', h('div', h('div.acts', ssid, scan),
      d.can_scan ? null : h('div.help', d.interface ? T('Scanning needs iw, which this firmware does not have.') : T('Scanning works once the adapter\'s interface is up.')), list), null, 'ssid'),
      row(T('Password'), pw, d.password_set ? T('Set. Type a new one to change it; empty: an open network.') : T('Empty: an open network.'), 'password'));
    pane.appendChild(form);
    pane.appendChild(saveBar(async () => {
      if (ssid.value === (d.ssid || '') && !pw.value) return;
      const body = { ssid: ssid.value };
      if (pw.value) body.password = pw.value;
      const r = await VG.api('PUT', '/network/wifi', body);
      if (!r.ok && r.status !== 202) { showErrors(pane, r); return; }
      VG.toast(T('Saved'), 'ok');
    }, () => VG.route()));
  }


  // Network -> LTE, as the screen's (ui_set_network.c): each USB modem,
  // its driver and the firmware profile, Use this profile; the interface.
  async function ltePage(pane) {
    const d = await VG.get('/network/lte');
    title(pane, 'LTE', T('A USB LTE modem: the firmware starts it at boot from its profile (wlandev).'));
    const mods = d.modems || [];
    if (!d.interface && !mods.length) {
      pane.appendChild(h('h4', T('No modem found')));
      pane.appendChild(h('p.muted', T('No LTE modem\'s network interface (RNDIS, ECM, NCM or QMI) and no USB modem this firmware has a driver or a profile for. Plug one in: it shows up here.')));
      if (d.profile) pane.appendChild(kv([['wlandev', d.profile]]));
      return;
    }
    mods.forEach((m, k) => {
      if (!k) pane.appendChild(h('h4', T('Modem')));
      pane.appendChild(kv([[T('Device'), (m.name || T('unnamed')) + ' (USB ' + m.usb_id + ')'],
        [T('Driver'), m.driver ? m.driver + (m.bound ? T(', loaded') : T(', not loaded yet')) : T('none in this firmware')],
        [T('Firmware profile'), m.profile || T('none for it')]]));
      if (!m.profile) pane.appendChild(h('p.muted', T('No profile of /etc/wireless/modem names this modem: the firmware loads its driver only if the device\'s class matches (RNDIS, ECM, NCM).')));
      else if (m.profile === d.profile) pane.appendChild(h('p.st-ok', T('wlandev names this profile: the firmware starts the modem at boot.')));
      else {
        pane.appendChild(h('div.acts', h('button', { type: 'button', on: { click: async () => {
          const r = await VG.api('PUT', '/network/lte', { profile: m.profile });
          VG.toast(r.ok ? (r.data && r.data.message) || T('Saved: the modem starts at the next boot') : r.status === 409 ? T('Not changed: vigild does not manage this system') : VG.why(r), r.ok ? 'ok' : 'bad');
          if (r.ok) VG.route();
        } } }, T('Use this profile'))));
        pane.appendChild(h('p.muted', T('Sets wlandev; the modem starts at the next boot. Wi-Fi and the modem share wlandev: a Wi-Fi profile set there is replaced.')));
      }
    });
    if (d.interface) {
      pane.appendChild(h('h4', T('Interface')));
      const st = d.status || {};
      pane.appendChild(kv([[T('Interface'), d.interface], [T('Driver'), d.driver || '-'], ['wlandev', d.profile || '-'],
        [T('State'), st.up ? T('up {0}', st.address || '') : T('down')], st.addresses ? [T('Addresses in force'), addrsText(st.addresses)] : null]));
    }
  }

  // Network -> Ports: each server's port, in its own section.
  async function ports(pane) {
    title(pane, T('Ports'));
    const P = [['web', 'listen', T('Web server'), 'users', 'web', T('The zero channel: this screen in a browser (web.listen). 80 is HTTP\'s own port.')],
      ['api', 'listen', T('HTTP API'), 'users', 'api', T('The HTTP API (api.listen): apps, scripts, the API\'s event WebSocket.')],
      ['onvif_server', 'port', 'ONVIF', 'network', 'onvif', T('ONVIF for video management software and other recorders (onvif_server). 8899 is XM\'s ONVIF port; 80, ONVIF\'s usual one, is the web server\'s here.')],
      ['rtsp_server', 'port', 'RTSP', 'users', 'rtsp', T('The cameras\' streams to players, VMS and other recorders (rtsp_server). 554 is RTSP\'s own; RTP over UDP goes from a pair of ports from 6970 up.')],
      ['netip_server', 'port', 'NETIP', 'network', 'netip', T('XM\'s NETIP for CMS, VMS and XMEye (netip_server); 34567 is XM\'s. It also answers XM\'s search on UDP 34569.')]];
    const portOf = (v, k) => (k === 'listen' ? Number(String(v || '').replace(/^.*:/, '')) || 0 : Number(v) || 0);
    const withPort = (old, k, port) => (k === 'listen' ? (String(old).indexOf(':') >= 0 ? String(old).replace(/:[^:]*$/, ':') + port : String(port)) : port);
    const docs = {}, ins = {}, stateL = {}, port = {};
    pane.appendChild(h('h4', T('Servers')));
    const panel = h('div.panel');
    for (const [sec, k, label, perm, , help] of P) {
      const r = await VG.api('GET', '/config/' + sec);
      docs[sec] = r.ok ? r.data : null;
      port[sec] = docs[sec] ? portOf(docs[sec][k], k) : 0;
      ins[sec] = h('input', { type: 'number', min: 1, max: 65535, value: port[sec] || '', style: { width: '7em' } });
      ins[sec].disabled = !VG.can(perm) || !docs[sec] || !port[sec];
      stateL[sec] = h('div.help.warn');
      panel.appendChild(row(label, h('div', ins[sec], stateL[sec], docs[sec] && !port[sec] && k === 'listen'
        ? h('div.help', sec === 'web' ? T('Off: web.listen is empty (System -> Zero channel).') : T('Off: api.listen is empty (System -> HTTP API).')) : null), help, sec + '.' + k));
    }
    // NETIP's encryption, under its port.
    const enc = h('select', [['disable', T('Disable')], ['enable', T('Enable')], ['force', T('Force')]].map(([v, t]) => h('option', { value: v }, t)));
    if (docs.netip_server) enc.value = docs.netip_server.encryption;
    enc.disabled = !VG.can('network') || !docs.netip_server;
    panel.appendChild(row(T('NETIP encryption'), enc, T('Enable: clients that can encrypt do, the others connect as before. Force: only clients that encrypt. Video and sound are not encrypted.'), 'netip_server.encryption'));
    pane.appendChild(panel);
    if (!VG.can('users')) pane.appendChild(h('p.muted', T('Changing the web server\'s, the API\'s and RTSP\'s ports needs the users permission, as their sections (api, web, rtsp_server: who gets in) do.')));
    pane.appendChild(h('p.muted', T('Saved, a server moves to its new port at once; its open connections close (a browser showing the zero channel reconnects at the new address; ONVIF clients find the new port by WS-Discovery, XM\'s clients by their search). A port that cannot be had is refused, and said why.')));
    let t = null;
    const look = async () => {
      if (t && !pane.isConnected) { clearInterval(t); return; }
      const r = await VG.api('GET', '/network/ports');
      if (!r.ok) return;
      for (const [sec, , , , key] of P) {
        const x = r.data[key];
        if (!x) continue;
        // On its port it says nothing: the field has the port.
        stateL[sec].textContent = !x.listening ? T('Not listening{0}', x.why ? ': ' + x.why : '') : x.why ? T('Listening on {0}; {1}', x.listen, x.why) : '';
      }
    };
    look();
    t = setInterval(look, 1000);
    pane.appendChild(saveBar(async () => {
      const want = {};
      for (const [sec] of P) want[sec] = port[sec] ? Number(ins[sec].value) || 0 : 0;
      for (let a = 0; a < P.length; ++a) for (let b = 0; b < a; ++b) {
        const x = P[a][0], y = P[b][0];
        if (want[x] && want[x] === want[y]) { VG.toast(T('{0} and {1} cannot both be on port {2}', P[b][2], P[a][2], want[x]), 'bad'); return; }
      }
      // The order, planned before anything is sent: a server goes once no
      // other holds its new port any more. Two that would trade ports wait
      // on each other: a free port in between, as the screen says. This
      // page's own moves last (the page goes with it), so another that
      // wants its port now is refused, not half saved.
      const plan = [], cur = Object.assign({}, port);
      let left = P.filter(([sec]) => want[sec] !== port[sec] && sec !== 'web');
      while (left.length) {
        const p = left.find(([sec]) => !P.some(([o]) => o !== sec && cur[o] === want[sec]));
        if (!p) {
          const [a] = left, holder = P.find(([o]) => o !== a[0] && cur[o] === want[a[0]]);
          VG.toast(holder && holder[0] === 'web' ? T('{0} wants the web server\'s port: move the web server first and save, then {1}', a[2], a[2])
            : T('Not saved: swapping two ports takes a free port in between'), 'bad');
          return;
        }
        plan.push(p);
        cur[p[0]] = want[p[0]];
        left = left.filter((x) => x !== p);
      }
      if (docs.netip_server && enc.value !== docs.netip_server.encryption) {
        const r = await VG.api('PUT', '/config/netip_server', Object.assign({}, docs.netip_server, { encryption: enc.value }));
        if (!r.ok) { VG.toast(T('{0} encryption not saved: {1}', 'NETIP', VG.why(r)), 'bad'); showErrors(pane, r); return; }
        docs.netip_server = r.data;
      }
      for (const [sec, k, label] of plan) {
        const r = await VG.api('PUT', '/config/' + sec, Object.assign({}, docs[sec], { [k]: withPort(docs[sec][k], k, want[sec]) }));
        if (!r.ok) { VG.toast(T('{0} port not saved: {1}', label, VG.why(r)), 'bad'); showErrors(pane, r); return; }
        docs[sec] = r.data;
        port[sec] = want[sec];
      }
      if (want.web && want.web !== port.web) {
        const r = await VG.api('PUT', '/config/web', Object.assign({}, docs.web, { listen: withPort(docs.web.listen, 'listen', want.web) }));
        if (!r.ok) { VG.toast(T('Web server port not saved: {0}', VG.why(r)), 'bad'); return; }
        location.href = location.protocol + '//' + location.hostname + ':' + want.web + '/';
        return;
      }
      VG.toast(T('Ports saved'), 'ok');
      look();
    }, () => VG.route()));
  }

  async function serviceState(pane, key) {
    const r = await VG.api('GET', '/network/services');
    const s = r.ok && r.data[key];
    // what sends anything (DDNS, mail, Telegram) goes through curl
    if (r.ok && r.data.curl === false && ['ddns', 'smtp', 'telegram'].includes(key)) pane.appendChild(h('p.st-warn', T('This firmware has no curl: nothing can be sent.')));
    if (s && 'last' in s) pane.appendChild(kv([[T('Last'), fmtTime(s.last) + (s.last ? (s.ok ? ', OK' : T(', failed')) : '')], [T('Result'), s.result]]));
    else if (s && s.note) pane.appendChild(h('p.muted', s.note));
  }

  // Webhooks (hooks[]): a row each with its last request (GET
  // /network/services), Edit in a form under the list, Test, Remove asked
  // first; the alarm rules pick a hook by name (on the recorder's Alarm page).
  async function hooksPage(pane) {
    const s = (await sections()).hooks;
    let items = await VG.get('/config/hooks');
    title(pane, T('Webhooks'), s.help);
    const list = h('div.scroll'), editor = h('div');
    const add = h('button', { type: 'button', on: { click: () => edit(items.length) } }, icon('plus'), T(' Add webhook'));
    pane.appendChild(list);
    pane.appendChild(h('div.acts', add));
    pane.appendChild(editor);
    async function draw() {
      const r = await VG.api('GET', '/network/services');
      const st = (r.ok && r.data.hooks) || [];
      list.textContent = '';
      if (r.ok && r.data.curl === false) list.appendChild(h('p.lv-warning', T('This firmware has no curl: nothing can be sent.')));
      if (!items.length) { list.appendChild(h('p.muted', T('No webhook yet: Add one, then pick it in an alarm rule (Events > Camera events on the recorder).'))); return; }
      list.appendChild(h('table.t', h('thead', h('tr', [T('Name'), 'URL', T('Last request'), ''].map((x) => h('th', x)))),
        h('tbody', items.map((it, i) => {
          const x = st.find((y) => y.name === it.name) || {};
          const last = !it.enabled ? h('span.muted', T('off')) : !x.last ? h('span.muted', T('none yet'))
            : h('span', { class: x.ok ? 'lv-good' : 'lv-failing' }, fmtTime(x.last) + ', ' + (x.result || (x.ok ? T('ok') : T('failed'))));
          return h('tr', { dataset: { hook: it.name } }, h('td', { class: it.enabled ? '' : 'muted' }, it.name), h('td.muted', it.url), h('td', last),
            h('td', h('button', { type: 'button', on: { click: () => edit(i) } }, T('Edit')), ' ',
              h('button', { type: 'button', on: { click: () => test(it.name) } }, T('Test')), ' ',
              h('button', { type: 'button', on: { click: () => remove(i) } }, T('Remove'))));
        }))));
    }
    function edit(i) {
      editor.textContent = '';
      const fresh = i >= items.length;
      const doc = fresh ? Object.fromEntries(s.fields.map((f) => [f.key, f.default])) : items[i];
      const f = objForm(s, doc);
      editor.appendChild(h('h4', fresh ? T('New webhook') : T('Webhook {0}', doc.name)));
      editor.appendChild(f.el);
      editor.appendChild(saveBar(async () => {
        const next = items.slice();
        next[i] = f.collect();
        const r = await VG.api('PUT', '/config/hooks', next);
        if (!r.ok) {
          // The errors' paths name the item: hooks[i].url is the form's hooks[].url.
          showErrors(editor, r);
          return;
        }
        items = r.data;
        editor.textContent = '';
        VG.toast(T('Saved'), 'ok');
        draw();
      }, () => { editor.textContent = ''; }));
      editor.scrollIntoView && editor.scrollIntoView({ block: 'nearest' });
    }
    async function remove(i) {
      const ok = await VG.ask({ title: T('Remove the webhook {0}?', items[i].name), yes: T('Remove'),
        body: h('p', T('An alarm rule that sends to it must be changed first.')) });
      if (!ok) return;
      const next = items.slice();
      next.splice(i, 1);
      const r = await VG.api('PUT', '/config/hooks', next);
      if (!r.ok) { showErrors(pane, r); return; }
      items = r.data;
      editor.textContent = '';
      draw();
    }
    async function test(name) {
      const r = await VG.api('POST', '/network/hooks/' + encodeURIComponent(name) + '/test');
      if (!r.ok && r.status !== 202) { VG.toast(VG.why(r), 'bad'); return; }
      if (r.data && r.data.job) {
        const j = await VG.job(r.data.job);
        VG.toast(name + ': ' + (j.message || j.state), j.state === 'done' ? 'ok' : 'bad');
      }
      draw();
    }
    await draw();
    const t = setInterval(draw, 5000);
    return () => clearInterval(t);
  }

  // LLDP: where this recorder is announced and the neighbours heard (GET
  // /network/lldp), under the form.
  // This recorder's announcements and the neighbours heard, every 2 s as
  // on the screen (the timer ends with the page).
  async function lldpState(pane) {
    const box = h('div');
    pane.appendChild(box);
    const draw = async () => {
      const r = await VG.api('GET', '/network/lldp');
      if (!r.ok || !box.isConnected) return;
      const d = r.data;
      box.textContent = '';
      box.appendChild(h('h4', T('This recorder')));
      box.appendChild(kv(!d.enabled ? [['LLDP', T('off: nothing is announced')]]
        : d.interfaces.length ? d.interfaces.map((x) => [x.name, x.sending ? 'announced' : (x.error || 'starting')])
          : [['LLDP', T('no interface to announce on')]]));
      box.appendChild(h('h4', T('Neighbours')));
      if (!d.neighbors.length) { box.appendChild(h('p.muted', d.enabled ? T('No neighbour heard yet.') : T('LLDP is off.'))); return; }
      const port = (n) => n.port_id + (n.vlan ? T(', VLAN {0}', n.vlan) : '');
      box.appendChild(h('div.scroll', h('table.t',
        h('thead', h('tr', [T('Interface'), T('Neighbour'), T('Port'), T('Address'), T('Is')].map((x) => h('th', x)))),
        h('tbody', d.neighbors.map((n) => h('tr',
          h('td', n.interface), h('td', n.system_name || n.chassis_id), h('td', port(n)),
          h('td', n.management_address || '—'), h('td', n.enabled_capabilities || n.capabilities)))))));
    };
    await draw();
    const t = setInterval(() => { if (!box.isConnected) clearInterval(t); else draw(); }, 2000);
  }


  // Network > QoS, as the screen's (ui_set_network.c): the type, then the
  // four classes' DSCP with their names, editable for Custom only.
  const dscpName = (v) => {
    if (v % 8 === 0 && v >= 0 && v <= 56) return [T('CS0 (best effort)'), 'CS1', 'CS2', 'CS3', 'CS4', 'CS5', 'CS6', 'CS7'][v / 8];
    if (v >= 10 && v <= 38 && v % 2 === 0 && v % 8 !== 0 && v % 8 <= 6) return ['AF11', 'AF12', 'AF13', 'AF21', 'AF22', 'AF23', 'AF31', 'AF32', 'AF33', 'AF41', 'AF42', 'AF43'][(Math.floor(v / 8) - 1) * 3 + (v % 8) / 2 - 1];
    return v === 46 ? 'EF' : v === 44 ? 'VOICE-ADMIT' : v === 1 ? T('LE (lower effort)') : '';
  };
  async function qosPage(pane) {
    const s = (await sections()).qos;
    let doc = await VG.get('/config/qos');
    const def = {};
    for (const f of s.fields) def[f.key] = f.default;
    const CLS = [['video', T('Video'), T('The zero channel\'s picture (the web server\'s WebSocket), the NETIP server\'s live streams.')],
      ['management', T('Management'), T('The HTTP API, the web pages and logins, the ONVIF service and WS-Discovery, the NETIP server\'s requests and search answers, DDNS, camera searches.')],
      ['camera', T('Cameras'), T('vigild\'s connections to cameras: RTSP and NETIP control, and the ACKs of the video they send.')],
      ['alarm', T('Alarms and events'), T('The API\'s event WebSocket, the alarm center\'s POSTs and the mails.')]];
    const type = h('select', [['off', T('Off')], ['standard', T('Standard (RFC 4594)')], ['custom', T('Custom')]].map(([v, t]) => h('option', { value: v }, t)));
    pane.appendChild(h('h4', T('QoS (DSCP marking)')));
    pane.appendChild(h('div.panel', row(T('QoS type'), type, T('Marks the packets vigild sends with a DSCP class, for switches and routers that queue by it.'), 'qos.type')));
    const offNote = h('p.muted', T('Nothing is marked: every packet goes with DSCP 0 (best effort).'));
    const clsHead = h('h4', T('DSCP per traffic class')), clsBox = h('div.panel');
    const nums = {};
    for (const [k, label, help] of CLS) {
      const n = h('input', { type: 'number', min: 0, max: 63, style: { width: '5em' } }), nm = h('span.muted');
      n.oninput = () => { nm.textContent = ' ' + dscpName(Number(n.value)); };
      nums[k] = [n, nm];
      clsBox.appendChild(row(label, h('span', n, nm), help, 'qos.' + k));
    }
    pane.append(offNote, clsHead, clsBox, h('p.muted', T('Applied at once to new connections, to the cameras\' sessions and to open WebSockets; an open web page or API connection keeps its old mark until it reconnects. Only vigild\'s own packets are marked, not other programs\' (sshd, ntpd).')));
    const show = () => {
      const t = type.value;
      offNote.hidden = t !== 'off';
      clsHead.hidden = clsBox.hidden = t === 'off';
      for (const [k] of CLS) {
        const v = t === 'standard' ? def[k] : doc[k];
        nums[k][0].value = v;
        nums[k][0].disabled = t !== 'custom';
        nums[k][1].textContent = ' ' + dscpName(Number(v));
      }
    };
    type.value = doc.type;
    type.onchange = show;
    show();
    pane.appendChild(saveBar(async () => {
      // Only Custom takes the numbers: the others keep the stored ones for
      // when it is chosen again.
      const body = Object.assign({}, doc, { type: type.value });
      if (type.value === 'custom') for (const [k] of CLS) body[k] = Number(nums[k][0].value);
      const r = await VG.api('PUT', '/config/qos', body);
      if (!r.ok) { showErrors(pane, r); return; }
      doc = r.data;
      VG.toast(T('Saved'), 'ok');
    }, () => VG.route()));
  }

  // ---- Storage -------------------------------------------------------------------------
  // P2P: the Camex networks joined (GET /network/p2p) with their clients'
  // state; Add and Edit open the network's form (POST, PUT
  // /network/p2p/<name>), Remove asks first (DELETE).
  async function p2pPage(pane) {
    const s = (await sections()).p2p;
    title(pane, 'P2P', T('Camex networks this recorder joins: its web page and cameras are then reached through the network\'s tunnel.'));
    const note = h('div'), box = h('div.scroll'), editor = h('div'), add = h('button', { type: 'button' }, icon('plus'), T(' Add'));
    pane.appendChild(note);
    pane.appendChild(box);
    pane.appendChild(h('div.acts', add));
    pane.appendChild(editor);
    let timer;
    const where = (x) => x.server + (x.port !== 5800 ? ':' + x.port : '');
    function state(x) {
      const st = x.status || {};
      if (!x.enabled || st.state === 'off') return h('span', h('span.dot.none'), T('off'));
      if (st.state === 'connected') return h('span', h('span.dot.ok'), T('connected, {0} {1}', st.interface, st.address));
      if (st.state === 'error') return h('span', h('span.dot.bad'), (st.retry_in ? T('again in {0} s: ', st.retry_in) : '') + st.message + (st.restarts ? T('; restarts: {0}', st.restarts) : ''));
      if (st.state === 'unavailable') return h('span', h('span.dot.bad'), st.message || T('not available'));
      return h('span', h('span.dot.none'), T('connecting...') + (st.message ? ' ' + st.message : '') + (st.restarts ? T('; restarts: {0}', st.restarts) : ''));
    }
    function peers(x) {
      const p = (x.status && x.status.peers) || [];
      return p.map((q) => q.id + (q.path === 'direct' ? ' (direct)' : T(' (via server)'))).join(', ');
    }
    async function draw() {
      const r = await VG.api('GET', '/network/p2p');
      if (!r.ok) { box.textContent = VG.why(r); return; }
      note.textContent = '';
      if (!r.data.available) note.appendChild(h('p.err', T('P2P is not available on this image: it has no camex.')));
      else if (!r.data.managed) note.appendChild(h('p.err', T('vigild does not manage this system: nothing is started.')));
      box.textContent = '';
      if (!r.data.networks.length) { box.appendChild(h('p.muted', T('No networks yet.'))); return; }
      box.appendChild(h('table.t', h('thead', h('tr', [T('Name'), T('Server'), T('State'), T('Client ID'), T('Peers'), ''].map((x) => h('th', x)))),
        h('tbody', r.data.networks.map((x) => h('tr', h('td', x.name), h('td', where(x)), h('td', state(x)),
          h('td', (x.status && x.status.client_id) || x.client_id || ''), h('td', peers(x)), h('td',
            h('button', { type: 'button', on: { click: () => edit(x) } }, T('Edit')), ' ',
            h('button.danger', { type: 'button', on: { click: () => remove(x) } }, T('Remove'))))))));
    }
    function edit(x) {
      editor.textContent = '';
      const doc = {};
      for (const f of s.fields) doc[f.key] = x ? x[f.key] : f.default;
      const f = objForm(s, doc, null, ['options']);         // as the screen's window: options are the file's and the API's
      for (const r of f.el.querySelectorAll('.row')) r.dataset.path = r.dataset.path.replace(/^p2p\[\]\./, '');
      editor.appendChild(h('h4', x ? T('Edit {0}', x.name) : T('Add network')));
      editor.appendChild(f.el);
      editor.appendChild(h('div.acts', h('button.primary', { type: 'button', on: { click: async () => {
        const v = f.own();
        const r = x ? await VG.api('PUT', '/network/p2p/' + encodeURIComponent(x.name), v) : await VG.api('POST', '/network/p2p', v);
        if (!r.ok) { showErrors(editor, r); return; }
        editor.textContent = '';
        VG.toast(T('Saved'), 'ok');
        draw();
      } } }, T('Save')), h('button', { type: 'button', on: { click: () => { editor.textContent = ''; } } }, T('Cancel'))));
      editor.scrollIntoView({ behavior: 'smooth', block: 'nearest' });
    }
    async function remove(x) {
      if (!confirm(T('Remove {0}? Its client stops.', x.name))) return;
      const r = await VG.api('DELETE', '/network/p2p/' + encodeURIComponent(x.name));
      if (!r.ok) { VG.toast(VG.why(r), 'bad'); return; }
      VG.toast(T('Removed'), 'ok');
      draw();
    }
    add.onclick = () => edit(null);
    await draw();
    timer = setInterval(() => { if (pane.isConnected) draw(); else clearInterval(timer); }, 3000);
    return () => clearInterval(timer);
  }

  // RTMP: the cameras' streams pushed to RTMP servers (the rtmp_push
  // section, GET /network/rtmp for their states), as the screen's
  // Network > RTMP: a row each with its state, the details under it, Add
  // and Edit in a form (every channel in its list, the key kept as *** when
  // not typed over), Remove asks first. The list is saved whole.
  async function rtmpPage(pane) {
    const s = (await sections()).rtmp_push;
    title(pane, 'RTMP', T('The cameras\' streams to YouTube, Twitch or a media server, as the cameras send them. Each takes the upload\'s bandwidth of its stream.'));
    const note = h('div'), box = h('div.scroll'), editor = h('div'), add = h('button', { type: 'button' }, icon('plus'), T(' Add'));
    pane.appendChild(note);
    pane.appendChild(box);
    pane.appendChild(h('div.acts', add));
    pane.appendChild(editor);
    const AUDIO = [['camera', T('The camera\'s (AAC)')], ['silent', T('Silence')], ['off', T('None')]];
    let list = [], timer, nch = 1, names = [];
    const chText = (c) => VG.chanName(c, names[c - 1]);
    const sent = (b) => (b >= 1e9 ? T('{0} GB', (b / 1e9).toFixed(1)) : b >= 1e6 ? T('{0} MB', (b / 1e6).toFixed(1)) : T('{0} KB', Math.round(b / 1e3)));
    function state(x, st) {
      if (!x.enabled || !st || st.state === 'off') return h('span', h('span.dot.none'), T('off'));
      if (st.state === 'live') return h('span', h('span.dot.ok'), T('live, {0} kbit/s', st.kbps));
      if (st.state === 'error') return h('span', h('span.dot.bad'), (st.retry_in ? T('again in {0} s: ', st.retry_in) : '') + st.message);
      if (st.state === 'waiting') return h('span', h('span.dot.none'), st.message || T('waiting for the camera'));
      return h('span', h('span.dot.none'), T('connecting...'));
    }
    function details(x, st) {
      const l = [T('Server: {0}', (st && st.server) || x.url)];
      if (st && st.state === 'live') {
        l.push(T('{0}, sound: {1}   Sent {2} in {3} min', st.video, st.audio, sent(st.bytes), Math.floor(st.live_s / 60)));
        if (st.dropped) l.push(T('{0} frames dropped: the network takes the stream more slowly than the camera sends it', st.dropped));
      }
      if (st && st.reconnects) l.push(T('Connected again: {0}', st.reconnects));
      return h('div.help', l.map((t) => h('div', t)));
    }
    async function load() {
      const [c, cams, st] = await Promise.all([VG.api('GET', '/config/rtmp_push'), VG.api('GET', '/config/cameras'), VG.api('GET', '/status')]);
      if (!c.ok) { box.textContent = VG.why(c); return false; }
      list = c.data;
      names = cams.ok ? cams.data.map((x) => x.name || '') : [];
      // every channel, as the screen's list and the camera pages count them
      nch = Math.max(1, names.length, st.ok ? ((st.data.platform && st.data.platform.max_channels) || 0) : 0,
        st.ok && st.data.channels ? st.data.channels.length : 0);
      return true;
    }
    async function draw() {
      const r = await VG.api('GET', '/network/rtmp');
      const sts = r.ok ? r.data.push : [];
      note.textContent = '';
      if (r.ok && (!r.data.tls || !r.data.aac_encoder))
        note.appendChild(h('p.st-warn', T('⚠ This build has {0}.', [!r.data.tls ? T('no rtmps://') : '', !r.data.aac_encoder ? T('no AAC encoder: a camera\'s G.711 goes as silence') : ''].filter(Boolean).join(' and '))));
      box.textContent = '';
      if (!list.length) { box.appendChild(h('p.muted', T('No pushes yet.'))); return; }
      box.appendChild(h('table.t', h('thead', h('tr', [T('Name'), T('Channel'), T('State'), ''].map((x) => h('th', x)))),
        h('tbody', list.flatMap((x, i) => {
          const st = sts.find((q) => q.name === x.name);
          return [h('tr', h('td', x.name), h('td', chText(x.channel) + (x.stream === 'sub' ? ' ' + T('sub') : '')), h('td', state(x, st)), h('td',
            h('button', { type: 'button', on: { click: () => edit(i) } }, T('Edit')), ' ',
            h('button.danger', { type: 'button', on: { click: () => remove(i) } }, T('Remove')))),
          h('tr', h('td', { colSpan: 4 }, details(x, st)))];
        }))));
    }
    async function save(next) {
      const r = await VG.api('PUT', '/config/rtmp_push', next);
      if (!r.ok) return r;
      await load();
      await draw();
      return r;
    }
    function edit(i) {
      editor.textContent = '';
      const x = i >= 0 ? list[i] : null, def = {};
      for (const f of s.fields) def[f.key] = f.default;
      const v = Object.assign({}, def, x || {});
      const name = h('input', { value: v.name || '', maxlength: 23, placeholder: T('youtube'), spellcheck: 'false' });
      const ch = h('select', Array.from({ length: nch }, (_, k) => h('option', { value: String(k + 1) }, chText(k + 1))));
      ch.value = String(v.channel || 1);
      const stream = h('select', [['main', T('Main')], ['sub', T('Sub')]].map(([a, t]) => h('option', { value: a }, t)));
      stream.value = v.stream || 'main';
      const url = h('input', { value: v.url || '', placeholder: 'rtmp://a.rtmp.youtube.com/live2', spellcheck: 'false' });
      const key = h('input', { type: 'password', autocomplete: 'new-password', value: v.key || '', placeholder: T('the service\'s stream key') });
      const audio = h('select', AUDIO.map(([a, t]) => h('option', { value: a }, t)));
      audio.value = v.audio || 'camera';
      const en = h('input', { type: 'checkbox' });
      en.checked = x ? !!v.enabled : true;
      const help = (k) => (s.fields.find((f) => f.key === k) || {}).help;
      editor.appendChild(h('h4', x ? T('Edit push') : T('Add push')));
      editor.appendChild(h('div.panel', row(T('Name'), name, help('name'), 'rtmp_push.name'), row(T('Channel'), ch, help('channel'), 'rtmp_push.channel'),
        row(T('Stream'), stream, help('stream'), 'rtmp_push.stream'), row(T('Server'), url, help('url'), 'rtmp_push.url'),
        row(T('Stream key'), key, help('key'), 'rtmp_push.key'), row(T('Sound'), audio, help('audio'), 'rtmp_push.audio'),
        row(T('Enabled'), en, null, 'rtmp_push.enabled')));
      const err = h('div');
      editor.appendChild(err);
      editor.appendChild(h('div.acts', h('button.primary', { type: 'button', on: { click: async () => {
        const e = { name: name.value.trim(), enabled: en.checked, channel: Number(ch.value), stream: stream.value, url: url.value.trim(), key: key.value, audio: audio.value };
        const next = list.map((q) => Object.assign({}, q));
        if (x) next[i] = e; else next.push(e);
        const r = await save(next);
        if (!r.ok) { showErrors(err, r); return; }
        editor.textContent = '';
        VG.toast(T('Saved'), 'ok');
      } } }, T('Save')), h('button', { type: 'button', on: { click: () => { editor.textContent = ''; } } }, T('Cancel'))));
      editor.scrollIntoView({ behavior: 'smooth', block: 'nearest' });
    }
    async function remove(i) {
      if (!confirm(T('Remove {0}? Its stream stops.', list[i].name))) return;
      const r = await save(list.filter((_, k) => k !== i));
      if (!r.ok) { VG.toast(VG.why(r), 'bad'); return; }
      VG.toast(T('Removed'), 'ok');
    }
    add.onclick = () => {
      if (list.length >= 8) { VG.toast(T('At most 8 pushes'), 'bad'); return; }
      edit(-1);
    };
    if (await load()) await draw();
    timer = setInterval(() => { if (pane.isConnected) draw(); else clearInterval(timer); }, 3000);
    return () => clearInterval(timer);
  }

  // Plugins (GET /plugins; docs/plugins.md), as the screen's Network >
  // Plugins: a list, each with its switch and state, and behind a name its
  // page: its own settings and states as it describes them, who is connected.
  // A QR code from its rows of 0 and 1, dark on white whatever the theme, with the margin a reader needs.
  // `side`: about how wide, in CSS pixels; whole device pixels a module, so that its edges are sharp.
  function qrCanvas(rows, side) {
    const n = rows.length + 8, dpr = window.devicePixelRatio || 1, px = Math.max(2, Math.floor(side * dpr / n)), c = h('canvas', { width: n * px, height: n * px });
    const g = c.getContext('2d');
    g.fillStyle = '#fff';
    g.fillRect(0, 0, n * px, n * px);
    g.fillStyle = '#000';
    rows.forEach((r, y) => { for (let x = 0; x < r.length; ++x) if (r[x] === '1') g.fillRect((x + 4) * px, (y + 4) * px, px, px); });
    c.style.width = c.style.height = n * px / dpr + 'px';
    return c;
  }

  // A click opens it large, for a phone's camera; any click or Escape closes it.
  function drawQr(box, rows) {
    box.textContent = '';
    if (!rows || !rows.length) return;
    box.appendChild(h('button.qrbtn', { type: 'button', title: T('Enlarge'), 'aria-label': T('Enlarge'), on: { click: () => {
      const veil = h('div.veil', qrCanvas(rows, Math.min(640, window.innerWidth * 0.94, window.innerHeight * 0.94)));
      const end = () => { veil.remove(); document.removeEventListener('keydown', key); };
      const key = (e) => { if (e.key === 'Escape') end(); };
      veil.onclick = end;
      document.addEventListener('keydown', key);
      document.body.appendChild(veil);
    } } }, qrCanvas(rows, 200)));
  }

  // How plugin `x` does, a dot and words.
  function plugState(x) {
    const S = { off: ['none', T('off')], missing: ['bad', T('not installed')], starting: ['none', T('starting...')], offline: ['bad', T('offline')], online: ['ok', T('online')], error: ['bad', T('error')] };
    const [dot, text] = S[x ? x.state : 'missing'];
    return h('span', h('span.dot.' + dot), text + (x && x.message ? ': ' + x.message : '') + (x && x.retry_in ? ' ' + T('(again in {0} s)', x.retry_in) : ''));
  }
  const switchBox = (v) => { const el = h('input.switch', { type: 'checkbox' }); el.checked = !!v; return el; };
  const PLUGS = '#/settings/network/plugins';

  // The list; its switches at once, as there is nothing else to save there.
  function pluginList(pane, load, d) {
    const box = pane.appendChild(h('div.panel.plugs'));
    let ids = '', at = {};
    const draw = (n) => {
      const now = n.plugins.map((p) => [p.id, p.name, p.version, p.about].join('\n')).join('\n');
      if (now !== ids || !now) {
        ids = now;
        at = {};
        box.textContent = '';
        if (!now) box.appendChild(h('p.muted', T('No plugins.')));
        for (const p of n.plugins) {
          const sw = switchBox(p.enabled), st = h('span.st');
          sw.setAttribute('aria-label', p.name);
          sw.onchange = async () => {
            const r = await VG.api('PUT', '/plugins/' + p.id, { enabled: sw.checked });
            if (!r.ok) { sw.checked = !sw.checked; VG.toast(VG.why(r), 'bad'); return; }
            draw(await load());
          };
          at[p.id] = { sw, st };
          box.appendChild(h('div.plug', h('a', { href: PLUGS + '/' + p.id },
            h('b', p.name, p.version ? h('span.muted', ' (v' + p.version + ')') : null, icon('next')), p.about ? h('span.help', p.about) : null), st, sw));
        }
      }
      for (const p of n.plugins) { const x = at[p.id]; x.st.replaceChildren(plugState(p)); if (document.activeElement !== x.sw) x.sw.checked = p.enabled; }
    };
    draw(d);
    return draw;
  }

  async function pluginsPage(pane, args) {
    const load = () => VG.get('/plugins?lang=' + T.lang);
    const d = await load();
    const p = args[0] && d.plugins.find((x) => x.id === args[0]);
    const draw = p ? pluginPage(pane, load, d, p) : pluginList(pane, load, d);
    const timer = setInterval(async () => {
      if (!pane.isConnected) { clearInterval(timer); return; }
      const r = await VG.api('GET', '/plugins?lang=' + T.lang);
      if (r.ok) draw(r.data);
    }, 3000);
    return () => clearInterval(timer);
  }

  function pluginPage(pane, load, d, p) {
    // The header leads back to the list, and names the plugin.
    const head = pane.closest('.set') && pane.closest('.set').querySelector('.shead');
    if (head) {
      head.querySelector('.back').href = PLUGS;
      head.querySelector('h1').classList.add('deep');
      head.querySelector('h1').append(icon('next'), h('span', { title: p.name }, p.name));
    }
    const state = h('div.st'), rows = {}, get = {}, shows = {};
    // A QR code, what one comes to the page for, goes first, its text under its middle; under them what is wrong, when something is (the list says how it does).
    const qr = p.fields.find((f) => f.type === 'qr'), pic = h('div.qr'), idText = h('b');
    const main = h('div.panel', qr ? h('div.qrbox', h('div.code', pic, idText), state)
      : h('div.row.ro', h('label', T('State')), h('div.ctl', state, p.about ? h('span.help', p.about) : null)));
    let into = main;
    pane.appendChild(main);
    for (const f of p.fields) {
      let el;
      if (f.type === 'qr') continue;
      if (f.type === 'block') {
        pane.appendChild(h('h4', f.label));
        pane.appendChild(into = h('div.panel'));
        continue;
      }
      if (f.type === 'state') {
        el = shows[f.key] = h('span', f.value || '—');
        rows[f.key] = h('div.row.ro', h('label', f.label), h('div.ctl', el));
      } else if (f.type === 'button') {
        el = h('button', { type: 'button', on: { click: async () => {
          const r = await VG.api('POST', '/plugins/' + p.id + '/button', { key: f.key });
          VG.toast(r.ok ? T('Sent') : VG.why(r), r.ok ? 'ok' : 'bad');
        } } }, f.label);
        rows[f.key] = row('', el, f.hint);
        shows[f.key] = el;
      } else {
        if (f.type === 'bool') { el = switchBox(f.value); get[f.key] = () => el.checked; }
        else if (f.type === 'list') { el = h('select', f.options.map((o) => h('option', { value: o.value }, o.label))); el.value = f.value; get[f.key] = () => el.value; }
        else if (f.type === 'number') { el = h('input', { type: 'number', min: f.min, max: f.max, value: f.value, placeholder: f.placeholder || '' }); get[f.key] = () => (el.value === '' && f.placeholder ? '' : Number(el.value)); }
        else { el = h('input', { type: f.type === 'password' ? 'password' : 'text', maxlength: f.max, value: f.value, placeholder: f.placeholder || '', autocomplete: 'new-password', spellcheck: 'false' }); get[f.key] = () => el.value; }
        rows[f.key] = row(f.label, el, f.hint, f.key);
      }
      into.appendChild(rows[f.key]);
    }
    const hide = () => { for (const f of p.fields) if (f.show_if && get[f.show_if] && rows[f.key]) rows[f.key].classList.toggle('hidden', !get[f.show_if]()); };
    pane.addEventListener('change', hide);
    hide();
    let who = null;
    if (p.clients) {
      who = h('div.scroll');
      pane.appendChild(h('h4', T('Connected')));
      pane.appendChild(who);
    }
    const now = () => { const o = { settings: {} }; for (const k in get) o.settings[k] = get[k](); return o; };
    let was = JSON.stringify(now());
    pane.vgDirty = () => JSON.stringify(now()) !== was;
    pane.appendChild(saveBar(async () => {
      const r = await VG.api('PUT', '/plugins/' + p.id, now());
      if (!r.ok) { showErrors(pane, r); return; }
      was = JSON.stringify(now());
      for (const x of pane.querySelectorAll('.row')) if (x.err) x.err('');
      VG.toast(T('Saved'), 'ok');
      draw(await load());
    }, () => VG.route()));
    function draw(n) {
      const x = n.plugins.find((q) => q.id === p.id);
      state.replaceChildren(plugState(x));
      state.classList.toggle('hidden', !!qr && !!x && !x.message && x.state !== 'error' && x.state !== 'missing');
      for (const f of x ? x.fields : []) {
        if (f.type === 'qr' && f === x.fields.find((q) => q.type === 'qr') && idText.textContent !== (f.value || '—')) {
          idText.textContent = f.value || '—';
          drawQr(pic, f.qr);
        }
        if (!shows[f.key]) continue;            // come since the page was opened: there the next time
        if (f.type === 'state') shows[f.key].textContent = f.value || '—';
        if (f.type === 'button') shows[f.key].disabled = !x.pid;
      }
      if (!who) return;
      who.textContent = '';
      if (!n.clients.length) { who.appendChild(h('p.muted', T('Nobody.'))); return; }
      who.appendChild(h('table.t', h('thead', h('tr', [T('User'), T('Address'), T('Streams')].map((t) => h('th', t)))),
        h('tbody', n.clients.map((c) => h('tr', h('td', c.user), h('td', c.from), h('td', String(c.streams)))))));
    }
    draw(d);
    return draw;
  }

  // ---- the list (settings.js's S: the group, id, title, permission, page, order, icon) ----
  S('network', 'ethernet', T('Ethernet'), 'network', ethernet, 10, 'network');
  S('network', 'wifi', T('Wi-Fi'), 'network', wifi, 20, 'wifi');
  S('network', 'lte', 'LTE', 'network', ltePage, 25, 'antenna');
  S('network', 'ports', T('Ports'), 'network', ports, 30, 'plug');
  S('network', 'ddns', 'DDNS', 'network', sectionPage('ddns', { after: (p) => serviceState(p, 'ddns'), action: serviceAction('/network/ddns/update', T('Update now')) }), 40, 'www');
  S('network', 'upnp', T('UPnP'), 'network', sectionPage('upnp', { after: (p) => serviceState(p, 'upnp') }), 50, 'router');
  S('network', 'smtp', 'SMTP', 'network', sectionPage('smtp', { after: (p) => serviceState(p, 'smtp'), action: serviceAction('/network/smtp/test', T('Send test mail')) }), 60, 'mail');
  // Where the alarms' pictures go: the network's and the system's both (the API asks the same).
  VG.subpage({ group: 'network', id: 'telegram', title: T('Telegram'), perm: 'network', perms: ['network', 'system'], order: 65, icon: 'telegram',
               render: sectionPage('telegram', { after: (p) => serviceState(p, 'telegram'), action: serviceAction('/network/telegram/test', T('Send test message')) }) });
  VG.subpage({ group: 'network', id: 'hooks', title: T('Webhooks'), perm: 'network', perms: ['network', 'system'], order: 67, icon: 'webhook', render: hooksPage });
  S('network', 'alarm', T('Alarm center'), 'network', sectionPage('alarm', { after: (p) => serviceState(p, 'alarm') }), 70, 'bellring');
  S('network', 'qos', 'QoS', 'network', qosPage, 80, 'traffic');
  S('network', 'lldp', 'LLDP', 'network', sectionPage('lldp', { after: lldpState }), 82, 'sitemap');
  S('network', 'p2p', 'P2P', 'network', p2pPage, 85, 'cloudnet');
  // The cameras' streams sent away: the network's and the system's both (the API asks the same).
  VG.subpage({ group: 'network', id: 'rtmp', title: 'RTMP', perm: 'network', perms: ['network', 'system'], order: 87, icon: 'broadcast',
               render: rtmpPage });
  // There while a plugin is; who gets in from outside: the network's and the users' both.
  VG.subpage({ group: 'network', id: 'plugins', title: T('Plugins'), perm: 'network', perms: ['network', 'users'], order: 90, icon: 'puzzle', gone: true,
               there: async () => { const r = await VG.api('GET', '/plugins'); return r.ok && r.data.plugins.length > 0; }, render: pluginsPage });
})();
