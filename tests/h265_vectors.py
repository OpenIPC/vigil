#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Generate tests/h265_vectors.h: small H.265 streams from libx265 and what
test_core expects of them (h265_hdr.c), taken from ffmpeg's trace_headers
bitstream filter, which prints every syntax element with its bit position.

Run at generation time only (the tests never run ffmpeg):
    tests/h265_vectors.py [ffmpeg] > tests/h265_vectors.h
"""
import os
import random
import re
import subprocess
import sys
import tempfile

FFMPEG = sys.argv[1] if len(sys.argv) > 1 else "ffmpeg"

# name, size, frames, x265 parameters, what it covers
STREAMS = [
    ("p_only", "62x50", 6, "bframes=0:keyint=30:ref=2:crf=51",
     "IDR then P pictures; a conformance window (62x50 coded as 64x56)"),
    ("open_gop", "64x64", 20, "bframes=3:b-adapt=0:b-pyramid=1:open-gop=1:keyint=8:min-keyint=8:"
     "scenecut=0:ref=3:crf=51", "B pictures out of order, CRA pictures with RASL pictures"),
    ("sl_default", "64x64", 1, "scaling-list=default:crf=51", "scaling lists on, the default ones"),
    ("sl_custom", "64x64", 1, "scaling-list=custom.sl:crf=51", "scaling lists coded, some predicted"),
    ("temporal", "64x64", 12, "bframes=3:b-adapt=0:keyint=12:temporal-layers=3:hrd=1:vbv-maxrate=300:"
     "vbv-bufsize=300:crf=51", "three sub-layers (TemporalId > 0), HRD in the VUI"),
]


def diag(n):
    """6.5.3: the up-right diagonal scan, (x, y) per coded position."""
    out, x, y = [], 0, 0
    while len(out) < n * n:
        while y >= 0:
            if x < n and y < n:
                out.append((x, y))
            y -= 1
            x += 1
        y, x = x, 0
    return out


def custom_lists():
    """The custom.sl x265 reads (rows of each matrix in raster order) and
    the lists h265_hdr.c should end with, in coded order: [size][m] -> list,
    (size, m) -> DC."""
    rnd = random.Random(7)
    text, lists, dcs = [], {}, {}

    def mat(name, n, vals, size, m):
        text.append(name + " =\n" + "\n".join(",".join(map(str, vals[r * n:(r + 1) * n])) for r in range(n)) + "\n")
        lists[(size, m)] = [vals[y * n + x] for (x, y) in diag(n)]

    l4 = [16 + i for i in range(16)]
    mat("INTRA4X4_LUMA", 4, l4, 0, 0)
    mat("INTRA4X4_CHROMAU", 4, l4, 0, 1)           # the same as the one before: predicted
    mat("INTRA4X4_CHROMAV", 4, [16] * 16, 0, 2)     # flat: the default
    mat("INTER4X4_LUMA", 4, [rnd.randint(8, 60) for _ in range(16)], 0, 3)
    mat("INTER4X4_CHROMAU", 4, l4, 0, 4)            # the same as matrix 0
    mat("INTER4X4_CHROMAV", 4, [rnd.randint(8, 60) for _ in range(16)], 0, 5)
    for size, sz in ((1, 8), (2, 16), (3, 32)):
        for t, base in (("INTRA", 0), ("INTER", 3)):
            for c, off in (("LUMA", 0), ("CHROMAU", 1), ("CHROMAV", 2)):
                if sz == 32 and c != "LUMA":
                    continue
                mat(f"{t}{sz}X{sz}_{c}", 8, [rnd.randint(4, 200) for _ in range(64)], size, base + off)
                if sz >= 16:
                    dc = rnd.randint(4, 200)
                    text.append(f"{t}{sz}X{sz}_{c}_DC =\n{dc}\n")
                    dcs[(size, base + off)] = dc
    return "\n".join(text), lists, dcs


def nals(data):
    """Annex-B NAL units, start codes dropped."""
    out, i, n = [], 0, len(data)
    starts = [m.end() for m in re.finditer(b"\x00\x00\x01", data)]
    for k, s in enumerate(starts):
        e = starts[k + 1] - 3 if k + 1 < len(starts) else n
        while e > s and data[e - 1] == 0:
            e -= 1
        out.append(data[s:e])
    return out


def trace(path):
    """trace_headers' units after the extradata: (title, [(pos, name, nbits, value)])."""
    r = subprocess.run([FFMPEG, "-hide_banner", "-i", path, "-c", "copy", "-bsf:v", "trace_headers",
                        "-f", "null", "-"], capture_output=True, text=True)
    units, cur, in_packets = [], None, False
    for line in r.stderr.splitlines():
        m = re.match(r"\[trace_headers @ [^\]]*\] (.*)$", line)
        if not m:
            continue
        body = m.group(1)
        if body.startswith("Packet:"):
            in_packets = True
            continue
        if not in_packets:
            continue
        e = re.match(r"(\d+)\s+(\S+)\s+([01]+) = (-?\d+)$", body)
        if e:
            if cur is not None:
                cur[1].append((int(e.group(1)), e.group(2), len(e.group(3)), int(e.group(4))))
        else:
            cur = (body, [])
            units.append(cur)
    return units


ST = re.compile(r"(inter_ref_pic_set_prediction_flag|delta_idx_minus1|delta_rps_sign|abs_delta_rps_minus1|"
                r"used_by_curr_pic_flag|use_delta_flag|num_negative_pics|num_positive_pics|delta_poc_s[01]_minus1|"
                r"used_by_curr_pic_s[01]_flag)(\[|$)")
SKIPPED = re.compile(r"(pic_output_flag|colour_plane_id|slice_pic_order_cnt_lsb|short_term_ref_pic_set_sps_flag|"
                     r"short_term_ref_pic_set_idx|num_long_term_sps|num_long_term_pics|lt_idx_sps|poc_lsb_lt|"
                     r"used_by_curr_pic_lt_flag|delta_poc_msb_present_flag|delta_poc_msb_cycle_lt)(\[|$)")


def field(els, name, default=None):
    for (_, n, _, v) in els:
        if n == name:
            return v
    return default


def pictures(units):
    """Per first slice: type, tid, slice_type, lsb, hdr_skip_bits, st_rps_bits, deltas (s0, s1) with used."""
    sps_sets, max_lsb, out = [], 16, []
    for title, els in units:
        if title == "Sequence Parameter Set":
            max_lsb = 1 << (field(els, "log2_max_pic_order_cnt_lsb_minus4") + 4)
            if field(els, "num_short_term_ref_pic_sets"):
                raise SystemExit("x265 put RPS sets in the SPS: not handled here")
        if title != "Slice Segment Header" or not field(els, "first_slice_segment_in_pic_flag"):
            continue
        names = [e[1] for e in els]
        st_i = names.index("slice_type")
        st_end = els[st_i][0] + els[st_i][2]
        end = None
        st_from = st_to = None
        for (pos, n, nb, v) in els[st_i + 1:]:
            if ST.match(n):
                st_from = pos if st_from is None else st_from
                st_to = pos + nb
                continue
            if SKIPPED.match(n):
                continue
            end = pos
            break
        neg = field(els, "num_negative_pics", 0)
        pos_ = field(els, "num_positive_pics", 0)
        s0, s1, d = [], [], 0
        for i in range(neg):
            d -= field(els, f"delta_poc_s0_minus1[{i}]") + 1
            s0.append((d, field(els, f"used_by_curr_pic_s0_flag[{i}]")))
        d = 0
        for i in range(pos_):
            d += field(els, f"delta_poc_s1_minus1[{i}]") + 1
            s1.append((d, field(els, f"used_by_curr_pic_s1_flag[{i}]")))
        out.append(dict(type=field(els, "nal_unit_type"), tid=field(els, "nuh_temporal_id_plus1") - 1,
                        slice_type=field(els, "slice_type"), lsb=field(els, "slice_pic_order_cnt_lsb", 0),
                        skip=end - st_end, st_bits=(st_to - st_from) if st_from is not None else 0,
                        s0=s0, s1=s1, max_lsb=max_lsb))
    # 8.3.1, written separately from h265_hdr.c, from the first picture on
    prev = 0
    for p in out:
        t, lsb, ml = p["type"], p["lsb"], p["max_lsb"]
        if t in (19, 20):
            msb = 0
        elif 16 <= t <= 21 and p is out[0]:
            msb = 0
        else:
            plsb = prev % ml
            pmsb = prev - plsb
            if lsb < plsb and plsb - lsb >= ml // 2:
                msb = pmsb + ml
            elif lsb > plsb and lsb - plsb > ml // 2:
                msb = pmsb - ml
            else:
                msb = pmsb
        p["poc"] = msb + lsb
        if p["tid"] == 0 and not (t <= 14 and t % 2 == 0) and not (6 <= t <= 9):
            prev = p["poc"]
    return out


def c_bytes(name, data):
    lines = [f"static const uint8_t {name}[{len(data)}] = {{"]
    for i in range(0, len(data), 16):
        lines.append("    " + " ".join(f"0x{b:02x}," for b in data[i:i + 16]))
    lines.append("};")
    return "\n".join(lines)


def main():
    out = ["/* SPDX-License-Identifier: GPL-3.0-or-later */",
           "/* h265_vectors.h — generated by tests/h265_vectors.py from libx265 streams and",
           " * ffmpeg's trace_headers; do not edit. */",
           "",
           "typedef struct { int32_t delta; uint8_t used; } h265v_delta_t;",
           "typedef struct {",
           "    uint8_t type, tid, slice_type;",
           "    int32_t poc;",
           "    uint16_t skip, st_bits;",
           "    uint8_t n_s0, n_s1;",
           "    h265v_delta_t s0[8], s1[8];",
           "} h265v_pic_t;",
           ""]
    with tempfile.TemporaryDirectory() as tmp:
        text, lists, dcs = custom_lists()
        with open(os.path.join(tmp, "custom.sl"), "w") as f:
            f.write(text)
        streams = []
        for name, size, frames, params, what in STREAMS:
            path = os.path.join(tmp, name + ".hevc")
            subprocess.run([FFMPEG, "-hide_banner", "-loglevel", "error", "-y", "-f", "lavfi",
                            "-i", f"testsrc=size={size}:rate=25", "-pix_fmt", "yuv420p", "-c:v", "libx265",
                            "-frames:v", str(frames), "-x265-params", params + ":info=0:log-level=error",
                            "-f", "hevc", path], cwd=tmp, check=True, capture_output=True)
            data = open(path, "rb").read()
            pics = pictures(trace(path))
            out.append(f"/* {what} ({size}, x265 {params}) */")
            out.append(c_bytes(f"h265v_{name}", data))
            out.append(f"static const h265v_pic_t h265v_{name}_pics[{len(pics)}] = {{")
            for p in pics:
                def ds(lst):
                    return "{ " + ", ".join(f"{{ {d}, {u} }}" for d, u in lst) + " }" if lst else "{ { 0, 0 } }"
                out.append(f"    {{ {p['type']}, {p['tid']}, {p['slice_type']}, {p['poc']}, {p['skip']}, "
                           f"{p['st_bits']}, {len(p['s0'])}, {len(p['s1'])}, {ds(p['s0'])}, {ds(p['s1'])} }},")
            out.append("};")
            out.append("")
            streams.append(name)
        out.append("/* sl_custom's lists, coded (up-right diagonal) order: from custom.sl */")
        out.append("static const uint8_t h265v_sl_custom_lists[4][6][64] = {")
        for size in range(4):
            out.append("    {")
            for m in range(6):
                lst = lists.get((size, m), [])
                out.append("        { " + ", ".join(map(str, lst)) + " }," if lst else "        { 0 },")
            out.append("    },")
        out.append("};")
        out.append("static const uint8_t h265v_sl_custom_dc[2][6] = {")
        for size in (2, 3):
            out.append("    { " + ", ".join(str(dcs.get((size, m), 0)) for m in range(6)) + " },")
        out.append("};")
    print("\n".join(out))


if __name__ == "__main__":
    main()
