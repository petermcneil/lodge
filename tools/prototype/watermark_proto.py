"""v2: hardened preamble (sync + ML-decoded header), RS block interleaving, erasure decoding."""
import os
for _v in ("OMP_NUM_THREADS", "OPENBLAS_NUM_THREADS", "MKL_NUM_THREADS"):
    os.environ[_v] = "1"
import sys, zlib, struct, subprocess, time, multiprocessing as mp, numpy as np
from scipy.ndimage import uniform_filter
from reedsolo import RSCodec, ReedSolomonError

W, H = 1280, 720
SEG, M, KEY, NSYM, BLK = 16, 64, 12345, 48, 255
fs = W * H * 3 // 2
NPROC = int(os.environ.get("NPROC", os.cpu_count() or 1))
G = {}
SYNC = np.random.default_rng(99).integers(0, 2, 64).astype(np.float32) * 2 - 1
_GEN = np.random.default_rng(7).integers(0, 2, (16, 64))     # [64,16] random linear code for the header
_CODE = None
_pat = {}


def pmap(fn, n):
    with mp.get_context("fork").Pool(NPROC) as p:
        return list(p.imap(fn, range(n), chunksize=max(1, n // (NPROC * 4))))


def patterns(f, c):
    if (f, c) not in _pat:
        _pat[(f, c)] = np.random.default_rng([KEY, f, c]).choice(np.float32([-1, 1]), size=(M, H // c, W // c))
    return _pat[(f, c)]


def bits_of(b):
    return np.unpackbits(np.frombuffer(b, np.uint8)).astype(np.float32) * 2 - 1


def bytes_of(bits):
    return np.packbits((np.asarray(bits) > 0).astype(np.uint8)).tobytes()


def hdr_bits(val):
    return ((((val >> np.arange(16)) & 1) @ _GEN) % 2).astype(np.float32) * 2 - 1


def hdr_ml(soft):
    """Maximum-likelihood decode of the header over all 65536 codewords."""
    global _CODE
    if _CODE is None:
        v = np.arange(65536)
        _CODE = ((((v[:, None] >> np.arange(16)) & 1) @ _GEN) % 2).astype(np.float32) * 2 - 1
    return int(np.argmax(_CODE @ soft))


# ------------------------------------------------------------ RS layout + interleaving
def layout(n, il):
    """Stream indices (in transmission order) of each RS block's bytes."""
    lens = [BLK] * (n // BLK) + ([n % BLK] if n % BLK else [])
    if not il:
        off = np.cumsum([0] + lens)
        return [list(range(off[i], off[i + 1])) for i in range(len(lens))]
    pos, p = [[] for _ in lens], 0
    for i in range(BLK):
        for b, l in enumerate(lens):
            if i < l:
                pos[b].append(p); p += 1
    return pos


def rs_stream(raw, il):
    k = BLK - NSYM
    blocks = [bytes(RSCodec(NSYM).encode(raw[i:i + k])) for i in range(0, len(raw), k)]
    n = sum(map(len, blocks)); out = bytearray(n)
    for blk, idx in zip(blocks, layout(n, il)):
        for j, i in enumerate(idx):
            out[i] = blk[j]
    return bytes(out)


# ------------------------------------------------------------ encode
def build_cycle(payload, il):
    body = zlib.compress(payload, 9)
    raw = b"LG" + struct.pack(">II", len(body), zlib.crc32(body)) + body
    cw = rs_stream(raw, il)
    n = len(cw)
    if n >= 32768:
        raise ValueError("payload too large: the stream length must fit in 15 bits")
    K = -(-n // 8)
    data = bits_of(cw + bytes(K * 8 - n)).reshape(K, M)
    return np.vstack([SYNC[None], hdr_bits(n | (il << 15))[None], data]), n


def _embed_one(t):
    orig, cycle, c, alpha = G["orig"], G["cycle"], G["c"], G["alpha"]
    s = cycle[(t // SEG) % len(cycle)]
    field = np.tensordot(s, patterns(t % SEG, c), axes=(0, 0)) / np.sqrt(M) * alpha
    up = np.kron(field, np.ones((c, c), np.float32))
    y = orig[t, :W * H].reshape(H, W).astype(np.float32)
    mu = uniform_filter(y, 16); sd = np.sqrt(np.maximum(uniform_filter(y * y, 16) - mu * mu, 0))
    wgt = np.clip(sd / (sd.mean() + 1e-6), 0.25, 2.5); wgt /= wgt.mean()
    return np.clip(np.round(y + up * wgt), 0, 255).astype(np.uint8).reshape(-1)


def embed(orig, cycle, c, alpha):
    for f in range(SEG):
        patterns(f, c)
    G.update(orig=orig, cycle=cycle, c=c, alpha=alpha)
    out = orig.copy()
    for t, y in enumerate(pmap(_embed_one, len(orig))):
        out[t, :W * H] = y
    return out


# ------------------------------------------------------------ decode
def lowres_hp(frame, c):
    y = frame[:W * H].reshape(H, W).astype(np.float32)
    lr = y.reshape(H // c, c, W // c, c).mean(axis=(1, 3))
    return lr - uniform_filter(lr, 7)


def _hp_one(t):
    return lowres_hp(G["frames"][t], G["c"])


def _energy_one(i):
    hp = G["hps"][G["sel"][i]]
    return [(np.tensordot(patterns(p, G["c"]), hp, axes=([1, 2], [0, 1])) ** 2).sum() for p in range(SEG)]


def _z_one(i):
    return np.tensordot(patterns(i % SEG, G["c"]), G["hps"][G["o"] + i], axes=([1, 2], [0, 1]))


def stage1(frames, c):
    for f in range(SEG):
        patterns(f, c)
    G.update(frames=frames, c=c)
    hps = pmap(_hp_one, len(frames)); n = len(hps)
    sel = np.linspace(0, n - 1, min(48, n)).astype(int)
    G.update(hps=hps, sel=sel)
    E = np.array(pmap(_energy_one, len(sel)))
    o = int(np.argmax([sum(E[i, (t - o) % SEG] for i, t in enumerate(sel)) for o in range(SEG)]))
    G["o"] = o
    S = (n - o) // SEG
    if S < 3:
        return o, None
    return o, np.array(pmap(_z_one, S * SEG), np.float32).reshape(S, SEG, M)


def combine(zs, weighted):
    soft = zs.sum(1)
    if weighted:   # per-frame reliability weights a/sigma^2 -> proper likelihood-ratio combining
        bh = np.sign(soft) + (soft == 0)
        a = (zs * bh[:, None, :]).mean(2)
        var = (zs - a[..., None] * bh[:, None, :]).var(2) + 1e-6
        soft2 = (zs * (np.clip(a, 0, None) / var)[..., None]).sum(1)
        soft = np.where(np.abs(soft2).sum(1, keepdims=True) > 0, soft2, soft)
    return soft


def try_candidate(p0, soft, S, truth, erasure):
    st = {}
    hv = hdr_ml(soft[p0 + 1])
    for _ in range(2):   # second pass: re-decode header with all repeated copies once Lc is known
        n, il = hv & 0x7FFF, hv >> 15
        if n <= NSYM:
            st["why"] = "implausible length"; return st
        Lc = -(-n // 8) + 2
        hs = sum(soft[q] for q in range((p0 + 1) % Lc, S, Lc))
        hv2 = hdr_ml(hs)
        if hv2 == hv:
            break
        hv = hv2
    n, il = hv & 0x7FFF, hv >> 15
    K = -(-n // 8); Lc = K + 2
    st.update(n=n, il=il)
    acc = np.zeros((Lc, M), np.float32); cnt = np.zeros(Lc, int)
    for s in range(S):
        acc[(s - p0) % Lc] += soft[s]; cnt[(s - p0) % Lc] += 1
    st["min_copies"] = int(cnt[2:].min())
    if cnt[2:].min() == 0:
        st["why"] = "missing slots"; return st
    if truth is not None and acc[2:].shape == truth[2:].shape:   # a false header candidate may differ in length
        st["raw_ber"] = float(((acc[2:] > 0) != (truth[2:] > 0)).mean() * 100)
    stream = bytes_of(acc[2:])[:n]
    rel = np.abs(acc[2:]).reshape(K, 8, 8).mean(2).reshape(-1)[:n]   # per-byte reliability
    thr = 0.4 * np.median(rel)
    msg, fixed, erased = b"", 0, 0
    for idx in layout(n, il):
        blk = bytes(stream[i] for i in idx)
        try:
            dec, _, errata = RSCodec(NSYM).decode(blk); fixed += len(errata)
        except ReedSolomonError:
            if not erasure:
                st["why"] = "RS failed"; return st
            r = np.array([rel[i] for i in idx]); e = [j for j in np.argsort(r)[:NSYM] if r[j] < thr]
            try:
                dec, _, errata = RSCodec(NSYM).decode(blk, erase_pos=sorted(int(j) for j in e))
                fixed += len(errata); erased += len(e)
            except ReedSolomonError:
                st["why"] = "RS failed (even with erasures)"; return st
        msg += bytes(dec)
    st["rs_fixed"], st["erased"] = fixed, erased
    if msg[:2] != b"LG":
        st["why"] = "bad magic"; return st
    if len(msg) < 10:
        st["why"] = "short payload"; return st
    L, crc = struct.unpack(">II", msg[2:10]); body = msg[10:10 + L]
    if len(body) != L or zlib.crc32(body) != crc:
        st["why"] = "payload crc"; return st
    try:
        st["payload"] = zlib.decompress(body)
    except zlib.error:
        st["why"] = "payload decompression failed"; return st
    st["ok"] = True
    return st


def decode(o, zs, weighted, truth=None, erasure=True):
    st = {"ok": False, "why": "", "offset": o}
    if zs is None:
        st["why"] = "too short"; return st
    S = len(zs)
    soft = combine(zs, weighted)
    rms = np.sqrt((soft ** 2).mean(1)) + 1e-9
    ps = (soft / rms[:, None]) @ SYNC / 8.0
    st["best_sync"] = float(ps.max())
    picks = []
    for i in np.argsort(-ps):
        if ps[i] < 2.5 or len(picks) >= 8:
            break
        if i + 1 < S and all(abs(i - p) > 1 for p in picks):
            picks.append(int(i))
    st["cands"] = len(picks)
    if not picks:
        st["why"] = f"no sync candidate (best {ps.max():.1f})"; return st
    soft = soft / np.median(rms)     # one global scale: reliable segments keep more weight
    last = {}
    for p0 in picks:
        r = try_candidate(p0, soft, S, truth, erasure)
        if r.get("ok"):
            st.update(r); return st
        last = r
    st.update({k: v for k, v in last.items() if k != "ok"})
    st["why"] = "all candidates failed: " + last.get("why", "?")
    return st


# ------------------------------------------------------------ harness
def run(cmd, inp=None):
    r = subprocess.run(cmd, input=inp, capture_output=True)
    if r.returncode:
        sys.exit(f"{cmd[0]} failed (exit {r.returncode}): {r.stderr.decode(errors='replace')[-600:]}")
    return r.stdout


def through(frames, crf):
    out = run(["ffmpeg", "-v", "error", "-f", "rawvideo", "-pix_fmt", "yuv420p", "-s", f"{W}x{H}", "-r", "25",
               "-i", "-", "-c:v", "libx264", "-crf", str(crf), "-preset", "fast", "-f", "matroska", "-"],
              frames.tobytes())
    dec = run(["ffmpeg", "-v", "error", "-i", "-", "-pix_fmt", "yuv420p", "-f", "rawvideo", "-"], out)
    return np.frombuffer(dec, np.uint8).reshape(-1, fs)


def load(src, N):
    raw = run(["ffmpeg", "-v", "error", "-stream_loop", "30", "-i", src, "-vf", f"scale={W}:{H}", "-pix_fmt",
               "yuv420p", "-frames:v", str(N), "-f", "rawvideo", "-"])
    return np.frombuffer(raw, np.uint8).reshape(-1, fs)


def env_list(name, default):
    return [int(x) for x in os.environ.get(name, default).split(",")]


if __name__ == "__main__":
    src, pp, N, c, alpha = sys.argv[1], sys.argv[2], int(sys.argv[3]), int(sys.argv[4]), float(sys.argv[5])
    payload = (np.random.default_rng(5).bytes(int(pp.split(":")[1])) if pp.startswith("random:")
               else open(pp, "rb").read())
    burst = env_list("BURST", "0,0")     # first data-slot, number of slots to wipe (replace with clean frames)
    for il in env_list("IL", "1"):
        cycle, n = build_cycle(payload, il)
        orig = load(src, N)
        t0 = time.time(); mod = embed(orig, cycle, c, alpha)
        d = orig[:, :W * H].astype(np.float32) - mod[:, :W * H]
        psnr = 10 * np.log10(255 ** 2 / (d ** 2).mean()); del d
        a, b = (2 + burst[0]) * SEG, (2 + burst[0] + burst[1]) * SEG
        clean = orig[a:b].copy(); del orig
        print(f"[il={il}] payload {len(payload)} B -> stream {n} B ({len(cycle)-2} data segs, cycle {len(cycle)*SEG} fr, "
              f"clip {len(mod)} fr = {len(mod)/len(cycle)/SEG:.2f} cycles) embed {time.time()-t0:.0f}s "
              f"PSNR {psnr:.1f} dB" + (f", wiping data slots {burst[0]}..{burst[0]+burst[1]-1}" if burst[1] else ""),
              flush=True)
        for crf in env_list("CRFS", "28"):
            enc = through(mod, crf).copy()
            if burst[1]:
                enc[a:b] = clean
            for skip in env_list("SKIPS", "0"):
                o, zs = stage1(enc[skip:], c)
                for wtd in env_list("WTD", "1"):
                    for er in env_list("ERASURE", "1"):
                        r = decode(o, zs, wtd, cycle, bool(er))
                        res = "OK  identical" if r["ok"] and r["payload"] == payload else \
                            ("WRONG PAYLOAD" if r["ok"] else "FAIL " + r["why"])
                        print(f"  crf{crf} skip{skip} wtd={wtd} erasure={er}: {res:44s} off={r.get('offset')} "
                              f"sync={r.get('best_sync', float('nan')):.1f} copies>={r.get('min_copies')} "
                              f"rawBER={r.get('raw_ber', float('nan')):.2f}% rs_fixed={r.get('rs_fixed')} "
                              f"erased={r.get('erased')}", flush=True)
            del enc
        del mod
