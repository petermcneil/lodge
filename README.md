<p align="center">
<img src="resources/logos/logo_half.png" alt="Lodge logo"/>
</p>
<p align="center">
<a href="https://travis-ci.org/petermcneil/lodge"><img src="https://travis-ci.org/petermcneil/lodge.svg?branch=master"/></a>
<a href="https://github.com/petermcneil/lodge/releases"><img src="https://img.shields.io/github/release-pre/petermcneil/lodge.svg"/></a>
</p>

---

Lodge is a third year project, written by
[Peter McNeil](https://pop.ski).

Traditionally video and subtitle files have been separated; requiring
distributing many files to play a video with subtitles or for the video
editor to burn the subtitles visibly into the video frame. This project,
Lodge, aims to fix this by using video steganography to "lodge" the
subtitles inside individual video frames.

Lodge will consist of two software products for dealing with subtitling
in videos. One program (Lodge Encoder) will be used by video editors or
stenographers and will merge the subtitles into the video file. The
other program (Lodge Viewer) will be used by the layperson while
watching videos and will extract the subtitles from the video file and
display them to the user. The two products together will provide a
complete end-to-end workflow for subtitling.

Currently only supports uncompressed video files, however Lodge will
decompress H.264 files to an uncompressed format.

Compiled for MacOS 10.12.+

Dependencies -- For using the Lodge binaries on a system FFmpeg must be
installed. Use Homebrew for easiest installation.

To build Lodge for development purposes the following dependencies need
to be installed

    - Qt5
    - FFmpeg
    - Boost
    - Spdlog

The script `./configure` is provided for convenience of setting these
up. It will use Homebrew to install these packages.

To build Lodge for releasing, Qt must be compiled statically. The script
`qt.sh` in `scripts/` will download and compile it for you. Be warned
this process takes a substantial amount of time. Currently it is set up
to use 8 cores - 4 physical, 4 logical - this can be changed if needed
by editing the script.


Hiding methods
--------------

`ldge write` has two ways of hiding a subtitle:

| | `lsb` (default) | `robust` (`--robust`) |
|---|---|---|
| Hidden in | least-significant bits of I-frame pixels | a faint noise pattern over every frame |
| Survives lossy re-encoding | **no** (output is written losslessly) | yes: x264/x265 up to about CRF 28 from one copy, CRF 35 with ~3 repetitions |
| Visible change | none | none to the eye (about 2 grey levels RMS, ~40 dB), but it is a real change to the picture |
| Capacity | whole subtitle files | roughly 100 bits/s before error correction: a typical subtitle needs a minute or two of video |
| Reading | `ldge read -i video -o out.srt` | the same command: it tries `lsb` first, then looks for a watermark |

```bash
ldge write --robust -i video.mp4 -s subs.srt -o out.mp4      # --strength 2.0 --crf 18 are the defaults
ldge read -i out.mp4 -o recovered.srt                        # also works after the video has been re-encoded
```

Notes on `--robust`:

- The video must be long enough to hold one copy of the subtitle (the error tells you how long). The bundled test
  clips are only a few seconds, so loop them first or use `make test-robust`, which does that for you.
- It only survives re-encoding **at the same resolution and frame rate**. Scaling, cropping or dropping frames
  breaks it; trimming the start or end is fine.
- Reading decodes the whole video, so it takes noticeably longer than the `lsb` check.
- The pattern key defaults to a public constant (the command line has no option to change it), so this hides the
  subtitle from the eye, not from anyone who knows the format. Do not use it for secrets.
- `--strength` (> 0) trades sturdiness against visibility; `--crf` (0-51) should stay at or below ~28, because a file
  compressed harder than the watermark survives cannot be read back. Both need `--robust`.
- The measurements and the design are in `tools/prototype/`.

Building
--------

There are two build systems in use in this project. CMake for the
library portions and Qmake for the GUI portion. A top-level make file
has been provided for convenience.


- make build: builds all non-gui parts
- make gui: builds everything and runs GUI
- make tests: runs the tests
- make read: runs a full write and read of a subtitle file
- make run: runs a write of a subtitle file

Detecting Lodge in video frames
-------------------------------

A header will be written to each frame that Lodge writes to, of the
format:

```
|L|(number of characters in file)|(filename of subtitle file)|(number of frames)|(frame number - zero indexed)|L|
```

Using the lodge CLI tool
------------------------

```
lodge read  -i pathToVideo (REQUIRED)  -o pathToSubtitle 
      write -i pathToInputVideo (REQUIRED) -s pathToSubtitle (REQUIRED) -o pathToOutput
```

