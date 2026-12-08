#!/bin/sh
# Run with a corpus from gen_h264_transport_corpus.sh and the host mr_decode.
set -eu
corpus=${1:?usage: run_h264_transport_check.sh CORPUS [MR_DECODE]}
decoder=${2:-./mr_decode}
fixture=$(dirname "$0")/http_fixture_server.py
tmp=$(mktemp -d)
server=
cleanup() {
    if [ -n "$server" ]; then
        kill "$server" 2>/dev/null || true
        wait "$server" 2>/dev/null || true
    fi
    rm -rf "$tmp"
}
trap cleanup EXIT INT TERM
python3 "$fixture" --root "$corpus" --live-segments 4 --port-file "$tmp/port" > "$tmp/server.log" 2>&1 &
server=$!
attempt=0
until [ -s "$tmp/port" ]; do
    attempt=$((attempt + 1))
    if [ "$attempt" -ge 100 ]; then cat "$tmp/server.log"; exit 1; fi
    sleep 0.05
done
base="http://127.0.0.1:$(cat "$tmp/port")"
check() {
    input=$1 frames=$2
    pictures=$(mktemp -d "$tmp/pictures.XXXXXXXX")
    timeout 40 "$decoder" "$input" --ppm "$pictures" > "$tmp/decoder.log" 2>&1 || {
        cat "$tmp/decoder.log"; return 1;
    }
    grep "^decoded $frames frames\$" "$tmp/decoder.log"
    if grep -i 'decode error' "$tmp/decoder.log"; then return 1; fi
    (cd "$pictures" && sha256sum f*.ppm | cut -d ' ' -f 1) > "$tmp/actual"
    if [ ! -e "$tmp/reference" ]; then
        cp "$tmp/actual" "$tmp/reference"
        cat "$tmp/reference" "$tmp/reference" > "$tmp/repeated"
    elif [ "$frames" -eq 200 ]; then
        cmp "$tmp/reference" "$tmp/actual"
    else
        cmp "$tmp/repeated" "$tmp/actual"
    fi
    rm -r "$pictures"
}
check "$corpus/h264-live.mp4" 200
check "$corpus/h264-live.ts" 200
check "$corpus/h264-twitch-layout.ts" 200
check "$corpus/h264-fragmented.mp4" 200
check "$base/media/h264-live.ts" 200
check "$base/media/hls/media.m3u8" 200
check "$base/live/playlist.m3u8" 200
check "$base/jitter/drop/media/hls/media.m3u8" 200
check "$base/media/discontinuity/media.m3u8" 400
# Pictures held for reordering may be lost at a change, but every part must
# decode without errors.
for change in size settings; do
    timeout 40 "$decoder" "$corpus/h264-$change-change.ts" > "$tmp/decoder.log" 2>&1
    if grep -i 'decode error' "$tmp/decoder.log"; then exit 1; fi
    frames=$(sed -n 's/^decoded \([0-9]*\) frames$/\1/p' "$tmp/decoder.log")
    echo "$change change: decoded $frames of 150 frames"
    if [ "$frames" -lt 140 ]; then exit 1; fi
done
timeout 40 "$decoder" "$base/media/fmp4/media.m3u8" > "$tmp/decoder.log" 2>&1
if grep -i 'decode error' "$tmp/decoder.log"; then exit 1; fi
frames=$(sed -n 's/^decoded \([0-9]*\) frames$/\1/p' "$tmp/decoder.log")
echo "fragmented MP4 over HLS: decoded $frames of 200 frames"
if [ "$frames" -lt 195 ]; then exit 1; fi
