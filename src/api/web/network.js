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
  // Keep these network settings? The countdown from the API (pending), on
  // whatever page is open: the change waits for it even when the user has
  // moved on, as on the screen.
  let keepOpen = false;
  function keepAsk(after) {
    if (keepOpen) return;
    keepOpen = true;
    const line = h('p.muted');
    const veil = h('div.veil');
    let t = null;
    const end = (msg, kind) => { clearInterval(t); veil.remove(); keepOpen = false; if (msg) VG.toast(msg, kind); if (after) after(); };
    const act = (ok) => async () => {
      const r = await VG.api('POST', '/network/ethernet/' + (ok ? 'confirm' : 'revert'));
      end(r.ok ? (ok ? 'Network settings kept' : 'Undoing the network change') : VG.why(r), r.ok ? (ok ? 'ok' : 'bad') : 'bad');
    };
    veil.appendChild(h('div.ask.win', h('h3', 'Keep these network settings?'), line,
      h('div.acts', h('button', { type: 'button', on: { click: act(false) } }, 'Undo'), h('button.primary', { type: 'button', on: { click: act(true) } }, 'Keep'))));
    document.body.appendChild(veil);
    const tick = async () => {
      const r = await VG.api('GET', '/network/ethernet');
      if (!r.ok) return;                    // the address moved: the countdown goes on by itself
      if (!r.data.pending) { end('No confirmation: the previous network settings are back', 'bad'); return; }
      line.textContent = 'Undone in ' + r.data.pending.seconds + ' s unless you keep them.';
    };
    tick();
    t = setInterval(tick, 500);
  }
  // Network > Ethernet, as the screen's: its state, the settings (DHCP's
  // lease shown, greyed, while it is on), a change undone after 60 s
  // unless kept, the IP aliases and VNIC.
  async function ethernet(pane) {
    const d = await VG.get('/network/ethernet');
    title(pane, 'Ethernet');
    if (!d.managed) pane.appendChild(h('p.st-warn', '⚠ vigild does not manage this system\'s network: shown, not changed.'));
    const st = d.status || {};
    pane.appendChild(h('h4', 'Status'));
    pane.appendChild(netStatus(st));
    const c = d.config, F = {};
    const dhcp = h('input', { type: 'checkbox' });
    dhcp.checked = c.dhcp;
    pane.appendChild(h('h4', 'Settings'));
    const panel = h('div.panel', row('DHCP', dhcp, 'Get the address from the network\'s DHCP server.', 'dhcp'));
    for (const [k, l] of [['address', 'IP address'], ['netmask', 'Netmask'], ['gateway', 'Gateway'], ['dns1', 'DNS 1'], ['dns2', 'DNS 2'], ['mtu', 'MTU']]) {
      F[k] = h('input', { value: c[k] || '', inputmode: k === 'mtu' ? 'numeric' : 'decimal', spellcheck: 'false' });
      panel.appendChild(row(l, F[k], null, k));
    }
    // DHCP on: the address fields greyed, showing what the lease gave.
    const lease = { address: st.address, netmask: st.netmask, gateway: st.gateway, dns1: (st.dns || [])[0], dns2: (st.dns || [])[1] };
    const typed = {};                       // the static values, as stored or as typed since
    for (const k of ['address', 'netmask', 'gateway', 'dns1', 'dns2']) { typed[k] = c[k] || ''; F[k].addEventListener('input', () => { if (!dhcp.checked) typed[k] = F[k].value; }); }
    const syncDhcp = () => {
      for (const k of ['address', 'netmask', 'gateway', 'dns1', 'dns2']) {
        F[k].disabled = dhcp.checked;
        F[k].value = dhcp.checked ? lease[k] || '' : typed[k];
      }
    };
    dhcp.onchange = syncDhcp;
    syncDhcp();
    pane.appendChild(panel);
    pane.appendChild(h('p.muted', 'A change is undone after 60 s unless you keep it: if the new settings cut the recorder off, it comes back by itself.'));
    let al = null;
    pane.appendChild(saveBar(async () => {
      const body = { dhcp: dhcp.checked };
      for (const k in F) if (!(dhcp.checked && k !== 'mtu')) body[k] = k === 'mtu' ? Number(F[k].value || 0) : F[k].value;
      const ethDirty = body.dhcp !== !!c.dhcp || Object.keys(F).some((k) => !(dhcp.checked && k !== 'mtu') && String(body[k]) !== String(k === 'mtu' ? c.mtu || 0 : c[k] || ''));
      const alDirty = !!(al && al.dirty());
      // Aliases alone: saved on their own, no countdown.
      if (!ethDirty) { if (alDirty && await al.save() && pane.isConnected) VG.route(); return; }
      // The interface first: refused or not applied, nothing is saved (the
      // aliases typed stay to be saved again); applied, the aliases after it.
      if (!d.managed) { VG.toast('Not changed: vigild does not manage this system', 'bad'); return; }
      const r = await VG.api('PUT', '/network/ethernet', body);
      if (!r.ok && r.status !== 202) { showErrors(pane, r); return; }
      // asked only once the change is applied, as on the screen
      if (r.data && r.data.job) {
        const j = await VG.job(r.data.job);
        if (j.state !== 'done') { VG.toast('Not applied: ' + (j.message || j.state), 'bad'); return; }
      }
      if (alDirty) await al.save('Ethernet changed;');
      keepAsk(() => { if (pane.isConnected) VG.route(); });
    }, () => VG.route()));
    al = await aliasesPanel(pane, 'eth0', true);
    if (d.pending) keepAsk(() => { if (pane.isConnected) VG.route(); });
  }

  // Every IPv4 address ip listed at vigild's last look, the aliases marked.
  function addrsText(list) {
    if (!list) return null;
    return list.map((a) => a.address + (a.auto ? ' (alias, auto: VNIC)' : a.alias ? ' (alias)' : '')).join(', ');
  }

  // IP aliases of `ifname` (and VNIC on Ethernet): saved on their own, at once,
  // without the interface's countdown. VNIC's aliases are shown, not removable.
  async function aliasesPanel(pane, ifname, withVnic) {
    const d = await VG.get('/network/aliases');
    let list = d.aliases.map((a) => Object.assign({}, a));
    pane.appendChild(h('h4', 'IP aliases'));
    const panel = h('div.panel');
    pane.appendChild(panel);
    const vnic = h('input', { type: 'checkbox' });
    vnic.checked = d.vnic;
    const rows = h('div'), addr = h('input', { placeholder: '192.168.1.250/24', spellcheck: 'false', inputmode: 'decimal' });
    const addRow = row('Add an address', h('span', addr, ' ', h('button', { type: 'button', on: { click: add } }, 'Add')),
      'With its prefix. Kept beside the interface\'s own address, static or DHCP.', 'add');
    if (withVnic) panel.appendChild(row('VNIC', vnic, 'A camera added at a private address that none of the recorder\'s ' +
      'addresses reaches (XM\'s 192.168.1.10) gets an address in its /24 here, the first free one from .250 down (auto). ' +
      'It goes when no camera is left in that subnet.', 'vnic'));
    panel.appendChild(rows);
    panel.appendChild(addRow);
    function draw() {
      rows.textContent = '';
      list.forEach((a, i) => {
        if (a.interface !== ifname) return;
        const state = a.applied === undefined ? 'new: added when saved' : a.applied ? 'in force' : 'not on the interface yet';
        rows.appendChild(row(a.address, h('span', (a.auto ? 'auto (VNIC), ' : '') + state + ' ',
          a.auto ? null : h('button', { type: 'button', on: { click: () => { list.splice(i, 1); draw(); } } }, 'Remove')),
          null, 'aliases[' + list.filter((x) => !x.auto).indexOf(a) + ']'));
      });
      if (!rows.childNodes.length) rows.appendChild(h('p.muted', 'No aliases: the interface has its own address only.'));
    }
    function add() {
      const v = addr.value.trim(), ip = v.split('/')[0];
      if (!/^\d+\.\d+\.\d+\.\d+\/\d+$/.test(v)) { addRow.err('An address and its prefix: 192.168.1.250/24'); return; }
      if (list.some((a) => a.address.split('/')[0] === ip)) { addRow.err('Listed already'); return; }
      addRow.err('');
      list.push({ interface: ifname, address: v, auto: false });
      addr.value = '';
      draw();
    }
    draw();
    // Saved with the page's Save, as on the screen (on their own, without
    // the interface's countdown): the page asks whether they changed.
    const body = () => ({ vnic: withVnic ? vnic.checked : d.vnic,
      aliases: list.filter((a) => !a.auto).map((a) => ({ interface: a.interface, address: a.address })) });
    let stored = JSON.stringify(body());
    return {
      dirty: () => JSON.stringify(body()) !== stored,
      // what: the page's other change saved before ('Ethernet changed;'), for the toast
      save: async (what) => {
        const sent = JSON.stringify(body());
        const r = await VG.api('PUT', '/network/aliases', JSON.parse(sent));
        if (!r.ok) { showErrors(panel, r); VG.toast((what ? what + ' ' : '') + 'IP aliases not saved: ' + VG.why(r), 'bad'); return false; }
        stored = sent;                         // saved: a change back is one again
        VG.toast((what ? what + ' ' : '') + 'IP aliases saved', 'ok');
        return true;
      },
    };
  }

  // An interface's state as the screen's Status section (ui_set_network.c).
  function netStatus(st) {
    if (!st) return null;
    const link = !st.present ? 'no such interface' : !st.up ? 'down' : st.link === false ? 'no cable'
      : st.speed ? 'up, ' + st.speed + ' Mb/s ' + (st.duplex || '') : 'up';
    return kv([['Link', link], ['MAC address', st.mac], ['Address', st.address ? st.address + (st.netmask ? ' / ' + st.netmask : '') : ''],
      st.addresses ? ['Addresses in force', addrsText(st.addresses)] : null, ['Gateway', st.gateway], ['DNS', (st.dns || []).join(', ')]]);
  }
  // Network > Wi-Fi, as the screen's: the adapter (its driver and the
  // firmware's profile), the interface's state, the network to join with
  // Scan, its IP aliases.
  async function wifi(pane) {
    const d = await VG.get('/network/wifi');
    title(pane, 'Wi-Fi', 'A USB Wi-Fi adapter: the network to join.');
    const ads = d.adapters || [];
    if (!d.interface && !ads.length) {
      pane.appendChild(h('h4', 'No Wi-Fi adapter'));
      pane.appendChild(h('p.muted', 'No wireless interface and no USB Wi-Fi adapter this firmware has a driver for. Plug one in: it shows up here.'));
      return;
    }
    const ad = ads[0];
    if (ad) {
      pane.appendChild(h('h4', 'Adapter'));
      pane.appendChild(kv([['Device', (ad.name || 'unnamed') + ' (USB ' + ad.usb_id + ')'],
        ['Driver', ad.driver ? ad.driver + (ad.bound ? ', loaded' : ', not loaded yet') : 'none in this firmware'],
        ['Firmware profile', ad.profile || 'none for it'], ['wlandev', d.profile || 'not set']]));
      if (!ad.driver || !ad.profile) {
        pane.appendChild(h('p.st-warn', '⚠ This firmware has no driver profile for this adapter (/etc/wireless/usb), so it cannot be used.'));
        return;
      }
      if (!d.interface) pane.appendChild(h('p.muted', 'No wireless interface yet: Save sets wlandev to the profile above, loads the driver the firmware\'s way and ' +
        'joins the network; the firmware starts it by itself at every boot from then on.'));
    }
    if (d.interface) { pane.appendChild(h('h4', 'Status')); pane.appendChild(netStatus(d.status)); }
    pane.appendChild(h('h4', 'Network to join'));
    const ssid = h('input', { value: d.ssid || '', spellcheck: 'false', maxlength: 32 });
    const pw = h('input', { type: 'password', autocomplete: 'new-password', maxlength: 64 });
    const list = h('div.netlist');
    const scan = h('button', { type: 'button', disabled: !d.can_scan }, icon('search'), ' Scan');
    scan.onclick = async () => {
      list.textContent = '';
      list.appendChild(h('p.muted', 'Scanning...'));
      const r = await VG.api('GET', '/network/wifi/scan');
      list.textContent = '';
      if (!r.ok) { list.appendChild(h('p.st-bad', VG.why(r))); return; }
      const nets = r.data.networks || [];
      if (!nets.length) list.appendChild(h('p.muted', 'No networks found.'));
      for (const n of nets) list.appendChild(h('button', { type: 'button', on: { click: () => { ssid.value = n.ssid; } } },
        (n.secured ? '🔒 ' : '') + n.signal + ' dBm  ', h('b', n.ssid)));
    };
    pane.appendChild(h('div.panel', row('SSID', h('div', h('div.acts', ssid, scan),
      d.can_scan ? null : h('div.help', d.interface ? 'Scanning needs iw, which this firmware does not have.' : 'Scanning works once the adapter\'s interface is up.'), list), null, 'ssid'),
      row('Password', pw, d.password_set ? 'Set. Type a new one to change it; empty: an open network.' : 'Empty: an open network.', 'password')));
    let al = null;
    pane.appendChild(saveBar(async () => {
      const alDirty = !!(al && al.dirty());
      if (ssid.value === (d.ssid || '') && !pw.value) { if (alDirty) await al.save(); return; }
      // the network first; refused, nothing is saved
      const body = { ssid: ssid.value };
      if (pw.value) body.password = pw.value;
      const r = await VG.api('PUT', '/network/wifi', body);
      if (!r.ok && r.status !== 202) { showErrors(pane, r); return; }
      if (alDirty) await al.save('Wi-Fi saved;');
      else VG.toast('Saved', 'ok');
    }, () => VG.route()));
    if (d.interface) al = await aliasesPanel(pane, d.interface, false);
  }


  // Network -> LTE, as the screen's (ui_set_network.c): each USB modem,
  // its driver and the firmware profile, Use this profile; the interface.
  async function ltePage(pane) {
    const d = await VG.get('/network/lte');
    title(pane, 'LTE', 'A USB LTE modem: the firmware starts it at boot from its profile (wlandev).');
    const mods = d.modems || [];
    if (!d.interface && !mods.length) {
      pane.appendChild(h('h4', 'No modem found'));
      pane.appendChild(h('p.muted', 'No LTE modem\'s network interface (RNDIS, ECM, NCM or QMI) and no USB modem this firmware has a driver or a profile for. ' +
        'Plug one in: it shows up here.'));
      if (d.profile) pane.appendChild(kv([['wlandev', d.profile]]));
      return;
    }
    mods.forEach((m, k) => {
      if (!k) pane.appendChild(h('h4', 'Modem'));
      pane.appendChild(kv([['Device', (m.name || 'unnamed') + ' (USB ' + m.usb_id + ')'],
        ['Driver', m.driver ? m.driver + (m.bound ? ', loaded' : ', not loaded yet') : 'none in this firmware'],
        ['Firmware profile', m.profile || 'none for it']]));
      if (!m.profile) pane.appendChild(h('p.muted', 'No profile of /etc/wireless/modem names this modem: the firmware loads its driver only if the device\'s class matches (RNDIS, ECM, NCM).'));
      else if (m.profile === d.profile) pane.appendChild(h('p.st-ok', 'wlandev names this profile: the firmware starts the modem at boot.'));
      else {
        pane.appendChild(h('div.acts', h('button', { type: 'button', on: { click: async () => {
          const r = await VG.api('PUT', '/network/lte', { profile: m.profile });
          VG.toast(r.ok ? (r.data && r.data.message) || 'Saved: the modem starts at the next boot' : r.status === 409 ? 'Not changed: vigild does not manage this system' : VG.why(r), r.ok ? 'ok' : 'bad');
          if (r.ok) VG.route();
        } } }, 'Use this profile')));
        pane.appendChild(h('p.muted', 'Sets wlandev; the modem starts at the next boot. Wi-Fi and the modem share wlandev: a Wi-Fi profile set there is replaced.'));
      }
    });
    if (d.interface) {
      pane.appendChild(h('h4', 'Interface'));
      const st = d.status || {};
      pane.appendChild(kv([['Interface', d.interface], ['Driver', d.driver || '-'], ['wlandev', d.profile || '-'],
        ['State', st.up ? 'up ' + (st.address || '') : 'down'], st.addresses ? ['Addresses in force', addrsText(st.addresses)] : null]));
    }
  }

  // Network -> Ports: each server's port, in its own section.
  async function ports(pane) {
    title(pane, 'Ports');
    const P = [['web', 'listen', 'Web server', 'users', 'web', 'The zero channel: this screen in a browser (web.listen). 80 is HTTP\'s own port.'],
      ['api', 'listen', 'HTTP API', 'users', 'api', 'The HTTP API (api.listen): apps, scripts, the API\'s event WebSocket.'],
      ['onvif_server', 'port', 'ONVIF', 'network', 'onvif', 'ONVIF for video management software and other recorders (onvif_server). 8899 is XM\'s ONVIF port; 80, ONVIF\'s usual one, is the web server\'s here.'],
      ['rtsp_server', 'port', 'RTSP', 'users', 'rtsp', 'The cameras\' streams to players, VMS and other recorders (rtsp_server). 554 is RTSP\'s own; RTP over UDP goes from a pair of ports from 6970 up.'],
      ['netip_server', 'port', 'NETIP', 'network', 'netip', 'XM\'s NETIP for CMS, VMS and XMEye (netip_server); 34567 is XM\'s. It also answers XM\'s search on UDP 34569.']];
    const portOf = (v, k) => (k === 'listen' ? Number(String(v || '').replace(/^.*:/, '')) || 0 : Number(v) || 0);
    const withPort = (old, k, port) => (k === 'listen' ? (String(old).indexOf(':') >= 0 ? String(old).replace(/:[^:]*$/, ':') + port : String(port)) : port);
    const docs = {}, ins = {}, stateL = {}, port = {};
    pane.appendChild(h('h4', 'Servers'));
    const panel = h('div.panel');
    for (const [sec, k, label, perm, , help] of P) {
      const r = await VG.api('GET', '/config/' + sec);
      docs[sec] = r.ok ? r.data : null;
      port[sec] = docs[sec] ? portOf(docs[sec][k], k) : 0;
      ins[sec] = h('input', { type: 'number', min: 1, max: 65535, value: port[sec] || '', style: { width: '7em' } });
      ins[sec].disabled = !VG.can(perm) || !docs[sec] || !port[sec];
      stateL[sec] = h('div.help');
      panel.appendChild(row(label, h('div', ins[sec], stateL[sec], docs[sec] && !port[sec] && k === 'listen'
        ? h('div.help', sec === 'web' ? 'Off: web.listen is empty (System -> Zero channel).' : 'Off: api.listen is empty (System -> HTTP API).') : null), help, sec + '.' + k));
    }
    pane.appendChild(panel);
    if (!VG.can('users')) pane.appendChild(h('p.muted', 'Changing the web server\'s, the API\'s and RTSP\'s ports needs the users permission, as their sections (api, web, rtsp_server: who gets in) do.'));
    pane.appendChild(h('p.muted', 'Saved, a server moves to its new port at once; its open connections close (a browser showing the zero channel reconnects at the ' +
      'new address; ONVIF clients find the new port by WS-Discovery, XM\'s clients by their search). A port that cannot be had is refused, and said why.'));
    let t = null;
    const look = async () => {
      if (t && !pane.isConnected) { clearInterval(t); return; }
      const r = await VG.api('GET', '/network/ports');
      if (!r.ok) return;
      for (const [sec, , , , key] of P) {
        const x = r.data[key];
        if (!x) continue;
        stateL[sec].textContent = x.listening ? 'Listening on ' + x.listen : 'Not listening' + (x.why ? ': ' + x.why : '');
        stateL[sec].className = 'help' + (x.listening ? '' : ' st-warn');
      }
    };
    look();
    t = setInterval(look, 1000);
    pane.appendChild(saveBar(async () => {
      const want = {};
      for (const [sec] of P) want[sec] = port[sec] ? Number(ins[sec].value) || 0 : 0;
      for (let a = 0; a < P.length; ++a) for (let b = 0; b < a; ++b) {
        const x = P[a][0], y = P[b][0];
        if (want[x] && want[x] === want[y]) { VG.toast(P[b][2] + ' and ' + P[a][2] + ' cannot both be on port ' + want[x], 'bad'); return; }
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
          VG.toast(holder && holder[0] === 'web' ? a[2] + ' wants the web server\'s port: move the web server first and save, then ' + a[2]
            : 'Not saved: swapping two ports takes a free port in between', 'bad');
          return;
        }
        plan.push(p);
        cur[p[0]] = want[p[0]];
        left = left.filter((x) => x !== p);
      }
      for (const [sec, k, label] of plan) {
        const r = await VG.api('PUT', '/config/' + sec, Object.assign({}, docs[sec], { [k]: withPort(docs[sec][k], k, want[sec]) }));
        if (!r.ok) { VG.toast(label + ' port not saved: ' + VG.why(r), 'bad'); showErrors(pane, r); return; }
        docs[sec] = r.data;
        port[sec] = want[sec];
      }
      if (want.web && want.web !== port.web) {
        const r = await VG.api('PUT', '/config/web', Object.assign({}, docs.web, { listen: withPort(docs.web.listen, 'listen', want.web) }));
        if (!r.ok) { VG.toast('Web server port not saved: ' + VG.why(r), 'bad'); return; }
        location.href = location.protocol + '//' + location.hostname + ':' + want.web + '/';
        return;
      }
      VG.toast('Ports saved', 'ok');
      look();
    }, () => VG.route()));
  }

  async function serviceState(pane, key) {
    const r = await VG.api('GET', '/network/services');
    const s = r.ok && r.data[key];
    // what sends anything (DDNS, mail, Telegram) goes through curl
    if (r.ok && r.data.curl === false && ['ddns', 'smtp', 'telegram'].includes(key)) pane.appendChild(h('p.st-warn', 'This firmware has no curl: nothing can be sent.'));
    if (s && 'last' in s) pane.appendChild(kv([['Last', fmtTime(s.last) + (s.last ? (s.ok ? ', OK' : ', failed') : '')], ['Result', s.result]]));
    else if (s && s.note) pane.appendChild(h('p.muted', s.note));
  }

  // Webhooks (hooks[]): a row each with its last request (GET
  // /network/services), Edit in a form under the list, Test, Remove asked
  // first; the alarm rules pick a hook by name (on the recorder's Alarm page).
  async function hooksPage(pane) {
    const s = (await sections()).hooks;
    let items = await VG.get('/config/hooks');
    title(pane, 'Webhooks', s.help);
    const list = h('div.scroll'), editor = h('div');
    const add = h('button', { type: 'button', on: { click: () => edit(items.length) } }, icon('plus'), ' Add webhook');
    pane.appendChild(list);
    pane.appendChild(h('div.acts', add));
    pane.appendChild(editor);
    async function draw() {
      const r = await VG.api('GET', '/network/services');
      const st = (r.ok && r.data.hooks) || [];
      list.textContent = '';
      if (r.ok && r.data.curl === false) list.appendChild(h('p.lv-warning', 'This firmware has no curl: nothing can be sent.'));
      if (!items.length) { list.appendChild(h('p.muted', 'No webhook yet: Add one, then pick it in an alarm rule (Events > Camera events on the recorder).')); return; }
      list.appendChild(h('table.t', h('thead', h('tr', ['Name', 'URL', 'Last request', ''].map((x) => h('th', x)))),
        h('tbody', items.map((it, i) => {
          const x = st.find((y) => y.name === it.name) || {};
          const last = !it.enabled ? h('span.muted', 'off') : !x.last ? h('span.muted', 'none yet')
            : h('span', { class: x.ok ? 'lv-good' : 'lv-failing' }, fmtTime(x.last) + ', ' + (x.result || (x.ok ? 'ok' : 'failed')));
          return h('tr', { dataset: { hook: it.name } }, h('td', { class: it.enabled ? '' : 'muted' }, it.name), h('td.muted', it.url), h('td', last),
            h('td', h('button', { type: 'button', on: { click: () => edit(i) } }, 'Edit'), ' ',
              h('button', { type: 'button', on: { click: () => test(it.name) } }, 'Test'), ' ',
              h('button', { type: 'button', on: { click: () => remove(i) } }, 'Remove')));
        }))));
    }
    function edit(i) {
      editor.textContent = '';
      const fresh = i >= items.length;
      const doc = fresh ? Object.fromEntries(s.fields.map((f) => [f.key, f.default])) : items[i];
      const f = objForm(s, doc);
      editor.appendChild(h('h4', fresh ? 'New webhook' : 'Webhook ' + doc.name));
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
        VG.toast('Saved', 'ok');
        draw();
      }, () => { editor.textContent = ''; }));
      editor.scrollIntoView && editor.scrollIntoView({ block: 'nearest' });
    }
    async function remove(i) {
      const ok = await VG.ask({ title: 'Remove the webhook ' + items[i].name + '?', yes: 'Remove',
        body: h('p', 'An alarm rule that sends to it must be changed first.') });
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
      box.appendChild(h('h4', 'This recorder'));
      box.appendChild(kv(!d.enabled ? [['LLDP', 'off: nothing is announced']]
        : d.interfaces.length ? d.interfaces.map((x) => [x.name, x.sending ? 'announced' : (x.error || 'starting')])
          : [['LLDP', 'no interface to announce on']]));
      box.appendChild(h('h4', 'Neighbours'));
      if (!d.neighbors.length) { box.appendChild(h('p.muted', d.enabled ? 'No neighbour heard yet.' : 'LLDP is off.')); return; }
      const port = (n) => n.port_id + (n.vlan ? ', VLAN ' + n.vlan : '');
      box.appendChild(h('div.scroll', h('table.t',
        h('thead', h('tr', ['Interface', 'Neighbour', 'Port', 'Address', 'Is'].map((x) => h('th', x)))),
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
    if (v % 8 === 0 && v >= 0 && v <= 56) return ['CS0 (best effort)', 'CS1', 'CS2', 'CS3', 'CS4', 'CS5', 'CS6', 'CS7'][v / 8];
    if (v >= 10 && v <= 38 && v % 2 === 0 && v % 8 !== 0 && v % 8 <= 6) return ['AF11', 'AF12', 'AF13', 'AF21', 'AF22', 'AF23', 'AF31', 'AF32', 'AF33', 'AF41', 'AF42', 'AF43'][(Math.floor(v / 8) - 1) * 3 + (v % 8) / 2 - 1];
    return v === 46 ? 'EF' : v === 44 ? 'VOICE-ADMIT' : v === 1 ? 'LE (lower effort)' : '';
  };
  async function qosPage(pane) {
    const s = (await sections()).qos;
    let doc = await VG.get('/config/qos');
    const def = {};
    for (const f of s.fields) def[f.key] = f.default;
    const CLS = [['video', 'Video', 'The zero channel\'s picture (the web server\'s WebSocket), the NETIP server\'s live streams.'],
      ['management', 'Management', 'The HTTP API, the web pages and logins, the ONVIF service and WS-Discovery, the NETIP server\'s requests and search answers, DDNS, camera searches.'],
      ['camera', 'Cameras', 'vigild\'s connections to cameras: RTSP and NETIP control, and the ACKs of the video they send.'],
      ['alarm', 'Alarms and events', 'The API\'s event WebSocket, the alarm center\'s POSTs and the mails.']];
    const type = h('select', [['off', 'Off'], ['standard', 'Standard (RFC 4594)'], ['custom', 'Custom']].map(([v, t]) => h('option', { value: v }, t)));
    pane.appendChild(h('h4', 'QoS (DSCP marking)'));
    pane.appendChild(h('div.panel', row('QoS type', type, 'Marks the packets vigild sends with a DSCP class, for switches and routers that queue by it.', 'qos.type')));
    const offNote = h('p.muted', 'Nothing is marked: every packet goes with DSCP 0 (best effort).');
    const clsHead = h('h4', 'DSCP per traffic class'), clsBox = h('div.panel');
    const nums = {};
    for (const [k, label, help] of CLS) {
      const n = h('input', { type: 'number', min: 0, max: 63, style: { width: '5em' } }), nm = h('span.muted');
      n.oninput = () => { nm.textContent = ' ' + dscpName(Number(n.value)); };
      nums[k] = [n, nm];
      clsBox.appendChild(row(label, h('span', n, nm), help, 'qos.' + k));
    }
    pane.append(offNote, clsHead, clsBox, h('p.muted', 'Applied at once to new connections, to the cameras\' sessions and to open WebSockets; an open web page or API ' +
      'connection keeps its old mark until it reconnects. Only vigild\'s own packets are marked, not other programs\' (sshd, ntpd).'));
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
      VG.toast('Saved', 'ok');
    }, () => VG.route()));
  }

  // ---- Storage -------------------------------------------------------------------------
  // P2P: the Camex networks joined (GET /network/p2p) with their clients'
  // state; Add and Edit open the network's form (POST, PUT
  // /network/p2p/<name>), Remove asks first (DELETE).
  async function p2pPage(pane) {
    const s = (await sections()).p2p;
    title(pane, 'P2P', 'Camex networks this recorder joins: its web page and cameras are then reached through the network\'s tunnel.');
    const note = h('div'), box = h('div.scroll'), editor = h('div'), add = h('button', { type: 'button' }, icon('plus'), ' Add');
    pane.appendChild(note);
    pane.appendChild(box);
    pane.appendChild(h('div.acts', add));
    pane.appendChild(editor);
    let timer;
    const where = (x) => x.server + (x.port !== 5800 ? ':' + x.port : '');
    function state(x) {
      const st = x.status || {};
      if (!x.enabled || st.state === 'off') return h('span', h('span.dot.none'), 'off');
      if (st.state === 'connected') return h('span', h('span.dot.ok'), 'connected, ' + st.interface + ' ' + st.address);
      if (st.state === 'error') return h('span', h('span.dot.bad'), (st.retry_in ? 'again in ' + st.retry_in + ' s: ' : '') + st.message + (st.restarts ? '; restarts: ' + st.restarts : ''));
      if (st.state === 'unavailable') return h('span', h('span.dot.bad'), st.message || 'not available');
      return h('span', h('span.dot.none'), 'connecting...' + (st.message ? ' ' + st.message : '') + (st.restarts ? '; restarts: ' + st.restarts : ''));
    }
    function peers(x) {
      const p = (x.status && x.status.peers) || [];
      return p.map((q) => q.id + (q.path === 'direct' ? ' (direct)' : ' (via server)')).join(', ');
    }
    async function draw() {
      const r = await VG.api('GET', '/network/p2p');
      if (!r.ok) { box.textContent = VG.why(r); return; }
      note.textContent = '';
      if (!r.data.available) note.appendChild(h('p.err', 'P2P is not available on this image: it has no camex.'));
      else if (!r.data.managed) note.appendChild(h('p.err', 'vigild does not manage this system: nothing is started.'));
      box.textContent = '';
      if (!r.data.networks.length) { box.appendChild(h('p.muted', 'No networks yet.')); return; }
      box.appendChild(h('table.t', h('thead', h('tr', ['Name', 'Server', 'State', 'Client ID', 'Peers', ''].map((x) => h('th', x)))),
        h('tbody', r.data.networks.map((x) => h('tr', h('td', x.name), h('td', where(x)), h('td', state(x)),
          h('td', (x.status && x.status.client_id) || x.client_id || ''), h('td', peers(x)), h('td',
            h('button', { type: 'button', on: { click: () => edit(x) } }, 'Edit'), ' ',
            h('button.danger', { type: 'button', on: { click: () => remove(x) } }, 'Remove')))))));
    }
    function edit(x) {
      editor.textContent = '';
      const doc = {};
      for (const f of s.fields) doc[f.key] = x ? x[f.key] : f.default;
      const f = objForm(s, doc, null, ['options']);         // as the screen's window: options are the file's and the API's
      for (const r of f.el.querySelectorAll('.row')) r.dataset.path = r.dataset.path.replace(/^p2p\[\]\./, '');
      editor.appendChild(h('h4', x ? 'Edit ' + x.name : 'Add network'));
      editor.appendChild(f.el);
      editor.appendChild(h('div.acts', h('button.primary', { type: 'button', on: { click: async () => {
        const v = f.own();
        const r = x ? await VG.api('PUT', '/network/p2p/' + encodeURIComponent(x.name), v) : await VG.api('POST', '/network/p2p', v);
        if (!r.ok) { showErrors(editor, r); return; }
        editor.textContent = '';
        VG.toast('Saved', 'ok');
        draw();
      } } }, 'Save'), h('button', { type: 'button', on: { click: () => { editor.textContent = ''; } } }, 'Cancel')));
      editor.scrollIntoView({ behavior: 'smooth', block: 'nearest' });
    }
    async function remove(x) {
      if (!confirm('Remove ' + x.name + '? Its client stops.')) return;
      const r = await VG.api('DELETE', '/network/p2p/' + encodeURIComponent(x.name));
      if (!r.ok) { VG.toast(VG.why(r), 'bad'); return; }
      VG.toast('Removed', 'ok');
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
    title(pane, 'RTMP', 'The cameras\' streams to YouTube, Twitch or a media server, as the cameras send them. Each takes the upload\'s bandwidth of its stream.');
    const note = h('div'), box = h('div.scroll'), editor = h('div'), add = h('button', { type: 'button' }, icon('plus'), ' Add');
    pane.appendChild(note);
    pane.appendChild(box);
    pane.appendChild(h('div.acts', add));
    pane.appendChild(editor);
    const AUDIO = [['camera', 'The camera\'s (AAC)'], ['silent', 'Silence'], ['off', 'None']];
    let list = [], timer, nch = 1, names = [];
    const chText = (c) => String(c) + (names[c - 1] ? ' · ' + names[c - 1] : '');
    const sent = (b) => (b >= 1e9 ? (b / 1e9).toFixed(1) + ' GB' : b >= 1e6 ? (b / 1e6).toFixed(1) + ' MB' : Math.round(b / 1e3) + ' KB');
    function state(x, st) {
      if (!x.enabled || !st || st.state === 'off') return h('span', h('span.dot.none'), 'off');
      if (st.state === 'live') return h('span', h('span.dot.ok'), 'live, ' + st.kbps + ' kbit/s');
      if (st.state === 'error') return h('span', h('span.dot.bad'), (st.retry_in ? 'again in ' + st.retry_in + ' s: ' : '') + st.message);
      if (st.state === 'waiting') return h('span', h('span.dot.none'), st.message || 'waiting for the camera');
      return h('span', h('span.dot.none'), 'connecting...');
    }
    function details(x, st) {
      const l = ['Server: ' + ((st && st.server) || x.url)];
      if (st && st.state === 'live') {
        l.push(st.video + ', sound: ' + st.audio + '   Sent ' + sent(st.bytes) + ' in ' + Math.floor(st.live_s / 60) + ' min');
        if (st.dropped) l.push(st.dropped + ' frames dropped: the network takes the stream more slowly than the camera sends it');
      }
      if (st && st.reconnects) l.push('Connected again: ' + st.reconnects);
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
        note.appendChild(h('p.st-warn', '⚠ This build has ' + [!r.data.tls ? 'no rtmps://' : '', !r.data.aac_encoder ? 'no AAC encoder: a camera\'s G.711 goes as silence' : ''].filter(Boolean).join(' and ') + '.'));
      box.textContent = '';
      if (!list.length) { box.appendChild(h('p.muted', 'No pushes yet.')); return; }
      box.appendChild(h('table.t', h('thead', h('tr', ['Name', 'Channel', 'State', ''].map((x) => h('th', x)))),
        h('tbody', list.flatMap((x, i) => {
          const st = sts.find((q) => q.name === x.name);
          return [h('tr', h('td', x.name), h('td', chText(x.channel) + (x.stream === 'sub' ? ' sub' : '')), h('td', state(x, st)), h('td',
            h('button', { type: 'button', on: { click: () => edit(i) } }, 'Edit'), ' ',
            h('button.danger', { type: 'button', on: { click: () => remove(i) } }, 'Remove'))),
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
      const name = h('input', { value: v.name || '', maxlength: 23, placeholder: 'youtube', spellcheck: 'false' });
      const ch = h('select', Array.from({ length: nch }, (_, k) => h('option', { value: String(k + 1) }, chText(k + 1))));
      ch.value = String(v.channel || 1);
      const stream = h('select', [['main', 'Main'], ['sub', 'Sub']].map(([a, t]) => h('option', { value: a }, t)));
      stream.value = v.stream || 'main';
      const url = h('input', { value: v.url || '', placeholder: 'rtmp://a.rtmp.youtube.com/live2', spellcheck: 'false' });
      const key = h('input', { type: 'password', autocomplete: 'new-password', value: v.key || '', placeholder: 'the service\'s stream key' });
      const audio = h('select', AUDIO.map(([a, t]) => h('option', { value: a }, t)));
      audio.value = v.audio || 'camera';
      const en = h('input', { type: 'checkbox' });
      en.checked = x ? !!v.enabled : true;
      const help = (k) => (s.fields.find((f) => f.key === k) || {}).help;
      editor.appendChild(h('h4', x ? 'Edit push' : 'Add push'));
      editor.appendChild(h('div.panel', row('Name', name, help('name'), 'rtmp_push.name'), row('Channel', ch, help('channel'), 'rtmp_push.channel'),
        row('Stream', stream, help('stream'), 'rtmp_push.stream'), row('Server', url, help('url'), 'rtmp_push.url'),
        row('Stream key', key, help('key'), 'rtmp_push.key'), row('Sound', audio, help('audio'), 'rtmp_push.audio'),
        row('Enabled', en, null, 'rtmp_push.enabled')));
      const err = h('div');
      editor.appendChild(err);
      editor.appendChild(h('div.acts', h('button.primary', { type: 'button', on: { click: async () => {
        const e = { name: name.value.trim(), enabled: en.checked, channel: Number(ch.value), stream: stream.value, url: url.value.trim(), key: key.value, audio: audio.value };
        const next = list.map((q) => Object.assign({}, q));
        if (x) next[i] = e; else next.push(e);
        const r = await save(next);
        if (!r.ok) { showErrors(err, r); return; }
        editor.textContent = '';
        VG.toast('Saved', 'ok');
      } } }, 'Save'), h('button', { type: 'button', on: { click: () => { editor.textContent = ''; } } }, 'Cancel')));
      editor.scrollIntoView({ behavior: 'smooth', block: 'nearest' });
    }
    async function remove(i) {
      if (!confirm('Remove ' + list[i].name + '? Its stream stops.')) return;
      const r = await save(list.filter((_, k) => k !== i));
      if (!r.ok) { VG.toast(VG.why(r), 'bad'); return; }
      VG.toast('Removed', 'ok');
    }
    add.onclick = () => {
      if (list.length >= 8) { VG.toast('At most 8 pushes', 'bad'); return; }
      edit(-1);
    };
    if (await load()) await draw();
    timer = setInterval(() => { if (pane.isConnected) draw(); else clearInterval(timer); }, 3000);
    return () => clearInterval(timer);
  }

  // ---- the list (settings.js's S: the group, id, title, permission, page, order, icon) ----
  S('network', 'ethernet', 'Ethernet', 'network', ethernet, 10, 'network');
  S('network', 'wifi', 'Wi-Fi', 'network', wifi, 20, 'wifi');
  S('network', 'lte', 'LTE', 'network', ltePage, 25, 'antenna');
  S('network', 'ports', 'Ports', 'network', ports, 30, 'plug');
  S('network', 'ddns', 'DDNS', 'network', sectionPage('ddns', { after: (p) => serviceState(p, 'ddns'), action: serviceAction('/network/ddns/update', 'Update now') }), 40, 'www');
  S('network', 'upnp', 'UPnP', 'network', sectionPage('upnp', { after: (p) => serviceState(p, 'upnp') }), 50, 'router');
  S('network', 'smtp', 'SMTP', 'network', sectionPage('smtp', { after: (p) => serviceState(p, 'smtp'), action: serviceAction('/network/smtp/test', 'Send test mail') }), 60, 'mail');
  // Where the alarms' pictures go: the network's and the system's both (the API asks the same).
  VG.subpage({ group: 'network', id: 'telegram', title: 'Telegram', perm: 'network', perms: ['network', 'system'], order: 65, icon: 'telegram',
               render: sectionPage('telegram', { after: (p) => serviceState(p, 'telegram'), action: serviceAction('/network/telegram/test', 'Send test message') }) });
  VG.subpage({ group: 'network', id: 'hooks', title: 'Webhooks', perm: 'network', perms: ['network', 'system'], order: 67, icon: 'webhook', render: hooksPage });
  S('network', 'alarm', 'Alarm center', 'network', sectionPage('alarm', { after: (p) => serviceState(p, 'alarm') }), 70, 'bellring');
  S('network', 'qos', 'QoS', 'network', qosPage, 80, 'traffic');
  S('network', 'lldp', 'LLDP', 'network', sectionPage('lldp', { after: lldpState }), 82, 'sitemap');
  S('network', 'p2p', 'P2P', 'network', p2pPage, 85, 'cloudnet');
  // The cameras' streams sent away: the network's and the system's both (the API asks the same).
  VG.subpage({ group: 'network', id: 'rtmp', title: 'RTMP', perm: 'network', perms: ['network', 'system'], order: 87, icon: 'broadcast',
               render: rtmpPage });
})();
