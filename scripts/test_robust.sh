#!/usr/bin/env bash
# End-to-end check of the robust (watermark) method with the real ldge binary:
# embed a subtitle, re-encode the result with ffmpeg at several qualities, and check the subtitle comes back
# byte-identical. Also checks that an unmarked video is NOT reported as containing a subtitle.
#
# Needs the ffmpeg CLI and a built ldge. On Bazzite run it on the host (the box has no ffmpeg CLI):
#   ./scripts/test_robust.sh
set -u

LDGE="${LDGE:-build/build/Release/app/ldge}"
VIDEO="${VIDEO:-resources/videos/Time Lapse Video Of Night Sky.mp4}"
SUBTITLE="${SUBTITLE:-resources/subtitles/proper_test.srt}"
CRFS="${CRFS:-18 23 28}"       # CRF 35 also works on this clip but sits near the limit; CRF 40 does not
LOOPS="${LOOPS:-5}"            # the bundled clips are shorter than one watermark cycle, so loop them

command -v ffmpeg >/dev/null || { echo "ffmpeg CLI not found"; exit 2; }
[ -x "$LDGE" ] || { echo "ldge not built at $LDGE (run: make build)"; exit 2; }

TMP="$(mktemp -d)"
trap 'rm -rf -- "${TMP:?}"' EXIT
fail=0

check() { # name file
    if "$LDGE" read -i "$2" -o "$TMP/$1.srt" >"$TMP/$1.log" 2>&1 && cmp -s "$SUBTITLE" "$TMP/$1.srt"; then
        echo "PASS  $1"
    else
        echo "FAIL  $1  ($(grep -ihE 'error|does not contain' "$TMP/$1.log" | head -1 | cut -c1-150))"
        fail=1
    fi
}

# re-encode the marked video with the given ffmpeg args, then check the subtitle survives.
# A failed re-encode is a failed check, never a silent pass.
reencode_check() { # name outfile ffmpeg-args...
    local name="$1" out="$2"; shift 2
    if ffmpeg -v error -y -i "$TMP/marked.mp4" "$@" "$out" >"$TMP/$name.ffmpeg.log" 2>&1; then
        check "$name" "$out"
    else
        echo "FAIL  $name  (ffmpeg re-encode failed: $(head -1 "$TMP/$name.ffmpeg.log" | cut -c1-120))"
        fail=1
    fi
}

echo "Preparing a $((LOOPS + 1))x looped copy of: $VIDEO"
ffmpeg -v error -y -stream_loop "$LOOPS" -i "$VIDEO" -c copy "$TMP/long.mp4" || exit 2

echo "Embedding (robust method)..."
"$LDGE" write --robust -i "$TMP/long.mp4" -s "$SUBTITLE" -o "$TMP/marked.mp4" >"$TMP/write.log" 2>&1 \
    || { cat "$TMP/write.log"; echo "FAIL  write"; exit 1; }

check "direct" "$TMP/marked.mp4"
for crf in $CRFS; do
    reencode_check "x264-crf$crf" "$TMP/re$crf.mp4" -c:v libx264 -crf "$crf" -an
done
reencode_check "x264-crf28-first-37-frames-cut" "$TMP/trim.mp4" \
    -vf "trim=start_frame=37,setpts=PTS-STARTPTS" -c:v libx264 -crf 28 -an

# a different codec family, when this ffmpeg has the encoder
if ffmpeg -hide_banner -encoders 2>/dev/null | grep -q libx265; then
    reencode_check "x265-crf28" "$TMP/h265.mp4" -c:v libx265 -crf 28 -an -x265-params log-level=error
else
    echo "SKIP  x265-crf28  (this ffmpeg has no libx265)"
fi

# the negative control: the same video without a watermark must not "decode"
if ffmpeg -v error -y -i "$TMP/long.mp4" -c:v libx264 -crf 23 -an "$TMP/plain.mp4" 2>"$TMP/plain.ffmpeg.log"; then
    if "$LDGE" read -i "$TMP/plain.mp4" -o "$TMP/plain.srt" >"$TMP/plain.log" 2>&1; then
        echo "FAIL  unmarked video was reported as containing a subtitle"; fail=1
    else
        echo "PASS  unmarked video is not detected"
    fi
else
    echo "FAIL  unmarked-video control (ffmpeg re-encode failed)"; fail=1
fi

[ "$fail" = 0 ] && echo "All robust-method checks passed." || echo "Some robust-method checks FAILED."
exit "$fail"
