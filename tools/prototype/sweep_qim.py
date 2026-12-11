"""Prototype: block-mean QIM watermark survival through x264 re-encoding."""
import subprocess, sys, itertools, numpy as np

SRC = sys.argv[1]
W, H, N = 1280, 720, 48
fs = W * H * 3 // 2


def run(cmd, inp=None):
    return subprocess.run(cmd, input=inp, capture_output=True, check=True).stdout


raw = run(["ffmpeg", "-v", "error", "-i", SRC, "-vf", f"scale={W}:{H}", "-pix_fmt", "yuv420p",
           "-frames:v", str(N), "-f", "rawvideo", "-"])
orig = np.frombuffer(raw, np.uint8).reshape(-1, fs)
n = len(orig)


def embed(B, delta, bits):
    """bits: (H//B, W//B). Same pattern in every frame. Returns modified frames."""
    out = orig.copy()
    for i in range(n):
        y = out[i, :W * H].reshape(H, W).astype(np.float32)
        blk = y[:H // B * B, :W // B * B].reshape(H // B, B, W // B, B)
        m = blk.mean(axis=(1, 3))
        k = np.round(m / delta)
        # force parity of k to equal bit (move to nearest lattice pt with right parity)
        wrong = (k.astype(np.int64) & 1) != bits
        up = (m / delta) > k
        k = np.where(wrong, np.where(up, k + 1, k - 1), k)
        target = k * delta
        blk += (target - m)[:, None, :, None]
        y[:H // B * B, :W // B * B] = blk.reshape(H // B * B, W // B * B)
        out[i, :W * H] = np.clip(np.round(y), 0, 255).astype(np.uint8).reshape(-1)
    return out


def soft(frames, B, delta):
    """Per-frame soft value: >0 means bit 0 (even), <0 means bit 1 (odd)."""
    s = []
    for i in range(len(frames)):
        y = frames[i, :W * H].reshape(H, W).astype(np.float32)
        blk = y[:H // B * B, :W // B * B].reshape(H // B, B, W // B, B)
        m = blk.mean(axis=(1, 3))
        s.append(np.cos(np.pi * m / delta))
    return np.array(s)


def psnr(a, b):
    d = a[:, :W * H].astype(np.float32) - b[:, :W * H].astype(np.float32)
    return 10 * np.log10(255 ** 2 / (d ** 2).mean())


def through(frames, crf):
    enc = ["-c:v", "libx264", "-crf", str(crf), "-preset", "fast"]
    out = run(["ffmpeg", "-v", "error", "-f", "rawvideo", "-pix_fmt", "yuv420p", "-s", f"{W}x{H}",
               "-r", "25", "-i", "-"] + enc + ["-f", "matroska", "-"], frames.tobytes())
    dec = run(["ffmpeg", "-v", "error", "-i", "-", "-pix_fmt", "yuv420p", "-f", "rawvideo", "-"], out)
    return np.frombuffer(dec, np.uint8).reshape(-1, fs)[:n]


rng = np.random.default_rng(7)
print(f"{'B':>3} {'delta':>5} {'bits/f':>6} {'PSNR':>5} | " +
      " | ".join(f"crf{c}: raw / x{n}fr" for c in (18, 28, 35)))
for B, delta in itertools.product((8, 16, 32), (8, 16, 24)):
    bits = rng.integers(0, 2, (H // B, W // B))
    mod = embed(B, delta, bits)
    row = []
    for crf in (18, 28, 35):
        dec = through(mod, crf)
        s = soft(dec, B, delta)
        raw_ber = ((s < 0) != bits.astype(bool)).mean()
        comb = s.mean(axis=0)
        comb_ber = ((comb < 0) != bits.astype(bool)).mean()
        row.append(f"{raw_ber*100:5.1f}% / {comb_ber*100:5.2f}%")
    print(f"{B:3d} {delta:5d} {bits.size:6d} {psnr(orig, mod):5.1f} | " + " | ".join(row), flush=True)
