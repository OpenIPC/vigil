#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""i18n.py: keeps i18n/strings.tsv, the menus' languages, in step with the
code (docs/i18n.md).

  scripts/i18n.py update             add the texts new in the code, drop the gone ones
  scripts/i18n.py check              what CI runs: rows, formats, lines, order (ctest i18n)
  scripts/i18n.py missing <lang>     the texts without a translation, as "N<TAB>English"
                                     (one for those that differ only in a symbol or
                                     in how an argument is written: apply fills the rest)
  scripts/i18n.py apply <lang> FILE  "N<TAB>translation" lines for `missing`'s, or
                                     "=English<TAB>translation" ones for any row

  scripts/i18n.py chars zh           the characters the screen's Chinese needs (gen-fonts.sh)

A text is marked where it is used: _("..."), N_("..."), ui_tn(n, "...", "...")
and UI_STRINGS in the screen's C; T('...') and T.n(n, '...', '...') in the
web's JavaScript; the text and titles of its HTML; every .label and .help of
the schema; the core's own messages, found by scan_core. A row with the flag k is kept by hand: a message made elsewhere
in the recorder and translated where it is shown.
"""
import glob
import html
import os
import re
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TSV = os.path.join(ROOT, "i18n", "strings.tsv")
LANGS = ["es", "pt", "ru", "zh"]
C_ESC = {"n": "\n", "t": "\t", "r": "\r", "a": "\a", "0": "\0"}


def c_unescape(s):
    """A C or JavaScript literal's inside as text."""
    out, i, raw = [], 0, bytearray()

    def flush():
        if raw:
            out.append(raw.decode("utf-8"))
            raw.clear()

    while i < len(s):
        if s[i] != "\\":
            flush()
            out.append(s[i])
            i += 1
            continue
        c = s[i + 1]
        m = re.match(r"\\x([0-9a-fA-F]{2})", s[i:]) if c == "x" else None
        u = re.match(r"\\u([0-9a-fA-F]{4})", s[i:]) if c == "u" else None
        if m:
            raw.append(int(m[1], 16))
            i += 4
            continue
        flush()
        if u:
            out.append(chr(int(u[1], 16)))
            i += 6
            continue
        if c != "\n":
            out.append(C_ESC.get(c, c))
        i += 2
    flush()
    return "".join(out)


STR = r'"(?:[^"\\\n]|\\.)*"'
GROUP = re.compile(r'\s*(?:(' + STR + r')|([A-Z][A-Z0-9_]+)\b)', re.S)


def read(p):
    with open(os.path.join(ROOT, p), encoding="utf-8") as f:
        return f.read()


def no_comments(s):
    """C source without its comments (the literals untouched)."""
    return re.sub(r'(' + STR + r"|'(?:[^'\\\n]|\\.)*')|/\*.*?\*/|//[^\n]*",
                  lambda m: m[1] if m[1] else " " + "\n" * m[0].count("\n"), s, flags=re.S)


def group(s, i, macros):
    """The adjacent literals and string macros at s[i:]: (text or None, end)."""
    out, any_ = "", False
    while True:
        m = GROUP.match(s, i)
        if not m:
            break
        if m[1]:
            out += c_unescape(m[1][1:-1])
        elif m[2] in macros:
            out += macros[m[2]]
        else:
            return None, i
        any_, i = True, m.end()
    return (out if any_ else None), i


def c_macros(s, base):
    macros = dict(base)
    joined = s.replace("\\\n", " ")
    for m in re.finditer(r'^[ \t]*#[ \t]*define[ \t]+([A-Z]\w*)[ \t]+(?=["A-Z])([^\n]*)', joined, re.M):
        t, e = group(m[2], 0, macros)
        if t is not None and not m[2][e:].strip():
            macros[m[1]] = t
    return macros


def skip_arg(s, i):
    """Past the comma that ends the argument at s[i:]."""
    depth = 0
    while True:
        m = re.compile(STR + r"|'(?:[^'\\\n]|\\.)*'|`(?:[^`\\]|\\.)*`").match(s, i)
        if m:
            i = m.end()
            continue
        c = s[i]
        if c in "([{":
            depth += 1
        elif c in ")]}":
            depth -= 1
        elif c == "," and not depth:
            return i + 1
        i += 1


def scan_c(found):
    base = c_macros(no_comments(read("third_party/lvgl/src/font/lv_symbol_def.h")), {})
    files = sorted(glob.glob(os.path.join(ROOT, "src/ui/*.[ch]")) + glob.glob(os.path.join(ROOT, "src/app/ui_*.c")))
    for f in files:
        base.update({k: v for k, v in c_macros(no_comments(read(f)), base).items() if f.endswith(".h")})
    for f in files:
        rel = os.path.relpath(f, ROOT)
        s = no_comments(read(f))
        macros = c_macros(s, base)
        flat = s.replace("\\\n", "  ")
        if rel.endswith("ui_i18n.h"):
            for m in re.finditer(r"\bX\(S_\w+,", flat):
                found(group(flat, m.end(), macros)[0], "u", rel)
        for m in re.finditer(r"\bN?_\((?=\s*[\"A-Z])", flat):
            t, e = group(flat, m.end(), macros)
            if t is None or not re.match(r"\s*\)", flat[e:]):
                if '"' in flat[m.end():m.end() + 60].split(")")[0]:
                    sys.exit("%s: cannot read %r" % (rel, flat[m.start():m.start() + 90]))
                continue
            found(t, "uw" if rel.endswith("ui_i18n.h") else "u", rel)      # the header's: the API sends them too
        for m in re.finditer(r"\bui_tn\(", flat):
            i = skip_arg(flat, m.end())
            one, i = group(flat, i, macros)
            many, _ = group(flat, i + 1, macros)
            found(one, "u", rel)
            found(many, "u", rel)


def scan_schema(found):
    cc = os.environ.get("CC", "cc").split()
    s = subprocess.run(cc + ["-E", "-P", "-Isrc/core", "-Isrc/core/source", "-Isrc/hal", "-Isrc/arch", "-Isrc", "-Ithird_party/cJSON", "src/core/config_schema.c"],
                       cwd=ROOT, check=True, stdout=subprocess.PIPE).stdout.decode()
    for m in re.finditer(r"\.(?:label|help) = ", s):
        t, _ = group(s, m.end(), {})
        found(t, "uw", "schema")
    # the choices, named as the forms do: "overwrite" is Overwrite
    for m in re.finditer(r"static const char \*const (\w+)\[\] = \{([^}]*)\}", s):
        for w in re.findall(r'"([a-z][a-z-]{2,})"', m[2]) if m[1] != "languages" else []:
            found(w[0].upper() + w[1:], "uw", "schema")


# The core's own messages: what it puts into an err, why or msg, or into the
# events. One with a text in it (%s) is not known whole, so stays as it is; one
# with numbers is a row with {0}, {1} for them (numbered).
MSG = re.compile(r'(?:snprintf\(\s*[\w.>\-\[\]]*(?:err|why|msg|error|reason|result|note)\w*\s*,[^,]+,|events_pushk?f?\([^,]+,|'
                 r'\{ \d+, "[a-z][\w -]+",|(?:err|why|msg|error|result)\w* = |set_err\([^"]*|fail\([^"]*|refuse\([^"]*|return |job_msg\(|'
                 r'WARN_ADD\(|set_state\([^"]*|set_listening\([^"]*"",\s*|\bstate\(|api_server_state\([^"]*"",\s*|"(?:note|why|error|message|reason)",\s*)\s*(?=")')
# The API's answers about the recorder's state, which the web shows; a 400 or
# a 405 is about the request itself, the pages' own doing.
ANSWER = re.compile(r'send(?:_json)?_error\(conn, (?:404|409|5\d\d), (?=")')
TABLE = re.compile(r"/\* i18n:.*?\*/\s*[^={]*=\s*\{(.*?)\};", re.S)
PHRASE = re.compile(r"[a-z]{3,}.*[ ].*[a-z]{2,}")
NUMBER = re.compile(r"%\d*(?:hh?|ll?|z|j)?[ud]|\d+")


def numbered(t):
    """A message of the core with {0}, {1}... for each number, as ui_tm() and T.m
    look it up; None when it takes more than numbers, or over ten."""
    n = iter("{%d}" % i for i in range(99))
    k = NUMBER.sub(lambda m: next(n), t.replace("%%", "\0"))
    return None if "%" in k or "{10}" in k else k.replace("\0", "%")


def scan_core(found):
    for d in ("src/core", "src/core/source", "src/sys", "src/api", "src/app"):
        for f in sorted(glob.glob(os.path.join(ROOT, d, "*.c"))):
            if os.path.basename(f).startswith("ui_"):
                continue
            for m in TABLE.finditer(read(f)):
                for w in re.findall(STR, m[1]):
                    found(c_unescape(w[1:-1]), "uw", os.path.relpath(f, ROOT))
            s = no_comments(read(f))
            macros = c_macros(s, {})
            for m in ANSWER.finditer(s) if d == "src/api" else ():
                t, _ = group(s, m.end(), macros)
                if t and PHRASE.search(t):
                    found(t, "w", os.path.relpath(f, ROOT))
            for m in MSG.finditer(s):
                t, _ = group(s, m.end(), macros)
                # whole, or, "what: %s" and the like, its halves that are known (ui_tm, T.m)
                for p in [t] if t and "%" not in t else (t or "").split(": "):
                    if "%" in p:
                        p = numbered(p) or "%"
                    if p != "%" and "\n" not in p and PHRASE.search(p) and p == p.strip() and p.count("(") == p.count(")"):
                        found(p, "uw", os.path.relpath(f, ROOT))


def js_lit(s, i):
    m = re.compile(r"\s*('(?:[^'\\\n]|\\.)*'|" + STR + ")").match(s, i)
    return (c_unescape(m[1][1:-1]), m.end()) if m else (None, i)


def scan_web(found):
    for f in sorted(glob.glob(os.path.join(ROOT, "src/api/web/*.js"))):
        rel = os.path.relpath(f, ROOT)
        if rel.endswith("i18n.js"):
            continue
        s = read(f)
        for m in re.finditer(r"(?<![\w.$])T\(", s):
            found(js_lit(s, m.end())[0], "w", rel)
        for m in re.finditer(r"(?<![\w.$])T\.n\(", s):
            one, i = js_lit(s, skip_arg(s, m.end()))
            found(one, "w", rel)
            found(js_lit(s, i + 1)[0], "w", rel)
    for rel in ("src/api/web/index.html", "src/api/web/kvm.html"):
        s = re.sub(r"<!--.*?-->|<(script|style)\b.*?</\1>", "", read(rel), flags=re.S)
        for m in re.finditer(r">([^<>]+)<|\btitle=\"([^\"]*)\"", s):
            t = html.unescape(m[1] or m[2] or "")
            if re.search(r"[A-Za-z]{2}", t):
                found(t, "w", rel)


def scan():
    """{text: flags} of everything marked in the code."""
    out, seen = {}, {}

    def found(t, flags, where):
        if t is None:
            return
        if "w" in flags:
            t2 = t.strip()
            for fl in flags:
                k = t if fl == "u" else t2
                if k:
                    out.setdefault(k, set()).add(fl)
                    seen.setdefault(k, where)
        elif t:
            out.setdefault(t, set()).add(flags)
            seen.setdefault(t, where)

    scan_c(found)
    scan_schema(found)
    scan_web(found)
    scan_core(found)
    return out, seen


def esc(s):
    return s.replace("\\", "\\\\").replace("\n", "\\n").replace("\t", "\\t")


def unesc(s):
    return re.sub(r"\\(.)", lambda m: {"n": "\n", "t": "\t"}.get(m[1], m[1]), s)


def load():
    rows = {}
    if os.path.exists(TSV):
        with open(TSV, encoding="utf-8") as f:
            for i, l in enumerate(f):
                if not i:
                    continue
                c = l.rstrip("\n").split("\t")
                if len(c) != 2 + len(LANGS):
                    sys.exit("strings.tsv:%d: %d columns" % (i + 1, len(c)))
                rows[unesc(c[1])] = [set(c[0])] + [unesc(x) for x in c[2:]]
    return rows


def order(rows):
    return sorted(rows, key=lambda t: t.encode("utf-8"))


def save(rows):
    with open(TSV, "w", encoding="utf-8", newline="\n") as f:
        f.write("where\ten\t" + "\t".join(LANGS) + "\n")
        for t in order(rows):
            r = rows[t]
            f.write("".join(sorted(r[0], key="uwk".index)) + "\t" + esc(t) + "\t" + "\t".join(esc(x) for x in r[1:]) + "\n")


FMT = re.compile(r"%[-+#0]*(?:\*|\d+)?(?:\.(?:\*|\d+))?(?:hh|h|ll|l|z|j)?[a-zA-Z%]")


def problems(t, flags, tr):
    """What is wrong with the translation `tr` of `t`."""
    if "u" in flags and [re.sub(r"^%[-+ #0]*\d*", "%", x) for x in FMT.findall(t)] != \
            [re.sub(r"^%[-+ #0]*\d*", "%", x) for x in FMT.findall(tr)]:
        yield "its %-arguments are not the English ones in their order"
    if sorted(set(re.findall(r"\{\d\}", t))) != sorted(set(re.findall(r"\{\d\}", tr))):
        yield "its {n} arguments are not the English ones"
    if t.count("\n") != tr.count("\n"):
        yield "another number of lines"
    if re.findall(r"[\ue000-\uf8ff]", t) != re.findall(r"[\ue000-\uf8ff]", tr):
        yield "other symbols"
    if "u" in flags and (t[:1] == " ") != (tr[:1] == " ") or "u" in flags and (t[-1:] == " ") != (tr[-1:] == " "):
        yield "a space at its start or end lost or added"
    if re.search(r"[\x00-\x09\x0b-\x1f]", tr):
        yield "a control character"


EDGE = re.compile(r"^([\ue000-\uf8ff\s]*)(.*?)(\s*)$", re.S)
ARG = re.compile(FMT.pattern + r"|\{\d\}")


def core(t):
    """`t` as its twins share it: without the symbol before it and the spaces
    around it, each argument as \\0; and what it takes to put it back."""
    pre, mid, post = EDGE.match(t).groups()
    args = [a for a in ARG.findall(mid) if a != "%%"]
    web = [a for a in args if a[0] == "{"]
    if web != ["{%d}" % i for i in range(len(web))]:            # not in order: a text of its own
        return mid, pre, post, []
    return ARG.sub(lambda m: "%" if m[0] == "%%" else "\0", mid), pre, post, args


def twins(rows, k):
    """{core: the row that has the translation}, and the rows it is the same for."""
    out = {}
    for t in order(rows):
        out.setdefault(core(t)[0], []).append(t)
    return out


def fill(rows, k):
    """Give each row without a translation its twin's."""
    n = 0
    for c, ts in twins(rows, k).items():
        src = next((t for t in ts if rows[t][k]), None)
        if not src or len(ts) < 2:
            continue
        tc, _, _, targs = core(rows[src][k])
        if tc.count("\0") != c.count("\0"):                      # {n} in another order: not to be copied blindly
            continue
        for t in ts:
            if rows[t][k]:
                continue
            _, pre, post, args = core(t)
            it = iter(args)
            u = any(a[0] == "%" for a in args) or ("u" in rows[t][0] and "%%" in t)
            tr = pre + "".join(next(it) if ch == "\0" else "%%" if ch == "%" and u else ch for ch in tc) + post
            if not list(problems(t, rows[t][0], tr)):
                rows[t][k] = tr
                n += 1
    return n


def check():
    code, seen = scan()
    rows, bad = load(), []
    for t, fl in code.items():
        if t not in rows:
            bad.append("%s: not in strings.tsv: %r" % (seen[t], t[:80]))
        elif rows[t][0] - {"k"} != fl:
            bad.append("%s: flags %s, not %s: %r" % (seen[t], "".join(rows[t][0]), "".join(fl), t[:80]))
    for t, r in rows.items():
        if t not in code and "k" not in r[0]:
            bad.append("no longer in the code: %r" % t[:80])
        for l, tr in zip(LANGS, r[1:]):
            if not tr:
                bad.append("no %s: %r" % (l, t[:80]))
            else:
                bad += ["%s: %s: %r -> %r" % (l, p, t[:80], tr[:80]) for p in problems(t, r[0], tr)]
    font = os.path.join(ROOT, "src/ui/fonts/vg_font_cjk_12.c")
    if os.path.exists(font):
        with open(font, encoding="utf-8") as f:
            lost = set(chars(rows, "zh")) - set(re.search(r"--symbols (\S*)", f.read(200000))[1])
        if lost:
            bad.append("not in the Chinese fonts, run scripts/gen-fonts.sh: " + "".join(sorted(lost)))
    with open(TSV, encoding="utf-8") as f:
        have = [unesc(l.split("\t")[1]) for l in f][1:]
    if have != order(rows):
        bad.append("not sorted")
    for b in bad[:60]:
        print(b)
    if bad:
        print("%d problems; scripts/i18n.py update brings the rows up to date (docs/i18n.md)" % len(bad))
    return 1 if bad else 0


def chars(rows, lang):
    """The characters beyond the menus' own fonts (Latin, Cyrillic) in the screen's texts."""
    k = 1 + LANGS.index(lang)
    texts = [r[k] for r in rows.values() if "u" in r[0]] + ["\u7b80\u4f53\u4e2d\u6587"]      # and the language's own name
    return "".join(sorted({c for t in texts for c in t if "\u2e80" <= c < "\ue000" or c > "\uf900"}))


def update():
    code, _ = scan()
    old, rows = load(), {}
    for t, fl in code.items():
        rows[t] = [fl | (old[t][0] & {"k"} if t in old else set())] + (old[t][1:] if t in old else [""] * len(LANGS))
    for t, r in old.items():
        if t not in rows and "k" in r[0]:
            rows[t] = r
    save(rows)
    print("%d texts: %d new, %d gone" % (len(rows), len(set(rows) - set(old)), len(set(old) - set(rows))))


def main():
    cmd = sys.argv[1] if len(sys.argv) > 1 else ""
    if cmd == "update":
        update()
    elif cmd == "check":
        sys.exit(check())
    elif cmd == "chars":
        print(chars(load(), sys.argv[2]), end="")
    elif cmd in ("missing", "apply"):
        rows, k = load(), 1 + LANGS.index(sys.argv[2])
        todo = [ts[0] for ts in twins(rows, k).values() if not any(rows[t][k] for t in ts)]
        if cmd == "missing":
            for i, t in enumerate(todo):
                print("%d\t%s" % (i, esc(t)))
            return
        n, bad = 0, 0
        with open(sys.argv[3], encoding="utf-8") as f:
            for l in f:
                a, _, tr = l.rstrip("\n").partition("\t")
                t = unesc(a[1:]) if a.startswith("=") else todo[int(a)] if a.isdigit() and int(a) < len(todo) else None
                if t not in rows or not tr:
                    print("no such row: %s" % l.rstrip()[:90])
                    bad += 1
                    continue
                tr = unesc(tr)
                p = list(problems(t, rows[t][0], tr))
                if p:
                    print("%s: %s: %r -> %r" % (a[:60], "; ".join(p), t[:70], tr[:70]))
                    bad += 1
                    continue
                rows[t][k] = tr
                n += 1
        print("%d applied, %d refused, %d the same as those" % (n, bad, fill(rows, k)))
        save(rows)
    else:
        sys.exit(__doc__)


if __name__ == "__main__":
    main()
