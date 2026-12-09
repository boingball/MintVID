# Smooth Operator P1 handover for Claude (8 December 2026)

## Source and checkpoints

- Draft PR #260 remains open against `main`. Work only on `codex/smooth-operator`; do not merge or release without Darren's approval.
- Last known physically working Claude source is the `main` commit `37bdd54` (the `Latest` build `1.5.0_261207-1934`). Darren reports that its live AmigaBill stream on his A1200/68060 showed moving video and perfect audio. Claude's `CLAUDE.md` also records a physical confirmation that network throughput mode restored moving video after an earlier late-frame starvation. The exact binary and options of the AmigaBill session are not yet confirmed; treat `37bdd54` as the comparison candidate, not a proven byte-for-byte bisect endpoint.
- Latest published private diagnostic is Testing `1.5.0_261208-1411-test`, source `68ace57`. Later commits, including bounded HTTP Range recovery and the changes below, have not been packaged. Preserve the Phase 2 and Phase 3 Testing baselines.

## Darren's physical 68060 results

- A1200 with Motorola 68060 at 50 MHz, live Twitch `amiga_cammy`, 284×160 H.264/AVC using libavc, MPEG-TS, AAC-LC through Paula. In HAM6 with Kalms C2P, Adaptive and Skip Frames, the first picture shows coloured block corruption and video then freezes near 0:01. Audio continues perfectly and Workbench remains usable. The same freeze occurs in AGA with Smooth quality, so neither HAM6 nor Adaptive alone explains it.
- On the 1411 diagnostic build, Escape now exits the stream. Preserve the HLS worker cancellation and player input service changes. The earlier unresponsive Stop/Exit symptom is improved on this physical configuration, though all network/TLS states still need acceptance checks.
- YouTube Adaptive produced a black screen. Double-clicking a Dan Wood result left the GUI at `Waiting for www.youtube.com` after apparent initial processing. A previously downloaded YouTube video played slowly but correctly from `Work:`. Test a YouTube session after a Twitch session and the reverse without restarting the GUI.
- MPEG-1/2 stutter, few pictures and premature termination were already present in older versions on the same physical machine. This is a separate longstanding P1, not a Smooth Operator regression.

## Regression candidates and evidence

1. **Presentation starvation:** the GUI's `Skip Frames` option explicitly sets `--no-throughput`, overriding the network-source throughput default that Claude had physically verified. The late-PTS and micro-rescue branches can discard output after the presentation queue reaches zero while audio time advances. This branch now lets a valid picture through when `qcount == 0` and keeps the libavc skip-output flag in step with the queue decision. One 68060 emulator local TS Quality run with `--no-throughput` reached EOF: 196 decoded, 104 presented, 92 dropped, last timed video 7.800 s, 177,152 PCM frames played for 8.034 s; 157 emulated Paula starvations. It did not prove real Twitch recovery. Older `37bdd54` local TS Quality data under variable host load showed only 5 presented, but the runs were not paired and should not be used as a speed claim. An HLS comparison was stopped at Darren's usage-limit checkpoint before a result. Re-run it with identical source/options, old and new binaries, both `--throughput` and `--no-throughput`, then all fixed quality presets and Adaptive.
2. **Decoder/reference integrity:** the host differential fixture has 98 reference-B slices. MP4 Adaptive kept 104 pixel-identical pictures and skipped 96 disposable pictures. MPEG-TS Annex-B Adaptive skipped none by design and output all 200 hash-matching pictures. Local MP4, TS, HTTP TS, HLS, interrupted HLS and a two-epoch discontinuity all decoded the same generated source correctly on the host. This does not cover Twitch's actual encoder/packet boundaries or 68060 alignment/cache behaviour. Capture the first damaged access unit and inspect TS continuity, IDR/SPS/PPS changes, libavc output buffer ID, held buffer and `RAM:MintVID-H264.last`; avoid attributing corruption to reference B pictures without proof.
3. **Shared display buffers:** commit `109aec9` bounds a known libavc synchronous wait for a shared display slot. It converted an interlaced MBAFF timeout to a returned decode error in one Factory run; correct interlaced rendering remains open. Check whether this path fires in the physical Twitch trace rather than increasing buffer counts blindly.
4. **TS/HLS:** commit `5bfaf19` rejects incomplete PES data after a continuity gap; inspect its behaviour with a captured Twitch stream and segment transitions. Host synthetic continuity checks passed. Live missing-reference recovery remains unproven. Do not assume a complete MPEG-TS PES implies a decodable independent H.264 picture after loss.
5. **YouTube wait:** `Waiting for www.youtube.com` is published by `read_headers()` after TCP/TLS establishment and before response headers complete. It could have been stale while the body was being fetched, since that stage formerly had no immediate progress update. This branch now publishes `Reading response from ...` when headers complete and preserves timeout/interruption errors when header read fails. A repeated host HTTP fixture run passed; the first run had a transient 404 and was not counted as a pass. No physical Dan Wood URL or serial log was supplied, so actual network stall versus extraction failure remains undetermined. Check `mr_youtube_resolve_media()` page fetch, player API responses, redirect and Range handling, AmiSSL TLS timeouts, and cleanup between subprocesses. The YouTube GUI spawns a fresh `mrplay` process; distinguish its status file from a prior session.

## Immediate controlled checks

1. On physical 68060, run the 1411 diagnostic with `--live-diag` and optionally `--h264-trace`, log decoder/queued/presented/dropped and `skip-pts-late`, `skip-micro-rescue`, `skip-queue-full`. Compare same Twitch rendition using All Frames/Skip Frames and Quality, Balanced, Fast, Turbo, Turbo+, Smooth and Adaptive. Record whether video decode count rises when presentation stays at one.
2. Remux the same captured encoded bytes to MP4 and TS, serve TS through HTTP and HLS, then add controlled segment loss/discontinuities. Compare local and network paths with the same 68060 and display mode. Run `player/tools/gen_h264_transport_corpus.sh` and `player/tests/run_h264_transport_check.sh` as reproducible controls.
3. Repeat matched old `37bdd54` and current builds with identical CPU, clock, source, display, audio and GUI settings. Then isolate the smallest source change. Preserve Escape cancellation. Do not claim the current scheduler guard resolves coloured corruption or the Dan Wood URL stall until physical tests pass.
4. For YouTube, save the exact watch URL and status/log sequence through page fetch, headers, body, Innertube response and media open. Test direct clean launch and after Twitch Escape. Check for `HTTP read timed out`, TLS handshake failure and unsupported extraction separately.
5. Keep both P1s open on PR #260. Continue MPEG full-duration and Paula testing separately from H.264; do not revert the verified MPEG presentation fix during the streaming bisect.

## Checkpoint limits

The new empty-queue guard passed one Factory local TS test and a native 68060 build. The HTTP progress change passed the repeated host `check-http` fixture but was not in that native binary. Neither change has physical acceptance or a new Testing package. The interrupted HLS test produced no verdict. No public release or tag was made.

## Root causes found with captured Twitch data (Claude, 8 December 2026, evening)

Darren clarified that the coloured blocks appeared with Smoosh, which smears by design, and not with Adaptive. Decoder corruption is therefore no longer part of this P1. The freeze was reproduced with real 160p Twitch segments. `37bdd54` fails on the same bytes, so it is not a Smooth Operator regression.

1. **PES and picture boundaries differ.** In the "Commercial break in progress" stream, the last bytes of a keyframe arrive at the front of the next PES. `mr_ts.c` truncated the keyframe and prefixed the next picture with its tail. libavc then ran out of picture buffers and refused every later picture (`0x2028`, zero bytes consumed). `pes_split()` now rejoins them.
2. **Picture size change.** The ad is 256x144 and the stream 284x160. Every picture after the switch failed. `mr_h264.c` now reopens libavc from the in-band SPS/PPS and scales to the size the display opened with. Playback that starts in an ad therefore stays at 256x144.
3. **SEI errors.** libavc misreads some Twitch SEI and failed the whole keyframe (`0x26a`), so Turbo+ showed nothing. `ih264d_parse_headers-sei.patch` ignores SEI parse failures.
4. **No recovery.** When libavc is out of buffers it is now reopened and resumes at the next keyframe.

Host: 900 of 900 ad pictures (123 before) and 240 of 240 stream pictures match FFmpeg. `h264-twitch-layout.ts` and `h264-size-change.ts` reproduce the faults synthetically.

Emulated 68060, HAM6/Kalms, HLS over Roadshow. Ad only (900 pictures): `37bdd54` Quality and the 1411 build Adaptive each showed 4; the fix showed 621 and was still playing at the 240 s limit. Ad then stream (420 pictures): 1411 Adaptive showed 5; the fix showed 328 and was still playing at 150 s.

Still open: physical acceptance. These Twitch samples have few or no disposable pictures that Adaptive can use, because it keeps every Annex-B picture. With the empty-queue guard, Skip Frames shed nothing in these runs and audio starved at about 3 fps. Judge speed on the real 68060. The MPEG-1/2 P1 was not investigated.

### YouTube wait

Darren's URL (`X4fmWAIv7FE`) stalled, then played on another click. About half of the ANDROID player replies for it say `OK` but contain no muxed format, at random, and the other clients refuse it. The resolver now asks up to six times while the reply is `OK` without media. Host: 12 of 12 opened (3 of 8 before). Emulated 68060 over Roadshow/AmiSSL: played after two empty replies. Both YouTube windows now also read the player's final status from `T:`, so a failure is shown after its port closes. That window change is compiled but not exercised. The 1.8 MB watch page is still fetched first and is a large part of the startup time on a 68060. A network stall on the physical machine has not been ruled out.

### Physical result and follow-up (8 December 2026, night)

Darren ran `1.5.0_261208-1852-test` on the A1200/68060 at 50 MHz. Live Twitch played with perfect audio, at about one picture every two seconds in one mode. Open: an occasional solid green picture, also at the start, and block damage in Fast and Adaptive, on AGA and HAM8.

Block damage reproduced later that night with a capture of the channel Darren used. Joining segments whose counters hit the duplicate-packet fault below gave displaced chunks and a green block with the 1852 code, and clean pictures with the fix, in all nine jumps tried. 49 of 946 possible jumps in that capture hit it. A full green picture was not reproduced. Physical confirmation with `1.5.0_261208-2029-test` is pending.

The 68k assembly matched the C decoder exactly on Twitch captures in Fast, Turbo and Turbo+ (Quality differs slightly, by at most 31 per RGB sample). A recorded Turbo+ run on the 68060 emulator across an ad switch was clean. Three nearby faults were found and fixed:

- A packet whose counter equals the last one was always dropped as a duplicate. After a jump between segments that could be the start of a keyframe, and wrong pictures followed. The payload must now match too. This came from `5bfaf19`.
- An ad and the stream after it can have the same size but a different SPS. Every later picture failed. Any SPS change now reopens libavc.
- libavc can reject filler data after decoding a picture, and the good picture was discarded.

`run_m68k_check.sh` lacked `mr_twitch.c`, so its decoder could not link. The list is fixed, but the full script has not been rerun. If the damage remains, capture a `--live-diag` log and note whether an ad had just ended.

YouTube in Adaptive stayed black at "Display open; buffering first frame...". Playback waits for about 400 ms of sound, which took 8 or 9 full-quality 640x360 pictures. The first picture is now shown as soon as it is decoded. On the 68060 emulator with a local 640x360 file the black time fell from 11.7 s to 4.5 s. Decoding speed is unchanged, so Turbo or Turbo+ remains the sensible choice for 360p at 50 MHz.

An offline Twitch channel left "Reading response from usher.ttvnw.net..." in the controller although the player had exited. Stopping the fetch worker ran the progress hook once more and replaced the final status. A final status is now kept. Reproduced and checked through the MintVID window on the 68060 emulator. The earlier stuck "Waiting for www.youtube.com" may have had the same cause.

## Adaptive levels, MP2 and MJPEG speed (8 December 2026, late)

Physical results from Darren's A1200/68060 at 50 MHz with `1.5.0_261208-2110-test`:

- Twitch 160p: 2-3 fps, perfect sound. The "060 fast" preset always uses Smoosh, mono and low-rate sound, whatever VQ says.
- Twitch 360p, Turbo, mono, low rate, HAM8: about 0.3 fps, good sound.
- YouTube 360p: Turbo+ with mono, low-rate sound was watchable. Smoosh with the same sound settings kept pausing.
- `mintvid_mpeg1_100p_25fps.mpg` (5 s, 134x100, mono MP2): audio decode 7042 ms, video decode 1791 ms, conversion 1908 ms, display 1244 ms, elapsed 12618 ms, 85 starvations. The MPEG-2 version: audio decode 7040 ms.
- `mintvid_mjpeg_100p_25fps.avi` (5 s): video decode 11499 ms (92 ms a picture), elapsed 16813 ms.

Changes:

- **Adaptive** steps through Quality, Fast, Turbo, Smoosh and Turbo+ (`core/mr_video_budget.h`). Emulated 68060, 24 s 360p clip: the old Adaptive had not finished after 200 s; the new one took 32.8 s with 2 starvations, against 26.7 s and 4 with Darren's manual settings.
- **Smoosh** waits for enough buffered sound to cover the next picture. At 160p, starvations fell from 2 to 0 and the longest picture gap from 3.9 to 2.0 s. At 360p it barely helped (1012 to 967).
- **MP2 on the 68060** uses a 16-bit synthesis window, table scale factors and a faster bit reader. 2.8 times as fast in QEMU for mono at 22 kHz. The window's error is at most 6 of 32768 on the files tried. The other two changes are exact.
  In the player on the 68060 emulator, a 12 s MPEG-1 clip went from 37.5 to
  10.1 s of audio decoding and from 54.1 to 27.5 s overall.
- **MJPEG** reads bits through a lookup table and converts colour per chroma sample. Output is identical over 185 JPEGs and 900 damaged ones. About twice as fast in QEMU.

None of these has run on the physical machine yet. Run the three `--benchmark` clips above again for a direct comparison.

The publisher copies the source again for each compiler it tries. Publish from `~/dev/builds/MintVID-publish`, not from the folder being edited. Builds 1821 and 2029 picked up uncommitted work that way: 1821 also has the YouTube retry, 2029 also shows the first picture early.

## Fragmented MP4 over HLS (8 December 2026, late)

Twitch sends some channels, such as `atari`, as fragmented MP4 with an `EXT-X-MAP` header. `core/mr_fmp4.c` reads them and delivers Annex-B and ADTS packets like the transport stream demuxer, so ad switches use the same decoder recovery. `mr_hls.c` queues each new header before its segments.

Host: a recorded ad and stream gave 1624 of 1628 pictures, the missing four at the switch, and the 720 pictures after it match FFmpeg. 500 damaged files ran without memory errors. Emulated 68060: the recording played through the switch with no starvations, and the live channel played over Roadshow/AmiSSL. H.264 only. Byte-range headers are refused. A file whose first moov already has samples still plays only that part. The physical test is pending.

A Codex test process from the morning, `mr_decode .../mbaff.mp4` (PID 177515), was still using a full core after 14 hours. Emulator timings taken on this day ran beside it.

## Smoosh on Twitch, GCC 16, favourites and MJPEG (9 December 2026)

- **Smoosh showed only keyframes on Twitch.** After one dropped picture libavc refused every later one until the next keyframe: 177 refused and 29 shown in one emulated run. `ih264d_dpb_mgr-missing-ref.patch` fixes the reference list, release commands for missing pictures and a wrapped frame_num. Host: 336 drop patterns and 102 AddressSanitizer runs without a refused picture; undropped output is unchanged. Emulated 68060, two 30 s 160p recordings, HAM8, mono, low rate:

  | | Pictures shown | Longest gap |
  |---|---|---|
  | Smoosh before | 14 and 16 | 4.0 and 4.5 s |
  | Smoosh after | 33 and 31 | 1.9 and 1.9 s |
  | Adaptive after | 23 and 41 | 2.0 and 1.8 s |
  | Turbo+ | 15 and 15 | 2.0 and 2.0 s |

  None had sound gaps. Other emulators were running during some of these. Judging by the MP2 timings, the emulated 68060 is about 2.2 times slower than Darren's.
- **060 fast** keeps Smoosh, but Adaptive and Turbo+ in VQ now stand.
- **GCC 16 crash on the 68030 Workbench.** MintVID, ytgui and iptvgui defined `UtilityBase`, so libnix did not open it, and its startup code called `stricmp()` through NULL.
- **GCC 16 rc13 hang, not explained.** Its 68020 `mrplay` hung once on `test_cinepak.avi` after opening the display. 6 more boots and 120 plays in one boot passed.
- **Twitch window.** ReAction in MintVID, GadTools in MintVID-GT, both with up to 32 favourites in `ENV(ARC):MintVID-Twitch`.
- **MJPEG** decodes to YUV420P. Emulated 68060, `test_mjpeg.avi`: 1620 to 905 ms of decoding. 4:2:2, 4:4:4 and grey files as FFmpeg writes them were, and are, refused for their sampling factors.
- Turbo labels some pictures with out-of-order timestamps on streams with B-frames. The unpatched libavc does the same. Not investigated.

The physical tests of all this are pending.

## Twitch chat (9 December 2026)

The Twitch windows have a **Chat** tick box (`--twitch-chat`). `amiga/chat_task.c` reads the channel's public IRC chat as an anonymous `justinfan` user in a task of its own; `core/mr_twitch_chat.c` parses and wraps it, with host tests. The AGA full-screen display moves the picture to the top and draws the chat below it: 11 rows of 40 for 160p, 9 rows of 80 for 360p. Pictures that leave fewer than 4 rows show no chat; RTG and the AGA window modes get a separate chat window (below); PiStorm (mrberry) has none. Emoji are left out.

Checked live on the emulated 68060 in HAM8 and 256 colours, through the window and at 360p, including the exit. On a channel with about 8 messages a second, audio decoding took about 5 s longer over 46 s and sound starvations rose from roughly 45-130 to 135-180, with some pictures lost. Joining a silent channel instead cost little, so most of that is the incoming traffic. Drawing is 1-4 %. The physical test is pending.

## Twitch emotes (9 December 2026)

A second tick box, `--twitch-emotes`. Before playback `core/mr_emotes.c` asks Twitch's GraphQL address for the channel's subscriber emotes, fetches the 28x28 PNGs, shrinks them to 16x16 and saves them as `PROGDIR:Emotes/<channel>`. 24 common ones (Kappa, LUL...) are in `common.set`. The chat then matches whole words, so there is no network or tag traffic for them during playback. Rows with emotes are two lines high.

- Playback waits 60 s at most. An unfinished set is saved and continued the next time. A list is asked for again after 30 days. Delete a file to start afresh.
- The emulated 68060 managed about 36 pictures in 60 s: each needs its own HTTPS connection, because `mr_http.c` always sends `Connection: close`. Keeping one open would be the next improvement.
- BTTV, FFZ and 7TV emotes are not supported. They are most of what very large channels use: xqc has 955 on 7TV in a 2.3 MB list, against 66 of its own. kim_justice had none there; brekk1e had 14 on BTTV and 35 on 7TV, beside 14 of their own.
- Checked in the emulator: live through both windows, HAM8, 256 colours and 360p, cached and continued sets, Stop during the download. The pictures were checked with test messages in a throwaway build, since nobody used a subscriber emote at the right moment. The physical test is pending.

## One HTTPS connection kept between fetches (9 December 2026)

`mr_http.c` sent `Connection: close` and made a new HTTPS connection for every fetch. On Twitch that meant a TLS handshake for every 2 s segment: about half a second each on the emulated 68060, even when resumed, and 4.5 s for a full one on the real A1200 (an earlier log). Complete fetches by the HLS worker (`mr_http_fetch_text_direct()`) now ask for keep-alive and leave their connection for the next fetch to the same server. There is only ever one: it is closed before any other connection opens, as the AmiSSL rule here requires, and after 20 s idle. A kept connection with anything to read is closed unused. One the server ended just before the request is retried once on a new connection. `tests/check_http_keep.py` tries ten server behaviours over HTTP and HTTPS, including closing quietly, dying mid-answer and sending more than it announced, and fails a client that holds two connections.

Emulated 68060, live 160p xqc, HAM8, 60 s runs taken in turns:

| | Segments | Connections | Sound played in ~48 s | Silence | Longest gap |
|---|---|---|---|---|---|
| Closed each time | 31-32 | 32-34 | 42-45 s | 15.5 s | 2.7 s |
| Kept | 39-42 | 14-16 | 49-54 s | 11.9 s | 2.0 s |

With every fetch closing, the player fell behind the live stream. Both lose a lot of sound on this channel because the emulated CPU is saturated; Darren heard perfect sound on the real one. `--benchmark` now also prints `benchmark network:` and the silence between Paula buffers.

## Hardware feedback and the next round (9 December 2026, morning)

Darren on the real A1200/060 with build `1.5.0_261209-0351-test`: Twitch is watchable (about 5 fps with chat), MPEG and MJPEG are much better, 144p local H.264 is good, YouTube Adaptive with Mono is good. Still poor: YouTube 360p in Adaptive (about one picture every 5 s, i.e. keyframes only) and Turbo on a Dan Wood video. Local MPEG/MJPEG/Cinepak: smooth video, but the sound has gaps of a few milliseconds.

**H.264 profile at 360p.** `tools/qemu_tbprof.sh` on a YouTube-like clip (x264 Constrained Baseline 640x360, 500 kbps, made from a real Twitch 1080p capture), 68060 flags, Turbo, 120 frames: 598M guest instructions, about 5M per picture. Motion compensation was 42% (`luma_bilinear` 24%, chroma 18%), then `ih264d_form_mb_part_info_bp` 5%, MV prediction 4.6%, the 420SP-to-420P copy 4%, padding memcpy 4%, `ih264d_rep_mv_colz` 3.4%. At roughly 5M instructions a picture a 50 MHz 68060 cannot decode 30 fps 360p however the hot spots are tuned; Adaptive falls back to keyframes. 144p (Low) is the practical YouTube setting.

**Exact byte averages for one-axis MC.** Every one-axis bilinear weight Turbo/Fast need is a chain of byte averages with no rounding difference: `(3a+b+2)>>2 == round(a, floor(a,b))`, `(7a+b+4)>>3 == round(a, floor(a, floor(a,b)))`, `(5a+3b+4)>>3 == round(a, floor(b, floor(a,b)))`, mirrored weights swap a and b (checked over all 65536 pairs). `weigh_block()` in `ih264_mc_degrade.c` now does luma quarter-sample and all chroma one-axis cases four samples per register with no multiplies (28 to 18 instructions per four samples). Turbo went from 598M to 569M instructions (-5%); frames are byte-identical in Turbo and Fast, `mr_h264_mc_degrade_check` passes on host and on m68k at 68030 and 68060. The two-axis case (both fractions non-zero) is now the biggest MC cost; it has no exact average form found, and is left as the lane multiply. Not tried: avoiding the 420SP-to-420P copy by consuming NV12 directly (4%); a SWAR version of that copy is not fewer instructions than the move.b pairs.

**Sound gaps on local files: not reproduced as such.** Tone clips (440 Hz) on the emulated 060: Cinepak 192x144 and a light 96x72 MPEG-1 with mono MP2 play without any gap; MPEG-1 192x144/128x96 with stereo 44.1 kHz MP2 and MJPEG 160x120 gap at fixed moments (3-10 gaps of 10-70 ms in 22 s), but there the emulated CPU cannot keep up (10-15 of 25 fps; the `--time` log shows the audio queue at 0 and audio rescue on every packet). For local files the scheduler reads ahead only while fewer than 3 pictures are decoded, and once the next picture is nearly due only when the audio queue is under `AUDIO_REFILL_WARNING_MS` (120 ms). Raising that to 400 ms for local files made no difference in the emulator (same gaps, same moments) and was not kept. Note that `benchmark audio: silent=` is not reliable in the emulator (it reported 37 s of silence in a 22 s recording): it compares against an estimated Paula timeline. The audio recording is the evidence. Next step needs a real-hardware `--time` log of a gapping MPEG file.

**Chat window for RTG and window modes.** `amiga/chat_window.c`: a 48x14 Topaz window on the default public screen, opened without activating it, used by `display.c` whenever the backend has no `chat_size` hook (CGX, P96, P96 PIP, AGA window). Emotes are written with CyberGraphX `WritePixelArray(RECTFMT_RGB)` when that screen is deeper than 8 bits; otherwise `display_chat_emote_cols()` answers 0 and mrplay leaves emote words as text. The close gadget turns chat off for the rest of the video. Checked live in the emulator in AGA window mode (Workbench). The emulated RTG Workbench here is not an RTG screen, so P96/CGX themselves fell back to AGA and could not be checked; a P96 full-screen picture covers the Workbench, so the window is only useful windowed. PiStorm's window display (mrberry `W=50`) uses the same chat window: the controllers add `--twitch-chat` there (pinned in `tests/mr_iptv_check.c`), and `pistorm/mrberry/amiga/mrb_chat.c` starts the chat task and polls it from mrberry's playback loop, text only. Builds with `build.sh`; not run, since the emulator has no VideoCore. Full screen has no chat.

The ReAction C2P chooser now reads "Kalms (fastest)"; GadTools' 128-pixel cycle gadget has no room for it.

**Real A1200/060 MPEG-1 log (134x100, 25 fps, mono).** Per frame: decode 13.1 ms, YUV->256-colour dither 16.2 ms, display (Kalms bitmap C2P to chip RAM) 10.4 ms: 39.7 of a 40 ms budget before sound. Mono played cleanly (5.0 s, one starvation); stereo MP2 decoding is what tips it into gaps. The dither, about 20 instructions per pixel, ran at about 60 cycles per pixel: its per-threshold table was 16 slices of 3.2 KB, and every four rows touch all of them, twice the 060's data cache. For the 6x6x6 palette all channels share one dither step, so the per-lane offset is now that step (<<8) into one 900-entry table (3.5 KB, `mr_yuv_dither_q6_flat`); `clip(clip(s)+d)` and `clip(s+d)` quantise alike for every s and threshold (checked exhaustively), and `tests/mr_yuv_dither_check.c` passes on 68030/68060 and fails on a deliberately shifted step. Depths 4/5 and Fused32 keep the per-threshold table. The kernel's inner loop is unchanged; whether it is faster needs the A1200 (`conversion=` in `--benchmark`), since neither qemu nor FS-UAE models the cache.

**A1200/060 results for the small table (build `1.5.0_261209-1158-test`, same 134x100 MPEG-1 clip).** Conversion 16.2 -> 9.5 ms per frame (-41%), frame total 39.7 -> 33.4 ms of 40. Stereo MP2 then played cleanly (`silent=0 ms`, one start-up starvation). C2P comparison on the same clip: Kalms 9.5 + 10.7 ms, Direct 25.9 + 6.7 ms (its own fused kernel still has the per-threshold table and writes chip RAM during conversion; 27 starvations), Portable 9.7 + 15.0 ms. Direct's display step is a plain copy of 16 KB of planes: about 2.4 MB/s to chip RAM on this A1200, so roughly two-thirds of Kalms' 10.7 ms is the chip write, not the transpose. Only writing fewer bytes (skipping unchanged blocks) can cut it further.

## Smoosh picture-quality experiments (9 December 2026)

YouTube live 144p and Twitch 160p have no B-frames and one reference picture (Twitch: a keyframe every 2 s), so every picture Smoosh drops is a reference: the next one is built on the wrong picture and colours smear until the keyframe. Fast motion (Minecraft) raises the decode cost, so Smoosh drops more and the smears show. Two Shell switches to compare on hardware, both off by default:
- `--smoosh-clean`: after a Smoosh drop, drop everything until the next keyframe (`mr_h264_await_keyframe()`, the wrapper's existing `await_sync`). No smears; a hold before each keyframe instead.
- `--smoosh-deblock`: keep libavc's deblocking in Smoosh (`mr_h264_set_smoosh_deblock()`, degrade bit 1 left off). Softer edges, about 10% more video decode time.

Emulated 060, 60 s of live forsen (overloaded, so relative only): plain 36 pictures / 13.3 s silence / longest 2.4 s; clean 27 / 9.3 s / 1.1 s; deblock 37 / 15.5 s / 2.8 s.

Both are also a **Smoosh** chooser in the controller windows (ReAction: third row; GadTools: bottom right): Smear (default, as before), Clean, Deblock. It is `mr_play_options.smoosh_style`, added at the end of the struct so `mr_saved_options_load()` still accepts settings saved by 1.5 (the shorter record) and keeps them; it reaches the IPTV/YouTube/Twitch browsers through `mr_master_options_apply()`. It applies to Smoosh and to Adaptive's Smoosh level. `tests/mr_iptv_check.c` pins the switches and their round trip.
