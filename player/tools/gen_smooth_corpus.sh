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
encode -f lavfi -i 'anoisesrc=duration=3:sample_rate=22050:amplitude=0.4:seed=6830' \
    -ac 1 -c:a mp2 -b:a 48k low.mp2
encode -f lavfi -i 'anoisesrc=duration=3:sample_rate=44100:amplitude=0.4:seed=6830' \
    -ac 2 -c:a mp2 -b:a 192k stereo.mp2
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
encode -f lavfi -i 'testsrc2=s=128x96:r=12:d=5' -f lavfi \
    -i 'sine=frequency=900:sample_rate=11025:d=2' -c:v cinepak \
    -threads:v 1 -g 12 -c:a pcm_s16le audio-tail.avi
cat >pulses.srt <<'CAPTIONS'
1
00:00:02,000 --> 00:00:05,000
MintVID native captions

2
00:00:05,000 --> 00:00:09,000
Second caption
with two lines
CAPTIONS
encode -f lavfi -i 'testsrc2=s=320x240:r=30000/1001' -f lavfi \
    -i 'sine=frequency=440:sample_rate=32000' -t 5 -c:v mpeg2video -q:v 5 \
    -g 15 -bf 2 -c:a mp2 -b:a 64k motion.ts
encode -f lavfi -i 'testsrc2=s=176x144:r=15' -f lavfi \
    -i 'sine=frequency=880:sample_rate=22050' -t 12 -c:v libx264 \
    -threads:v 1 -profile:v baseline -pix_fmt yuv420p -crf 25 \
    -g 30 -keyint_min 30 -sc_threshold 0 -c:a aac -b:a 32k seek-vbr.mkv
encode -f lavfi -i 'testsrc2=s=160x120:r=16' -f lavfi \
    -i 'sine=frequency=680:sample_rate=22050' -t 4 -c:v libx264 \
    -threads:v 1 -profile:v high -pix_fmt yuv420p -crf 25 \
    -x264-params 'bframes=3:b-adapt=0:b-pyramid=strict:scenecut=0:keyint=32:min-keyint=32:slices=2' \
    -c:a aac -b:a 32k h264-reference-b.mkv
# Interlaced sample that exhausted libavc's shared display buffers.
encode -f lavfi -i 'testsrc2=s=160x128:r=25:d=2' -t 2 -threads:v 1 \
    -flags +ilme+ildct -c:v libx264 \
    -x264-params 'interlaced=1:tff=1:bframes=3:b-pyramid=strict:ref=4:keyint=25' \
    -an h264-mbaff.mp4
cat >chapters.ffmeta <<'CHAPTERS'
;FFMETADATA1
[CHAPTER]
TIMEBASE=1/1000
START=0
END=4000
title=First
[CHAPTER]
TIMEBASE=1/1000
START=4000
END=8000
title=Middle
[CHAPTER]
TIMEBASE=1/1000
START=8000
END=12000
title=Last
CHAPTERS
encode -i seek-vbr.mkv -f lavfi -i 'sine=frequency=560:sample_rate=32000:d=12' \
    -i chapters.ffmeta -map 0:v:0 -map 0:a:0 -map 1:a:0 -map_chapters 2 \
    -c copy -c:a:1 aac -b:a:1 40k chapters-tracks.mkv
encode -i sync-pcm.avi -map 0:v -t 0.5 -c:v copy cycles.avi

size=$(wc -c < seek-vbr.mkv)
head -c "$((size / 2))" seek-vbr.mkv > truncated.mkv
printf 'invalid MintVID test payload\n' > corrupt.avi
ffmpeg -version | sed -n '1p' > FFmpeg-version.txt
sha256sum sync.mpg sync-pcm.avi endurance.mpg endurance-pcm.avi motion.ts \
    seek-vbr.mkv h264-reference-b.mkv h264-mbaff.mp4 chapters-tracks.mkv cycles.avi \
    audio-tail.avi pulses.srt truncated.mkv corrupt.avi low.mp2 stereo.mp2 > SHA256SUMS
