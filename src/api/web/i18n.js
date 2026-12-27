// SPDX-License-Identifier: GPL-3.0-or-later
// i18n.js: the pages' words in the language chosen (docs/i18n.md). The
// server sends this as /i18n.js, before every other script, behind the
// chosen language's texts, VG_I18N.v, in the order of the English ones of
// /i18n_keys.js, VG_I18N_KEYS (cmake/i18n.cmake, from i18n/strings.tsv): the browser's choice (the cookie vigil_lang), else
// the recorder's (ui.language).
//
//   T('Save')                         the text, English where there is no other
//   T('{0} of {1}', a, b)             {0}, {1}: the arguments, in any order
//   T.n(n, '{0} event', '{0} events', n)   by number: one, else many
'use strict';
VG_I18N.t = {};
VG_I18N.v.forEach((x, i) => { if (x) VG_I18N.t[VG_I18N_KEYS[i]] = x; });
function T(s, ...a) {
  // the spaces around a text are the layout's, not the text's
  const m = /^(\s*)([^]*?)(\s*)$/.exec(s);
  const r = Object.prototype.hasOwnProperty.call(VG_I18N.t, m[2]) ? m[1] + VG_I18N.t[m[2]] + m[3] : s;
  return a.length ? r.replace(/\{(\d)\}/g, (x, i) => (a[i] == null ? '' : a[i])) : r;
}
T.n = (n, one, many, ...a) => T(n === 1 ? one : many, ...a);
// A message of the recorder's own (a camera's answer, a state, an event):
// whole, its numbers as {0}, {1}; or, put together as "what: why" or "this;
// that", each part (as ui_tm() on the screen). T.data: those of an answer of
// the API, in place; its error's own words stay in errorEn, for what is
// decided by them.
const tnum = (s) => {
  const r = T(s), a = [];
  if (r !== s) return r;
  const k = s.replace(/\d+/g, (x) => '{' + (a.push(x) - 1) + '}');
  return a.length && a.length <= 10 && Object.prototype.hasOwnProperty.call(VG_I18N.t, k) ? T(k, ...a) : s;
};
T.m = (s) => {
  if (typeof s !== 'string' || !s) return s;
  const r = tnum(s), i = s.indexOf(': '), j = s.indexOf('; ');
  if (r !== s) return r;
  const h = i < 0 ? '' : tnum(s.slice(0, i));
  if (i >= 0 && (j < 0 || i < j || h !== s.slice(0, i))) return h + ': ' + T.m(s.slice(i + 2));
  return j < 0 ? s : tnum(s.slice(0, j)) + '; ' + T.m(s.slice(j + 2));
};
T.data = (d) => {
  if (T.lang === 'en' || !d || typeof d !== 'object') return d;
  if (typeof d.error === 'string') Object.defineProperty(d, 'errorEn', { value: d.error, configurable: true });
  for (const k in d) {
    const v = d[k];
    if (typeof v === 'string') { if (/^(error|message|why|result|note|\w+_note|reason)$/.test(k)) d[k] = T.m(v); } else if (v && typeof v === 'object') T.data(v);
  }
  return d;
};
T.langs = [['en', 'English'], ['es', 'Español'], ['pt', 'Português'], ['ru', 'Русский'], ['zh', '简体中文']];
T.lang = VG_I18N.lang;
// The dates' language: the browser's own for English, as its user set it.
T.loc = T.lang === 'en' ? undefined : T.lang;
// The browser's own choice: a language, or '' for the recorder's.
T.chosen = () => (/(?:^|; )vigil_lang=(\w*)/.exec(document.cookie) || [])[1] || '';
T.choose = (l) => {
  document.cookie = 'vigil_lang=' + l + '; Path=/; SameSite=Strict; Max-Age=' + (l ? 365 * 86400 : 0);
  location.reload();
};
// The texts written in a page's HTML: its text and its titles.
T.page = (root) => {
  document.documentElement.lang = T.lang;
  const w = document.createTreeWalker(root, NodeFilter.SHOW_TEXT);
  for (let n = w.nextNode(); n; n = w.nextNode()) if (n.data.trim() && !/^(SCRIPT|STYLE)$/.test(n.parentNode.nodeName)) n.data = T(n.data);
  for (const e of root.querySelectorAll('[title]')) e.title = T(e.title);
};
