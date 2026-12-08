#!/bin/sh
# Remux the same synthetic video and MP2 packets so container comparisons
# hold the encoded pictures and audio constant.
set -eu
out=${1:?usage: gen_mpeg_playback_corpus.sh OUTPUT_DIR}
seconds=${MPEG_SECONDS:-6}
mkdir -p "$out"
cd "$out"

encode() {
    ffmpeg -nostdin -hide_banner -loglevel error -y "$@"
}

encode -f lavfi -i 'aevalsrc=0.65*sin(2*PI*1000*t)*lt(mod(t\,1)\,0.12):s=44100' \
    -t "$seconds" -ac 2 -c:a mp2 -b:a 128k tone.mp2

for version in 1 2; do
    codec="mpeg${version}video"
    stem="mpeg$version"
    encode -f lavfi -i 'testsrc2=s=128x96:r=25' -t "$seconds" \
        -vf "drawbox=color=white:t=fill:enable='lt(mod(t,1),0.12)'" \
        -c:v "$codec" -threads:v 1 -g 12 -bf 2 -q:v 5 -an \
        "$stem-ts-video.ts"
    encode -i "$stem-ts-video.ts" -map 0:v:0 -c:v copy -f "$codec" "$stem.es"
    ps=mpeg
    [ "$version" = 1 ] || ps=vob
    for container in ps ts mkv; do
        case "$container" in
            ps) mux="$ps" ;;
            ts) mux=mpegts ;;
            mkv) mux=matroska ;;
        esac
        if [ "$container" != ts ]; then
            encode -i "$stem-ts-video.ts" -map 0:v:0 -c:v copy \
                -f "$mux" "$stem-$container-video.$container"
        fi
        encode -i "$stem-ts-video.ts" -i tone.mp2 \
            -map 0:v:0 -map 1:a:0 -c copy -f "$mux" "$stem-$container-mp2.$container"
    done
done
ffmpeg -version | sed -n '1p' > FFmpeg-version.txt
sha256sum ./*.es ./*.ps ./*.ts ./*.mkv tone.mp2 > SHA256SUMS
