# Smooth Operator phase 3

The preserved baseline is `MintVID/Testing/1.5.0_261208-0033-test`
at `1a914c62`. The phase-2 development checkpoint is `5bd440d`.
The Factory results record SHA-256 values for the baseline archive and
player executables in `baseline/published.sha256`.

## Testing publication

Build `1.5.0_261208-0902-test` is available in
`MintVID/Testing/1.5.0_261208-0902-test` on the Builds share.
The package uses source commit `ff35fd2`. The publisher passed
the 030 Workbench launcher, 020 AGA with 8 MiB Fast RAM, 040
Picasso96 and 060 HAM6 smoke checks. The sealed 020 executable
also passed the separate CD32 Adaptive H.264 run before publication.
The baseline archive and four player executables still match their
stored SHA-256 hashes.

## Layer II audio

The standalone `bench_mp2` target runs the same MP2 code as the player.
`MP2_PROFILE=1` separates bitstream and quantizer work, the inverse
transform, the polyphase window, and PCM packing. It adds timing calls
to every synthesis sub-block. Use the plain build for total-time A/B.
In the baseline 060 stage run at full rate, synthesis and the inverse
transform took 386 ms of 452 ms attributed for mono and 1,226 ms of
1,459 ms for stereo. This led the first optimisation pass.

The 68060 transform now splits the fixed-point product into pieces that
fit single-result integer multiplies. It rounds the low term once and
adds the two integral terms. The 68030 and 68040 use their existing
transform and window assembly. Grouped samples now use a bounded
reciprocal and the quantizer supplies the precomputed scale. The PCM
sink borrows the decoder's interleaved samples synchronously, saving a
copy of each block. The native link includes only the assembly it calls.

- The m68k transform test passed 4,800 transform comparisons, rounding
  boundaries, and 8,000 signed products. The reciprocal was checked
  for every encoding of the 3-, 5-, and 9-level grouped quantizers.
- Two proposed replacements for the 68060 window matched the decoded
  PCM. Their performance varied by decimation and regressed important
  settings, so the existing window was retained.
- The plain QEMU comparison used three samples per input and setting.
  Both binaries used the named CPU target and six iterations over
  the three-second fixture. All paired PCM hashes, decoded frame counts,
  and sample counts matched.

| Target and source | Decimation | Phase 2 median | Phase 3 median |
| --- | ---: | ---: | ---: |
| 68030, 22.05 kHz mono | 2 | 139 ms | 138 ms |
| 68030, 44.1 kHz stereo | 2 | 535 ms | 533 ms |
| 68060, 22.05 kHz mono | 1 | 944 ms | 404 ms |
| 68060, 22.05 kHz mono | 2 | 589 ms | 266 ms |
| 68060, 22.05 kHz mono | 4 | 411 ms | 186 ms |
| 68060, 44.1 kHz stereo | 1 | 3,702 ms | 1,594 ms |
| 68060, 44.1 kHz stereo | 2 | 2,314 ms | 1,036 ms |
| 68060, 44.1 kHz stereo | 4 | 1,613 ms | 748 ms |

The MPEG-1/MP2 playback test on the FS-UAE 68060 profile reached EOF
with the baseline and the initial transform candidate. Measured
audio-decode time fell from 33.486 s to 30.281 s. Playback elapsed
fell from 46.298 s to 44.085 s. Both runs recorded 223 Paula
starvations. The larger kernel-only speedup comes from QEMU user-mode
and excludes the Amiga scheduler, Paula, the display, and demux I/O.
The new playback benchmark also reports time spent in the PCM sink so
the next hardware test can separate it from the decoder.
An additional 68060 Factory run of the final transform measured
22.954 s in audio decode, including 0.953 s in the PCM sink, and
220 Paula starvations. It finished in 32.747 s. Emulator contention
varied across runs, so use the paired QEMU results for kernel
comparisons and repeat the full player A/B on hardware. The standalone
native benchmark also completed with 58 frames, 33,408 samples and
PCM hash `e3615f5a` for `low.mp2 2 1 1`.

## 8 MiB H.264 startup

A CD32 trace recorded a failed 5,184,131-byte request during decoder
creation. The 131 bytes are allocator alignment and bookkeeping. The
underlying libavc allocation reserves 256 reference descriptors, while
initialisation and frame/field paths use two arrays of 64 descriptors.
Both lists and their full indices remain available after the fix. On
the Amiga target the block is 2,592,000 bytes smaller.

The same 8 MiB CD32 profile that rejected the clip opened and played
the 128×96 High Profile fixture after the change in Adaptive mode.
It presented 20 pictures during decode and four at drain, with zero
drops. The pinned libavc
submodule stays pristine. Builds apply the one-hunk patch to a generated
copy of its API file. Host differential checks still preserve the
reference B-pictures and match retained pixels after seeking.

A separate 160×128 MBAFF fixture timed out with both the original
reference allocation and the smaller allocation. GDB caught the
candidate polling for a free libavc display buffer during sample 7.
The fixture exercises interlaced playback and is outside the passing
progressive H.264 coverage. The logs and synthetic clip are in
`candidate/mbaff/`. The next H.264 debugging pass should inspect
shared display-buffer ownership and make buffer exhaustion return
control to the player.

## Phase 4 follow-up

The libavc port now returns its existing buffer-exhaustion error when
the synchronous decode call has no free shared display buffer. The
decoder yields control without evicting a reference. The host
reproducer reports a decode error and exits, and the progressive
24-picture reference and adaptive reference-B checks still pass.
Correct decoding of the MBAFF fixture remains open.

On the Factory 68030 profile in Quality mode, the Phase 3 package
timed out at the 55-second limit. The Phase 4 020 binary reported
decode errors, drained seven pictures and shut down in 6.1 seconds
of harness-measured program time. This verifies recovery of player
control on that profile.

The corpus generator now includes the reproducer as `h264-mbaff.mp4`.
Run the host check with a time bound to catch a recurrence of the stall.

```sh
LONG_SECONDS=5 sh player/tools/gen_smooth_corpus.sh /tmp/mintvid-phase4
make -C player mr_decode mr_h264_smoosh_check
timeout 10 player/mr_decode /tmp/mintvid-phase4/h264-mbaff.mp4
(cd player && ./mr_h264_smoosh_check /tmp/mintvid-phase4/h264-reference-b.mkv)
```

## Presentation and subtitles

The scheduler can present an already decoded picture from an existing
codec service callback. The same task releases the queue for that
callback and reacquires it before enqueuing newly decoded output.
Measured nested presentation time is separated from the decode total.
The benchmark now reports the largest gap between presented pictures,
including any deliberate pause or seek present in the run.

The native text fitter now fits each subtitle line with one graphics
library call. On the FS-UAE 68030/AGA profile, the 12-second Cinepak
fixture presented 144 frames with and without subtitles, with zero
Paula starvations. Subtitle lookup and drawing together took 34.859 ms
across 144 calls (about 0.29% of playback time). The slowest call was
9.955 ms. A Workbench capture shows both lines. Dense subtitles, Chip
RAM bandwidth under contention, and different native fonts still need
physical measurement.

## Progressive HTTP interruptions

The Factory RTG profile used native Roadshow through the emulated
A2065. The 12-second Cinepak/PCM fixture was served in bursts, with
the fixture server closing each response after 16 KiB. Ordinary
progressive playback kept 133 of 144 pictures and recorded 18 Paula
starvations. A speculative read-ahead change raised startup time and
still starved Paula. The normal buffering policy is unchanged.

The opt-in `--net-preload` mode completed the same file with 19 Range
reconnects, ahead of playback. It presented all 144 pictures without
drops or Paula starvations. First picture took 21.126 s from launch
instead of 5.626 s with the baseline. Playback after preload took
11.993 s, against 20.630 s for the baseline. The largest observed
presentation gap after preload was 97.920 ms. Preload uses the existing
compressed cache and is limited to known-length files up to 512 KiB.
Larger files and live streams still depend on real-time network delivery.
A host fixture also verified the reassembled file byte for byte.

The host decoder, audio, planar and reporting checks passed. The
HTTP and HTTPS fixture suites and the 68060 assembly audit also passed.
The shortened corpus-generation check produced a complete manifest
and byte-identical MP2 fixtures.

## Reproducing the physical benchmarks

Generate the same media once and copy it unchanged to each machine.
For the first pass, use local storage and the corresponding CPU drawer
from the baseline and candidate packages. Keep the exact flags,
display mode, stack and media filenames matched. Run each command
three times. Record all runs and compare medians.

```sh
LONG_SECONDS=1800 sh player/tools/gen_smooth_corpus.sh /tmp/mintvid-physical
```

From the Amiga Shell, run the following from the media drawer, changing
`Baseline:` and `Candidate:` to the two player directories. Keep the
source and timer defaults identical. The extra arguments shown on the
last line select the separate caption measurement.

```text
Stack 320000
Baseline:mrplay >RAM:mp2-base sync.mpg --aga --c2p --audio-rate=low --benchmark
Candidate:mrplay >RAM:mp2-new sync.mpg --aga --c2p --audio-rate=low --benchmark
Candidate:mrplay >RAM:avc h264-reference-b.mkv --aga --c2p --h264-speed=adaptive --benchmark
Candidate:mrplay >RAM:pcm sync-pcm.avi --aga --c2p --benchmark
Candidate:mrplay >RAM:srt sync-pcm.avi --aga --c2p --benchmark --srt=pulses.srt
```

For isolated MP2 measurements, cross-build and copy `bench_mp2` to the
media drawer. Use `CPU=68030` for the 030 and `CPU=68060` for the 060.
A plain build measures total time. Build again with `MP2_PROFILE=1`
for stage diagnosis and keep those timings in separate log files.

```sh
amiga-make -C player --toolchain imported-amiga -- -f Makefile.amiga bench_mp2 CPU=68060 AMIGA_ROOT=/path/to/toolchain
```

```text
bench_mp2 low.mp2 2 1 6
bench_mp2 stereo.mp2 2 0 6
```

Record clock speed, Kickstart/AmigaOS version, available and largest
contiguous Fast RAM, audio mode, output sample rate, and storage type
with each log. Record first-picture latency, decoded/presented/dropped
counts, maximum picture gap, Paula underruns, PCM sink time, and decoder
times. Capture the flash/tone fixture with external A/V recording at
start and end to measure real lip-sync. Repeat its local runs from SMB
only after the local pass.

On a supported PiStorm Pi 4 or CM4, use the 040 drawer and keep the same
RTG output geometry. Run the H.264 fixture twice with the optional
`videocodec.library` installed, once with default selection and once
with `--no-videocore` early in the command line. Save the actual
`decoder open:` line, the installed driver and Emu68 versions, and
the same audio/display counters. Confirm initial fallback with the
library absent on a separate hardware configuration. These are
AmigaOS driver interfaces. The native 68k backend operates independently.
Physical coverage of VideoCore decode, mid-stream hardware failure, and
PiStorm audio output remains open.
[Emu68 driver stack](https://github.com/rondoval/emu68-driver-stack) ·
[VideoCore library documentation](https://github.com/rondoval/emu68-vchiq-library)

## Remaining physical checks

- Repeat MP2 benchmarks at the actual 68030 and 68060 clock rates.
  Compare PCM submission and kernel costs with clean line captures to
  locate any remaining gaps. The 68060 emulation test still starved.
- Sweep H.264 memory on one CD32 or expanded 020 configuration.
  Check progressive reference-B, interlaced, and higher resolutions,
  plus repeated open/close, before changing the 320,000-byte shell
  stack guidance.
- Capture cadence and long-run A/V skew on real AGA and RTG. Test
  subtitles and seek/loop with the existing EOS, buffering and native
  display features enabled.
- Run the HTTP interruption fixture from a machine reachable by the
  physical Amiga. Keep network/driver variables fixed between builds
  and separate genuine underruns from delay introduced by buffering.
