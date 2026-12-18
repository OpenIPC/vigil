# SPDX-License-Identifier: GPL-3.0-or-later
"""A stand-in for GitHub's releases of OpenIPC/nvtnpu-models, for the tests
of the models page (api_test.py, webui_test.py): vigild started with
VIGIL_MODELS_API=http://127.0.0.1:<port> lists and downloads from it.

    srv = models_fake.start()          # a thread; srv.port, srv.base
    srv.cut_once = "lpr-test-rec.nvtm" # the next download of it breaks half way
    srv.stop()

Releases, newest first:
  v3  a named set, lpr-test (its manifest lpr-test.json, two countries),
      the networks' own manifests beside, and a model that is not a plate set
  v2  a fixed-names set (lpr_recognizer.json), one of whose files the
      server sends wrong (its digest is not what comes): refused
  v1  a set too big for any disk (its size says a petabyte): refused before
      anything is fetched

and master's tree (/git/trees/master, files under /raw/...), for what no
release has: the face detector yunet-160x160 (its sha256 in master's
SHA256SUMS, with its manifest) and the recognizer sface-112 (no SHA256SUMS
line: its sha256 from its own manifest, which is then left out).

The files' bytes are made here; none is a real network.
"""
import hashlib
import http.server
import json
import threading
import time

REPO = "/repos/OpenIPC/nvtnpu-models/releases"
TREE = "/repos/OpenIPC/nvtnpu-models/git/trees/master"
RAW = "/raw/OpenIPC/nvtnpu-models/master/"


def blob(name, size):
    h = hashlib.sha256(name.encode()).digest()
    return (h * (size // len(h) + 1))[:size]


class Fake:
    def __init__(self):
        self.files = {}           # name -> bytes served
        self.claims = {}          # name -> (size, sha256) the release says, when not the bytes'
        self.releases = []
        self.master = {}          # path in master's tree -> name in files
        self.cut_once = None
        self.slow = set()         # served at about 400 KB/s
        self.requests = []
        self._make()

    def _add(self, tag, names):
        rel = {"tag_name": tag, "draft": False, "published_at": "2026-12-%02dT10:00:00Z" % (10 - len(self.releases)),
               "assets": []}
        for n in names:
            data = self.files[n]
            size, sha = self.claims.get(n, (len(data), hashlib.sha256(data).hexdigest()))
            rel["assets"].append({"name": n, "size": size, "digest": "sha256:" + sha,
                                  "browser_download_url": "{base}/dl/%s/%s" % (tag, n)})
        self.releases.append(rel)

    def _make(self):
        f = self.files
        man = {"name": "lpr-test", "files": {"spotter": "lpr-test-spotter", "stn": "lpr-test-stn",
                                             "rec": "lpr-test-rec", "decoder": "lpr-test-dec.bin",
                                             "region": "lpr-test-region.bin"},
               "region_head": {"codes": ["ru", "nl"]}, "chars": ["0", "1", "A"]}
        for n, s in (("lpr-test-spotter.nvtm", 40000), ("lpr-test-stn.nvtm", 3000), ("lpr-test-stn_head.bin", 900),
                     ("lpr-test-rec.nvtm", 600000), ("lpr-test-dec.bin", 20000), ("lpr-test-region.bin", 5000),
                     ("yolov8n.nvtm", 7000)):
            f[n] = blob(n, s)
        f["lpr-test.json"] = json.dumps(man).encode()
        f["lpr-test-spotter.json"] = b'{"model": {"name": "lpr-test-spotter", "output": "quads"}}'
        f["yolov8n.json"] = b'{"model": {"name": "yolov8n", "output": "boxes"}}'
        self._add("v3", ["lpr-test-spotter.nvtm", "lpr-test-spotter.json", "lpr-test-stn.nvtm",
                         "lpr-test-stn_head.bin", "lpr-test-rec.nvtm", "lpr-test-dec.bin", "lpr-test-region.bin",
                         "lpr-test.json", "yolov8n.nvtm", "yolov8n.json"])
        for n, s in (("lpr_spotter.nvtm", 30000), ("lpr_stn.nvtm", 2000), ("lpr_stn_head.bin", 800),
                     ("lpr_rec.nvtm", 50000), ("lpr_dec.bin", 9000)):
            f[n] = blob(n, s)
        rec = {"model": {"name": "lpr_recognizer", "output": "text", "charset": ["0", "A"],
                         "files": {k: hashlib.sha256(f[k]).hexdigest() for k in
                                   ("lpr_stn.nvtm", "lpr_stn_head.bin", "lpr_rec.nvtm", "lpr_dec.bin")}}}
        f["lpr_recognizer.json"] = json.dumps(rec).encode()
        f["lpr_spotter.json"] = b'{"model": {"name": "lpr_spotter", "output": "quads"}}'
        # what the server sends of lpr_dec.bin is not what the release says
        self.claims["lpr_dec.bin"] = (9000, hashlib.sha256(b"x" + f["lpr_dec.bin"][1:]).hexdigest())
        self._add("v2", ["lpr_spotter.nvtm", "lpr_spotter.json", "lpr_stn.nvtm", "lpr_stn_head.bin", "lpr_rec.nvtm",
                         "lpr_dec.bin", "lpr_recognizer.json"])
        big = {"name": "lpr-huge", "files": {"spotter": "lpr-huge-spotter", "stn": "lpr-huge-stn",
                                             "rec": "lpr-huge-rec", "decoder": "lpr-huge-dec.bin"}}
        for n in ("lpr-huge-spotter.nvtm", "lpr-huge-stn.nvtm", "lpr-huge-stn_head.bin", "lpr-huge-rec.nvtm",
                  "lpr-huge-dec.bin"):
            f[n] = blob(n, 100)
        f["lpr-huge.json"] = json.dumps(big).encode()
        self.claims["lpr-huge-rec.nvtm"] = (1 << 50, "0" * 64)
        self._add("v1", ["lpr-huge-spotter.nvtm", "lpr-huge-stn.nvtm", "lpr-huge-stn_head.bin", "lpr-huge-rec.nvtm",
                         "lpr-huge-dec.bin", "lpr-huge.json"])
        # master: the face networks, in no release
        f["yunet-160x160.nvtm"] = blob("yunet-160x160.nvtm", 30000)
        f["yunet-160x160.json"] = b'{"model": {"name": "yunet-160x160", "output": "faces"}}'
        f["sface-112.nvtm"] = blob("sface-112.nvtm", 50000)
        f["sface-112.json"] = json.dumps({"model": {"name": "sface-112", "output": "embedding", "files": {
            "sface-112.nvtm": hashlib.sha256(f["sface-112.nvtm"]).hexdigest()}}}).encode()
        f["SHA256SUMS"] = "".join("%s  out/%s\n" % (hashlib.sha256(f[n]).hexdigest(), n)
                                  for n in ("yunet-160x160.nvtm", "yunet-160x160.json")).encode()
        f["check.yml"] = b"name: check\n"
        for path in ("SHA256SUMS", "out/yunet-160x160.nvtm", "out/yunet-160x160.json", "out/sface-112.nvtm",
                     "out/sface-112.json", ".github/workflows/check.yml"):
            self.master[path] = path.split("/")[-1]

    def tree(self):
        return {"sha": "0" * 40, "truncated": False,
                "tree": [{"path": p, "type": "blob", "size": len(self.files[n])} for p, n in sorted(self.master.items())] +
                        [{"path": "out", "type": "tree"}]}


def start(port=0):
    fake = Fake()

    class H(http.server.BaseHTTPRequestHandler):
        def log_message(self, *a):
            pass

        def do_GET(self):
            fake.requests.append(self.path)
            path = self.path.split("?")[0]
            if path in (REPO, TREE):
                body = json.dumps(fake.releases if path == REPO else fake.tree()).replace("{base}", fake.base).encode()
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
                return
            parts = self.path.split("/")
            if path.startswith(RAW) and path[len(RAW):] in fake.master:
                name = fake.master[path[len(RAW):]]
            elif len(parts) == 4 and parts[1] == "dl" and parts[3] in fake.files:
                name = parts[3]
            else:
                self.send_error(404)
                return
            data = fake.files[name]
            start_at = 0
            rng = self.headers.get("Range", "")
            if rng.startswith("bytes=") and rng.endswith("-"):
                start_at = int(rng[6:-1])
            if start_at >= len(data) and data:
                self.send_response(416)
                self.send_header("Content-Range", "bytes */%d" % len(data))
                self.end_headers()
                return
            part = data[start_at:]
            self.send_response(206 if start_at else 200)
            if start_at:
                self.send_header("Content-Range", "bytes %d-%d/%d" % (start_at, len(data) - 1, len(data)))
            self.send_header("Content-Length", str(len(part)))
            self.send_header("Accept-Ranges", "bytes")
            self.end_headers()
            cut = fake.cut_once == name
            if cut:
                fake.cut_once = None
            sent = 0
            while sent < len(part):
                n = min(16384, len(part) - sent)
                if cut and sent + n > len(part) // 2:
                    self.wfile.flush()
                    self.connection.close()       # the link drops half way
                    return
                self.wfile.write(part[sent:sent + n])
                sent += n
                if name in fake.slow:
                    time.sleep(0.04)

    srv = http.server.ThreadingHTTPServer(("127.0.0.1", port), H)
    fake.port = srv.server_address[1]
    fake.base = "http://127.0.0.1:%d" % fake.port
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    fake.stop = srv.shutdown
    return fake
