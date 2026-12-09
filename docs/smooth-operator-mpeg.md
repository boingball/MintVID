# P1 MPEG-1 and MPEG-2 playback

Darren reproduced unreliable MPEG-1 and MPEG-2 playback on a physical
68060 with versions predating Smooth Operator. The symptoms are stutter,
very few visible pictures and early termination. This is a longstanding
P1 defect. Physical reproduction of the original files remains the
acceptance target.

## Cause of the few-picture failure

The player used the incoming PES timestamp to reject decoded work before
libmpeg2 returned the actual picture and its display PTS. A single MPEG
packet can finish an earlier picture, and B pictures reorder presentation.
When the decoder missed real-time deadlines, this check could discard all
subsequent output even with an empty display queue. Quality mode still
paid the libmpeg2 decode cost for those discarded frames.

MPEG Quality now applies lateness when presenting the decoded picture.
That queue has the picture's display PTS and can skip stale output when
a newer decoded picture is available. MPEG Auto still uses its existing
decoder-safe B-picture skip. The Phase 3 codec and rendering optimisations
remain in use.

A six-second MPEG-1 program stream with MP2 showed 16 pictures including
drain on the pre-Smooth Operator 68060 emulator build, while libmpeg2
decoded all 150. The muted Phase 3 player also decoded all 150 but showed
only 10. The candidate presented 144 in the muted test, with a timed
picture at 5.880 s and two more at drain. The maximum presentation gap
fell from 7.896 s to 0.137 s in those observed runs. The emulator host load
varied, and the tests do not establish real-time playback on a physical
68060.

## Separating demux, decode and audio

The generator encodes each six-second video once with B-pictures and
multiplexes it unchanged into MPEG-PS, MPEG-TS and Matroska. Every
container has a video-only and stereo MP2 variant. The elementary video
and MP2 files isolate each codec. The video has one-second flash markers
and the audio has matching 1 kHz bursts. To make a longer run, set
`MPEG_SECONDS` when generating the corpus.

The host decoder produced 150 pictures for each stream. For each MPEG
version the elementary video and all six remuxes produced matching RGB
hashes on all 150 pictures. Local MPEG-1/2 elementary video and MPEG-1 in
Matroska needed container-dispatch fixes before those cases could run.
Neither changes the MPEG decoder. The PS regression covers picture splits,
timestamps, audio interleaving, elementary EOF and rewind.

The audible stutter remains a separate acceptance item. The few-picture
failure occurs with audio explicitly disabled. The stereo MP2 path also
made the loaded 68060 emulator slower than real time. Audio decode used
40.803 s of the pre-Smooth Operator run's 49.715 s playback loop. The
220 Paula starvations from the earlier 12-second test still need a
matching physical audio capture.

| Factory 68060 diagnostic run | Pictures shown, including drain | Last timed picture | Audio played | Paula underruns |
| --- | ---: | ---: | ---: | ---: |
| MPEG-1 PS, Quality and stereo MP2 | 148 | 5.880 s | 6.008 s | 212 |
| MPEG-1 PS, Auto and stereo MP2 | 46 | 5.880 s | 6.008 s | 213 |
| MPEG-1 PS, Quality and low-rate mono MP2 | 150 | 5.880 s | 6.008 s | 210 |
| MPEG-1 elementary, Quality | 134 | 5.880 s | — | — |
| MPEG-2 elementary, Quality | 134 | 5.880 s | — | — |
| MPEG-2 PS, Quality and stereo MP2 | 144 | 5.880 s | 6.008 s | 212 |
| MPEG-2 TS, Quality and stereo MP2 | 103 | 5.880 s | 6.008 s | 210 |
| MPEG-2 TS, Quality and audio disabled | 150 | 5.880 s | — | — |

The samples reached the end of their presentation timeline. The MP2
clock counts played samples and excludes silent underrun intervals.
Real elapsed time substantially exceeded source duration at this
emulator load. The menu's Adaptive setting is separate from
`--mpeg2-speed=auto`, which explicitly enables MPEG B-picture skipping.

The Phase 3 player also reproduced the loss with video-only PS on
68020 and muted PS on 68030. It showed 8 of 150 MPEG-1 pictures and 9
of 150 MPEG-2 pictures on the 020 profile, and 9 of 150 MPEG-1
pictures on 030, including drain. The muted MPEG-2 TS test showed
5 of 150 on 040, while the MP2 Matroska run showed 149 of 150 with
211 underruns. Harness deadlines were inconclusive on several
MP2 combinations. These are emulator observations under varying load.

| Candidate Factory profile, video-only PS | MPEG-1 loop | MPEG-2 loop | Pictures shown per file, including drain |
| --- | ---: | ---: | ---: |
| 68020 A1200, 8 MiB Fast RAM | 50.079 s | 51.944 s | 144 of 150 |
| 68030 A1200, AGA | 8.676 s | 8.935 s | 144 of 150 |
| 68040 Picasso96 | 12.648 s | 11.450 s | 144 of 150 |

All six presented the last timed picture at 5.880 s. Profiles and
concurrent host load differ, so the elapsed times should not be used
to rank physical processors.

## Reproduction

```sh
sh player/tools/gen_mpeg_playback_corpus.sh /tmp/mintvid-mpeg
(cd /tmp/mintvid-mpeg && sha256sum -c SHA256SUMS)
make -C player mr_decode mr_ps_check
player/mr_decode /tmp/mintvid-mpeg/mpeg1-ps-mp2.ps
player/mr_decode /tmp/mintvid-mpeg/mpeg2.es
player/mr_ps_check
```

Run the baseline and candidate in the same display, audio and CPU setup.
These Amiga Shell commands distinguish video decode, normal MP2, low-rate
MP2 and decoder-assisted B-picture skipping. H.264 Adaptive is a separate
mode. Repeat for MPEG-2 and for PS, TS and Matroska.

```text
Stack 320000
mrplay >RAM:mpeg-muted mpeg1-ps-mp2.ps --aga --benchmark --mpeg2-speed=quality --no-audio
mrplay >RAM:mpeg-quality mpeg1-ps-mp2.ps --aga --benchmark --mpeg2-speed=quality
mrplay >RAM:mpeg-auto mpeg1-ps-mp2.ps --aga --benchmark --mpeg2-speed=auto
mrplay >RAM:mpeg-low mpeg1-ps-mp2.ps --aga --benchmark --mpeg2-speed=quality --audio-rate=low --audio-mono
```

Record the media duration and capture picture and line audio through the
last flash/tone. Compare `last-video`, `timed-pictures`, `drain-frames`,
maximum picture gap, PCM frames and played milliseconds. `last-video`
tracks the timed presentation queue. The EOF drain reports its own
picture count. EOF alone cannot show that the full timeline was played.
Record the storage source, output mode, CPU model and clock, and Chip/Fast
RAM. Measure without tracing before repeating with detailed timings.

P1 remains open for physical 68060 reproduction, full-duration playback
of the files that end early, audio continuity, and real-hardware scaling
across 68020, 68030, 68040, 68060 and accelerated machines.
