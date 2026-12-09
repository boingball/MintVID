#!/bin/sh
# Encode one synthetic source, then keep the H.264/AAC packets across transports.
set -eu
out=${1:?usage: gen_h264_transport_corpus.sh OUTPUT_DIR}
tools=$(cd "$(dirname "$0")" && pwd)
mkdir -p "$out/hls" "$out/discontinuity"
cd "$out"

encode() {
    ffmpeg -nostdin -hide_banner -loglevel error -y "$@"
}

# The rate and geometry reproduce the load of the reported stream. A
# reference-B pyramid and uneven GOPs exercise decode/display reordering.
encode -f lavfi -i 'testsrc2=s=284x160:r=25:d=8' \
    -f lavfi -i 'sine=frequency=1000:sample_rate=44100:duration=8' \
    -c:v libx264 -threads:v 1 -profile:v high -pix_fmt yuv420p \
    -x264-params 'bframes=3:b-adapt=0:b-pyramid=strict:keyint=60:min-keyint=15:scenecut=0:slices=2' \
    -force_key_frames '0,2,4.4,6' -c:a aac -profile:a aac_low -ac 2 -b:a 64k h264-live.mp4
encode -i h264-live.mp4 -map 0 -c copy -f mpegts h264-live.ts
# A Twitch ad is smaller than the stream after it, in the same transport stream.
encode -f lavfi -i 'testsrc2=s=256x144:r=25:d=2' -c:v libx264 -threads:v 1 -profile:v main \
    -pix_fmt yuv420p -x264-params 'bframes=0:keyint=25' -f mpegts size-ad.ts
encode -f lavfi -i 'testsrc2=s=284x160:r=25:d=2' -c:v libx264 -threads:v 1 -profile:v main \
    -pix_fmt yuv420p -x264-params 'bframes=0:keyint=25' -output_ts_offset 2 \
    -mpegts_flags +initial_discontinuity -f mpegts size-stream.ts
cat size-ad.ts size-stream.ts size-ad.ts > h264-size-change.ts
rm size-ad.ts size-stream.ts
# The same size with other reference and reorder settings, then a constant
# bitrate stream whose pictures end in filler data.
encode -f lavfi -i 'testsrc2=s=284x160:r=25:d=2' -c:v libx264 -threads:v 1 -profile:v main \
    -pix_fmt yuv420p -x264-params 'bframes=0:ref=1:keyint=25' -f mpegts set-a.ts
encode -f lavfi -i 'testsrc2=s=284x160:r=25:d=2' -c:v libx264 -threads:v 1 -profile:v main \
    -pix_fmt yuv420p -x264-params 'bframes=3:b-pyramid=normal:ref=4:keyint=25:nal-hrd=cbr:filler=1:bitrate=900:vbv-maxrate=900:vbv-bufsize=450' \
    -output_ts_offset 2 -mpegts_flags +initial_discontinuity -f mpegts set-b.ts
cat set-a.ts set-b.ts set-a.ts > h264-settings-change.ts
rm set-a.ts set-b.ts
python3 "$tools/h264_twitch_layout.py" h264-live.ts h264-twitch-layout.ts
encode -i h264-live.mp4 -map 0 -c copy -f hls -hls_time 1.5 -hls_list_size 0 \
    -hls_flags independent_segments -hls_segment_filename 'hls/seg%02d.ts' hls/media.m3u8
i=0
for segment in hls/seg*.ts; do
    cp "$segment" "hls/lseg$i.ts"
    i=$((i + 1))
done
cp h264-live.ts discontinuity/first.ts
encode -i h264-live.mp4 -map 0 -c copy -output_ts_offset 18 \
    -mpegts_flags +initial_discontinuity -f mpegts discontinuity/second.ts
cat > discontinuity/media.m3u8 <<'PLAYLIST'
#EXTM3U
#EXT-X-VERSION:3
#EXT-X-TARGETDURATION:8
#EXTINF:8.0,
first.ts
#EXT-X-DISCONTINUITY
#EXTINF:8.0,
second.ts
#EXT-X-ENDLIST
PLAYLIST
# Fragmented MP4 over HLS with a new header halfway, as Twitch sends some
# channels, and a file whose fragments hold seconds of reordered video.
mkdir -p fmp4
for part in 256x144:a 284x160:b; do
    encode -f lavfi -i "testsrc2=s=${part%:*}:r=25:d=4" -f lavfi -i 'sine=600:r=48000:d=4' \
        -c:v libx264 -threads:v 1 -profile:v main -pix_fmt yuv420p -x264-params 'bframes=0:keyint=50' \
        -c:a aac -ac 2 -f hls -hls_time 2 -hls_list_size 0 -hls_segment_type fmp4 \
        -hls_fmp4_init_filename "${part#*:}-init.mp4" -hls_segment_filename "fmp4/${part#*:}%d.m4s" \
        "fmp4/${part#*:}.m3u8"
done
{
    sed '/ENDLIST/d' fmp4/a.m3u8
    echo '#EXT-X-DISCONTINUITY'
    sed -n '/EXT-X-MAP/,$p' fmp4/b.m3u8
} > fmp4/media.m3u8
encode -i h264-live.mp4 -map 0 -c copy -movflags +frag_keyframe+empty_moov+default_base_moof h264-fragmented.mp4
ffmpeg -version | sed -n '1p' > FFmpeg-version.txt
sha256sum h264-live.mp4 h264-live.ts h264-twitch-layout.ts h264-size-change.ts h264-settings-change.ts hls/* discontinuity/* > SHA256SUMS
