# Watermark prototypes (reference implementation)

Python prototypes used to design the robust (`qim`/spread-spectrum) embedding mode before porting to C++.

- `watermark_proto.py` - **reference implementation**: payload -> zlib -> Reed-Solomon (interleaved) -> keyed
  spread-spectrum watermark -> x264 -> sync search -> ML header -> RS (+erasures) -> payload.
- `sweep_spread_spectrum.py` - parameter sweep (cell size, amplitude, masking) with BER after x264.
- `sweep_qim.py` - the abandoned block-mean QIM approach (works, but visibly blocky; kept for the record).

Run: `uv run --with numpy --with scipy --with reedsolo python watermark_proto.py <video> <payload|random:N> <frames> <cell> <alpha>`
Env: `CRFS=28,35 SKIPS=0,5 IL=0,1 ERASURE=0,1 BURST=10,8 WTD=1 NPROC=n`.

Findings (aerial clip, cell 4, alpha 2.0, ~40.8 dB PSNR): recovers through x264 CRF 28 from a single cycle and CRF 35
with ~3 cycles; fails at CRF 40. See git history for the design discussion.
