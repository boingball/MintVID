# Smooth Operator phase 2

The preserved reference is `MintVID/Testing/1.5.0_261207-1905-test`
on the Builds share, source `430e552d`. The Factory results directory is
`local Factory results`.
It contains the baseline archive and checksums under `pristine`, generated
media under `media`, and the per-run baseline and candidate JSON. The source
work is on `codex/smooth-operator-phase2`. The NAS Testing publisher uses a
separate local checkout.

The first phase-2 package is `MintVID/Testing/1.5.0_261207-2359-test`
at `5224bb3c`. The publisher passed 020 with Fast RAM, the 030 Workbench
launcher, 040 Picasso96, and 060 HAM6. The checkpoint package
`MintVID/Testing/1.5.0_261208-0033-test` at `1a914c62` passed the same
four checks. It adds the stricter H.264 classifier and Adaptive in both
native launchers. The phase-1 archive SHA-256 matched the preserved copy.

## Playback fixes and controls

- At local EOF, Paula and AHI finish draining their queued samples. When
  video outlasts audio, the scheduler moves the playhead to a monotonic
  clock at the last audio position. A final normal drain no longer counts as
  a starvation. The baseline's five-second Cinepak clip with two seconds of
  PCM stalled in the remaining video. The candidate showed all 60 frames
  and exited in 5.096 seconds with zero starvation. The twelve-second
  Cinepak/PCM sample showed all 144 frames in 11.981 seconds with zero
  starvation. Both results use FS-UAE with a 68040/P96 profile. Earlier
  stress runs showed actual PCM starvation with the host under load.
- Local video packet lateness now follows played audio time. Unplayed audio
  no longer makes a slow local movie appear increasingly late against wall
  time. Network streams still use a wall-clock deadline to keep up with the
  live stream. The earlier MPEG-1/MP2 run issued packets and starved rather
  than freezing immediately. The corresponding no-audio run reached EOF.
  The separate Cinepak test reproduces the EOF clock stall without MP2,
  which isolates a scheduling failure from the cost of MPEG or MP2 decode.
  The 12-second MP2 fixture finished in 68.793 s on the 030 profile and
  65.669 s on the 060 profile, including 298 decoded pictures and another
  two at EOF on each. They logged 199 and 222 Paula starvations respectively.
  These runs were under host load. At that throughput, a 650-second test
  budget gives a five-minute file insufficient time to complete.
  The original 299.8 s fixture was still running on the 060 profile after
  929.033 s. A controlled Escape stopped it cleanly for the checkpoint.
  It decoded 6,399 pictures, presented 1,525, and logged 5,735 Paula
  starvations. MP2 decoding used 760.292 s, about 82% of elapsed time, and
  video decoding used 72.830 s. This reproduces active progress well past
  the earlier 650-second timeout and points to decode throughput and audio
  starvation. The longer replay intentionally has no EOF result.
- `--h264-speed=adaptive` is opt-in for the software H.264 path. During
  playback it can skip a length-prefixed sample when audio is short or the
  picture misses its presentation deadline. It keeps the Quality decoder.
  It requires progressive POC type 0 with one configured SPS and PPS and
  excludes reference NALs, interlaced and Annex-B streams, non-reference P
  pictures, uncertain access unit boundaries, and parameter-set changes.
  VideoCore is independent. Both ReAction and GadTools expose `VQ: Adaptive`.
  The command-line options round-trip check passed, and the GadTools
  Workbench capture shows the persisted Adaptive option restored.
- `--srt=FILE` renders local SubRip captions in Amiga display-encoding text.
  AGA uses a dedicated screen, including when launched from AGA window mode.
  On RTG it selects ordinary P96/CGX presentation so captions have drawable
  space. The bounded parser accepts plain text up to 4,096 cues and 256 KiB
  of stored cue text. The screens captured during playback verified single
  and double lines in AGA and P96.
- The native Matroska path accepts `--audio-track=N` at startup, for up to
  16 supported tracks. Defaults still use the first available supported
  track. `--info` shows the count and the selected rate. The baseline
  single-track support also accepts track 1 on other demuxers.
- `--chapter=N` and `[` or `]` use the normal keyframe seek for Matroska.
  The player uses visible top-level chapter starts from the first edition
  if the metadata appears before the first cluster. The three-chapter
  fixture completed three keyboard seeks and displayed the first picture
  within 1.754 seconds of each request in the tested emulation run. The
  second AAC track identified itself as 32 kHz.
- `--resume` saves an optional per-file bookmark for seekable local video
  (currently Matroska and MP4/MOV). It uses path, file size and datestamp.
  An explicit starting chapter takes precedence and EOF clears the
  bookmark. A new Workbench process reopened a saved bookmark at 4,000 ms.
  The subtitle, track, chapter and resume options are command-line switches.

## H.264 validation and profiling

The host checks compare decoded pixels and picture identities. With the
four-second generated High Profile Matroska fixture, FFmpeg traced 32
reference-B slices and 60 non-reference-B slices, two slices per picture.
Always dropping eligible samples preserved 34 pictures exactly and
discarded 30. After warming the decoder, repositioning to the second
keyframe, resetting it, and draining at EOF, all 17 retained pictures
matched and 15 were skipped. The checked-in High Profile MP4 retained 17 of
24 pictures byte for byte. A no-B MP4 and a TS Annex-B clip retained every
picture. The tests also cover ambiguous AVCC sample lengths, slice order,
an in-band PPS, and existing Smoosh and Turbo+ behaviour.

The matching 68030/AGA emulation runs on that fixture reached EOF. Early
throughput results with a single run per setting are useful for estimating
the tradeoff under load.

| 68030/AGA | Player time | Total presented including EOF drain | Classified skips | Paula starvations |
| --- | ---: | ---: | ---: | ---: |
| Quality | 34.593 s | 62 | 0 | 58 |
| Adaptive | 19.249 s | 37 | 27 | 32 |

The 68060/AGA adaptive smoke reached EOF and skipped 27. It ran alongside
a full package build, so its elapsed time cannot be compared to the
earlier quiet Quality run. The above rates and counts describe emulation,
including wall-clock scheduling and host load. They cannot be interpreted
as cycle-accurate CPU results.

Use `STAGE_PROFILE=1 CABAC_PROFILE=1` with `--time --no-videocore` to
collect native decoder-stage timings. Representative averages from one
reporting interval, rounded to milliseconds:

| FS-UAE profile | Input packaging | libavc core | Deblock | CABAC coefficients | Reconstruction | Motion compensation |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 68030/AGA | 0.8 | 601.8 | 118.2 | 102.6 | 41.8 | 36.8 |
| 68060/AGA | 0.2 | 251.1 | 31.0 | 45.4 | 21.7 | 20.5 |

Per-macroblock instrumentation adds clock overhead and its dispatch totals
overlap other counters. The existing portable implementation and 68k
assembly for deblock, CABAC, interpolation and inverse transform remain in
place. These measurements show where to measure on the physical machines
before changing them. They do not justify a new assembly kernel on their own.

## Rendering and network

The prior RGB24 optimisation now has a 16-bit packed-pixel counterpart for
the RTG downscaler. It computes source columns once per strip and reuses
them on each row, with the existing centre-sampled nearest-neighbour
coordinates. Unusual widths, small batches, and scaling up keep the usual
path. The padded-stride and partial-strip tests compare against independent
source coordinates. Five QEMU m68k CPU-time samples per pair at widths
160, 320 and 640 reduced median kernel time by about 26–34% with identical
output hashes. This isolates the scaler. It does not measure RTG board
writes or Amiga playback FPS.

The host HTTP suite verified 50 MPEG-2 frames under variable chunk delay
and forced disconnects with a nonzero Range retry. It also passed HLS
segment, redirect and chunked-transfer checks. This exercises common
HTTP, HLS and demux code on the dev host. Native socket, AmiSSL and Roadshow
coverage are distinct from the host result.

An AmigaOS 3.2.2 snapshot with Roadshow and the emulated A2065 also played
the jitter-and-disconnect MPEG-2 fixture to EOF. All 150 pictures were
presented, including the two EOF-drained pictures. The server logged
repeated nonzero Range requests. This run disabled audio and used local HTTP.
The FS-UAE bsdsocket profile timed out on the same type of fixture before
the first request reached the server.

A Roadshow run with Cinepak/PCM and the forced HTTP interruptions decoded
all 144 pictures and reached EOF. It presented 128, with 18 Paula starvations
and zero dropped PCM samples. The request log confirms Range recovery with
read-ahead disabled. Continuous audio across the same injected outages is
still an open requirement.

The supported optional Emu68 path is the documented `videocodec.library`
driver stack. MintVID already checks the installed library, codec support
and output limits, and falls back to the native decoder if opening a
hardware session fails. It can be disabled with `--no-videocore` or the
existing GUI setting. A failed active VideoCore session still stops
playback. Continuing in software after a mid-stream failure requires a
known safe keyframe and a complete audio/decoder clock reset. Linux
VideoCore device interfaces are outside this AmigaOS path. The separate
`mrberry` launcher uses a different interface.
[Emu68 driver stack](https://github.com/rondoval/emu68-driver-stack) ·
[Emu68 VideoCore interface](https://github.com/rondoval/emu68-vchiq-library)

The checkpoint also retains the last video packet read during live
resynchronisation, which may carry a reference picture. The branch builds
and passes the package smoke tests. Triggering that specific catch-up
boundary during native network playback remains an open test.

## Reproducing the checks

Run these in the MintVID checkout, using the Factory compile budget for
builds.

```sh
LONG_SECONDS=1800 sh player/tools/gen_smooth_corpus.sh /tmp/mintvid-phase2
cd player
amiga jobs run --want 1 -- make mr_h264_smoosh_check mr_scale_check mr_media_clock_check
./mr_h264_smoosh_check /tmp/mintvid-phase2/h264-reference-b.mkv
./mr_scale_check
./mr_media_clock_check
cd ..
sh player/tools/factory_reopen.sh /path/to/mrplay /tmp/mintvid-phase2/cycles.avi /tmp/reopen-result.json
```

The Factory reopen check warms the video path and measures free Chip and
Fast RAM, then opens and closes the same Cinepak file 50 times in one
Workbench session. Every log must show six decoded and presented pictures.
It passed with free Chip RAM at 1,959,936 bytes and free Fast RAM at
137,720,448 bytes both before and after. Separate negative runs returned
code 10 with a readable message for an invalid AVI and a truncated MKV.
The endurance file is generated from the same 12 fps flash-and-tone signal.
A 30-minute Cinepak/PCM run reached EOF with all 21,600 pictures decoded
and zero Paula starvations or FIFO sample drops. The run presented 11,341
pictures and discarded 10,259 with the host reporting 97.8% total CPU use.
An instrumented replay with the host busy showed that queued pictures
became late together when the scheduler missed presentation deadlines.
For example, reported clock steps reached over one second. The audio
clock stayed within about 3 ms of the monotonic playback clock in that
interval, the video queue still had pictures, and the pre-decode skip
counters stayed at zero. The deadline drop therefore protected sync and
audio. This run establishes decode and audio endurance under the tested
conditions. Physical display cadence and long-run A/V drift need capture
on the target hardware.
The player times decode and display before the final reorder or audio
drain. Keep both counts when comparing H.264 tests.

## Native profile checks

- ECS with a 68020 CPU override and 8 MiB Fast RAM presented all six
  pictures through true six-plane HAM6. The AGA profile exercised the
  ordinary AGA screen, HAM6, HAM8 and the 32-colour compatibility mode.
  Its twelve-second caption runs reached EOF and decoded all 144 frames.
  Both captions were visible in the five-, six- and eight-plane paths.
- CD32 with 8 MiB Fast RAM presented six Cinepak frames with `Stack 64000`.
  The 8,000-byte attempt stalled. The same CPU-specific binary returned
  code 10 during H.264 decoder setup at 128,000 and 320,000 bytes. A smaller
  64×48 baseline clip also failed on CD32. The High Profile fixture failed
  on the ROM-only A1200 with 8 MiB Fast RAM and played all 24 pictures
  using the same binary on the accelerated 030 profile with 64 MiB Fast
  RAM. The tests establish a limit for these configurations. The cause of
  the restricted setup failure still needs an allocation trace or a
  controlled memory sweep. The stack cookie and launcher default remain
  320,000 bytes.

## Physical hardware acceptance

- A1200/68020 with Fast RAM and CD32/68EC020. Launch from the supplied
  GadTools frontend and from an older Shell with `Stack 320000`.
  Confirm startup, play/quit, actual memory available and CD32 Akiko
  selection. Keep the current stack setting until a smaller value has
  passed H.264 with B references and repeated open/close under load.
- 68030 and 68060 at 50 MHz. Compare Quality and Adaptive on the generated
  two-slice fixture and owner media. Record introduced gaps, late pictures,
  time to first frame, seek timing and guest memory. Use headphone or line
  capture to distinguish actual DMA underruns from diagnostics.
- ECS, AGA, HAM6, HAM8 and RTG. Pause and seek across captions, look for
  extra rows, edge damage, changed colours or tile boundaries, and compare
  captions and 16-bit downscaling to the same source on the baseline.
- Run long Cinepak/PCM and MPEG/MP2 clips from the hard disk and NAS,
  recording lip-sync at the beginning and the end. Exercise slow storage,
  network interruption, pause/resume and abort during a stalled read and
  again after recovery.
- PiStorm/Pi 4 or CM4 running a supported Emu68 driver stack. Check hardware
  selection, CPU use, picture order, resize/seek, and audio clocks.
  Repeat with `--no-videocore` and with a session that cannot be opened.
  The Factory profiles cannot substitute for these tests.

## Continuation

1. Profile MP2 synthesis and PCM delivery on physical 030/060 hardware,
   compare against the saved short and five-minute fixtures, and target
   continuous audio before reducing any playback quality.
2. Instrument H.264 startup allocations and test the same binary and clip
   while varying Fast RAM on one profile. Use the result to set actionable
   CD32 memory guidance and validate safe stack settings.
3. Capture the stress clips on physical AGA/RTG and PiStorm. Measure video
   cadence, audio underruns, and A/V skew before further renderer or
   hardware recovery changes.
