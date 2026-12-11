# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## What this is

Lodge hides subtitle files inside video frames (video steganography). Three pieces:

- `lib/` - the `lodge` static library (FFmpeg 7.1.2 for demux/decode/filter/encode)
- `app/` - the `ldge` CLI (`read` / `write`, boost::program_options)
- `gui/` - legacy Qt5 GUI, separate qmake build, not part of the CMake build

There are **two independent hiding methods** (see the table in `README.md`). `lsb` is the default; `--robust` is the one that survives re-encoding. They share only the FFmpeg plumbing in `video.cpp`.

## Commands

```bash
make build         # deps (conan) + cmake configure + build; binary: build/build/Release/app/ldge
make test          # ctest -> build/build/Release/lib/test/lodge_tests (Catch2)
make test-robust   # end-to-end re-encode survival check (needs the ffmpeg CLI on this machine)
make run / read    # LSB encode / decode of the bundled clip (output/test.mp4)
make clean
```

Setup: `./scripts/dependencies.sh` (creates `.venv` with Conan; Makefile uses `.venv/bin/conan` itself). A full build compiles static FFmpeg from source via Conan, so the first one takes a long time; later builds are incremental (`cmake --build build/build/Release -j $(nproc)`).

Single test (name or tag; the binary takes any Catch2 expression):
```bash
./build/build/Release/lib/test/lodge_tests "[watermark]"          # tags in use: [rs] [watermark] [video]
./build/build/Release/lib/test/lodge_tests "header code has a usable minimum distance"
```

`ldge` hides all logging unless `-d` is given, except errors, which are shown by default. Debug mode prints the robust decoder's diagnostics (lock ratio, sync score, RS corrections). There is no lint config.

### Bazzite / immutable Fedora

The host has no apt/dnf. `./scripts/dependencies.sh` detects this, creates an Ubuntu 24.04 distrobox (`lodge-build`, override with `LODGE_BOX`) and re-runs itself inside it. Run **builds and tests in the box** (`distrobox enter lodge-build -- make build`; home and repo are shared), but run `make test-robust` / `scripts/test_robust.sh` **on the host**, because the box has no ffmpeg CLI and the static `ldge` binary runs fine on the host.

## Architecture

### The FFmpeg pipeline (`video.cpp`, ~1200 lines, the only file that touches FFmpeg)

`write_subtitle_file()`: `open_input_file` -> `open_output_file` -> `init_filters` -> per packet: decode -> `filter_encode_write_frame` -> `encode_write_frame` -> mux. `encode_write_frame()` is the single hook where frames are modified before encoding; both methods embed there. Non-video/audio streams are remuxed untouched.

Reading is **not symmetric**: LSB uses `has_steg_file()` (must be called first; it reads the header from the first I-frame) then `read_subtitle_file()`. The robust method has its own self-contained path, `read_subtitle_robust()`, which opens/decodes the file itself and feeds every luma plane to `wm::decoder`. The CLI `read` tries LSB first and falls back to robust.

FFmpeg gotchas that cost time before (do not undo):
- Filter graph `time_base` must come from the **encoder**, never the decoder (often 0/1).
- Videos without timestamps get PTS generated from a per-stream `frame_count`; encoder time_base falls back to the stream's if the framerate is invalid.
- `AVERROR_EOF` during encoder flush is normal.
- Don't reset `filt_frame->pict_type` after filtering: LSB embedding keys off `AV_PICTURE_TYPE_I`.
- Frames from the filter graph can share buffers with the decoder's reference pictures. Call `av_frame_make_writable` before modifying a frame in place (the robust path does; the LSB path only touches I-frames).
- Reference commit `ed2338f` for the FFmpeg 4 -> 7 API migration patterns.

### LSB method (`encoder.h`, `subtitle.*`, `frame_header.*`, LSB half of `video.cpp`)

Each I-frame gets a text header `|L|(char count)|(filename)|(total frames)|(frame number)|L|` (regex-parsed) written into pixel LSBs, followed by one subtitle chunk. The output is encoded with `crf 0` (lossless) because any lossy encode destroys LSBs; this is why the files are huge. `subtitle` reads/writes line by line and converts chars to `bitset<8>`.

### Robust method (`watermark.*`, `reed_solomon.*`; independent of FFmpeg)

Faint (~2 grey levels RMS, ~40 dB) spread-spectrum pattern over 4x4-pixel cells of the **luma plane of every frame**. API: `wm::embedder::embed_frame()` per frame in order; `wm::decoder::add_frame()` per frame then `finish()`. Both are unit-tested with synthetic frames, no video needed.

How the bits are laid out (all of it is part of the on-disk format):
- payload -> zlib -> `"LG"` + len + CRC32 -> Reed-Solomon (48 parity bytes per 255-byte block, byte-interleaved across blocks) -> 8-byte segments
- a segment = 64 bits = 16 frames; the 64 pattern signs for a cell come from **one** splitmix64 hash, so embedding is a popcount per cell
- the video carries repeating cycles `[sync segment][header segment][data segments...]`; the header (stream length + interleave flag) uses a [64,16] random linear code that is maximum-likelihood decoded
- the decoder is blind: it finds the frame phase by energy search, finds sync by correlation, tries each sync candidate (accepting only the one whose payload CRC passes), soft-combines every repeated copy, and falls back to RS erasure decoding for unreliable bytes

Consequences to remember:
- **Changing any layout parameter (hash/patterns, header code, RS parameters, interleaving, cell size, segment length) silently breaks decoding of existing files.** There is no format version field yet.
- The video must hold at least one full cycle; `write` refuses otherwise. The bundled clips (127 and 168 frames) are too short, so `scripts/test_robust.sh` loops them.
- Survives re-encoding at the **same resolution and frame rate** only (trimming the ends is fine). Measured limits: x264/x265 up to about CRF 28 from one copy, CRF 35 with ~3 copies, CRF 40 fails.
- Robust output is encoded with `--crf` (default 18) instead of lossless.
- Capacity is only ~100 bits/s before error correction (a 94-byte subtitle needs ~13 s of video).
- The pattern key defaults to a public constant (`wm::params::key`); library callers can override it but the CLI cannot. Either way the watermark is invisible, not secret.

`tools/prototype/` holds the Python reference implementation (`watermark_proto.py`) and the parameter sweeps that justify these numbers, including the abandoned block-QIM approach (works but visibly blocky). Prototype and C++ are not bit-compatible (different pattern generators).

## Tests

- Catch2 v3 in `lib/test/src/` (`TestEncoder`, `TestSubtitleFile`, `TestVideoFile`, `TestReedSolomon`, `TestWatermark`). `TEST_RESOURCES_DIR` is defined by the test CMake so tests find `resources/` from any build dir.
- `TestReedSolomon` checks parity against a vector generated with Python `reedsolo`, so the RS code is cross-validated.
- Unit tests can't measure codec survival; `make test-robust` does (real x264 re-encodes at several CRFs, a trimmed start, and an unmarked-video negative control).

## Dependencies

`conanfile.txt`: Boost 1.84 (filesystem, program_options, regex), FFmpeg 7.1.2 (static, ~160 MB binary), spdlog, Catch2. zlib comes in transitively via FFmpeg (`find_package(ZLIB)` in `lib/CMakeLists.txt`). New library sources in `lib/src/*.cpp` are picked up by a glob; re-run cmake after adding files.

## Conventions

- Library code is in `namespace lodge` (watermark code in `lodge::wm`, RS in `lodge::rs`); snake_case functions, PascalCase classes.
- FFmpeg-style int return codes in `video.cpp`; the newer watermark/RS code returns bool / result structs and throws `std::invalid_argument` for unusable input.
- Logging goes through spdlog, user-facing output through `cout` in `app/src/lodge.cpp`.
- `ldge read -o` creates the output file up front, so a failed read leaves an empty file behind (pre-existing behavior).
