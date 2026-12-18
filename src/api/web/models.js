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
  const size = (b) => (b >= 1 << 30 ? (b / (1 << 30)).toFixed(1) + ' GB' : b >= 1 << 20 ? (b / (1 << 20)).toFixed(1) + ' MB'
    : b >= 1 << 10 ? Math.round(b / (1 << 10)) + ' KB' : b + ' B');
  const countries = (s) => (s.fixed_names ? 'RU (fixed names)' : (s.countries || []).length ? s.countries.map((c) => c.toUpperCase()).join(' ') : '-');
  const WHERE = { custom: 'your directory', disk: 'the disk', firmware: 'firmware' };
  const STATE = { same: 'installed', differs: 'another release', partial: 'incomplete', installed: 'installed (copied)', no: '-' };
  const when = (t) => new Date(t * 1000).toLocaleString();

  // The section, appended to `pane`; returns what stops it.
  VG.models = function (pane) {
    const sec = h('div.panel'), body = h('div'), path = h('input', { type: 'text', maxlength: 159, size: 48,
      placeholder: 'the recording disk\'s vigil-models' });
    let st = null, sig = '', fill = null, prog = null, stopped = false;
    const may = () => { if (VG.can('system')) return true; VG.toast('Changing the models needs the system permission', 'bad'); return false; };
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
    const apply = h('button', { type: 'button', on: { click: () => setModels(path.value.trim(), st ? st.plates : '', 'Saved') } }, 'Apply');
    sec.appendChild(h('h4', 'Plate models'));
    sec.appendChild(h('div.acts', h('span', 'Models directory '), path, apply));
    sec.appendChild(body);
    pane.appendChild(sec);
    pane.appendChild(h('p.muted', 'The licence-plate networks are too big for the firmware\'s flash: they live on the recording disk ' +
      '(vigil-models), or in a directory of your own such as a mounted NFS share, looked in first. Download takes a set or a face ' +
      'model from OpenIPC/nvtnpu-models\' releases (one no release has yet, from its master), each file checked against its size ' +
      'and sha256; one stopped half way continues where it was.'));

    const signature = (s) => JSON.stringify([s.plates, s.install_dir, s.install_error, s.catalog.checking, s.catalog.checked,
      s.catalog.error, s.download.state, s.download.id, s.download.message, s.dirs,
      s.installed.map((i) => [i.name, i.complete, i.selected, i.dir_kind, i.release]), s.catalog.sets.map((o) => [o.id, o.installed]),
      (s.faces || []).map((i) => [i.name, i.complete, i.dir_kind, i.release, i.bytes]), (s.catalog.faces || []).map((o) => [o.id, o.installed])]);

    function installed() {
      const rows = st.installed.map((s) => {
        const use = h('button', { type: 'button', disabled: !s.complete && !s.selected, on: { click: () =>
          setModels(st.dirs.find((d) => d.kind === 'custom') ? st.dirs.find((d) => d.kind === 'custom').path : '', s.selected ? '' : s.name,
            s.selected ? 'No plate model set in use' : 'The recorder reads plates with ' + s.name) } }, s.selected ? 'Stop using' : 'Use');
        const rm = s.removable ? h('button', { type: 'button', on: { click: async () => {
          if (!may()) return;
          const dir = st.install_dir;
          if (!await VG.ask({ title: 'Remove ' + s.name + '?', body: h('p', 'From ' + dir + '. It can be downloaded again.'), yes: 'Remove' })) return;
          // the directory asked about: refused if downloads go elsewhere now
          act('DELETE', '/ai/models/sets/' + encodeURIComponent(s.name) + '?dir=' + encodeURIComponent(dir), undefined, s.name + ' removed');
        } } }, icon('trash'), ' Remove') : null;
        return h('tr', h('td' + (s.selected ? '.st-ok' : ''), (s.selected ? '✓ ' : '') + s.name), h('td', countries(s)),
          h('td.muted', s.release || 'copied'), h('td.muted', WHERE[s.dir_kind] || s.dir_kind || ''),
          h('td' + (s.complete ? '.muted' : '.st-warn'), s.complete ? size(s.bytes) : 'incomplete'), h('td', h('div.acts', use, rm)));
      });
      if (!rows.length) rows.push(h('tr', h('td.muted', { colSpan: 6 }, 'No plate model set installed: download one below, or copy one into the models directory.')));
      return h('div.scroll', h('table.t', h('thead', h('tr', ['Installed', 'Countries', 'Release', 'Where', 'Size', ''].map((x) => h('th', x)))),
        h('tbody', rows)));
    }

    function offers() {
      const c = st.catalog, out = h('div');
      const chk = h('button', { type: 'button', disabled: c.checking, on: { click: () => act('POST', '/ai/models/check', {}) } },
        c.checking ? 'Checking...' : 'Check GitHub');
      if (!c.checked) { out.appendChild(h('div.acts', chk, h('span.muted', ' The plate model sets in OpenIPC/nvtnpu-models\' releases.'))); return out; }
      if (c.error) { out.appendChild(h('div.acts', chk)); out.appendChild(h('p.st-warn', '⚠ The check at ' + when(c.checked) + ' failed: ' + c.error)); return out; }
      const master = c.sets.some((s) => s.unreleased);
      out.appendChild(h('div.acts', chk, h('span.muted', ' Checked ' + when(c.checked) + ': ' + c.sets.length + ' set' +
        (c.sets.length === 1 ? '' : 's') + ' in OpenIPC/nvtnpu-models\' releases' + (master ? ' and on its master' : '') + '.')));
      if (!c.sets.length) return out;
      const busy = st.download.state === 'downloading';
      out.appendChild(h('div.scroll', h('table.t', h('thead', h('tr', ['On GitHub', 'Countries', 'Release', 'Here', 'Size', ''].map((x) => h('th', x)))),
        h('tbody', c.sets.map((s) => h('tr', h('td', s.name), h('td', countries(s)),
          h('td' + (s.unreleased ? '.st-warn' : '.muted'), s.unreleased ? 'master*' : s.release),
          h('td' + (s.installed === 'same' ? '.st-ok' : '.muted'), STATE[s.installed] || s.installed), h('td.muted', size(s.bytes)),
          h('td', h('button' + (s.installed === 'same' ? '' : '.primary'), { type: 'button', disabled: busy || !st.install_dir,
            on: { click: () => act('POST', '/ai/models/download', { id: s.id }) } }, icon('download'), s.installed === 'same' ? ' Again' : ' Download'))))))));
      if (master) out.appendChild(h('p.muted', '* From master (unreleased): in no release of nvtnpu-models yet.'));
      return out;
    }

    // The face networks: each one's state here and where the catalogue offers it.
    const FACES = [{ kind: 'face', name: 'yunet-160x160', what: 'Face detection' }, { kind: 'face_embed', name: 'sface-112', what: 'Face search' }];
    function faces() {
      const c = st.catalog, busy = st.download.state === 'downloading';
      const rows = FACES.map((f) => {
        const inst = (st.faces || []).find((x) => x.kind === f.kind), of = (c.faces || []).find((x) => x.kind === f.kind);
        const src = of ? (of.unreleased ? 'master (unreleased)' : 'release ' + of.release) : !c.checked ? '-' : c.error ? 'not known' : 'not published yet';
        const dl = of ? h('button' + (of.installed === 'same' ? '' : '.primary'), { type: 'button', disabled: busy || !st.install_dir,
          on: { click: () => act('POST', '/ai/models/download', { id: of.id }) } }, icon('download'), of.installed === 'same' ? ' Again' : ' Download') : null;
        const rm = inst && inst.removable ? h('button', { type: 'button', on: { click: async () => {
          if (!may()) return;
          const dir = st.install_dir;
          if (!await VG.ask({ title: 'Remove ' + inst.name + '?', body: h('p', 'From ' + dir + '. It can be downloaded again.'), yes: 'Remove' })) return;
          act('DELETE', '/ai/models/sets/' + encodeURIComponent(inst.name) + '?dir=' + encodeURIComponent(dir), undefined, inst.name + ' removed');
        } } }, icon('trash'), ' Remove') : null;
        return h('tr', h('td' + (inst ? '' : '.muted'), inst ? inst.name : of ? of.name : f.name), h('td', f.what),
          h('td' + (of && of.unreleased ? '.st-warn' : '.muted'), src), h('td' + (inst ? '.st-ok' : '.muted'), inst ? (WHERE[inst.dir_kind] || inst.dir_kind || '') : '-'),
          h('td.muted', inst || of ? size((inst || of).bytes) : '-'), h('td', h('div.acts', dl, rm)));
      });
      return h('div.scroll', h('table.t', h('thead', h('tr', ['Face models', 'For', 'Offered', 'Here', 'Size', ''].map((x) => h('th', x)))),
        h('tbody', rows)));
    }

    function download() {
      const d = st.download;
      fill = prog = null;
      if (d.state === 'idle') return null;
      if (d.state === 'downloading') {
        fill = h('progress', { max: 100, value: d.percent || 0, style: { width: '100%' } });
        prog = h('span.muted');
        const box = h('div', fill, h('div.acts', prog, h('button', { type: 'button', on: { click: () => act('POST', '/ai/models/cancel', {}) } }, 'Cancel')));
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
      prog.textContent = d.id + ': ' + size(d.done || 0) + ' of ' + size(d.total || 0) + ' (' + (d.percent || 0) + ' %), file ' +
        d.file_no + ' of ' + d.files + ': ' + (d.file || '');
    }

    function build() {
      body.textContent = '';
      if (st.install_dir) body.appendChild(h('p.muted', 'Downloads go to ' + st.install_dir + ' (' +
        (st.install_kind === 'custom' ? 'your directory' : 'the recording disk') + '), ' + size(st.free_bytes || 0) + ' free.'));
      else body.appendChild(h('p.st-warn', '⚠ Nowhere to download to: ' + (st.install_error || '')));
      const there = st.plates_installed;
      if (st.plates) {
        // not there: the whole sets that are, to Use one of instead
        const others = there ? [] : (st.installed || []).filter((s) => s.complete).map((s) => s.name);
        body.appendChild(h('p' + (there ? '' : '.st-warn'), (there ? '' : '⚠ ') + st.plates + ' is the plate model set in use' +
          (there ? (st.engine_plates ? ', read by the engine now' : '') : ', but it is not installed') + '.' +
          (others.length ? ' Installed: ' + others.join(', ') + ' (Use, below).' : '')));
      }
      // a set there and still no plates read: the board's reason, not a model to download
      if (st.engine && !st.engine_plates && st.plates_why && (st.installed || []).length && (there || !st.plates))
        body.appendChild(h('p.st-warn', '⚠ The recorder does not read plates: ' + st.plates_why + '.'));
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
