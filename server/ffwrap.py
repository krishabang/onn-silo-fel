#!/usr/bin/env python3
import os, signal, struct, subprocess, sys, threading, time, ctypes

REAL = "/usr/bin/ffmpeg.real"
BSF_OLD = "hevc_mp4toannexb,filter_units=remove_types=63"
LOG = "/tmp/ffwrap.log"
try:
    sys.path.insert(0, "/usr/local/bin")
    import thdmerge
except Exception:
    thdmerge = None

def log(msg):
    try:
        with open(LOG, "a") as f:
            f.write(time.strftime("%H:%M:%S ") + msg + "\n")
    except Exception:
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
        if sz == 0:
            sz = e - s
        if sz < h:
            return
        yield t, s + h, s + sz
        s += sz

def moof_edits(b):
    out = []
    for t2, s2, e2 in boxes(b, 8, len(b)):
        if t2 != b"traf":
            continue
        for t3, s3, e3 in boxes(b, s2, e2):
            if t3 != b"trun":
                continue
            v = b[s3]
            fl = int.from_bytes(b[s3 + 1:s3 + 4], "big")
            n = u32(b, s3 + 4)
            if v != 0 or not (fl & 0x800) or n < 4:
                continue
            p = s3 + 8
            if fl & 1:
                p += 4
            if fl & 4:
                p += 4
            recs = []
            for i in range(4):
                d = 0
                if fl & 0x100:
                    d = u32(b, p)
                    p += 4
                if fl & 0x200:
                    p += 4
                if fl & 0x400:
                    p += 4
                recs.append((d, p, u32(b, p)))
                p += 4
            (d0, p0, c0), (d1, _, c1), (d2, _, c2), (d3, _, c3) = recs
            if c1 == 0 and c2 == 0 and c3 > 1000 and 0 < c0 < c3 and c0 <= d0 + 16:
                out.append((p0, c3))
    return out

def fixfile(path):
    done = 0
    with open(path, "r+b") as f:
        size = os.fstat(f.fileno()).st_size
        pos = 0
        while pos + 8 <= size:
            f.seek(pos)
            h = f.read(16)
            sz = struct.unpack(">I", h[:4])[0]
            t = h[4:8]
            hl = 8
            if sz == 1:
                sz = struct.unpack(">Q", h[8:16])[0]
                hl = 16
            if sz == 0:
                sz = size - pos
            if sz < hl:
                break
            if t == b"moof":
                f.seek(pos)
                b = bytearray(f.read(sz))
                for p0, val in moof_edits(b):
                    f.seek(pos + p0)
                    f.write(struct.pack(">I", val))
                    done += 1
            pos += sz
    return done

def pdeathsig():
    try:
        ctypes.CDLL("libc.so.6", use_errno=True).prctl(1, signal.SIGKILL)
    except Exception:
        pass

def main():
    argv = sys.argv[1:]
    args = [("hevc_mp4toannexb" if a == BSF_OLD else a) for a in argv]
    ht = os.environ.get("FFWRAP_HLS_TIME")
    if ht and "-hls_time" in args:
        args[args.index("-hls_time") + 1] = ht
    mode = os.environ.get("FFWRAP_MODE", "")
    is_hls = False
    for k in range(len(args) - 1):
        if args[k] == "-f" and args[k + 1] == "hls":
            is_hls = True
    if not is_hls:
        os.execv(REAL, [REAL] + args)
    for k in range(len(args) - 1):
        if args[k] == "-strict" and args[k + 1] == "unofficial":
            args[k + 1] = "experimental"
    pi = max([k for k, a in enumerate(args) if a.endswith(".m3u8")] or [-1])
    staged = (mode != "plain" and "-hls_segment_filename" in args
              and "fmp4" in args and pi >= 0)
    outdir = stage = pname = None
    if staged:
        i = args.index("-hls_segment_filename")
        segpath = args[i + 1]
        outdir = os.path.dirname(segpath)
        plpath = args[pi]
        pname = os.path.basename(plpath)
        if os.path.dirname(plpath) != outdir:
            staged = False
    if staged:
        stage = os.path.join(outdir, ".fix")
        os.makedirs(stage, exist_ok=True)
        args[i + 1] = os.path.join(stage, os.path.basename(segpath))
        args[pi] = os.path.join(stage, pname)
    log("hls run staged=%s mode=%s" % (staged, mode))
    p = subprocess.Popen([REAL] + args, stdin=subprocess.PIPE, preexec_fn=pdeathsig)

    def fwd(sig, frm):
        try:
            p.send_signal(signal.SIGCONT)
            p.send_signal(sig)
        except Exception:
            pass
    for sg in (signal.SIGTERM, signal.SIGINT, signal.SIGHUP):
        signal.signal(sg, fwd)

    def pump():
        try:
            while True:
                data = os.read(0, 256)
                if not data:
                    break
                rest = bytearray()
                for ch in data:
                    if ch == 112:
                        try:
                            p.send_signal(signal.SIGSTOP)
                            log("pause")
                        except Exception:
                            pass
                    elif ch == 117:
                        try:
                            p.send_signal(signal.SIGCONT)
                            log("resume")
                        except Exception:
                            pass
                    else:
                        rest.append(ch)
                if rest:
                    try:
                        p.stdin.write(bytes(rest))
                        p.stdin.flush()
                    except Exception:
                        pass
        except Exception:
            pass
        try:
            p.stdin.close()
        except Exception:
            pass
    threading.Thread(target=pump, daemon=True).start()

    if staged:
        state = {"last": None, "thd_checked": False, "merger": None}
        q = chr(34)

        def publish():
            try:
                text = open(os.path.join(stage, pname)).read()
            except OSError:
                return
            k = text.find("URI=" + q)
            if k >= 0:
                k += 5
                name = text[k:text.find(q, k)]
                src = os.path.join(stage, name)
                if os.path.exists(src):
                    os.replace(src, os.path.join(outdir, name))
                    if thdmerge is not None and not state["thd_checked"] and not os.environ.get("FFWRAP_NOTHD"):
                        state["thd_checked"] = True
                        try:
                            with open(os.path.join(outdir, name), "rb") as fh:
                                ids = thdmerge.truehd_ids(fh.read())
                            if ids:
                                state["merger"] = thdmerge.ThdMerger(ids)
                                log("truehd regroup on, track ids %s" % sorted(ids))
                        except Exception as ex:
                            log("thd init error " + repr(ex))
            names = [l.strip() for l in text.splitlines() if l.strip() and not l.startswith("#")]
            missing = False
            for name in names:
                dst = os.path.join(outdir, name)
                src = os.path.join(stage, name)
                if os.path.exists(src):
                    try:
                        if mode != "nofix" and BSF_OLD in argv:
                            fixfile(src)
                    except Exception as ex:
                        log("fix failed " + name + " " + repr(ex))
                    mg = state["merger"]
                    if mg is not None:
                        try:
                            with open(src, "rb") as fh:
                                data = fh.read()
                            out = mg.process(data)
                            with open(src + ".thd", "wb") as fh:
                                fh.write(out)
                            os.replace(src + ".thd", src)
                        except thdmerge.Skip as ex:
                            log("thd skip " + name + ": " + str(ex))
                            mg.carry = []
                        except Exception as ex:
                            log("thd error " + name + " " + repr(ex))
                            mg.carry = []
                    os.replace(src, dst)
                elif not os.path.exists(dst):
                    missing = True
            if not missing and text != state["last"]:
                tmp = os.path.join(outdir, pname + ".tmp")
                with open(tmp, "w") as f:
                    f.write(text)
                os.replace(tmp, os.path.join(outdir, pname))
                state["last"] = text

        while p.poll() is None:
            try:
                publish()
            except Exception as ex:
                log("publish error " + repr(ex))
            time.sleep(0.02)
        for _ in range(3):
            try:
                publish()
            except Exception as ex:
                log("final publish error " + repr(ex))
            time.sleep(0.02)
        try:
            for nm in os.listdir(stage):
                os.remove(os.path.join(stage, nm))
            os.rmdir(stage)
        except Exception:
            pass
    else:
        p.wait()
    rc = p.returncode
    sys.exit(rc if rc >= 0 else 128 - rc)

main()
