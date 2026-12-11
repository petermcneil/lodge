# Watermark prototypes (reference implementation)

Python prototypes used to design the robust (spread-spectrum) embedding mode before porting to C++.

- `watermark_proto.py` - **reference implementation**: payload -> zlib -> Reed-Solomon (interleaved) -> keyed
  spread-spectrum watermark -> x264 -> sync search -> ML header -> RS (+erasures) -> payload.
- `sweep_spread_spectrum.py` - parameter sweep (cell size, amplitude, masking) with BER after x264.
- `sweep_qim.py` - the abandoned block-mean QIM approach (works, but visibly blocky; kept for the record).

Run: `uv run --with numpy --with scipy --with reedsolo python watermark_proto.py <video> <payload|random:N> <frames> <cell> <alpha>`
Env: `CRFS=28,35 SKIPS=0,5 IL=0,1 ERASURE=0,1 BURST=10,8 WTD=1 NPROC=n`.

Findings (aerial clip, cell 4, alpha 2.0, ~40.8 dB PSNR): recovers through x264 CRF 28 from a single cycle and CRF 35
with ~3 cycles; fails at CRF 40. See git history for the design discussion.

Caveats when reading the sweeps: they are exploration scripts, not benchmarks. Each cell is scored on only a few
hundred bits (64 frames = 4 segments x 64 bits = 256 bits), so differences of a few percent BER between settings are within sampling noise;
re-run with more frames or other seeds before ranking close configurations. The pattern key is a fixed constant
(not a secret). The numbers in the repo docs come from the end-to-end runs (`watermark_proto.py`, `scripts/test_robust.sh`).
