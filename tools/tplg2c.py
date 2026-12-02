#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
#
# Copyright (c) 2026 Joseph Maloney
#
# tplg2c.py: turn a SOF IPC3 topology (.tplg) into the static C tables that
# sof(4) replays after fw_ready (E39 T6). The kernel has no topology parser:
# what this script writes is reviewed and committed, so every number the
# driver sends can be traced back to the .tplg.
#
# The .tplg is read with tplgtool2.py from thesofproject/sof-test
# (BSD-3-Clause), which is not copied here: pass its location with
# --tplgtool. The mapping from widgets and tokens to IPC3 messages follows
# what Linux sound/soc/sof/ipc3-topology.c, topology.c and sof-audio.c do
# for a dynamic pipeline (dual GPL-2.0-only OR BSD-3-Clause; nothing is
# copied, the rules are restated here):
#
#  - every widget gets a component id: its index in the file's widget list;
#  - a widget belongs to the pipeline in its block's header index;
#  - a scheduler widget becomes PIPE_NEW, with sched_id the component id of
#    the widget named in its stream name;
#  - a PCM direction is set up by walking the DAPM graph from its host
#    widget (playback) or from its DAI widgets (capture) towards the sinks:
#    each widget's pipeline first (PIPE_NEW), then the widget (COMP_NEW,
#    BUFFER_NEW, and DAI_CONFIG with the HW_PARAMS flag after a DAI); then
#    a COMP_CONNECT per route that has a buffer at one end; then
#    PIPE_COMPLETE per pipeline, in the order they were met;
#  - freeing goes the same way: DAI_CONFIG with HW_FREE before a DAI's
#    COMP_FREE, and PIPE_FREE once the last widget of a pipeline is gone;
#  - a component carries its UUID as 16 bytes of extended data, after any
#    process data;
#  - a process component carries its binary controls' data (without the
#    32-byte ABI header) when the whole message fits in 384 bytes;
#  - a PGA's min/max gain comes from its volume control's dB scale.
#
# usage:
#   tplg2c.py --tplgtool <dir with tplgtool2.py> --name <name> \
#       --pcm <id>[,<id>...] [--source <text>] <file.tplg> -o <out.c>
#   tplg2c.py --tplgtool <dir> --list --pcm <ids> <file.tplg>
#
# --list prints the kept widgets one per line ("<comp id> <type> <name>
# pipeline <n>"), the format of dev.sof.N.tplg_widgets, so the two can be
# compared with diff(1).

import argparse
import hashlib
import os
import re
import struct
import sys

SOF_IPC_MSG_MAX_SIZE = 384
VOLUME_FWL = 16
VOL_TWENTIETH_ROOT_OF_TEN = 73533
VOL_FORTIETH_ROOT_OF_TEN = 69419

FRAME_FMT = {"s16le": 0, "s24le": 1, "s32le": 2, "float": 3}
FRAME_NAME = {0: "SOF_IPC_FRAME_S16_LE", 1: "SOF_IPC_FRAME_S24_4LE",
              2: "SOF_IPC_FRAME_S32_LE", 3: "SOF_IPC_FRAME_FLOAT"}
DAI_TYPE = {"SSP": ("SOF_DAI_INTEL_SSP", 1), "DMIC": ("SOF_DAI_INTEL_DMIC", 2),
            "HDA": ("SOF_DAI_INTEL_HDA", 3), "ALH": ("SOF_DAI_INTEL_ALH", 4)}
PROCESS = {"EQFIR": ("SOF_PROCESS_EQFIR", "SOF_COMP_EQ_FIR"),
           "EQIIR": ("SOF_PROCESS_EQIIR", "SOF_COMP_EQ_IIR"),
           "CHAN_SELECTOR": ("SOF_PROCESS_CHAN_SELECTOR", "SOF_COMP_SELECTOR"),
           "MUX": ("SOF_PROCESS_MUX", "SOF_COMP_MUX"),
           "DEMUX": ("SOF_PROCESS_DEMUX", "SOF_COMP_DEMUX"),
           "DCBLOCK": ("SOF_PROCESS_DCBLOCK", "SOF_COMP_DCBLOCK")}

# Vendor tuple types (snd_soc_tplg_vendor_array.type).
TUPLE_UUID, TUPLE_STRING, TUPLE_BOOL, TUPLE_BYTE, TUPLE_WORD, TUPLE_SHORT = range(6)

# Tokens (include/uapi/sound/sof/tokens.h).
TKN = {
    "BUF_SIZE": 100, "BUF_CAPS": 101, "BUF_FLAGS": 102,
    "DAI_TYPE": 154, "DAI_INDEX": 155, "DAI_DIRECTION": 156,
    "SCHED_PERIOD": 200, "SCHED_PRIORITY": 201, "SCHED_MIPS": 202,
    "SCHED_CORE": 203, "SCHED_FRAMES": 204, "SCHED_TIME_DOMAIN": 205,
    "SCHED_DYNAMIC_PIPELINE": 206,
    "VOLUME_RAMP_STEP_TYPE": 250, "VOLUME_RAMP_STEP_MS": 251,
    "PCM_DMAC_CONFIG": 353,
    "COMP_PERIOD_SINK_COUNT": 400, "COMP_PERIOD_SOURCE_COUNT": 401,
    "COMP_FORMAT": 402, "COMP_CORE_ID": 404, "COMP_UUID": 405,
    "INTEL_SSP_CLKS_CONTROL": 500, "INTEL_SSP_MCLK_ID": 501,
    "INTEL_SSP_SAMPLE_BITS": 502, "INTEL_SSP_FRAME_PULSE_WIDTH": 503,
    "INTEL_SSP_QUIRKS": 504, "INTEL_SSP_TDM_PADDING_PER_SLOT": 505,
    "INTEL_SSP_BCLK_DELAY": 506,
    "PROCESS_TYPE": 900,
    "INTEL_ALH_RATE": 1400, "INTEL_ALH_CH": 1401,
    "INTEL_HDA_RATE": 1500, "INTEL_HDA_CH": 1501,
}


def die(msg):
    sys.exit("tplg2c: " + msg)


def tokname(tok):
    """A token as tplgtool2 gives it (an int-like enum string) to its id."""
    try:
        return int(tok)
    except (TypeError, ValueError):
        name = str(tok)
        if name.startswith("SOF_TKN_"):
            name = name[len("SOF_TKN_"):]
        return TKN.get(name.upper(), name)


def parse_vendor_arrays(blob):
    """Decode raw private data (snd_soc_tplg_vendor_array...) to tokens."""
    out = {}
    off = 0
    while off + 12 <= len(blob):
        size, vtype, num = struct.unpack_from("<III", blob, off)
        if size < 12 or off + size > len(blob):
            break
        p = off + 12
        for _ in range(num):
            if vtype == TUPLE_UUID:
                tok = struct.unpack_from("<I", blob, p)[0]
                out[tok] = bytes(blob[p + 4:p + 20])
                p += 20
            elif vtype == TUPLE_STRING:
                tok = struct.unpack_from("<I", blob, p)[0]
                out[tok] = blob[p + 4:p + 48].split(b"\0")[0].decode()
                p += 48
            else:
                tok, val = struct.unpack_from("<II", blob, p)
                out[tok] = val
                p += 8
        off += size
    return out


def widget_tokens(ww):
    """Tokens of a widget's private data, keyed by token id."""
    out = {}
    pv = ww.get("priv")
    if isinstance(pv, (bytes, bytearray)):
        return parse_vendor_arrays(pv)
    for va in pv or []:
        for e in va["elems"]:
            tok = tokname(e["token"])
            if "uuid" in e:
                out[tok] = bytes(e["uuid"])
            elif "string" in e:
                out[tok] = str(e["string"])
            else:
                v = e["value"]
                out[tok] = v if isinstance(v, (bytes, str)) else int(v)
    return out


def link_tokens(link):
    pv = link.get("priv")
    if isinstance(pv, (bytes, bytearray)):
        return parse_vendor_arrays(pv)
    raw = b""
    for va in pv or []:
        if isinstance(va, (bytes, bytearray)):
            raw += va
    return parse_vendor_arrays(raw) if raw else {}


def vol_shift_64(i, x):
    if x == 0:
        return i & 0xffffffff
    return (((i >> (x - 1)) + 1) >> 1) & 0xffffffff


def vol_pow32(a, exp, fwl):
    power = 1 << fwl
    if exp == 0:
        return power
    for _ in range(abs(exp)):
        power = vol_shift_64(power * a, fwl)
    if exp > 0:
        return power
    return ((1 << (fwl << 1)) // power) & 0xffffffff


def vol_gain(value, tlv_min_db, tlv_step, tlv_mute):
    """Linear Q1.16 gain of a volume step, as the Linux SOF driver gives it."""
    if value == 0 and tlv_mute:
        return 0
    db = tlv_min_db + (value * tlv_step) // 100
    gain = vol_pow32(VOL_TWENTIETH_ROOT_OF_TEN, db, VOLUME_FWL)
    f_step = tlv_step - (tlv_step // 100)
    if f_step == 50 and (value & 1):
        gain = vol_shift_64(gain * VOL_FORTIETH_ROOT_OF_TEN, VOLUME_FWL)
    return gain


def s32(v):
    v &= 0xffffffff
    return v - (1 << 32) if v & 0x80000000 else v


def cident(name):
    return re.sub(r"[^A-Za-z0-9]", "_", name)


def cbytes(data, indent="\t\t"):
    lines = []
    for i in range(0, len(data), 12):
        lines.append(indent + ", ".join("0x%02x" % b for b in data[i:i + 12]) + ",")
    return "\n".join(lines)


class Widget:
    def __init__(self, comp_id, raw, pipeline_id):
        ww = raw["widget"]
        self.comp_id = comp_id
        self.raw = raw
        self.type = str(ww["id"])
        self.name = str(ww["name"])
        self.sname = str(ww["sname"])
        self.pipeline_id = pipeline_id
        self.tok = widget_tokens(ww)
        self.kcontrols = list(raw.get("kcontrols") or [])
        self.core = self.tok.get(TKN["COMP_CORE_ID"], 0)
        if self.type == "SCHEDULER":
            self.core = self.tok.get(TKN["SCHED_CORE"], 0)

    @property
    def virtual(self):
        return self.type in ("INPUT", "OUTPUT", "OUT_DRV")


class Tplg:
    def __init__(self, tplgtool, path):
        sys.path.insert(0, tplgtool)
        try:
            import tplgtool2  # noqa: E402
        finally:
            sys.path.pop(0)
        self.t = tplgtool2
        raw = tplgtool2.TplgBinaryFormat().parse_file(path)
        self.widgets = []
        self.routes = []
        self.pcms = []
        self.links = []
        for item in raw:
            htype = str(item["header"]["type"])
            index = int(item["header"]["index"])
            blocks = item["blocks"]
            if htype == "DAPM_WIDGET":
                for b in blocks:
                    self.widgets.append(Widget(len(self.widgets), b, index))
            elif htype == "DAPM_GRAPH":
                for b in blocks:
                    self.routes.append((str(b["source"]), str(b["sink"]),
                                        str(b["control"])))
            elif htype == "PCM":
                self.pcms.extend(blocks)
            elif htype in ("DAI_LINK", "BACKEND_LINK"):
                self.links.extend(blocks)
        self.by_name = {w.name: w for w in self.widgets}
        self.sched = {}
        for w in self.widgets:
            if w.type == "SCHEDULER":
                self.sched[w.pipeline_id] = w

    def sinks(self, w):
        return [self.by_name[s] for src, s, _ in self.routes
                if src == w.name and s in self.by_name]

    def sources(self, w):
        return [self.by_name[s] for s, snk, _ in self.routes
                if snk == w.name and s in self.by_name]

    def link_for(self, dai):
        for l in self.links:
            if str(l["name"]) == dai.sname:
                return l
        die("no DAI link named %r for %s" % (dai.sname, dai.name))


def pcm_host(tp, pcm, direction):
    """The host widget of one PCM direction: AIF_IN/AIF_OUT named by caps."""
    cap = pcm["caps"][direction]
    want = "AIF_IN" if direction == 0 else "AIF_OUT"
    name = str(cap["name"])
    for w in tp.widgets:
        if w.type == want and w.sname == name:
            return w
    die("PCM %d: no %s widget for stream %r" % (pcm["pcm_id"], want, name))


def walk(tp, start, allowed, out, seen):
    if start.name in seen or start.name not in allowed:
        return
    seen.add(start.name)
    out.append(start)
    for s in tp.sinks(start):
        walk(tp, s, allowed, out, seen)


def reach(tp, start, forward):
    seen = set()
    todo = [start]
    while todo:
        w = todo.pop()
        if w.name in seen:
            continue
        seen.add(w.name)
        todo.extend(tp.sinks(w) if forward else tp.sources(w))
    return seen


def pcm_path(tp, pcm, direction):
    """Widgets of one PCM direction in Linux's set-up order."""
    host = pcm_host(tp, pcm, direction)
    if direction == 0:
        allowed = reach(tp, host, True)
        starts = [host]
    else:
        allowed = reach(tp, host, False)
        starts = [w for w in tp.widgets if w.name in allowed and w.type == "DAI_OUT"]
    out, seen = [], set()
    for s in starts:
        walk(tp, s, allowed, out, seen)
    return host, [w for w in out if not w.virtual]


class Gen:
    def __init__(self, tp, name):
        self.tp = tp
        self.name = name
        self.decls = []
        self.emitted = {}
        self.asserts = []

    def config(self, w):
        fmt = w.tok.get(TKN["COMP_FORMAT"])
        ff = FRAME_NAME[FRAME_FMT[fmt]] if fmt is not None else "0"
        return ("\t\t.config = {\n"
                "\t\t\t.hdr = { .size = sizeof(struct sof_ipc_comp_config) },\n"
                "\t\t\t.periods_sink = %d,\n"
                "\t\t\t.periods_source = %d,\n"
                "\t\t\t.frame_fmt = %s,\n"
                "\t\t},\n" % (w.tok.get(TKN["COMP_PERIOD_SINK_COUNT"], 0),
                              w.tok.get(TKN["COMP_PERIOD_SOURCE_COUNT"], 0), ff))

    def comp(self, w, ctype, size):
        uuid = w.tok.get(TKN["COMP_UUID"])
        ext = 16 if uuid and any(uuid) else 0
        return ("\t\t.comp = {\n"
                "\t\t\t.hdr = {\n"
                "\t\t\t\t.size = %d,\n"
                "\t\t\t\t.cmd = SOF_IPC_GLB_TPLG_MSG | SOF_IPC_TPLG_COMP_NEW,\n"
                "\t\t\t},\n"
                "\t\t\t.id = %d,\n"
                "\t\t\t.type = %s,\n"
                "\t\t\t.pipeline_id = %d,\n"
                "\t\t\t.core = %d,\n"
                "\t\t\t.ext_data_length = %d,\n"
                "\t\t},\n" % (size + ext, w.comp_id, ctype, w.pipeline_id,
                              w.core, ext)), uuid if ext else None

    def emit_comp(self, w, stype, ctype, size, body, data=None, comment=""):
        ident = "w_" + cident(w.name)
        head, uuid = self.comp(w, ctype, size + (len(data) if data else 0))
        members = "\tstruct %s c;\n" % stype
        init = "\t.c = {\n" + head + body + "\t},\n"
        if data:
            members += "\tuint8_t data[%d];\n" % len(data)
            init += "\t.data = {\n" + cbytes(data) + "\n\t},\n"
        if uuid:
            members += "\tuint8_t uuid[SOF_UUID_SIZE];\n"
            init += "\t.uuid = {\n" + cbytes(uuid) + "\n\t},\n"
        total = size + (len(data) if data else 0) + (16 if uuid else 0)
        if total > SOF_IPC_MSG_MAX_SIZE:
            die("%s: COMP_NEW is %d bytes" % (w.name, total))
        self.decls.append("/* %s: %s, comp %d, pipeline %d%s */\n"
                          "static const struct {\n%s} __packed %s = {\n%s};\n"
                          "_Static_assert(sizeof(%s) == %d, \"%s\");\n"
                          % (w.name, ctype, w.comp_id, w.pipeline_id, comment,
                             members, ident, init, ident, total, w.name))
        return "&%s.c.comp.hdr" % ident

    def widget_msg(self, w):
        t = w.type
        if t in ("AIF_IN", "AIF_OUT"):
            body = self.config(w) + (
                "\t\t.direction = %s,\n" % ("SOF_IPC_STREAM_PLAYBACK" if t == "AIF_IN"
                                           else "SOF_IPC_STREAM_CAPTURE"))
            if TKN["PCM_DMAC_CONFIG"] in w.tok:
                body += "\t\t.dmac_config = %d,\n" % w.tok[TKN["PCM_DMAC_CONFIG"]]
            return self.emit_comp(w, "sof_ipc_comp_host", "SOF_COMP_HOST", 76, body)
        if t == "MIXER":
            return self.emit_comp(w, "sof_ipc_comp_mixer", "SOF_COMP_MIXER", 64,
                                  self.config(w))
        if t == "PGA":
            return self.pga(w)
        if t == "EFFECT":
            return self.process(w)
        if t in ("DAI_IN", "DAI_OUT"):
            dt = w.tok.get(TKN["DAI_TYPE"])
            if dt not in DAI_TYPE:
                die("%s: DAI type %r not handled" % (w.name, dt))
            body = self.config(w) + (
                "\t\t.direction = %s,\n"
                "\t\t.dai_index = %d,\n"
                "\t\t.type = %s,\n" % (
                    "SOF_IPC_STREAM_CAPTURE" if w.tok.get(TKN["DAI_DIRECTION"], 0)
                    else "SOF_IPC_STREAM_PLAYBACK",
                    w.tok.get(TKN["DAI_INDEX"], 0), DAI_TYPE[dt][0]))
            return self.emit_comp(w, "sof_ipc_comp_dai", "SOF_COMP_DAI", 80, body)
        if t == "BUFFER":
            ident = "w_" + cident(w.name)
            self.decls.append(
                "/* %s: buffer, comp %d, pipeline %d */\n"
                "static const struct sof_ipc_buffer %s = {\n"
                "\t.comp = {\n"
                "\t\t.hdr = {\n"
                "\t\t\t.size = sizeof(struct sof_ipc_buffer),\n"
                "\t\t\t.cmd = SOF_IPC_GLB_TPLG_MSG | SOF_IPC_TPLG_BUFFER_NEW,\n"
                "\t\t},\n"
                "\t\t.id = %d,\n"
                "\t\t.type = SOF_COMP_BUFFER,\n"
                "\t\t.pipeline_id = %d,\n"
                "\t\t.core = %d,\n"
                "\t},\n"
                "\t.size = %d,\n"
                "\t.caps = 0x%x,\n"
                "\t.flags = 0x%x,\n"
                "};\n" % (w.name, w.comp_id, w.pipeline_id, ident, w.comp_id,
                          w.pipeline_id, w.core, w.tok.get(TKN["BUF_SIZE"], 0),
                          w.tok.get(TKN["BUF_CAPS"], 0), w.tok.get(TKN["BUF_FLAGS"], 0)))
            return "&%s.comp.hdr" % ident
        die("%s: widget type %s not handled" % (w.name, t))

    def pga(self, w):
        chans, vmin, vmax, note = 0, 0, 0, ""
        for kc in w.kcontrols:
            hdr = kc["hdr"]
            if str(hdr["type"]) != "MIXER":
                continue
            tlv = hdr["tlv"]
            if str(tlv["type"]) != "DB_SCALE":
                continue
            sc = tlv["scale"]
            body = kc["body"]
            mn, step, mute = s32(sc["min"]) // 100, int(sc["step"]), int(sc["mute"])
            mx = int(body["max"])
            chans = int(body["num_channels"])
            vmin = vol_gain(int(body["min"]), mn, step, mute)
            vmax = vol_gain(mx, mn, step, mute)
            note = ("\n * %s: %d steps of %d.%02d dB from %d dB%s" %
                    (hdr["name"], mx, step // 100, step % 100, mn,
                     ", step 0 mutes" if mute else ""))
            break
        body = self.config(w) + (
            "\t\t.channels = %d,\n"
            "\t\t.min_value = 0x%x,\n"
            "\t\t.max_value = 0x%x,\n"
            "\t\t.ramp = %d,\n"
            "\t\t.initial_ramp = %d,\n" % (
                chans, vmin, vmax, w.tok.get(TKN["VOLUME_RAMP_STEP_TYPE"], 0),
                w.tok.get(TKN["VOLUME_RAMP_STEP_MS"], 0)))
        return self.emit_comp(w, "sof_ipc_comp_volume", "SOF_COMP_VOLUME", 84, body,
                              comment=note)

    def process(self, w):
        pt = w.tok.get(TKN["PROCESS_TYPE"])
        if pt not in PROCESS:
            die("%s: process type %r not handled" % (w.name, pt))
        data = b""
        notes = []
        for kc in w.kcontrols:
            hdr = kc["hdr"]
            if str(hdr["type"]) != "BYTES":
                die("%s: process control %s is not binary" % (w.name, hdr["name"]))
            blob = bytes(kc["body"]["priv"])
            magic, btype, size, abi = struct.unpack_from("<IIII", blob, 0)
            if magic != 0x00464f53 or 32 + size > len(blob):
                die("%s: control %s has no valid ABI header" % (w.name, hdr["name"]))
            data += blob[32:32 + size]
            notes.append("%s: %d bytes, type %d, ABI 0x%08x" % (hdr["name"], size,
                                                               btype, abi))
        uuid_len = 16 if w.tok.get(TKN["COMP_UUID"]) else 0
        if 100 + len(data) + uuid_len > SOF_IPC_MSG_MAX_SIZE:
            die("%s: process data of %d bytes does not fit in COMP_NEW; "
                "sending it separately is not implemented" % (w.name, len(data)))
        body = self.config(w) + (
            "\t\t.size = %d,\n"
            "\t\t.type = %s,\n" % (len(data), PROCESS[pt][0]))
        note = "".join("\n * " + n for n in notes)
        return self.emit_comp(w, "sof_ipc_comp_process", PROCESS[pt][1], 100, body,
                              data=data, comment=note)

    def pipe_new(self, s):
        sched = self.tp.by_name.get(s.sname)
        if sched is None:
            die("%s schedules on unknown widget %r" % (s.name, s.sname))
        ident = "p_%d" % s.pipeline_id
        t = s.tok
        self.decls.append(
            "/* %s: pipeline %d, comp %d, scheduled by %s (comp %d) */\n"
            "static const struct sof_ipc_pipe_new %s = {\n"
            "\t.hdr = {\n"
            "\t\t.size = sizeof(struct sof_ipc_pipe_new),\n"
            "\t\t.cmd = SOF_IPC_GLB_TPLG_MSG | SOF_IPC_TPLG_PIPE_NEW,\n"
            "\t},\n"
            "\t.comp_id = %d,\n"
            "\t.pipeline_id = %d,\n"
            "\t.sched_id = %d,\n"
            "\t.core = %d,\n"
            "\t.period = %d,\n"
            "\t.priority = %d,\n"
            "\t.period_mips = %d,\n"
            "\t.frames_per_sched = %d,\n"
            "\t.time_domain = %d,\n"
            "};\n" % (s.name, s.pipeline_id, s.comp_id, sched.name, sched.comp_id,
                      ident, s.comp_id, s.pipeline_id, sched.comp_id,
                      t.get(TKN["SCHED_CORE"], 0), t.get(TKN["SCHED_PERIOD"], 0),
                      t.get(TKN["SCHED_PRIORITY"], 0), t.get(TKN["SCHED_MIPS"], 0),
                      t.get(TKN["SCHED_FRAMES"], 0), t.get(TKN["SCHED_TIME_DOMAIN"], 0)))
        return "&%s.hdr" % ident

    def simple(self, ident, comment, stype, cmd, fields):
        self.decls.append("/* %s */\nstatic const struct %s %s = {\n"
                          "\t.hdr = {\n\t\t.size = sizeof(struct %s),\n"
                          "\t\t.cmd = %s,\n\t},\n%s};\n"
                          % (comment, stype, ident, stype, cmd,
                             "".join("\t.%s = %s,\n" % f for f in fields)))
        return "&%s.hdr" % ident

    def dai_config(self, w, flags, suffix):
        link = self.tp.link_for(w)
        lt = link_tokens(link)
        dt = w.tok.get(TKN["DAI_TYPE"])
        hws = list(link["hw_config"])[:int(link["num_hw_configs"])]
        if not hws:
            die("link %s has no hw_config" % link["name"])
        hw = next((h for h in hws
                   if int(h["id"]) == int(link["default_hw_config_id"])), hws[0])
        fmt = int(hw["fmt"])
        fields = [("type", DAI_TYPE[dt][0]),
                  ("dai_index", str(w.tok.get(TKN["DAI_INDEX"], 0))),
                  ("flags", flags)]
        comment = "%s: DAI_CONFIG of link %s (%s)" % (w.name, link["name"], suffix)
        if dt == "ALH":
            fields.append(("format", str(fmt)))
            fields.append(("alh", "{\n\t\t.hdr = { .size = sizeof(struct "
                           "sof_ipc_dai_alh_params) },\n"
                           "\t\t.rate = %d,\n\t\t.channels = %d,\n\t}" % (
                               lt.get(TKN["INTEL_ALH_RATE"], 0),
                               lt.get(TKN["INTEL_ALH_CH"], 0))))
            comment += (";\n * the ALH stream id is the SoundWire PDI's and is "
                        "filled in when the stream starts (T13)")
        elif dt == "SSP":
            # sof_dai_set_format(): the clock roles and inversions.
            cp = str(hw["bclk_provider"]) == "CP"
            fp = str(hw["fsync_provider"]) == "CP"
            prov = ("SOF_DAI_FMT_CBP_CFP" if cp and fp else
                    "SOF_DAI_FMT_CBP_CFC" if cp else
                    "SOF_DAI_FMT_CBC_CFP" if fp else "SOF_DAI_FMT_CBC_CFC")
            ib, iff = bool(hw["invert_bclk"]), bool(hw["invert_fsync"])
            inv = ("SOF_DAI_FMT_IB_IF" if ib and iff else "SOF_DAI_FMT_IB_NF" if ib
                   else "SOF_DAI_FMT_NB_IF" if iff else "SOF_DAI_FMT_NB_NF")
            fields.append(("format", "%d | %s | %s" % (fmt & 0xf, prov, inv)))
            quirks = lt.get(TKN["INTEL_SSP_QUIRKS"], 0)
            fields.append(("ssp", (
                "{\n\t\t.hdr = { .size = sizeof(struct sof_ipc_dai_ssp_params) },\n"
                "\t\t.mclk_id = %d,\n\t\t.mclk_rate = %d,\n\t\t.fsync_rate = %d,\n"
                "\t\t.bclk_rate = %d,\n\t\t.tdm_slots = %d,\n\t\t.rx_slots = 0x%x,\n"
                "\t\t.tx_slots = 0x%x,\n\t\t.sample_valid_bits = %d,\n"
                "\t\t.tdm_slot_width = %d,\n\t\t.mclk_direction = %d,\n"
                "\t\t.frame_pulse_width = %d,\n\t\t.tdm_per_slot_padding_flag = %d,\n"
                "\t\t.clks_control = 0x%x,\n\t\t.quirks = 0x%x,\n"
                "\t\t.bclk_delay = %d,\n\t}") % (
                    lt.get(TKN["INTEL_SSP_MCLK_ID"], 0), int(hw["mclk_rate"]),
                    int(hw["fsync_rate"]), int(hw["bclk_rate"]), int(hw["tdm_slots"]),
                    int(hw["rx_slots"]), int(hw["tx_slots"]),
                    lt.get(TKN["INTEL_SSP_SAMPLE_BITS"], 0), int(hw["tdm_slot_width"]),
                    int(hw["mclk_direction"]),
                    lt.get(TKN["INTEL_SSP_FRAME_PULSE_WIDTH"], 0),
                    lt.get(TKN["INTEL_SSP_TDM_PADDING_PER_SLOT"], 0),
                    lt.get(TKN["INTEL_SSP_CLKS_CONTROL"], 0), quirks,
                    lt.get(TKN["INTEL_SSP_BCLK_DELAY"], 0))))
            if quirks & 0x40:
                comment += ";\n * quirk LBM: the SSP loops its output back to its input"
        else:
            die("%s: DAI config for %s not handled" % (w.name, dt))
        return self.simple("dc_%s_%s" % (cident(w.name), suffix), comment,
                           "sof_ipc_dai_config", "SOF_IPC_GLB_DAI_MSG | SOF_IPC_DAI_CONFIG",
                           fields)

    def once(self, key, fn):
        if key not in self.emitted:
            self.emitted[key] = fn()
        return self.emitted[key]

    def pcm(self, pcm, direction):
        tp = self.tp
        host, path = pcm_path(tp, pcm, direction)
        names = {w.name for w in path}
        setup, free, pipes, cores = [], [], [], set()
        for w in path:
            p = tp.sched.get(w.pipeline_id)
            if p is None:
                die("%s: pipeline %d has no scheduler" % (w.name, w.pipeline_id))
            if w.pipeline_id not in pipes:
                pipes.append(w.pipeline_id)
                cores.add(p.core)
                setup.append((p.name, self.once(("pipe", p.name), lambda: self.pipe_new(p))))
            cores.add(w.core)
            setup.append((w.name, self.once(("w", w.name), lambda: self.widget_msg(w))))
            if w.type in ("DAI_IN", "DAI_OUT"):
                setup.append((w.name + " config", self.once(
                    ("dc", w.name),
                    lambda: self.dai_config(w, "SOF_DAI_CONFIG_FLAGS_HW_PARAMS",
                                            "hw_params"))))
        for src, snk, _ in tp.routes:
            if src not in names or snk not in names:
                continue
            a, b = tp.by_name[src], tp.by_name[snk]
            if a.type != "BUFFER" and b.type != "BUFFER":
                continue
            ident = "c_%d_%d" % (a.comp_id, b.comp_id)
            setup.append(("%s -> %s" % (src, snk), self.once(
                ("c", ident), lambda: self.simple(
                    ident, "%s (comp %d) -> %s (comp %d)" % (src, a.comp_id, snk, b.comp_id),
                    "sof_ipc_pipe_comp_connect",
                    "SOF_IPC_GLB_TPLG_MSG | SOF_IPC_TPLG_COMP_CONNECT",
                    [("source_id", str(a.comp_id)), ("sink_id", str(b.comp_id))]))))
        for pid in pipes:
            p = tp.sched[pid]
            setup.append((p.name + " complete", self.once(
                ("pc", pid), lambda: self.simple(
                    "pc_%d" % pid, "%s: PIPE_COMPLETE" % p.name, "sof_ipc_pipe_ready",
                    "SOF_IPC_GLB_TPLG_MSG | SOF_IPC_TPLG_PIPE_COMPLETE",
                    [("comp_id", str(p.comp_id))]))))
        # Free: each widget in walk order, its pipeline after its last widget.
        last = {}
        for i, w in enumerate(path):
            last[w.pipeline_id] = i
        for i, w in enumerate(path):
            if w.type in ("DAI_IN", "DAI_OUT"):
                free.append((w.name + " config", self.once(
                    ("dcf", w.name),
                    lambda: self.dai_config(w, "SOF_DAI_CONFIG_FLAGS_HW_FREE", "hw_free"))))
            kind = "BUFFER_FREE" if w.type == "BUFFER" else "COMP_FREE"
            free.append((w.name, self.once(("f", w.name), lambda: self.simple(
                "f_%d" % w.comp_id, "%s: %s" % (w.name, kind), "sof_ipc_free",
                "SOF_IPC_GLB_TPLG_MSG | SOF_IPC_TPLG_%s" % kind,
                [("id", str(w.comp_id))]))))
            if last[w.pipeline_id] == i:
                p = tp.sched[w.pipeline_id]
                free.append((p.name, self.once(("pf", p.name), lambda: self.simple(
                    "f_%d" % p.comp_id, "%s: PIPE_FREE" % p.name, "sof_ipc_free",
                    "SOF_IPC_GLB_TPLG_MSG | SOF_IPC_TPLG_PIPE_FREE",
                    [("id", str(p.comp_id))]))))
        return host, path, setup, free, pipes, cores


def pcm_formats(pcm, direction):
    fmts = 0
    f = pcm["caps"][direction]["formats"]
    for name, bit in (("S16_LE", 0), ("S24_LE", 1), ("S32_LE", 2), ("FLOAT_LE", 3)):
        try:
            if f[name]:
                fmts |= 1 << bit
        except (KeyError, TypeError):
            pass
    return fmts


def main():
    ap = argparse.ArgumentParser(description="SOF IPC3 topology to C tables")
    ap.add_argument("--tplgtool", required=True, help="directory with tplgtool2.py")
    ap.add_argument("--name", help="C name of the table (sof_tplg_<name>)")
    ap.add_argument("--short", help="short name for hw.sof.tplg")
    ap.add_argument("--pcm", required=True, help="PCM ids to keep, comma separated")
    ap.add_argument("--source", default="", help="where the .tplg came from")
    ap.add_argument("--list", action="store_true", help="print the widget list")
    ap.add_argument("--core0", action="store_true",
                    help="run every pipeline and component on DSP core 0")
    ap.add_argument("-o", "--output")
    ap.add_argument("tplg")
    args = ap.parse_args()

    tp = Tplg(args.tplgtool, args.tplg)
    if args.core0:
        for w in tp.widgets:
            w.core = 0
            if TKN["SCHED_CORE"] in w.tok:
                w.tok[TKN["SCHED_CORE"]] = 0
    want = [int(x) for x in args.pcm.split(",")]
    pcms = {int(p["pcm_id"]): p for p in tp.pcms}
    gen = Gen(tp, args.name)
    entries = []
    kept = {}
    for pid in want:
        if pid not in pcms:
            die("no PCM %d in %s" % (pid, args.tplg))
        p = pcms[pid]
        for d in (0, 1):
            if not int(p["playback" if d == 0 else "capture"]):
                continue
            host, path, setup, free, pipes, cores = gen.pcm(p, d)
            for w in path:
                kept[w.comp_id] = w
            for pl in pipes:
                kept[tp.sched[pl].comp_id] = tp.sched[pl]
            entries.append((p, d, host, setup, free, cores))

    if args.list:
        for cid in sorted(kept):
            w = kept[cid]
            print("%d %s %s pipeline %d" % (w.comp_id, w.type, w.name, w.pipeline_id))
        return

    if not args.name or not args.output:
        die("--name and -o are needed to write a table")
    with open(args.tplg, "rb") as f:
        sha = hashlib.sha256(f.read()).hexdigest()
    base = os.path.basename(args.tplg)
    cname = "sof_tplg_" + args.name
    out = []
    out.append("/*\n * SPDX-License-Identifier: BSD-3-Clause\n *\n"
               " * Generated by tools/tplg2c.py from %s\n"
               " * (%s, sha256 %s), PCMs %s.\n"
               " * Do not edit: change the generator or the .tplg and run it again.\n"
               " *\n"
               " * The numbers are data from that topology, which Intel publishes in\n"
               " * thesofproject/sof-bin under BSD-3-Clause; see firmware/README.md.\n"
               " */\n\n#include <sys/param.h>\n\n#include \"sof_tplg.h\"\n"
               % (base, args.source or "unknown release", sha, args.pcm))
    out.append("\n".join(gen.decls))
    out.append("\nstatic const struct sof_tplg_widget %s_widgets[] = {" % cname)
    for cid in sorted(kept):
        w = kept[cid]
        out.append("\t{ \"%s\", \"%s\", \"%s\", %d, %d, %d },"
                   % (w.name, w.type, w.sname, w.comp_id, w.pipeline_id, w.core))
    out.append("};\n")
    pcm_inits = []
    for p, d, host, setup, free, cores in entries:
        tag = "%s_pcm%d_%s" % (cname, int(p["pcm_id"]), "p" if d == 0 else "c")
        out.append("static const struct sof_tplg_msg %s_setup[] = {" % tag)
        for what, ref in setup:
            out.append("\t{ \"%s\", %s }," % (what, ref))
        out.append("};\n")
        out.append("static const struct sof_tplg_msg %s_free[] = {" % tag)
        for what, ref in free:
            out.append("\t{ \"%s\", %s }," % (what, ref))
        out.append("};\n")
        cap = p["caps"][d]
        mask = 0
        for c in cores:
            mask |= 1 << c
        pcm_inits.append(
            "\t{\n\t\t.name = \"%s\",\n\t\t.pcm_id = %d,\n\t\t.dir = %s,\n"
            "\t\t.host_comp_id = %d,\t/* %s */\n\t\t.core_mask = 0x%x,\n"
            "\t\t.rate = %d,\n\t\t.channels = %d,\n\t\t.formats = 0x%x,\n"
            "\t\t.setup = %s_setup,\n\t\t.nsetup = nitems(%s_setup),\n"
            "\t\t.free = %s_free,\n\t\t.nfree = nitems(%s_free),\n\t},"
            % (p["pcm_name"], int(p["pcm_id"]),
               "SOF_IPC_STREAM_PLAYBACK" if d == 0 else "SOF_IPC_STREAM_CAPTURE",
               host.comp_id, host.name, mask, int(cap["rate_max"]),
               int(cap["channels_max"]), pcm_formats(p, d), tag, tag, tag, tag))
    out.append("static const struct sof_tplg_pcm %s_pcms[] = {" % cname)
    out.extend(pcm_inits)
    out.append("};\n")
    out.append("const struct sof_tplg %s = {\n\t.name = \"%s\",\n\t.file = \"%s\",\n"
               "\t.source = \"%s, sha256 %s\",\n"
               "\t.widgets = %s_widgets,\n\t.nwidgets = nitems(%s_widgets),\n"
               "\t.pcms = %s_pcms,\n\t.npcms = nitems(%s_pcms),\n};\n"
               % (cname, args.short or args.name, base, args.source or "unknown",
                  sha[:16], cname, cname, cname, cname))
    with open(args.output, "w") as f:
        f.write("\n".join(out))


if __name__ == "__main__":
    main()
