#!/usr/bin/env python3
"""Regroup TrueHD access units in HLS fMP4 segments into chunks of 16.

Media3's passthrough sink assumes every input buffer holds 16 TrueHD access
units. ffmpeg writes one access unit per MP4 sample. This module rewrites the
sample table (trun) of the TrueHD track so that every sample is a group of 16
access units. The audio bytes themselves are never changed. Leftover access
units (count % 16) are carried over to the next segment, so every group has
exactly 16 units.

Usage as a module: m = ThdMerger(tids); out = m.process(segment_bytes, first)
CLI test:  thdmerge.py test <srcdir> <outdir>
"""
import os
import struct
import sys

GROUP = 16
SYNC = b"\xf8\x72\x6f\xba"


class Skip(Exception):
    pass


def u32(b, p):
    return struct.unpack(">I", b[p:p + 4])[0]


def boxes(b, s, e):
    while s + 8 <= e:
        sz = u32(b, s)
        t = bytes(b[s + 4:s + 8])
        h = 8
        if sz == 1:
            sz = struct.unpack(">Q", b[s + 8:s + 16])[0]
            h = 16
        elif sz == 0:
            sz = e - s
        if sz < h or s + sz > e:
            return
        yield t, s, h, sz
        s += sz


def truehd_ids(init):
    ids = set()
    for t, s, h, sz in boxes(init, 0, len(init)):
        if t != b"moov":
            continue
        for t2, s2, h2, sz2 in boxes(init, s + h, s + sz):
            if t2 != b"trak" or b"mlpa" not in init[s2:s2 + sz2]:
                continue
            for t3, s3, h3, sz3 in boxes(init, s2 + h2, s2 + sz2):
                if t3 == b"tkhd":
                    v = init[s3 + h3]
                    ids.add(u32(init, s3 + h3 + (20 if v == 1 else 12)))
    return ids


def parse_tfhd(b, s, h):
    p = s + h
    fl = int.from_bytes(b[p + 1:p + 4], "big")
    d = {"flags": fl, "tid": u32(b, p + 4), "dur": None, "size": None, "sflags": None}
    q = p + 8
    if fl & 1:
        raise Skip("tfhd has explicit base_data_offset")
    if not fl & 0x20000:
        raise Skip("tfhd lacks default_base_moof")
    if fl & 2:
        q += 4
    if fl & 8:
        d["dur"] = u32(b, q)
        q += 4
    if fl & 0x10:
        d["size"] = u32(b, q)
        q += 4
    if fl & 0x20:
        d["sflags"] = u32(b, q)
    return d


def parse_trun(b, s, h, th):
    p = s + h
    ver = b[p]
    fl = int.from_bytes(b[p + 1:p + 4], "big")
    n = u32(b, p + 4)
    q = p + 8
    if not fl & 1:
        raise Skip("trun without data_offset")
    off = struct.unpack(">i", b[q:q + 4])[0]
    q += 4
    first_flags = None
    if fl & 4:
        first_flags = u32(b, q)
        q += 4
    smp = []
    for _ in range(n):
        dur = th["dur"]
        size = th["size"]
        sfl = th["sflags"]
        cts = 0
        if fl & 0x100:
            dur = u32(b, q)
            q += 4
        if fl & 0x200:
            size = u32(b, q)
            q += 4
        if fl & 0x400:
            sfl = u32(b, q)
            q += 4
        if fl & 0x800:
            cts = u32(b, q)
            q += 4
        if dur is None or size is None:
            raise Skip("sample without duration or size")
        smp.append([dur, size, sfl, cts])
    return {"ver": ver, "fl": fl, "off": off, "ff": first_flags, "smp": smp}


def parse_segment(b):
    """Returns dict with top-level boxes and the single moof/mdat layout."""
    tops = list(boxes(b, 0, len(b)))
    mo = [x for x in tops if x[0] == b"moof"]
    md = [x for x in tops if x[0] == b"mdat"]
    if len(mo) != 1 or len(md) != 1:
        raise Skip("need exactly one moof and one mdat")
    mt, ms, mh, msz = mo[0]
    dt, ds, dh, dsz = md[0]
    if mh != 8 or ms + msz != ds:
        raise Skip("moof not directly followed by mdat or 64-bit moof")
    if ds + dsz != len(b):
        raise Skip("data after mdat")
    trafs = []
    mfhd = None
    for t, s, h, sz in boxes(b, ms + mh, ms + msz):
        if t == b"mfhd":
            mfhd = bytes(b[s:s + sz])
        elif t == b"traf":
            tr = {"start": s, "hdr": h, "size": sz, "kids": [], "tfhd": None, "trun": None, "tfdt": None}
            for t2, s2, h2, sz2 in boxes(b, s + h, s + sz):
                tr["kids"].append((t2, s2, h2, sz2))
                if t2 == b"tfhd":
                    tr["tfhd"] = parse_tfhd(b, s2, h2)
                elif t2 == b"trun":
                    if tr["trun"] is not None:
                        raise Skip("more than one trun in a traf")
                    tr["trun"] = parse_trun(b, s2, h2, tr["tfhd"])
                elif t2 == b"tfdt":
                    tr["tfdt"] = (s2, h2, sz2)
            if tr["tfhd"] is None or tr["trun"] is None:
                raise Skip("traf without tfhd or trun")
            trafs.append(tr)
        else:
            raise Skip("unexpected box in moof: %r" % t)
    return {"tops": tops, "moof": mo[0], "mdat": md[0], "trafs": trafs, "mfhd": mfhd}


def read_tfdt(b, tr):
    s, h, sz = tr["tfdt"]
    p = s + h
    if b[p] == 1:
        return struct.unpack(">Q", b[p + 4:p + 12])[0]
    return u32(b, p + 4)


def audio_samples(b, seg, tr):
    """List of (dur, size, sflags, cts, bytes) for a traf, from the mdat."""
    ms = seg["moof"][1]
    out = []
    pos = ms + tr["trun"]["off"]
    for dur, size, sfl, cts in tr["trun"]["smp"]:
        out.append((dur, size, sfl, cts, bytes(b[pos:pos + size])))
        pos += size
    return out


def build_trun(orig, chunks):
    fl = 1 | 0x100 | 0x200 | (orig["fl"] & (0x400 | 0x800))
    if orig["ff"] is not None:
        fl |= 4
    body = bytes([orig["ver"]]) + fl.to_bytes(3, "big") + struct.pack(">I", len(chunks))
    body += struct.pack(">i", 0)
    if orig["ff"] is not None:
        body += struct.pack(">I", 0x02000000)
    for dur, size, sfl, cts in chunks:
        body += struct.pack(">II", dur, size)
        if fl & 0x400:
            body += struct.pack(">I", 0x02000000)  # every regrouped chunk is a sync sample
        if fl & 0x800:
            body += struct.pack(">I", cts)
    return struct.pack(">I", 8 + len(body)) + b"trun" + body


class ThdMerger:
    def __init__(self, tids):
        self.tids = set(tids)
        self.carry = []
        self.started = False
        self.stats = {}

    def process(self, b, first=False):
        seg = parse_segment(b)
        tr_a = [t for t in seg["trafs"] if t["tfhd"]["tid"] in self.tids]
        if len(tr_a) != 1:
            raise Skip("no single TrueHD traf")
        ta = tr_a[0]
        mt, ms, mh, msz = seg["moof"]
        dt, ds, dh, dsz = seg["mdat"]
        new = audio_samples(b, seg, ta)
        n_in = len(new)
        carry_in = len(self.carry)
        samples = self.carry + [list(x) for x in new]
        tfdt = read_tfdt(b, ta) - sum(x[0] for x in self.carry)
        if tfdt < 0:
            tfdt = 0
        dropped = []
        if first or not self.started:
            f = None
            for i, x in enumerate(samples):
                if x[4][4:8] == SYNC:
                    f = i
                    break
            if f is None:
                raise Skip("no major sync in first segment")
            dropped = samples[:f]
            samples = samples[f:]
            tfdt += sum(x[0] for x in dropped)
            self.started = True
        k = len(samples) // GROUP
        if k == 0:
            raise Skip("fewer than %d access units" % GROUP)
        use = samples[:k * GROUP]
        carry_out = samples[k * GROUP:]
        chunks = []
        data = bytearray()
        for i in range(k):
            g = use[i * GROUP:(i + 1) * GROUP]
            chunks.append((sum(x[0] for x in g), sum(x[1] for x in g), g[0][2], g[0][3]))
            for x in g:
                data += x[4]
        # regions of the mdat payload, in file order
        regs = []
        for tr in seg["trafs"]:
            tot = sum(x[1] for x in tr["trun"]["smp"])
            regs.append((tr["trun"]["off"], tot, tr))
        regs.sort(key=lambda r: r[0])
        pos = msz + dh
        for off, tot, tr in regs:
            if off != pos:
                raise Skip("mdat regions are not contiguous")
            pos += tot
        if pos != msz + dsz:
            raise Skip("mdat regions do not fill the mdat")
        payload = bytearray()
        starts = {}
        for off, tot, tr in regs:
            starts[id(tr)] = len(payload)
            if tr is ta:
                payload += data
            else:
                payload += b[ms + off:ms + off + tot]
        # rebuild moof
        mo = bytearray(seg["mfhd"])
        fixups = []
        for tr in seg["trafs"]:
            tb = bytearray()
            trun_pos = None
            for t2, s2, h2, sz2 in tr["kids"]:
                if t2 == b"trun":
                    trun_pos = len(tb)
                    if tr is ta:
                        tb += build_trun(tr["trun"], chunks)
                    else:
                        tb += b[s2:s2 + sz2]
                elif t2 == b"tfdt" and tr is ta:
                    kid = bytearray(b[s2:s2 + sz2])
                    p = h2
                    if kid[p] == 1:
                        struct.pack_into(">Q", kid, p + 4, tfdt)
                    else:
                        struct.pack_into(">I", kid, p + 4, tfdt)
                    tb += kid
                else:
                    tb += b[s2:s2 + sz2]
            fixups.append((8 + len(mo) + 8 + trun_pos + 16, tr))
            mo += struct.pack(">I", 8 + len(tb)) + b"traf" + tb
        moof = bytearray(struct.pack(">I", 8 + len(mo)) + b"moof" + mo)
        for pos2, tr in fixups:
            struct.pack_into(">i", moof, pos2, len(moof) + dh + starts[id(tr)])
        mdat = struct.pack(">I", 8 + len(payload)) + b"mdat" + bytes(payload) if dh == 8 else None
        if mdat is None:
            raise Skip("64-bit mdat header")
        new_total = len(moof) + len(mdat)
        # top-level: copy, patching sidx
        out = bytearray()
        for t, s, h, sz in seg["tops"]:
            if t == b"moof":
                out += moof
            elif t == b"mdat":
                out += mdat
            elif t == b"sidx":
                out += self._sidx(b, s, h, sz, ta, tfdt, chunks, new_total, msz + dsz)
            else:
                out += b[s:s + sz]
        self.carry = carry_out
        self.stats = {"in": n_in, "carry_in": carry_in, "dropped": len(dropped), "chunks": k,
                      "carry_out": len(carry_out), "tfdt": tfdt,
                      "dur": sum(c[0] for c in chunks), "dropped_bytes": b"".join(x[4] for x in dropped),
                      "carry_bytes": b"".join(x[4] for x in carry_out)}
        return bytes(out)

    def _sidx(self, b, s, h, sz, ta, tfdt, chunks, new_total, old_total):
        x = bytearray(b[s:s + sz])
        p = h
        ver = x[p]
        refid = u32(x, p + 4)
        q = p + 12 + (16 if ver == 1 else 8)
        count = struct.unpack(">H", x[q + 2:q + 4])[0]
        if count != 1:
            raise Skip("sidx with %d references" % count)
        e = q + 4
        word = u32(x, e)
        if (word & 0x7fffffff) != old_total:
            raise Skip("sidx size does not match moof+mdat")
        struct.pack_into(">I", x, e, (word & 0x80000000) | new_total)
        if refid == ta["tfhd"]["tid"]:
            if ver == 1:
                struct.pack_into(">Q", x, p + 12, tfdt)
            else:
                struct.pack_into(">I", x, p + 12, tfdt)
            struct.pack_into(">I", x, e + 4, sum(c[0] for c in chunks))
        return bytes(x)


# ---------------------------------------------------------------- test mode
def all_audio_bytes(b, tids):
    seg = parse_segment(b)
    out = b""
    for tr in seg["trafs"]:
        if tr["tfhd"]["tid"] in tids:
            out += b"".join(x[4] for x in audio_samples(b, seg, tr))
    return out


def other_bytes(b, tids):
    seg = parse_segment(b)
    out = b""
    for tr in seg["trafs"]:
        if tr["tfhd"]["tid"] not in tids:
            out += b"".join(x[4] for x in audio_samples(b, seg, tr))
    return out


def run_test(src, dst):
    os.makedirs(dst, exist_ok=True)
    init = open(os.path.join(src, "init.mp4"), "rb").read()
    open(os.path.join(dst, "init.mp4"), "wb").write(init)
    tids = truehd_ids(init)
    print("truehd track ids:", tids)
    names = sorted(n for n in os.listdir(src) if n.endswith(".m4s"))
    m = ThdMerger(tids)
    orig_audio = b""
    out_audio = b""
    dropped = b""
    prev_end = None
    ok = True
    for i, n in enumerate(names):
        b = open(os.path.join(src, n), "rb").read()
        try:
            o = m.process(b, first=(i == 0))
        except Skip as e:
            print(n, "SKIP:", e)
            ok = False
            break
        open(os.path.join(dst, n), "wb").write(o)
        st = m.stats
        orig_audio += all_audio_bytes(b, tids)
        out_audio += all_audio_bytes(o, tids)
        dropped += st["dropped_bytes"]
        # video bytes must be identical
        same = other_bytes(b, tids) == other_bytes(o, tids)
        seg = parse_segment(o)
        sizes = [x[1] for t in seg["trafs"] if t["tfhd"]["tid"] in tids for x in t["trun"]["smp"]]
        cont = "-" if prev_end is None else str(st["tfdt"] - prev_end)
        prev_end = st["tfdt"] + st["dur"]
        print("%s in=%d carry_in=%d dropped=%d chunks=%d carry_out=%d  tfdt_gap=%s  video_same=%s  first_chunk_has_sync=%s  %d->%d bytes"
              % (n, st["in"], st["carry_in"], st["dropped"], st["chunks"], st["carry_out"], cont, same,
                 all_audio_bytes(o, tids)[4:8] == SYNC, len(b), len(o)))
        if not same:
            ok = False
    total_ok = (orig_audio == dropped + out_audio + m.stats.get("carry_bytes", b""))
    print("audio bytes preserved (dropped + output + final carry == input):", total_ok)
    print("RESULT:", "OK" if ok and total_ok else "PROBLEM")


if __name__ == "__main__":
    if len(sys.argv) == 4 and sys.argv[1] == "test":
        run_test(sys.argv[2], sys.argv[3])
    else:
        print(__doc__)
