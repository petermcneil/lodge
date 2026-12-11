"""Prototype: keyed spread-spectrum (CDMA) watermark, blind decode, through x264."""
import subprocess, sys, itertools, numpy as np
from scipy.ndimage import uniform_filter

SRC = sys.argv[1]
W, H, N = 1280, 720, 64
SEG = 16            # frames per bit-segment (bits change every SEG frames)
M = 64              # bits per segment
fs = W * H * 3 // 2
KEY = 12345
STATIC = 0


def run(cmd, inp=None):
    r = subprocess.run(cmd, input=inp, capture_output=True)
    if r.returncode:
        sys.exit(f"{cmd[0]} failed (exit {r.returncode}): {r.stderr.decode(errors='replace')[-600:]}")
    return r.stdout


raw = run(["ffmpeg", "-v", "error", "-i", SRC, "-vf", f"scale={W}:{H}", "-pix_fmt", "yuv420p",
           "-frames:v", str(N), "-f", "rawvideo", "-"])
orig = np.frombuffer(raw, np.uint8).reshape(-1, fs)
n = len(orig)


def patterns(t, c):
    """(M, H/c, W/c) keyed +-1 patterns for frame t."""
    rng = np.random.default_rng([KEY, (t // SEG) if STATIC else t, c])
    return rng.choice(np.float32([-1, 1]), size=(M, H // c, W // c))


def embed(c, alpha, mask, bits):
    out = orig.copy()
    for t in range(n):
        s = bits[t // SEG]                       # (M,) +-1
        field = np.tensordot(s, patterns(t, c), axes=(0, 0))   # (H/c, W/c)
        field = field / np.sqrt(M) * alpha       # rms = alpha
        up = np.kron(field, np.ones((c, c), np.float32))
        y = out[t, :W * H].reshape(H, W).astype(np.float32)
        if mask:
            mu = uniform_filter(y, 16); var = uniform_filter(y * y, 16) - mu * mu
            sd = np.sqrt(np.maximum(var, 0))
            wgt = np.clip(sd / (sd.mean() + 1e-6), 0.25, 2.5)
            wgt /= wgt.mean()
            up = up * wgt
        out[t, :W * H] = np.clip(np.round(y + up), 0, 255).astype(np.uint8).reshape(-1)
    return out


def corr(frames, c):
    """Per-frame correlation z[t, j]."""
    z = np.zeros((len(frames), M), np.float32)
    for t in range(len(frames)):
        y = frames[t, :W * H].reshape(H, W).astype(np.float32)
        lr = y.reshape(H // c, c, W // c, c).mean(axis=(1, 3))
        hp = lr - uniform_filter(lr, 7)
        z[t] = np.tensordot(patterns(t, c), hp, axes=([1, 2], [0, 1]))
    return z


def ber(z, bits, T):
    errs = tot = 0
    for sidx in range(n // SEG):
        zz = z[sidx * SEG: sidx * SEG + T].sum(axis=0)
        errs += ((zz > 0) != (bits[sidx] > 0)).sum(); tot += M
    return errs / tot


def psnr(a, b):
    d = a[:, :W * H].astype(np.float32) - b[:, :W * H].astype(np.float32)
    return 10 * np.log10(255 ** 2 / (d ** 2).mean())


def through(frames, crf):
    out = run(["ffmpeg", "-v", "error", "-f", "rawvideo", "-pix_fmt", "yuv420p", "-s", f"{W}x{H}", "-r", "25",
               "-i", "-", "-c:v", "libx264", "-crf", str(crf), "-preset", "fast", "-f", "matroska", "-"],
              frames.tobytes())
    dec = run(["ffmpeg", "-v", "error", "-i", "-", "-pix_fmt", "yuv420p", "-f", "rawvideo", "-"], out)
    return np.frombuffer(dec, np.uint8).reshape(-1, fs)[:n]


rng = np.random.default_rng(3)
Ts = (1, 4, 16)
print("BER% at T=1/4/16 frames combined.  capacity = M/SEG = 4 bits per frame (before ECC)")
print(f"{'mode':>8} {'cell':>4} {'alpha':>5} {'mask':>4} {'PSNR':>5} | " +
      " | ".join(f"crf{c}  T=1 / 4 / 16" for c in (18, 23, 28)), flush=True)
# full grid: per-frame vs per-segment-static patterns, cell size, amplitude, with and without texture masking
cfgs = [(st, c, a, mk) for st in (0, 1) for c in (4, 8) for a in (1.0, 1.5, 2.0) for mk in (0, 1)]
for st, c, a, mk in cfgs:
    STATIC = st
    bits = rng.choice(np.float32([-1, 1]), size=(n // SEG, M))
    mod = embed(c, a, mk, bits)
    row = []
    for crf in (18, 23, 28):
        z = corr(through(mod, crf), c)
        row.append(" / ".join(f"{ber(z, bits, T)*100:5.1f}" for T in Ts))
    print(f"static={st} {c:3d} {a:5.1f} {mk:4d} {psnr(orig, mod):5.1f} | " + " | ".join(f"{r:>20s}" for r in row), flush=True)
