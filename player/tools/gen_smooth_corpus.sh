#!/bin/sh
# Generate original test signals with FFmpeg. No downloaded media is needed.
set -eu
out=${1:?usage: gen_smooth_corpus.sh OUTPUT_DIR}
long_seconds=${LONG_SECONDS:-300}
mkdir -p "$out"
cd "$out"

encode() {
    ffmpeg -nostdin -hide_banner -loglevel error -y -threads 1 "$@"
}

# White flashes and 1 kHz pulses start on the same whole-second boundaries.
# The dark background gives a simple visual reference for external capture.
timed_clip() {
    encode -f lavfi -i 'color=black:s=160x120:r=25' -f lavfi \
        -i 'aevalsrc=0.7*sin(2*PI*1000*t)*lt(mod(t\,1)\,0.08):s=22050' \
        -t "$1" -vf "drawbox=color=white:t=fill:enable='lt(mod(t,1),0.08)'" \
        -c:v mpeg1video -g 12 -bf 0 -q:v 4 -c:a mp2 -b:a 48k -f mpeg "$2"
}

timed_clip 12 sync.mpg
timed_clip "$long_seconds" endurance.mpg
# A second flash/tone clip avoids reordering and compressed audio, so a
# sync test can separate playback-clock behaviour from MPEG decoding.
pcm_clip() {
    encode -f lavfi -i 'color=black:s=128x96:r=12' -f lavfi \
        -i 'aevalsrc=0.7*sin(2*PI*1000*t)*lt(mod(t\,1)\,0.17):s=11025' \
        -t "$1" -vf "drawbox=color=white:t=fill:enable='lt(mod(t,1),0.17)'" \
        -c:v cinepak -threads:v 1 -g 12 -c:a pcm_s16le "$2"
}
pcm_clip 12 sync-pcm.avi
pcm_clip "$long_seconds" endurance-pcm.avi
encode -f lavfi -i 'testsrc2=s=320x240:r=30000/1001' -f lavfi \
    -i 'sine=frequency=440:sample_rate=32000' -t 5 -c:v mpeg2video -q:v 5 \
    -g 15 -bf 2 -c:a mp2 -b:a 64k motion.ts
encode -f lavfi -i 'testsrc2=s=176x144:r=15' -f lavfi \
    -i 'sine=frequency=880:sample_rate=22050' -t 12 -c:v libx264 \
    -threads:v 1 -profile:v baseline -pix_fmt yuv420p -crf 25 \
    -g 30 -keyint_min 30 -sc_threshold 0 -c:a aac -b:a 32k seek-vbr.mkv

size=$(wc -c < seek-vbr.mkv)
head -c "$((size / 2))" seek-vbr.mkv > truncated.mkv
printf 'invalid MintVID test payload\n' > corrupt.avi
ffmpeg -version | sed -n '1p' > FFmpeg-version.txt
sha256sum sync.mpg sync-pcm.avi endurance.mpg endurance-pcm.avi motion.ts \
    seek-vbr.mkv truncated.mkv corrupt.avi > SHA256SUMS
