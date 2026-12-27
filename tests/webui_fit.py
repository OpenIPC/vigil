#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The web interface's texts fit their places, in every language.

  webui_fit.py <vigild> <testdata dir> [--shots DIR] [--lang en,es,pt,ru,zh] [--any-font]

Opens every page the pages themselves link to, in Chrome, per language, at
a desktop's width and a phone's, and lists the texts that are cut: wider
than a box that hides the rest, a drop-down's choice under its arrow, a
label past its button's or card's edge, a page wider than the window. What
the page can scroll to is not cut. Skipped (77) without Chrome.
"""
import concurrent.futures
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time

import webui_test as U

SIZES = (("desktop", 1280, 800), ("phone", 390, 800))
LANGS = ("en", "es", "pt", "ru", "zh")

# Texts of the recorder's own data, or shortened on purpose with the whole
# text in a tooltip: dots there are the design.
FIT = r"""(() => {
  const out = [], seen = new Set(), W = innerWidth, cv = document.createElement('canvas').getContext('2d');
  const vis = (e) => { const s = getComputedStyle(e); if (s.visibility === 'hidden' || s.display === 'none' || +s.opacity === 0) return false;
    const r = e.getBoundingClientRect(); return r.width > 0 && r.height > 0; };
  const where = (e) => { let p = [], x = e; for (let i = 0; x && x !== document.body && i < 4; ++i, x = x.parentElement)
    p.unshift(x.tagName.toLowerCase() + (x.id ? '#' + x.id : '') + (x.classList.length ? '.' + [...x.classList].join('.') : '')); return p.join(' > '); };
  const add = (kind, e, text, need, have) => { text = text.replace(/\s+/g, ' ').trim(); const k = kind + '|' + text;
    if (!text || seen.has(k)) return; seen.add(k); out.push({ kind, text: text.slice(0, 70), need: Math.round(need), have: Math.round(have), at: where(e) }); };
  const font = (e) => { const s = getComputedStyle(e); cv.font = s.fontStyle + ' ' + s.fontWeight + ' ' + s.fontSize + ' ' + s.fontFamily; return s; };
  for (const e of document.querySelectorAll('select, input')) {
    if (!vis(e)) continue;
    const s = font(e), pad = parseFloat(s.paddingLeft) + parseFloat(s.paddingRight);
    if (e.tagName === 'SELECT') {
      if (e.multiple || e.size > 1) continue;
      const have = e.clientWidth - pad - (s.appearance === 'none' ? 0 : 16);   // the arrow's room
      for (const o of e.options) { const w = cv.measureText(o.textContent).width; if (w > have + 1) add('select', e, o.textContent, w, have); }
    } else if (e.placeholder && !e.value) {
      const w = cv.measureText(e.placeholder).width, have = e.clientWidth - pad;
      if (w > have + 1) add('placeholder', e, e.placeholder, w, have);
    }
  }
  // the recorder says DD.MM.YYYY and 12h: a date or a time shown another way
  // (a MAC address, a span of time and a file's name are neither)
  const stray = (e, t) => { t = t.replace(/\S+\.(mp4|jpg|csv|txt|yaml)\b/g, '');
    if (/(^|[^\d-])\d{4}-\d\d-\d\d(?!\d)/.test(t) || /(^|[^\w:.])\d\d?:\d\d(:\d\d)?(?![:\w])(?!\s*(AM|PM|上午|下午))/.test(t) || /\d\/\d\d?\/20\d\d/.test(t)) add('format', e, t, 0, 0); };
  { const w = document.createTreeWalker(document.body, NodeFilter.SHOW_TEXT); let n;
    while ((n = w.nextNode())) if (!/SCRIPT|STYLE|TEXTAREA|PRE/.test(n.parentElement.tagName)) stray(n.parentElement, n.data);
    for (const e of document.querySelectorAll('[title]')) stray(e, e.title);
    for (const e of document.querySelectorAll('input[type=text], input:not([type])')) stray(e, e.value + ' ' + e.placeholder); }
  // a field or button past the edge of the panel, dialog or window it is in
  for (const e of document.querySelectorAll('input, select, textarea, button')) {
    if (!vis(e)) continue;
    const r = e.getBoundingClientRect(), name = 'box of ' + (e.textContent.trim().slice(0, 30) || e.placeholder || e.id || e.type) + ' ' +
      ((e.closest('.row') || e).querySelector('label') || { textContent: '' }).textContent;
    for (let x = e.parentElement; x; x = x.parentElement) {
      const s = getComputedStyle(x), b = x.getBoundingClientRect();
      if (/auto|scroll/.test(s.overflowX) && x.scrollWidth > x.clientWidth && !x.matches('.ask, .win, .pane, .wbody')) break;
      if (x === document.body ? r.right > W + 1 : parseFloat(s.borderRightWidth) > 0 && r.left < b.right && r.right > b.right + 1) { add('box-out', e, name, r.right, b.right); break; }
      if (s.position === 'fixed' || /absolute/.test(getComputedStyle(e).position)) break;
    }
  }
  const bar = document.getElementById('top');
  if (bar) { const k = [...bar.children].filter((x) => x.id !== 'nav' && vis(x)), y = k.map((x) => { const r = x.getBoundingClientRect(); return (r.top + r.bottom) / 2; });
    if (Math.max(...y) - Math.min(...y) > 14) add('bar-wraps', bar, 'the bar: ' + k[k.length - 1].textContent, 0, 0); }
  const tw = document.createTreeWalker(document.body, NodeFilter.SHOW_TEXT);
  for (let n; (n = tw.nextNode());) {
    const t = n.nodeValue, e = n.parentElement;
    if (!t.trim() || !e || /^(SCRIPT|STYLE|OPTION|SELECT|TITLE|text)$/.test(e.tagName) || !vis(e)) continue;
    const g = document.createRange(); g.selectNodeContents(n);
    const r = g.getBoundingClientRect(); if (!r.width) continue;
    const beside = (b) => r.right <= b.left || r.left >= b.right;        // put outside its box on purpose
    let scroll = false, down = false;
    for (let x = e; x && x !== document.documentElement; x = x.parentElement) {
      const s = getComputedStyle(x), b = x.getBoundingClientRect(), blk = s.display !== 'inline' && s.display !== 'contents';
      if (/auto|scroll/.test(s.overflowX) && x.scrollWidth > x.clientWidth) scroll = true;
      if (scroll) break;
      if (/auto|scroll/.test(s.overflowY) && x.scrollHeight > x.clientHeight) down = true;    // reached by scrolling down
      if (/hidden|clip/.test(s.overflowX) && blk) {
        if (r.right > b.right + 1 || r.left < b.left - 1) { add(x.title || e.title ? 'dots' : 'cut', x, t, r.width, b.width); break; }
        if (!down && /hidden|clip/.test(s.overflowY) && (r.bottom > b.bottom + 3 || r.top < b.top - 3)) { add('cut-below', x, t, r.height, b.height); break; }
      }
      // a box one can see the edge of: its text stays inside
      const edge = parseFloat(s.borderRightWidth) > 0 || (s.backgroundColor !== 'rgba(0, 0, 0, 0)' && x !== document.body);
      if (blk && edge && !beside(b) && (r.right > b.right + 1 || r.left < b.left - 1)) { add('past-edge', x, t, r.right - b.left, b.width); break; }
      if (s.position === 'fixed') break;
    }
    if (!scroll && (r.right > W + 1) ) add('past-window', e, t, r.right, W);
  }
  // neighbours of one row or cell drawn on top of each other
  const leaf = [...document.querySelectorAll('button, label, th, td, b, h3, h4, .row > *, nav a, aside a')].filter(vis);
  for (const e of leaf) { const x = e.nextElementSibling; if (!x || !vis(x) || !e.textContent.trim() || !x.textContent.trim()) continue;
    if ([e, x].some((y) => /absolute|fixed/.test(getComputedStyle(y).position))) continue;
    const g = document.createRange(); g.selectNodeContents(e); const a = g.getBoundingClientRect(); g.selectNodeContents(x); const b = g.getBoundingClientRect();
    const ov = Math.min(a.right, b.right) - Math.max(a.left, b.left), oh = Math.min(a.bottom, b.bottom) - Math.max(a.top, b.top);
    if (ov > 2 && oh > 4) add('on-top', e, e.textContent + ' / ' + x.textContent, ov, 0); }
  // a row's name and its value or field beside it: on one line
  const line1 = (e) => { const w = document.createTreeWalker(e, NodeFilter.SHOW_ELEMENT | NodeFilter.SHOW_TEXT); let n;
    while ((n = w.nextNode())) {
      if (n.nodeType === 1) { if (/^(INPUT|SELECT|BUTTON|TEXTAREA|IMG|CANVAS|svg|TABLE|VIDEO)$/.test(n.tagName) && vis(n)) return [n, n.getBoundingClientRect()]; continue; }
      if (!n.nodeValue.trim() || !vis(n.parentElement)) continue;
      const g = document.createRange(); g.selectNodeContents(n); const r = g.getClientRects()[0]; if (r && r.width) return [n.parentElement, r]; }
    return null; };
  for (const e of document.querySelectorAll('.row')) { const l = e.querySelector(':scope > label'), c = e.querySelector(':scope > .ctl');
    const a = l && vis(l) && line1(l), b = c && vis(c) && line1(c);
    if (!a || !b || b[1].left < a[1].right || /^(TEXTAREA|IMG|CANVAS|TABLE|VIDEO|svg)$/.test(b[0].tagName) || b[1].height > 50) continue;
    const ya = (a[1].top + a[1].bottom) / 2, yb = (b[1].top + b[1].bottom) / 2;
    { const g = document.createRange(); g.selectNodeContents(l); if (g.getBoundingClientRect().height > a[1].height * 1.5) continue; }   // a name of two lines, in the middle
    if (Math.abs(ya - yb) > 3) add('crooked', e, l.textContent + ' / ' + (b[0].textContent || b[0].type || ''), ya, yb); }
  // a settings page's buttons, put at the header's right, over its title
  const h1 = document.querySelector('.shead h1'), last = h1 && h1.lastElementChild;
  for (const a of document.querySelectorAll('.acts.sticky')) if (last && getComputedStyle(a).position === 'absolute') {
    const have = a.getBoundingClientRect().left, need = last.getBoundingClientRect().right; if (need > have) add('on-top', a, h1.textContent, need, have); }
  return out; })()"""

# What a page's buttons and menus open: (page, name, script that opens it).
# Only what asks or shows; nothing here saves.
BTN = "(() => { const b = [...document.querySelectorAll('#main button, #main a.btn')].filter((x) => !x.disabled && x.offsetParent)" \
      ".find((x) => x.textContent.trim() === T(%s).trim() || (x.title && x.title.startsWith(T(%s)))); if (b) b.click(); return !!b; })()"
MENU = "(() => { const t = document.querySelector('.tile'); if (!t) return false; t.dispatchEvent(new MouseEvent('contextmenu'," \
       " { bubbles: true, cancelable: true, clientX: 60, clientY: 90 })); const s = document.querySelector('.ctxmenu .sub');" \
       " if (s) s.style.display = 'block'; return !!s; })()"
ADD = "#/settings/camera/channels"
KIND = "(() => { const s = document.querySelector('.win select'); if (!s || !s.options[%d]) return false; s.selectedIndex = %d;" \
       " s.dispatchEvent(new Event('change')); return true; })()"


TITLED = "(() => { const b = [...document.querySelectorAll('#main button')].find((x) => x.title === %s); if (b) b.click(); return !!b; })()"
EDIT = "(!!document.querySelector('.win') || " + TITLED % "T('Edit') + ' CAM1'" + ")"


def btn(label):
    return BTN % (json.dumps(label), json.dumps(label))


OPEN = [("#/live", "menu", MENU), ("#/live", "exit", "(VG.exit(), true)"), (ADD, "reorder", btn("Reorder")), (ADD, "titles", btn(" Title")), (ADD, "diag", TITLED % "T('Diag CAM{0}', 1)"),
        (ADD, "edit", EDIT)]
OPEN += [(ADD, "edit kind %d" % i, EDIT + ";" + KIND % (i, i)) for i in range(1, 9)]
OPEN += [(ADD + "/add/2", "window", "!!document.querySelector('.win')")]
# Devices found (canned: none are on a test's network), and what is done to those checked.
FOUND = """(() => { if (!window.__api) { window.__api = VG.api; const d = (n) => ({ device: 'a' + n, ip: '192.168.100.' + n, mask: '255.255.255.0',
  gateway: '192.168.100.1', mac: '3c:ef:8c:12:34:' + n, protocols: ['netip', 'onvif'], vendor: 'Xiongmai', model: 'IPC-HFW1230S', name: 'Gate', ports: {}, answered: true });
  VG.api = (m, p, b) => p === '/discovery' ? Promise.resolve({ ok: true, status: 200, data: { running: false, count: 2, generation: 77, devices: [d(20), d(21)] } })
  : p === '/discovery/ip' ? Promise.resolve({ ok: true, status: 200, data: { id: 1, kind: 'ip', running: false, dry_run: true, message: 'addresses planned: 2',
    results: [20, 21].map((n) => ({ device: 'a' + n, ip: '192.168.100.' + n, new_ip: '192.168.100.' + (n + 100), protocol: 'netip', done: true, ok: true,
      message: '192.168.100.' + n + ' -> 192.168.100.' + (n + 100) })) } }) : window.__api(m, p, b); VG.route(); return false; }
  const c = () => [...document.querySelectorAll('table.devs tbody input[type=checkbox]')]; if (c().length < 2) return false;
  if (!document.querySelector('.win')) { for (let i = 0; i < 2; ++i) { const x = c()[i]; if (x.checked !== i < %d) x.click(); }
    const b = [...document.querySelectorAll('#main button')].find((x) => x.textContent.trim() === T(%s).trim()); if (b) b.click(); }
  const w = document.querySelector('.win'); if (w && %d === 2) { const b = [...w.querySelectorAll('button')].find((x) => x.textContent === T('Preview')); if (b) b.click(); }
  return !!w; })()"""
OPEN += [(ADD, "set password", FOUND % (2, "'Set password'", 1) + " && [...document.querySelectorAll('.win .eye')].slice(0, 1).every((x) => (x.click(), true))")]
OPEN += [(ADD, "change ip", FOUND % (1, "' Change IP...'", 1)), (ADD, "mass change", FOUND % (2, "' Change IP...'", 2)),
         (ADD, "auto add", FOUND % (0, "'Auto add all'", 0))]
OPEN += [(p, "add", btn(b)) for p, b in (
    ("#/settings/network/rtmp", " Add"), ("#/settings/network/hooks", " Add webhook"), ("#/settings/network/p2p", " Add"),
    ("#/settings/storage/nas", " Add"), ("#/settings/storage/quota", " Add quota"),
    ("#/settings/account/users", " Add user"), ("#/settings/account/groups", " Add group"), ("#/settings/alarm/camera", "Copy to..."),
    ("#/settings/alarm/recorder", "Copy to..."))]
# IPC Settings, a camera with everything (webui_test's answers), each tab.
OPEN += [(ADD, "ipc " + k, U.IPC + "; VG.camset(1, '%s'); new Promise((r) => setTimeout(() => r(!!document.querySelector('.ipc .pane *')), 700))" % k)
         for k in ("encode", "light", "image", "osd", "masks", "roi", "detection", "maintenance", "info")]
OPEN += [(ADD, "ipc all " + k, U.IPC + "; VG.camset(1, '%s'); new Promise((r) => setTimeout(() => {"
          " const b = [...document.querySelectorAll('.ipc .shead button')].find((x) => x.textContent === T('All channels')); if (b) b.click();"
          " setTimeout(() => r(!!document.querySelector('.ipcall tbody select')), 600); }, 700))" % k) for k in ("encode", "light")]
# Ethernet on a board (webui_test's answers): the VLAN form, and the way to a new address.
ETHERNET = "#/settings/network/ethernet"
OPEN += [(ETHERNET, "vlan", U.ETH_BOARD + "; VG.route(); new Promise((r) => setTimeout(() => {"
          " const b = [...document.querySelectorAll('.pane button')].find((x) => x.textContent.trim() === T('Add VLAN'));"
          " if (b) b.click(); r(!!b); }, 900))"),
         (ETHERNET, "eth0", U.ETH_BOARD + "; VG.route(); new Promise((r) => setTimeout(() => r(!!document.querySelector('.pane [data-path=vnic]')), 900))"),
         (ETHERNET, "alias", U.ETH_BOARD + "; VG.route(); new Promise((r) => setTimeout(() => {"
          " const b = [...document.querySelectorAll('.pane button')].find((x) => x.textContent.trim() === T('Add alias'));"
          " if (b) b.click(); r(!!b); }, 900))"),
         (ETHERNET, "apply", U.ETH_BOARD + "; VG.route(); new Promise((r) => setTimeout(() => {"
          " document.querySelector('.pane [data-path=mtu] input').value = 1400; document.querySelector('.acts.sticky button.primary').click();"
          " setTimeout(() => r(!!document.querySelector('.netapply')), 300); }, 900))"),
         (ETHERNET, "move", U.ETH_BOARD + "; VG.route(); new Promise((r) => setTimeout(() => {"
          " const q = (k) => document.querySelector('.pane [data-path=' + k + '] input'); q('dhcp').click(); q('address').value = '192.0.2.60';"
          " document.querySelector('.acts.sticky button.primary').click();"
          " setTimeout(() => document.querySelector('.netapply button.primary').click(), 200);"
          " setTimeout(() => r(!!document.querySelector('.netmove a')), 900); }, 900))")]
CLOSE = "if (window.__api) VG.api = window.__api; if (window.__ipc) { VG.api = window.__ipc; delete window.__ipc; } document.querySelectorAll('.veil, .ctxmenu').forEach((x) => x.remove())"

SETTLED = """(() => { const m = document.getElementById('main'); if (!m) return ''; const n = m.querySelectorAll('*').length;
  const s = location.hash + n + ':' + m.textContent.length; const same = window.__fit === s; window.__fit = s;
  return same && n > 1 ? s : ''; })()"""
LINKS = """[...document.querySelectorAll('#main a[href^="#/"], #nav a[href^="#/"]')].map((a) => a.getAttribute('href'))"""


def cjk_font(dirname):
    """Machines without a Chinese font draw its texts in narrow boxes: one
    whose characters are an em wide, as a real font's are."""
    if subprocess.run(["fc-list", ":lang=zh"], capture_output=True, text=True).stdout.strip():
        return True
    try:
        from fontTools.fontBuilder import FontBuilder
        from fontTools.pens.ttGlyphPen import TTGlyphPen
    except ImportError:
        return False
    pen = TTGlyphPen(None)
    pen.moveTo((100, 0)), pen.lineTo((100, 800)), pen.lineTo((900, 800)), pen.lineTo((900, 0)), pen.closePath()
    sq = pen.glyph()
    fb = FontBuilder(1000, isTTF=True)
    fb.setupGlyphOrder([".notdef", "sq"])
    fb.setupCharacterMap({c: "sq" for r in ((0x3000, 0x3100), (0x4E00, 0xA000), (0xFF00, 0xFFF0)) for c in range(*r)})
    fb.setupGlyf({".notdef": sq, "sq": sq})
    fb.setupHorizontalMetrics({".notdef": (1000, 100), "sq": (1000, 100)})
    fb.setupHorizontalHeader(ascent=880, descent=-120)
    fb.setupNameTable({"familyName": "Fit CJK", "styleName": "Regular"})
    fb.setupOS2(sTypoAscender=880, usWinAscent=880, usWinDescent=120)
    fb.setupPost()
    os.makedirs(dirname + "/fonts", exist_ok=True)
    fb.save(dirname + "/fonts/fit-cjk.ttf")
    return True


def open_page(c, href):
    c.js("window.__fit = ''; location.hash = %s" % json.dumps(href))
    U.wait_for(lambda: c.js(SETTLED), 6, 0.12)


def login(c, base, lang):
    c.go(base + "/login")
    c.wait("!!document.querySelector('#password')")
    c.js("document.cookie = 'vigil_lang=%s; Path=/'; document.querySelector('#user').value='root';"
         "document.querySelector('#password').value='testpw'; document.querySelector('form').submit()" % lang)
    return c.wait("location.pathname === '/' && window.VG && VG.me && T.lang === '%s'" % lang, 15)


def crawl(c):
    todo, done = ["#/menu", "#/live", "#/playback", "#/settings/system", "#/settings/camera/channels/add/manual"], []
    while todo and len(done) < 150:
        h = todo.pop(0)
        if h in done:
            continue
        done.append(h)
        open_page(c, h)
        todo += [x for x in c.js(LINKS) if x not in done and x not in todo and "/console" not in x]
    return done


def measure(c, what, got, shots, lang):
    for size, w, h in SIZES:
        c.size(w, h)
        c.js("new Promise((r) => requestAnimationFrame(() => requestAnimationFrame(r)))")
        found = c.js(FIT)
        got += [(what, size, f) for f in found]
        if shots and (any(f["kind"] != "dots" for f in found) or " " in what):
            c.shot(os.path.join(shots, "fit-%s-%s-%s.png" % (lang, size, what.strip("#/").replace("/", "_").replace(" ", "_"))))
    c.size(*SIZES[0][1:])


OPENED = set()


def tour(exe, tmp, base, lang, pages, opens, shots):
    c, got = U.Chrome(exe, tmp, *SIZES[0][1:]), []
    try:
        if not login(c, base, lang):
            return [("login", "desktop", {"kind": "no-login", "text": lang, "need": 0, "have": 0, "at": ""})]
        for p in pages:
            open_page(c, p)
            measure(c, p, got, shots, lang)
        for p, name, script in opens:
            c.js(CLOSE)
            open_page(c, p)
            if U.wait_for(lambda: c.js(script), 3, 0.2):
                OPENED.add((p, name))
                time.sleep(0.25)
                measure(c, p + " " + name, got, shots, lang)
    finally:
        c.close()
    return got


def main():
    exe = U.find_chrome()
    if not exe:
        print("skip: no Chrome or Chromium")
        return 77
    # What fits is the font's too: the page's (system-ui) as it was laid out with.
    font = subprocess.run(["fc-match", "-f", "%{family}", "system-ui"], capture_output=True, text=True).stdout
    if "Noto Sans" not in font and "--any-font" not in sys.argv:
        print("skip: the desktop's font is %s, not Noto Sans (--any-font: go on)" % (font or "unknown"))
        return 77
    vigild, data = sys.argv[1], sys.argv[2]
    rest = [a for a in sys.argv[3:] if a != "--any-font"]
    arg = dict(zip(rest[::2], rest[1::2]))
    shots, langs = arg.get("--shots"), arg.get("--lang", ",".join(LANGS)).split(",")
    pw = subprocess.run(["openssl", "passwd", "-6", "testpw"], capture_output=True, text=True).stdout.strip()
    tmp = tempfile.mkdtemp(prefix="vigil-webfit-", dir=os.getcwd())
    port, cam = U.free_port(), U.free_port()
    if "zh" in langs and not cjk_font(tmp):
        print("note: no Chinese font, nor fontTools to stand in for one: zh left out")
        langs.remove("zh")
    os.environ["XDG_DATA_HOME"] = tmp
    with open(tmp + "/shadow", "w") as f:
        f.write("root:%s:19000:0:99999:7:::\n" % pw)
    with open(tmp + "/vigil.yaml", "w") as f:
        f.write("cameras:\n" + "".join("  - url: \"netip://admin:@127.0.0.1:%d/?stream=main\"\n    name: Front %d\n" % (cam, i)
                                       for i in range(2)) +
                "ui:\n  date_format: DD.MM.YYYY\n  time_format: 12h\n"
                "record:\n  path: %s/rec\n  allow_rootfs: true\n  chunk_mb: 4\n  pool_mb: 32\n"
                "api:\n  listen: \"\"\n  shadow: %s/shadow\n  users: %s/users.yaml\nweb:\n  listen: \"127.0.0.1:%d\"\n"
                "rtsp_server:\n  enabled: false\nonvif_server:\n  enabled: false\nnetip_server:\n  enabled: false\n"
                % (tmp, tmp, tmp, port))
    os.makedirs(tmp + "/rec")
    srv = subprocess.Popen([sys.executable, U.HERE + "/netip_server.py", data + "/testsrc_640x360.h264", "--port", str(cam)],
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    log = open(tmp + "/vigild.log", "w")
    vd = subprocess.Popen([vigild, "-f", tmp + "/vigil.yaml"], stdout=log, stderr=subprocess.STDOUT,
                          env=dict(os.environ, VIGIL_FAKE_DETECT="1", VIGIL_GENERIC_OUTPUTS="1920x1080@60,1280x720@60"))
    bad, npages = {}, 0
    try:
        U.wait_for(lambda: "web: web interface on" in open(tmp + "/vigild.log").read(), 10)
        base = "http://127.0.0.1:%d" % port
        c = U.Chrome(exe, tmp, *SIZES[0][1:])
        try:
            login(c, base, "en")
            pages = crawl(c)
        finally:
            c.close()
        npages = len(pages)
        with concurrent.futures.ThreadPoolExecutor(8) as ex:
            jobs = [(lang, ex.submit(tour, exe, tmp, base, lang, pages[i::2], OPEN[i::2], shots)) for lang in langs for i in range(2)]
            for lang, j in jobs:
                for p, size, f in j.result():
                    bad.setdefault((size, lang, f["kind"], f["text"]), (p, f, []))[2].append(p)
    finally:
        vd.terminate(), srv.terminate()
        vd.wait(15), srv.wait()
    n = 0
    for (size, lang, kind, text), (p, f, ps) in sorted(bad.items(), key=lambda x: (x[0][2] == "dots", x[0])):
        n += kind != "dots"
        print("%s %-7s %s %-11s '%s' needs %d has %d  %s%s  [%s]" % (
            "note" if kind == "dots" else "FAIL", size, lang, kind, text, f["need"], f["have"], p,
            " +%d" % (len(set(ps)) - 1) if len(set(ps)) > 1 else "", f["at"]))
    shut = ["%s %s" % (p, m) for p, m, _ in OPEN if (p, m) not in OPENED]
    if shut:
        print("note: not there to open: " + "; ".join(shut))
    ok = npages > 30 and len(OPENED) >= 12
    print("%d pages and %d dialogs, %s, %d texts do not fit%s" % (npages, len(OPENED), "/".join(langs), n, "" if ok else ": TOO FEW PAGES or dialogs"))
    shutil.rmtree(tmp, ignore_errors=True)
    return 1 if n or not ok else 0


if __name__ == "__main__":
    sys.exit(main())
