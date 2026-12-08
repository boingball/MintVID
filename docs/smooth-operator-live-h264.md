# P1 live H.264 freeze on physical 68060

Darren reproduced a frozen MintVID picture and playback counter at about
0:01 on a physical A1200 with a 50 MHz 68060. Severe red, blue and green
blocks appeared before the freeze. The mouse remained responsive and
screen switching returned to Workbench. Stop and Exit left the player
stuck.

The first run used Twitch `amiga_cammy`, 284×160 H.264/AVC (libavc),
AAC-LC through Paula, MPEG-TS, HAM6 with Kalms C2P, Adaptive and Skip
Frames. A later run froze with AGA and Smooth quality. A previously
downloaded YouTube video on local storage played slowly and remained
usable. The reports to date concern live Twitch. The pictures alone
cannot identify the responsible layer. This P1 and the longstanding
MPEG-1/2 defect are release blockers.

## Investigation

The software Adaptive classifier rejects Annex-B input before considering
slice type. MPEG-TS normally supplies Annex-B. On the reported path,
the GUI's Skip Frames setting still changes scheduler output policy
independently of disposable-picture classification. The trace should show
the actual source format, controls and decoder mode during the replay.

The TS reassembler previously joined continuity gaps into the same PES and
could deliver a video picture with missing bytes or duplicate payload.
It now checks each media PID's counter, discards partial PES on observed
loss or transport error, and resumes at a PES start. Adaptation-only packets
leave the payload counter alone. A clean signalled epoch boundary preserves
the preceding complete PES and restarts counter tracking. Bounded partial
audio is never emitted as complete.

The worker already invalidated requests when Stop advanced the HLS
generation. A running HTTP read could still wait for data because its
playback-service callback intentionally does nothing on the worker task.
The worker now has its own cancellation probe through socket poll and
response-copy paths, including shutdown. The main task still joins the
worker before it can unload. This needs a matched stop test on real Amiga
TCP/IP and AmiSSL. A blocking TLS operation, decoder call or display
driver needs its own measured cancellation boundary.

The Phase 4 shared-display-buffer guard bounds the exact libavc polling
loop previously found in the interlaced test. The physical Twitch freeze
has no confirmed program counter. Treat these as separate observations
until the physical trace connects them.

## Reproduction

```sh
sh player/tools/gen_h264_transport_corpus.sh /tmp/mintvid-live-h264
make -C player mr_decode mr_h264_smoosh_check mr_ts_video_pes_check
(cd player && sh tests/run_h264_transport_check.sh /tmp/mintvid-live-h264)
(cd player && ./mr_h264_smoosh_check /tmp/mintvid-live-h264/h264-live.mp4 /tmp/mintvid-live-h264/h264-live.ts)
```

The generator creates one 284×160 H.264/AAC-LC source with reference B
pictures, uneven GOP lengths and two slices per picture. It remuxes
without re-encoding to local MP4, local TS and segmented HLS. A second
HLS playlist reuses the same elementary video and audio with a separate
timestamp epoch and a signalled discontinuity. The HTTP fixture can
interrupt a response and serve ranges, or pause after headers so Stop
can be tested while a worker is waiting for response data.

Run both Quality and Adaptive, and test the native GUI's Smooth preset.
Compare both Skip Frames and All Frames. Keep HAM6/Kalms, HAM8, AGA
and functional RTG runs separate. Use the default build first to measure
behaviour. Re-run with `--live-diag` for segment activity and queue/control
state. An additional `--h264-trace` overwrites
`RAM:MintVID-H264.last` with the most recent libavc entry/exit and
buffer information. The trace writes synchronously to RAM for every codec
sub-call and will change timing. If playback stops responding, retain the
last checkpoint before re-running. Run with legacy and candidate
binaries against the same controlled source before attributing a regression.

The host passed 200 decoded pictures for local MP4, local TS, HTTP TS,
segmented HLS, sliding live HLS and interrupted HLS, and 400 for the two discontinuous
epochs. Every RGB hash matched the equivalent picture in the local MP4.
The Adaptive differential check retained all 200 Annex-B pictures and
104 MP4 pictures with matching pixels, skipping 96 disposable MP4
pictures. FFmpeg traced 98 reference B slices in the source.

On the Factory 68060 profile, the pre-Smooth Operator player reached
EOF on local TS but showed only nine pictures including drain under
load. Its MP4 and HLS trials timed out. The Phase 3 local TS, HTTP TS
and HLS trials also timed out. These trials establish a stress case,
but no emulator deadline or successful host decode classifies the
physical corruption as a regression. Keep the physical P1 open.

The diagnostic 68060 build completed local TS, direct HTTP TS and
finite HLS with all 200 pictures decoded, counting four EOF-drained
pictures. The player showed 104 on local TS and nine on each network
run under Skip Frames. Its full-quality local MP4 run exceeded the
profile deadline. These render and scheduling figures are under varying
host load. The low network presentation count still needs work.

The packaged 68060 executable also presented all 27 pictures in a short
video-only render control remuxed from the same H.264 source. AGA, native
HAM6/Kalms, native HAM8 and Picasso96 each showed 23 timed pictures and
four EOF-drained pictures without scheduler drops. The RTG profile used
a 68060 override. This isolates local renderer selection and output
progress from AAC and network delivery.

A separate Roadshow test held an HLS segment body for 40 seconds after
its headers. Escape during the wait produced `stop: quit` and the
process returned in about one second. This covers cancellable socket
polling with the emulator network stack. The failed interrupted
discontinuity trial used short responses, an independent buffered-read
condition.

Private diagnostic Testing build `1.5.0_261208-1411-test` carries the
TS integrity checks, HLS Stop cancellation, and both trace options.
It passed the 020 AGA, 030 Workbench, 040 Picasso96 and 060 HAM6 smoke
checks. It was built from `68ace57`.

The buffered-fetch follow-up resumes a finite interrupted body when
the preceding response advanced. It reuses the allocation and accepts
at most eight reconnects. The host byte comparison passed. A Workbench
Roadshow run forced connection closures after each 64 KiB of the
364 KiB initial segment, made five Range requests and reported the
expected 284×160 H.264 stream. This was an open/probe check. Full
live stream recovery remains part of physical acceptance. The
buffered-fetch follow-up landed after the diagnostic package snapshot.

For the physical trace, reproduce once with the ordinary build, then
start the same source with monitoring enabled. The second command
captures the most recent decoder call before a stall.

```text
mrplay >RAM:MintVID-live.log "https://www.twitch.tv/amiga_cammy" --ham6 --kalms-c2p --h264-speed=adaptive --no-throughput --live-diag
mrplay "https://www.twitch.tv/amiga_cammy" --ham6 --kalms-c2p --h264-speed=adaptive --no-throughput --h264-trace
```
