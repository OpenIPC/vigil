// SPDX-License-Identifier: GPL-3.0-or-later
// models.js: Events > Recorder events, Plate models (docs/web.md), the
// screen's section (ui_set_models.c) as it is: where the models are
// (models.path, Apply), the licence-plate sets installed with Use and
// Remove, the sets in OpenIPC/nvtnpu-models' releases (and on its master)
// with Check GitHub and Download, the face models (YuNet, SFace) with
// Download and Remove, the download's progress and Cancel. Its buttons act
// at once; seeing it needs live, acting system (/api/v1/ai/models).
'use strict';
(function () {
  const { h, icon } = VG;
  const size = (b) => (b >= 1 << 30 ? T('{0} GB', (b / (1 << 30)).toFixed(1)) : b >= 1 << 20 ? T('{0} MB', (b / (1 << 20)).toFixed(1))
    : b >= 1 << 10 ? T('{0} KB', Math.round(b / (1 << 10))) : T('{0} B', b));
  const countries = (s) => (s.fixed_names ? T('RU (fixed names)') : (s.countries || []).length ? s.countries.map((c) => c.toUpperCase()).join(' ') : '-');
  const WHERE = { custom: T('your directory'), disk: T('the disk'), firmware: 'firmware' };
  const STATE = { same: 'installed', differs: T('another release'), partial: 'incomplete', installed: T('installed (copied)'), no: '-' };
  const when = (t) => new Date(t * 1000).toLocaleString(T.loc);

  // The section, appended to `pane`; returns what stops it.
  VG.models = function (pane) {
    const sec = h('div.panel'), body = h('div'), path = h('input', { type: 'text', maxlength: 159, size: 48,
      placeholder: T('the recording disk\'s vigil-models') });
    let st = null, sig = '', fill = null, prog = null, stopped = false;
    const may = () => { if (VG.can('system')) return true; VG.toast(T('Changing the models needs the system permission'), 'bad'); return false; };
    async function act(method, url, body, done) {
      if (!may()) return;
      const r = await VG.api(method, url, body);
      if (!r.ok) VG.toast(VG.why(r), 'bad');
      else if (done) VG.toast(done, 'ok');
      look();
    }
    async function setModels(p, plates, done) {
      if (!may()) return;
      const r = await VG.api('PUT', '/config/models', { path: p, plates });
      VG.toast(r.ok ? done : VG.why(r), r.ok ? 'ok' : 'bad');
      setTimeout(look, 300);
    }
    const apply = h('button', { type: 'button', on: { click: () => setModels(path.value.trim(), st ? st.plates : '', T('Saved')) } }, T('Apply'));
    sec.appendChild(h('h4', T('Plate models')));
    sec.appendChild(h('div.acts', h('span', T('Models directory ')), path, apply));
    sec.appendChild(body);
    pane.appendChild(sec);
    pane.appendChild(h('p.muted', T('The licence-plate networks are too big for the firmware\'s flash: they live on the recording disk (vigil-models), or in a directory of your own such as a mounted NFS share, looked in first. Download takes a set or a face model from OpenIPC/nvtnpu-models\' releases (one no release has yet, from its master), each file checked against its size and sha256; one stopped half way continues where it was.')));

    const signature = (s) => JSON.stringify([s.plates, s.install_dir, s.install_error, s.catalog.checking, s.catalog.checked,
      s.catalog.error, s.download.state, s.download.id, s.download.message, s.dirs,
      s.installed.map((i) => [i.name, i.complete, i.selected, i.dir_kind, i.release]), s.catalog.sets.map((o) => [o.id, o.installed]),
      (s.faces || []).map((i) => [i.name, i.complete, i.dir_kind, i.release, i.bytes]), (s.catalog.faces || []).map((o) => [o.id, o.installed])]);

    function installed() {
      const rows = st.installed.map((s) => {
        const use = h('button', { type: 'button', disabled: !s.complete && !s.selected, on: { click: () =>
          setModels(st.dirs.find((d) => d.kind === 'custom') ? st.dirs.find((d) => d.kind === 'custom').path : '', s.selected ? '' : s.name,
            s.selected ? T('No plate model set in use') : T('The recorder reads plates with {0}', s.name)) } }, s.selected ? T('Stop using') : T('Use'));
        const rm = s.removable ? h('button', { type: 'button', on: { click: async () => {
          if (!may()) return;
          const dir = st.install_dir;
          if (!await VG.ask({ title: T('Remove {0} from {1}? It can be downloaded again.', s.name, dir), yes: T('Remove') })) return;
          // the directory asked about: refused if downloads go elsewhere now
          act('DELETE', '/ai/models/sets/' + encodeURIComponent(s.name) + '?dir=' + encodeURIComponent(dir), undefined, T('{0} removed', s.name));
        } } }, icon('trash'), T(' Remove')) : null;
        return h('tr', h('td' + (s.selected ? '.st-ok' : ''), (s.selected ? '✓ ' : '') + s.name), h('td', countries(s)),
          h('td.muted', s.release || T('copied')), h('td.muted', WHERE[s.dir_kind] || s.dir_kind || ''),
          h('td' + (s.complete ? '.muted' : '.st-warn'), s.complete ? size(s.bytes) : T('incomplete')), h('td', h('div.acts', use, rm)));
      });
      if (!rows.length) rows.push(h('tr', h('td.muted', { colSpan: 6 }, T('No plate model set installed: download one below, or copy one into the models directory.'))));
      return h('div.scroll', h('table.t', h('thead', h('tr', [T('Installed'), T('Countries'), T('Release'), T('Where'), T('Size'), ''].map((x) => h('th', x)))),
        h('tbody', rows)));
    }

    function offers() {
      const c = st.catalog, out = h('div');
      const chk = h('button', { type: 'button', disabled: c.checking, on: { click: () => act('POST', '/ai/models/check', {}) } },
        c.checking ? T('Checking...') : T('Check GitHub'));
      if (!c.checked) { out.appendChild(h('div.acts', chk, h('span.muted', T(' The plate model sets in OpenIPC/nvtnpu-models\' releases.')))); return out; }
      if (c.error) { out.appendChild(h('div.acts', chk)); out.appendChild(h('p.st-warn', T('⚠ The check at {0} failed: {1}', when(c.checked), c.error))); return out; }
      const master = c.sets.some((s) => s.unreleased);
      out.appendChild(h('div.acts', chk, h('span.muted', T.n(c.sets.length, ' Checked {0}: {1} set in OpenIPC/nvtnpu-models\' releases{2}.', ' Checked {0}: {1} sets in OpenIPC/nvtnpu-models\' releases{2}.', when(c.checked), c.sets.length, master ? T(' and on its master') : ''))));
      if (!c.sets.length) return out;
      const busy = st.download.state === 'downloading';
      out.appendChild(h('div.scroll', h('table.t', h('thead', h('tr', [T('On GitHub'), T('Countries'), T('Release'), T('Here'), T('Size'), ''].map((x) => h('th', x)))),
        h('tbody', c.sets.map((s) => h('tr', h('td', s.name), h('td', countries(s)),
          h('td' + (s.unreleased ? '.st-warn' : '.muted'), s.unreleased ? 'master*' : s.release),
          h('td' + (s.installed === 'same' ? '.st-ok' : '.muted'), STATE[s.installed] || s.installed), h('td.muted', size(s.bytes)),
          h('td', h('button' + (s.installed === 'same' ? '' : '.primary'), { type: 'button', disabled: busy || !st.install_dir,
            on: { click: () => act('POST', '/ai/models/download', { id: s.id }) } }, icon('download'), s.installed === 'same' ? T(' Again') : T(' Download')))))))));
      if (master) out.appendChild(h('p.muted', T('* From master (unreleased): in no release of nvtnpu-models yet.')));
      return out;
    }

    // The face networks: each one's state here and where the catalogue offers it.
    const FACES = [{ kind: 'face', name: 'yunet-160x160', what: T('Face detection') }, { kind: 'face_embed', name: 'sface-112', what: T('Face search') }];
    function faces() {
      const c = st.catalog, busy = st.download.state === 'downloading';
      const rows = FACES.map((f) => {
        const inst = (st.faces || []).find((x) => x.kind === f.kind), of = (c.faces || []).find((x) => x.kind === f.kind);
        const src = of ? (of.unreleased ? T('master (unreleased)') : T('release {0}', of.release)) : !c.checked ? '-' : c.error ? T('not known') : T('not published yet');
        const dl = of ? h('button' + (of.installed === 'same' ? '' : '.primary'), { type: 'button', disabled: busy || !st.install_dir,
          on: { click: () => act('POST', '/ai/models/download', { id: of.id }) } }, icon('download'), of.installed === 'same' ? T(' Again') : T(' Download')) : null;
        const rm = inst && inst.removable ? h('button', { type: 'button', on: { click: async () => {
          if (!may()) return;
          const dir = st.install_dir;
          if (!await VG.ask({ title: T('Remove {0} from {1}? It can be downloaded again.', inst.name, dir), yes: T('Remove') })) return;
          act('DELETE', '/ai/models/sets/' + encodeURIComponent(inst.name) + '?dir=' + encodeURIComponent(dir), undefined, T('{0} removed', inst.name));
        } } }, icon('trash'), T(' Remove')) : null;
        return h('tr', h('td' + (inst ? '' : '.muted'), inst ? inst.name : of ? of.name : f.name), h('td', f.what),
          h('td' + (of && of.unreleased ? '.st-warn' : '.muted'), src), h('td' + (inst ? '.st-ok' : '.muted'), inst ? (WHERE[inst.dir_kind] || inst.dir_kind || '') : '-'),
          h('td.muted', inst || of ? size((inst || of).bytes) : '-'), h('td', h('div.acts', dl, rm)));
      });
      return h('div.scroll', h('table.t', h('thead', h('tr', [T('Face models'), T('For'), T('Offered'), T('Here'), T('Size'), ''].map((x) => h('th', x)))),
        h('tbody', rows)));
    }

    function download() {
      const d = st.download;
      fill = prog = null;
      if (d.state === 'idle') return null;
      if (d.state === 'downloading') {
        fill = h('progress', { max: 100, value: d.percent || 0, style: { width: '100%' } });
        prog = h('span.muted');
        const box = h('div', fill, h('div.acts', prog, h('button', { type: 'button', on: { click: () => act('POST', '/ai/models/cancel', {}) } }, T('Cancel'))));
        progress();
        return box;
      }
      const ok = d.state === 'done';
      return h('p' + (ok ? '.st-ok' : d.state === 'failed' ? '.st-warn' : '.muted'), (ok ? '✓ ' : '⚠ ') + d.id + ': ' + (d.message || ''));
    }

    function progress() {
      const d = st.download;
      if (!fill || !prog) return;
      fill.value = d.percent || 0;
      prog.textContent = T('{0}: {1} of {2} ({3} %), file {4} of {5}: {6}', d.id, size(d.done || 0), size(d.total || 0), d.percent || 0, d.file_no, d.files, d.file || '');
    }

    function build() {
      body.textContent = '';
      if (st.install_dir) body.appendChild(h('p.muted', T('Downloads go to {0} ({1}), {2} free.', st.install_dir, st.install_kind === 'custom' ? T('your directory') : T('the recording disk'), size(st.free_bytes || 0))));
      else body.appendChild(h('p.st-warn', T('⚠ Nowhere to download to: {0}', st.install_error || '')));
      const there = st.plates_installed;
      if (st.plates) {
        // not there: the whole sets that are, to Use one of instead
        const others = there ? [] : (st.installed || []).filter((s) => s.complete).map((s) => s.name);
        body.appendChild(h('p' + (there ? '' : '.st-warn'), T('{0} is the plate model set in use{1}.{2}', (there ? '' : '⚠ ') + st.plates, there ? (st.engine_plates ? T(', read by the engine now') : '') : T(', but it is not installed'), others.length ? T(' Installed: {0} (Use, below).', others.join(', ')) : '')));
      }
      // a set there and still no plates read: the board's reason, not a model to download
      if (st.engine && !st.engine_plates && st.plates_why && (st.installed || []).length && (there || !st.plates))
        body.appendChild(h('p.st-warn', T('⚠ The recorder does not read plates: {0}.', T.m(st.plates_why))));
      body.appendChild(installed());
      body.appendChild(offers());
      body.appendChild(faces());
      const d = download();
      if (d) body.appendChild(d);
    }

    // Each look numbered: an answer older than one already shown (a poll
    // overtaken by an action's look) is dropped, not shown over it.
    let asked = 0, shown = 0, polling = false;
    async function look() {
      if (stopped) return;
      const n = ++asked;
      const r = await VG.api('GET', '/ai/models');
      if (!r.ok || stopped || n < shown) return;
      shown = n;
      const first = !st;
      st = r.data;
      if (first) {
        const c = st.dirs.find((d) => d.kind === 'custom');
        path.value = c ? c.path : '';
      }
      const s = signature(st);
      if (s !== sig) { sig = s; build(); } else progress();
    }
    look();
    // the timer's next look once its last one is answered: a directory
    // slow to answer gets one request at a time, not one a second
    const t = setInterval(async () => {
      if (polling) return;
      polling = true;
      try { await look(); } finally { polling = false; }
    }, 1000);
    return () => { stopped = true; clearInterval(t); };
  };
}());
