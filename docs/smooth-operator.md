# Smooth Operator development report

## Audit scope

Baseline source is `37bdd542`, the Twitch GUI merge, with MintAMP `ad6f05f` and libavc `28825e1` pinned. The existing NAS baseline was built with the lab's Amiga GCC 13.2. Recent work already addressed HLS chunked reads, Twitch discovery, small Workbench screens, Emu68 cache coherency, the separate mrberry distribution and its local background reader. Keep the original checkout and build open work in a separate branch.

Issue #246 describes a PiStorm A500 with a Pi 3A+ freezing at Connecting to stream when a USB device is attached through the experimental dwc2usb driver. The reporter later confirmed the stream worked with berrypi3 and with USB disconnected. Local playback with the same hardware and driver remains a useful control. [GitHub issue #246](https://github.com/boingball/MintVID/issues/246) · [Reporter follow-up](https://github.com/boingball/MintVID/issues/246#issuecomment-6114510865)

## Capability inventory at the baseline

| Area | Implementation and boundaries |
| --- | --- |
| Video | MPEG-1/2, H.264 8-bit, MPEG-4 Part 2 (including supported MP42/DIV2 variants), H.263 including supported H.263+ subsets, WMV1 and WMV2, Cinepak, MJPEG, Microsoft Video 1, Microsoft RLE8, DV PAL/NTSC and raw UYVY. WMV2 IntraX8, WMV3/VC-1, H.261 and RLE4 are outside the documented set. Individual container and FourCC combinations matter. |
| Containers | AVI, MOV/MP4/3GP, Matroska, MPEG-TS/M2TS, MPEG-PS and elementary MJPEG/M4V. MOV/MP4 depends on the ordinary sample tables. Fragmented MP4 is unsupported. Raw MJPEG/M4V and MPEG-1 PS use the whole-file source path. |
| Audio | PCM, MP2, MP3, AAC-LC (including TS ADTS and LATM) and AC-3 with fixed-point stereo downmix. Paula is the default with optional AHI and Paula fallback. Supported decoders can request mono. Paula can lower the playback rate and use the existing low-rate decode paths. |
| Displays | OCS/ECS chipset modes including EHB/HAM6 where supported, AGA including HAM8, laced and 2x options, CD32 Akiko C2P, Kalms C2P with a portable graphics.library path, ordinary CGX/P96 RTG, and optional P96 overlay. Backend and pixel-format support depend on the screen and driver. |
| Networking | HTTP(S), redirects, byte ranges, a rewind cache, HLS live/VOD and variant selection, optional background read-ahead, IPTV directory and M3U handling, compatible public YouTube streams, and experimental Twitch. Direct MOV/AVI byte seeking needs a range-capable finite resource. Chunked TS can play sequentially. |
| Controls | ReAction and GadTools frontends, keyboard play/pause/seek/quit, speed choices, preserved aspect for fitted output, resizable RTG windows, fullscreen, media metadata, playhead and last-used file drawer. Both controllers have a playlist with file selection, add/remove and M3U load/save. Seek availability follows the demuxer and input indexing. CD32 Akiko is the C2P processor. Controller navigation is a separate item. |
| CPU tiers | The baseline distributes 68030, 68040 and 68060 builds. The OS 3.0 UI path uses GadTools. The Testing candidate adds an optional 68020 drawer for expanded machines. Stock 68000 and 2 MB systems are outside that footprint. |

See [README.md](../README.md), [DESIGN.md](../DESIGN.md) and the [legacy codec notes](../README.md#vlc-era-video-compatibility-wave-1) for per-format limits.

## Playback path and bottlenecks

1. The source layer reads files or HTTP, HLS handles playlist and segment scheduling, and the demuxer provides compressed packets with timing and seek/index capabilities.
2. The registry chooses a codec. Native code already includes processor-specific H.264, MPEG-1/2, MP2, YUV, HAM and C2P routines. Existing H.264 stage and CABAC profiling is opt-in because reading the clock for each leaf call is expensive on 68k.
3. Decoded output goes through a bounded video queue in whichever pixel format the decoder and backend can share. AGA can use YUV-to-indexed, direct planar or HAM paths. RTG paths include native or converted pixel formats, scaled strips and optional overlay.
4. The scheduler samples the audio device clock, holds that clock through short starvations, and drops late frames. H.264 can skip selected work ahead of conversion and presentation. The player's audio rescue prioritises input and decode that refill Paula/AHI buffers. Its behaviour is sensitive to packet layout and to long synchronous decode/read calls.
5. Supported seeks reset the demux cursor, decoder, queues and clock origin. The control fix lets pause and seek reach the scheduler even when startup, refill, a stalled audio clock or video skipping leaves no due frame. Resume now retains the audio clock and moves the wall-clock anchor by the pause duration. In-flight audio can finish during pause. A seek entered while already paused still needs its own interaction design and test.

The initial ROM-only runs stopped at an AmigaDOS request for the unassigned `T:` volume. Use the Workbench snapshot for the benchmark. The baseline matrix below used the factory 68030 and Kickstart 3.2.2 profile with Workbench, software host rendering, AGA and the graphics.library C2P mode.

| 128×96 test clip | Loop ms | Video decode ms | Audio decode ms | Decoded / presented / dropped | EOF drain |
| --- | ---: | ---: | ---: | --- | ---: |
| Cinepak AVI, 12 fps | 2,075 | 1,094 | 0 | 24 / 24 / 0 | 0 |
| H.263 AVI, 12 fps | 7,291 | 5,988 | 0 | 24 / 24 / 0 | 0 |
| H.264/AAC MKV, 12 fps | 3,974 | 1,430 | 1,237 | 11 / 6 / 14 | 4 |
| MPEG-1/MP2 PS, 25 fps | 3,138 | 1,064 | 1,386 | 23 / 4 / 19 | 2 |
| MPEG-2 TS, 25 fps | 3,990 | 3,248 | 0 | 48 / 4 / 44 | 2 |
| WMV2 AVI, 12 fps | 10,072 | 8,822 | 0 | 24 / 24 / 0 | 0 |

The H.264 drop counter can include access units skipped before a picture is decoded. The MPEG-1/MP2 clip's first run took 6,461 ms while the host was under concurrent build load. Both runs put MP2 decode ahead of video decode for that clip. The roughly twofold spread makes tightly paired replicate runs important before drawing playback performance conclusions from this profile.

The second 68030 matrix alternated the published baseline and the first Testing binary. Normal MPEG-1/MP2 runs varied from 2.93 to 4.09 seconds with similar drop counts. On the run with an idle second emulator slot and the lower-rate option, 11.025 kHz MP2 decode cost 513 ms versus 1,821 ms in the preceding 22.05 kHz run. A concurrent emulator changed the following low-rate run to 1,390 ms of audio decode and 6.20 seconds overall. Physical testing needs to verify the audible trade-off.

On both MPEG-2 TS samples in this comparison, the existing Fast mode decoded 16 pictures versus 48 in Quality by skipping B-pictures. It completed in 2.34–2.57 seconds versus 4.89–7.31 seconds for the Quality runs, with four to ten presented pictures versus three in Quality during the timed loop. These are settings measurements under varying lab load. The scheduler change has no established whole-player speedup.

### RGB24 scale result

Small RTG windows now reuse one table of horizontal byte offsets for each strip of four or more rows. The table is shared with the established wide-window implementation. A portable scalar fallback still covers other geometries. The independent centre-sample test includes odd source sizes, padded rows, and short final strips.

| QEMU Linux-user CPU | 720×480 → 160×200 | 720×480 → 320×200 | 720×480 → 640×200 control |
| --- | --- | --- | --- |
| 68030 | 0.169732 → 0.109842 s (−35.3%) | 0.305332 → 0.199296 s (−34.7%) | 0.390391 → 0.394027 s |
| 68040 | 0.169932 → 0.109457 s (−35.6%) | 0.306120 → 0.199276 s (−34.9%) | 0.395218 → 0.389341 s |

Each cell is the median of five alternating runs of 400 frames in 16-row strips, with matching per-width output hashes. Compile `player/tools/bench_scale.c` and the revision's `player/core/mr_scale.c` with `m68k-linux-gnu-gcc -O2 -static -m68020-60 -Iplayer/core` and run `qemu-m68k -cpu m68030 ./bench-scale 320 400`. The QEMU process CPU times describe the scaler kernel. The 68060 Linux-user harness hit an illegal instruction in the baseline and supplies no result. Physical RTG measurements remain necessary.

### Workbench and ROM validation

| Factory configuration | Result |
| --- | --- |
| A1200/030 with Workbench 3.2.2.1 | Baseline six-codec matrix passed. Publisher Workbench GUI smoke passed for the first Testing package. |
| A4000/040, AGA, H.264/AAC | Pause while the queue was empty, resume, indexed right-arrow seek and Escape passed on both Testing packages. The four-CPU package reached the first picture after 2,854 ms and landed a seek in 951 ms, with 30 recorded audio starvations in the run. |
| A4000/040, Picasso96 | Cinepak displayed all 24 frames in P96 fullscreen. The initial default-window run selected AGA because the Workbench public screen did not provide the required RTG mode. |
| A1200/060, HAM6 | Cinepak displayed all 24 frames using the Kalms HAM6 path. This profile does not model a physical 50 MHz board. |
| A1200/68EC020, Kickstart 3.2.2, 8 MB Fast RAM | Cinepak displayed all 24 frames on the ROM-only boot. The player's chipset capabilities reported ECS-compatible 5-plane output in this environment. `--info` correctly probed the MKV fixture without opening a display. |
| CD32/68EC020, Kickstart 3.1, 8 MB Fast RAM | Cinepak displayed all 24 frames via Akiko when the Shell supplied a 320,000-byte stack. The default-stack attempt stalled before the timer diagnostic. Start with `Stack 320000` on the older Shell. The GadTools launcher already supplies that stack size. |
| Stock 2 MB A1200 and ECS 68000 | AmigaDOS reported insufficient memory before entering the executable. This is an OS loader result. The CPU requirement for that executable is 68020 or newer. |
| Corrupt AVI and truncated MKV | Both returned code 10 to the Shell without a crash or stuck requester. |

The 68020 compiler target selects the existing baseline C2P kernel and assembles it with `-m68020`. The ROM-only player's status port now works without an assigned `T:` snapshot directory. `--info` reports the registered decoder, video geometry, frame-rate fraction, audio rate and channel count, and seek availability. The existing September 2026 [physical 68060 at 50 MHz results](68060-50mhz-performance.md) remain the real-hardware baseline.

The publisher placed revision `430e552d` in `Builds/MintVID/Testing/1.5.0_261207-1905-test`. Its four checks passed on 020 with Fast RAM, 030 Workbench, 040 Picasso96 fullscreen and 060 HAM6. The publisher's `BuildInfo` and JSON record the exact toolchain and profile. The packaged 040 player also passed four sequential open/play/close cycles in the same Workbench snapshot. The post-warmup and final samples showed the same available Chip and Fast RAM.

The five-minute Cinepak/PCM file reached EOF on the 040 Picasso96 profile. It decoded 3,600 pictures, showed 3,365, dropped 235, and recorded one hardware starvation and zero FIFO sample drops. The scheduler elapsed time was 300.039 s. The P96 overlay was unavailable in these runs, and the plain P96 backend opened successfully. The 060 MPEG-1/MP2 endurance test timed out at 650 s. A shorter diagnostic run made slow progress and showed repeated Paula starvation. The physical baseline retains MPEG-1/2 as a priority for testing.

On the packaged 040 binary in AGA, the short Cinepak/PCM clip displayed all 144 pictures. A separate Paula recording detected the 1 kHz tone at 998.7 Hz. In the combined capture, restricting the video to the centre of the AGA canvas and trimming the first three seconds eliminated the Workbench-to-player screen transition. The content detector matched 11 flash/tone pairs and measured audio 46.2 ms ahead of video on average, with a 6.8 ms standard deviation. The uncropped automatic check failed to pair the events. The short, capture-dependent measurement supplies a repeatable starting point. Measuring drift over several minutes needs a correspondingly long capture.

## Optional hardware decoding and comparable players

- MintVID already opens `videocodec.library` on supported Pi 4/CM4 configurations with Emu68 and the VideoCore stack. The internal decoder supports hardware H.264 and MJPEG and can request native-size/format output, with software fallback at initial codec selection. The GUI checkbox and `--no-videocore` expose the override. A mid-stream hardware failure currently stops playback. A reliable fallback would need a known keyframe restart and fresh timing state. The bundled `mrberry` with `berryvp.library` is a separate playback path with its own constraints. [Emu68 documentation](https://pistorm.github.io/docs/emu68/) · [Emu68 driver stack](https://github.com/rondoval/emu68-driver-stack)
- Raspberry Pi Linux codec APIs cannot establish AmigaOS availability. The Emu68 driver stack and supported hardware define the interface. Pi 3 USB/network behaviour and VideoCore decoding on Pi 4/CM4 need different hardware checks.
- RiVA's classic build targets 68040 or newer and its separate Apollo build uses AMMX. It accepts MPEG-1 program streams and recommends full-screen RTG and Paula for performance. Its audio-rate controls make it a useful reference for measuring the audible quality trade-off of a low-rate preset on the same board. [RiVA source and setup](https://github.com/HenrykRichter/RiVA)
- Frogger and MooVID provide historical benchmarks for common-format convenience and startup/error behaviour. A practical comparison is time to first usable picture, switching folders or clips, and how clearly each explains an unsupported file. [Contemporary Amiga comparison](https://www.totalamiga.org/pdf/totalamiga_8.pdf#page=16)

## Reproducible tests

`player/tools/gen_smooth_corpus.sh /tmp/mintvid-corpus` generates MPEG-1/MP2 and Cinepak/PCM flash and tone signals, high-motion MPEG-2, seekable VBR H.264, five-minute low-motion samples, and truncated and invalid inputs. Set `LONG_SECONDS` for endurance. The generator records FFmpeg version and SHA-256 hashes. Use the pinned existing fixtures for legacy formats.

```sh
player/tools/factory_benchmark.sh baseline /path/to/base/mrplay a1200-030-ks322 /tmp/mintvid-base
player/tools/factory_benchmark.sh candidate /path/to/new/mrplay a1200-030-ks322 /tmp/mintvid-new
player/tools/factory_playback_checks.sh /path/to/new/MintVID040/mrplay /tmp/mintvid-corpus /tmp/mintvid-regressions
```

Use matching tools, profiles and inputs for comparisons. `MINTVID_BACKEND` overrides the normal `--aga --c2p` arguments. Each run leaves JSON with app elapsed, stage timings, frame counts, launch phases and available memory and host resources. The new `--benchmark` lines include output rate, time from argument parsing to the first presented picture, Paula/AHI starvation counts and time from an accepted seek request to the next picture. The scheduler's elapsed and presentation counts exclude EOF drain. Keep those counts separate when reporting FPS. Host CPU usage and emulator RSS describe the lab host. Guest CPU utilisation and peak guest RAM require guest measurements.

For the AGA flash/tone analysis, capture the complete `sync-pcm.avi` playback with `amiga test run --video 22 --encoder software`. Use `ffmpeg -ss 3 -i video.mkv -t 14 -vf 'crop=iw/4:ih/4' -c:a flac cropped.mkv` for the tested 1280×800 capture and run `amiga video avsync cropped.mkv --json`. Adjust the crop and time range for a different screen or launch time.

`player/tests/factory/playback-controls.input` reproduces the startup pause, resume and seek check against `seek-vbr.mkv --aga --c2p --benchmark --loop`. The host checks `make -C player check check-audio check-planar-modes` passed on the baseline, and the candidate scaler and planar checks passed after the change. The HTTP suite adds deterministic per-block delays to the existing interruption and HLS fixtures. It verified all 50 MPEG-2 reference frames across delayed chunking and a connection drop followed by a nonzero Range request. This test exercises the host HTTP library and demuxer. AmiSSL, audio continuity and reconnects on the Amiga client require separate validation.

## Physical hardware acceptance

- Record the MintVID build ID, CPU and clock, chipset, Chip/Fast RAM, OS, storage, graphics card/P96 driver, screen depth and audio backend. Repeat comparison on the same configuration and source. Record Pi model, Emu68 and driver versions where applicable.
- Boot the 030 package on a suitable A1200 or accelerated ECS system. Run each short codec clip from local storage, then from the NAS. Check start, pause/resume, Escape and controller Stop, especially while the screen is buffering or frames are late.
- Run `seek-vbr.mkv` and the longer existing seek fixture. Test left/right, repeated seeks before refill completes, EOF and reopening the same file. Confirm the playhead moves and audio rejoins the picture.
- Capture `sync.mpg` and `endurance.mpg` with video and Paula sound in the same recorder. Compare flash and tone near the beginning and end. Log audible cut-outs, actual offset, over-time drift and any underrun counters. Repeat with AHI on an installed unit.
- Repeat on a real 040 and a real 060 at 50 MHz, first in AGA and then in RTG if fitted. Verify P96 overlay separately from ordinary RTG window/fullscreen, including resize and mode switching. Compare rendering cost at both small and large sizes.
- Try the 020 edition on a 68020 A1200 and CD32 with Fast RAM. Run `Stack 320000` if starting from a Kickstart 3.1 Shell. Record chipset detection, Akiko selection and actual available Chip/Fast RAM. Verify the desired launch policy for 68000 systems separately.
- On a supported Pi 4/CM4, compare automatic VideoCore selection and `--no-videocore`, unsupported-format fallback, and local/HLS startup. In a separate Pi 3A+ session, reproduce issue #246 with and without the USB device and record which driver is active.
- Repeatedly play and stop clean, truncated and corrupt input. Confirm Workbench stays responsive and memory returns close to its initial level. Repeat finite and live streams with timeouts and interruptions in a controlled fixture before relying on public endpoints.

## Outstanding work

Native `mrplay` still needs SRT subtitles, selectable audio tracks, saved resume positions and chapter navigation. The separate `mrberry` path already has implementations for these features in its own UI, Matroska extensions and overlay. Its parsing and on-screen display boundaries provide a starting point for native support.

Playlist auto-advance, expanded scaling/overscan controls, CD32 controller playback, favourites/recent files, an on-screen statistics view, screenshot capture and unified error presentation remain open. Internet radio and adaptive switching need format and state coverage beyond the existing audio-only and HLS modes. Physical 68k profiling, exhaustive CPU/display compatibility, long-run A/V drift, memory high-water marks, and native client latency/interruption sweeps are separate acceptance items.
