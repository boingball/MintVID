# MintVID changelog

## 1.6.1 - unreleased

Fixes from user reports.

### Added

- **M3U channel lists in the IPTV browsers.** Type the address of an M3U list
  or the name of a local file (`Work:TV/it.m3u`) in the URL field and press
  Open URL: its channels fill the list, where Search and Category work as
  usual. A Country or Refresh brings the directory back. The user agent and
  referrer that a list gives for a channel are used.
- **35 countries in the IPTV browsers' Country list**, up from two. The GadTools
  one waits a second after the last click before it reads the channels, so
  stepping through the list is quick.

### Fixed

- **AmiSSL 5.1 or newer is enough.** The programs asked for exactly the AmiSSL
  release they were built with, so every older one, even 5.25, ended in
  "cannot initialise AmiSSL".
- **Downloads survive a lost connection.** The IPTV directory (12 MB) goes on
  where it stopped, and a page sent without its length, as YouTube's search
  results are, is asked for again. If it still fails, the message says how far
  it got and why, for example "stopped after 312 of 7928 KB: no data for 20
  seconds", in place of "ended before completion".
- **An MP4 that cannot be streamed says why**: its index (`moov`) is at the
  end and the server cannot seek, or the server gives no length. The second
  kind used to open and show nothing.
- The News and Entertainment filters of the GadTools IPTV browser found no
  channels.
- M3U lists: options after `#EXTM3U`, names with a comma, and more than one
  group are read, and a channel without a `tvg-name` no longer takes the
  next one's.

## 1.6.0 - 2026-12-22

### Added

- **YouTube videos with no muxed MP4 play, and play whole.** Since December
  2026 YouTube no longer offers a combined picture-and-sound MP4 for much
  major-label music (most Christmas songs, for one), and every such video
  failed with "YouTube returned no compatible live HLS or muxed MP4". MintVID
  now plays YouTube's separate H.264 video and AAC sound streams together,
  passing on the anonymous visitor ID that comes with every watch page.
  Quality Low plays 144p and 720p plays 720p wherever YouTube has them; 360p
  still uses the muxed MP4 when there is one. No account or login is used.
- **The same on a PiStorm.** `mrberry` plays the separate streams too, at up
  to 720p on the VideoCore. It also plays fragmented MP4 files and streams.
  Tested on an A600 PiStorm over WiFi. The separate Pi 4/CM4 decoder
  (`videocodec.library`, in `mrplay`) has not been tested with these yet.
- **The visitor ID is kept between videos** (`ENVARC:MintVID.visitor`), as a
  browser keeps a cookie. YouTube cuts every video off after 30-40 seconds
  for about one ID in three and plays them whole for the rest, so MintVID
  takes a new one only after a cut-off. If that happens, play the video
  again. Deleting the file resets the ID.

### Fixed

- **A video cut off part way no longer says "video ended".** When the server
  refuses the rest (HTTP 403) or a download of known length fails, MintVID
  and `mrberry` stop with a message saying why.
- **720p no longer freezes every 15-35 seconds and then races to catch up.**
  In fragmented MP4, MintVID read each fragment's data header only after
  playing the fragment. At 720p that was too far back for the network buffer,
  so an 8-byte read opened a new connection and fetched up to 4 MB again
  (7.5 seconds on a PiStorm). It is now read in order.
- **The playing time no longer flashes over the picture in RTG full screen.**
  It was the window's title, painted over the video once a second and wiped
  off by the next frame. A window still shows it in its title bar.
- **PiStorm: no more log files that keep growing.** `mrberry` and
  `berryvp.library` wrote `N76_HOST.TXT` and `N79_TRACE.TXT` beside the
  program on every run and added to them each time. They are now written only
  with **Log: On** in the YouTube and IPTV windows (which never reached
  `mrberry` before) or `--time` from the Shell, to `RAM:`, and start again each
  time. Copy the new `berryvp.library` to `LIBS:` too.
- **Fewer connections during playback.** Videos fetched in pieces keep one
  connection where the server allows it, instead of a new TLS handshake for
  every piece.

## 1.5.0 - 2026-12-09

### Added

- **Twitch live channels (experimental).** Give MintVID a channel address,
  `https://www.twitch.tv/<channel>`, from the Shell or the IPTV
  controller's Open URL. It asks Twitch for a playback token as Twitch's
  own web player does, then plays the channel's live HLS stream (H.264 and
  AAC) like any other: in software at 160p or 360p on a 68030 or 68060
  (`--hls-max-width`/`--hls-max-height` pick the quality), or decoded by the
  VideoCore through `mrberry` on a PiStorm, up to 720p. Live channels
  only; no recordings, clips or chat. It uses Twitch's web player API
  rather than an official one, so Twitch may break it without notice.
- **A Twitch button in both controllers.** Type a channel name (or paste
  its address) and pick a quality: **060 fast (160p)** plays the way that
  was watchable on a real A1200/060 (160p, mono, low rate, Smoosh, AGA full
  screen), **360p**, or **Best (to 720p)** for a PiStorm. The choice applies
  to that Twitch session only, and the last channel and quality are kept.
  A channel that is offline, or one Twitch only streams at full size (small
  channels get no lower qualities), is named plainly instead of failing
  later.

- **VideoCore decoding on a PiStorm.** With a Raspberry Pi 4 or CM4 and
  the VideoCore stack (`videocodec.library`), H.264 (8-bit 4:2:0
  Baseline, Main and High profile, up to 2032 pixels across) and MJPEG are
  decoded on the Pi's VPU. The VPU also scales each picture and converts it
  to the screen's own pixel format, full screen and in a P96 window, where
  it follows every resize, so on a Pi 4 1080p plays full screen at its full
  30 fps with **P96 (Fullscreen)**. Anything the VPU cannot take
  plays in software as before. It is on whenever the library is installed;
  the new **VideoCore decoding** checkbox in both controllers, or
  `--no-videocore`, turns it off. Saved controller settings are reset once
  by this update.
- **More P96 screen formats.** P96 (Fullscreen) also opens 16-bit
  little-endian, 24-bit RGB and 32-bit BGRA screens, the formats of a
  Raspberry Pi's VideoCore.card. At 1080p on a PiStorm it used to fall back
  to a CGX window scaled on the 68k.
- **AHI audio output.** Sound can play through any AHI card instead of
  Paula: pick an AHI unit in the new **Audio output** list of both
  controllers, or start mrplay with `--audio-out=ahi --ahi-unit=N`
  (units 0-3, whichever card and mode AHI's preferences give them).
  AHI plays the source's own sample rate, so 44.1 and 48 kHz sound is
  no longer halved as it is for Paula; **Audio: Low** still halves it.
  The list only appears when ahi.device is installed, Paula stays the
  default, and mrplay plays through Paula when the chosen unit cannot
  be opened. Saved controller settings are reset once by this update.
- **The mrberry PiStorm player is included** (by Michael, MichiB210),
  with berryvp.library. The PiStorm (VideoCore) displays play through
  Paula in the window and full screen and need no patched Emu68 kernel;
  HDMI sound is opt-in (`HDMI`). mrberry opens YouTube, IPTV and HTTP
  streams and shows connection progress while they open.

### Fixed

- **HLS segments sent chunked with no length** now play from Twitch (some of
  its edge servers do this).

- **The PiStorm display modes only show on a PiStorm.** They were offered
  whenever `mrberry` sat beside MintVID, so every machine the release was
  unpacked on (a real 68030, UAE) listed them. Both GUIs now also check for
  Emu68's `devicetree.resource`.
- PiStorm window playback no longer leaves a black screen when the
  window closes, and Paula sound plays in the window and full screen.

- Reconnecting to a live stream reopened the video decoder with codec data
  from the stream it had just closed.

### Changed

- **Adaptive is the default VQ.** A fresh install, and an upgrade whose
  saved controller settings are reset, start on Adaptive instead of Turbo.
  Settings saved with another VQ choice keep it.

## 1.4.1 - 2026-10-08

### Fixed

- **Titles in other languages, and typographic punctuation, now read
  properly.** Amiga system fonts are ISO Latin-1, so YouTube titles and
  IPTV channel names used to show a `?` for any character outside it,
  including the curly apostrophe in "it’s", curly quotes, dashes and
  "…". Display text now goes through one converter (`core/mr_text.h`):
  - Latin-1 characters (French, German, Spanish, Nordic, ...) show as
    they are, including in IPTV names, which used to come out as
    garbled UTF-8 bytes (`CafÃ©` for `Café`).
  - Typographic punctuation becomes its plain form: `’` `'`, `“”` `"`,
    `–—` `-`, `…` `...`, `€` `EUR`, `™` `TM`.
  - Central European letters lose their accent (`Zażółć` reads
    `Zazólc`), as do Vietnamese and pinyin, and Cyrillic and Greek are
    transliterated (`Первый канал` reads `Pervyy kanal`, `Καλημέρα`
    reads `Kalimera`). Fullwidth and "bold/italic" Unicode letters read
    as plain letters.
  - Emoji, flags, variation selectors and other invisible characters are
    dropped instead of each leaving a `?`.
  - Text in a script Latin-1 cannot spell (Japanese, Chinese, Korean,
    Arabic, ...) shows a single `?` per run instead of one per character.
  This covers YouTube search results and IPTV channel names, alternative
  names, networks and categories from both the iptv-org JSON and M3U
  playlists. Searching IPTV channels now also matches what is shown, so
  typing `Café` on the Amiga, or `Pervyy`, finds those channels.
- **IPTV M3U playlists saved with a UTF-8 byte order mark** are no longer
  rejected as invalid.
- YouTube titles with accented Latin-1 letters (`Café`) no longer show
  `?` (#244).

## 1.4.0 - 2026-09-25

### Highlights

- **Stereo audio.** Paula now plays through a synchronized left/right
  channel pair, so stereo sources keep their stereo image instead of being
  mixed down to one channel. Mono sources, and the Mono audio option, play
  the same signal on both speakers.
- **A1200 with a 68060/50 plays YouTube.** In VQ Turbo+ (keyframes
  only) YouTube's 360p stream plays with correct, high-quality stereo audio
  on a real A1200 with a 68060 at 50 MHz. Turbo+ no longer skips audio
  while it waits for keyframes, HTTPS segments resume their TLS session
  instead of paying a full handshake each time, and the AGA colour
  conversion needs about a third of the 68k instructions it did.
- **PiStorm 600 plays YouTube without the P96 overlay.** On the tested
  Pi3-based PiStorm 600 (MintVID040), YouTube's 360p stream plays with VQ
  Turbo and the new RTG (Half) display mode. The overlay is not available
  on the PiStorm's RTG, so it plays through CGX, where the YUV-to-RGB step
  fell from 57 ms to about 12 ms per 640x360 frame.
- **Much faster P96 on 16-bit screens.** When the overlay is refused, P96
  now copies H.264 pictures straight to a 16-bit screen. On WinUAE 720p
  YouTube the display step fell from about 34 ms to about 17 ms a frame,
  and shown frames rose from about 16-22 to about 32 fps.
- **Window display mode:** video in a window on a native-chipset
  Workbench, sharing its pens.

### Added

- **HAM6 (Dither)** and **HAM8 (Dither)** display modes (`--ham-dither`
  with `--ham6`/`--ham`). When a HAM pixel changes one colour channel, the
  new value used to be rounded down to the nearest step (16 levels on
  HAM6, 64 on HAM8). That banded smooth gradients and darkened the picture
  slightly. The Dither modes spread the rounding over a 4x4 ordered
  pattern, so smooth areas average to the right colour. On test frames the
  error seen at normal viewing distance halves on HAM6 gradients, and
  HAM8's horizontal banding goes. Edges fringe exactly as before, since the
  choice of what each pixel does is unchanged. HAM encoding costs about 15%
  more with dither on.
- **Window** display mode (`--aga-window`, listed as AGA/ECS/OCS Window
  after the chipset): plays in a sizeable window on a native-chipset
  Workbench instead of opening its own screen.
  Each colour of the dither palette is matched to a screen pen with
  ObtainBestPen(), using free pens where there are some, so Workbench's
  own colours never change. 216 colours on a 256-colour Workbench, 32 or
  16 on shallower ones. Drawn with WriteChunkyPixels() (WritePixelArray8()
  before graphics.library V40), so overlapping windows clip correctly. No
  HAM, C2P, Laced or 2x.
- **Window Half** display mode (`--aga-window-half`): the same window at
  half the video's width and height. H.264 and MPEG-1/2 are dithered
  straight to that size, so conversion and drawing each do about a quarter
  of the work.
- **HTTPS menu: TLS 1.2 or TLS 1.3.** The MintVID menu in every GUI has
  an HTTPS submenu. The default, **TLS 1.2 (faster)**, makes each repeat
  connection to a streaming server a short handshake. On an A1200/68060
  a resumed TLS 1.3 connection still took about 0.9 seconds per HLS
  segment, because it still does a key exchange. The choice is saved and
  used by the IPTV/YouTube browsers and mrplay. `mrplay --tls=1.2|1.3`
  overrides it for one run, and `--time` logs now show how many
  connections used TLS 1.3.
- **RTG (Half)** display mode: the window opens at half the video's width
  and height, and colour conversion writes straight to that size, so the
  conversion and the copy to the graphics card each do about a quarter of
  the work. H.264 only; other codecs and P96 overlays play at full size.
- **VQ: Smoosh** H.264 mode: Turbo's decode policy, plus ordinary P/B
  pictures that are already more than a frame late are not decoded at
  all. Motion smears until the next keyframe restores the picture, but
  the video keeps moving on a machine that cannot keep up. Audio comes
  first: pictures are also dropped while the audio buffer is low. Drops
  never run for more than a second, so the picture always advances.
- **No Video** (`--no-video`, the Display chooser's last row): plays only
  the soundtrack. No video is decoded or shown. A small Workbench window
  shows the position and takes ESC, space, seek and volume keys, for a
  machine that is too slow for the picture but can still play the audio.
  Video, Skip after and VQ grey out under it.
- **Skip after** (`--skip-trigger=200..2000`): how far a Video: Skip
  Frames session may fall behind before it starts skipping (default 0.7 s).
- **P96 Output Format** menu item (YVYU for WinUAE, YUYV for Voodoo) to
  select the packed chroma order a board's overlay expects. The choice is
  saved.
- The P96 overlay window can be resized, with the card doing the scaling;
  public-screen fullscreen now uses a borderless window with black bars
  added to the source picture to keep the aspect ratio.
- Fast buffer gains 32 MB and 64 MB choices. For YouTube and IPTV HLS the
  size bounds a queue of downloaded segments ahead of playback (up to
  eight for recorded videos, three for live streams).
- YouTube's Low setting now tries the original, combined 144p H.264/AAC HLS
  offered to some WEB sessions with Safari headers. Recorded HLS is marked
  finite, and
  unavailable or unreadable HLS falls back to the existing muxed 360p MP4;
  there is no re-encoding or separate audio/video stream. Availability still
  depends on YouTube's response for each video and session.
- The P96 hardware video overlay (PIP) now opens with `RGBFB_Y4U2V2`,
  matching the historical RiVA driver path, instead of a plain RGB
  request that older Voodoo drivers reject outright
  (`PIPERR_NOTAVAILABLE`) before a window is even opened. H.264/MPEG-2
  frames are packed directly into this format, skipping the full
  YUV->RGB24 conversion on this path entirely; other codecs still convert
  through an RGB fallback.
- If a board can't open the PIP overlay fullscreen at all (confirmed on
  real Voodoo3/P96 2.1 hardware, which returns `PIPERR_NOTAVAILABLE` then
  `PIPERR_CROPPED` for every geometry tried), MintVID now falls back to
  ordinary CGX fullscreen automatically instead of leaving the session
  stuck windowed - and switches back to the hardware overlay again once
  you return to a windowed view, since the overlay itself was working
  right up until the fullscreen attempt failed.

### Fixed

- **MPEG-1/2 ended on three grey copies of the last picture.** On AGA
  (and other paths that take decoded YUV), the last picture or two, held
  back by the decoder until the end of the file, were drawn as if they
  were RGB. They are now converted properly first.
- **The GadTools YouTube and IPTV browsers showed stale playback options.**
  Their "Playback:" line kept the options the browser was opened with,
  though Play already used the controller's current Display, C2P, VQ and
  audio choices. The line is now redrawn with those choices on every Play.
- **GadTools Scale could not be turned back off.** With a C2P that doesn't
  support Copper 2x (Kalms, Standard, Direct), clicking Scale from 2x went
  to Copper 2x, which was immediately put back to 2x, so None was never
  reached. The click now skips the unavailable row. The ReAction
  edition's pop-up list was not affected.
- **Turbo+ showed one picture, then stalled, on streams with B-frames.**
  This hit live IPTV like BBC One. The decoder held each keyframe back
  until two more had been decoded, and in Turbo+ those are the next
  keyframes. On BBC's 7.68-second GOPs every picture arrived about 15
  seconds late, and the player dropped it as stale. Turbo+ now outputs
  each keyframe as soon as it is decoded. YouTube's 360p stream has no
  B-frames, which is why it was unaffected.
- **Live HLS started at the oldest segment in the playlist.** For BBC
  that was four hours behind live, on segments the CDN no longer had
  cached. Live playback now starts about 30 seconds before the newest
  segment, and never fewer than three segments back.
- **HTTPS never resumed a TLS session, so every HLS segment paid a full
  handshake.** On an A1200 that was about 4.5 seconds of CPU per
  segment, taken from decoding while the next segment downloaded in the
  background. The session is now saved once the server has sent its
  resumption ticket, so later connections to the same host resume it.
- **HLS no longer looks up the CDN host again for every segment.** The
  last lookup is reused for up to five minutes, and dropped if
  connecting to that address fails. `--time` logs gain an
  `http fetches=` line that splits fetch time into DNS, connect, TLS,
  headers and body.
- **Live HLS stalled each time playback caught up with the playlist.**
  The playlist was only re-read once the last known segment had been
  played. Playback then waited for that re-read and for a segment nobody
  had prefetched, about 2.8 seconds on BBC One, and the audio ran dry.
  The playlist is now re-read in the background a few segments before
  the end, so the next segments are already downloading when playback
  gets there.
- Turbo+ no longer skips audio. With only keyframes shown the video queue
  sat empty between them, so the player read ahead as fast as it could and
  audio beyond the 4 s Paula buffer was thrown away - on a YouTube clip
  about 10 s, heard as a jump forward at the first keyframe. Reading now
  pauses while that buffer is nearly full.
- ESC stays responsive when no picture is queued (for example while Smoosh
  or Turbo+ wait for the next keyframe) and between H.264 decode calls.
- The Paula worker's exit handshake no longer races shutdown after ESC.
- The P96 overlay's packed chroma order was the opposite of what the
  `RGBFB_Y4U2V2` format name and the vendored Picasso96 headers imply -
  confirmed and fixed against real Voodoo3/P96 2.x hardware, which had
  been showing incorrect colour.
- Decoder Y/Cb/Cr samples that legally stray just outside the nominal
  studio range (compression ringing near high-contrast edges can produce
  a byte outside Y=16-235/Cb,Cr=16-240 even though every byte value is a
  legal 0-255 sample) are now clamped back to that range before reaching
  the overlay. Real hardware could otherwise render such a sample as a
  solid white or black fleck; two earlier attempts at a wider studio-to-
  full-range colour rescale were tried and reverted after real-hardware
  testing showed they either washed out colour or reintroduced worse
  clipping.
- P96 PIP geometry logging now reports the real public-screen/window
  bounds and destination rectangle. Fullscreen overlay opening now uses
  the same progressive retries at startup and from the F key: aspect-fit,
  even-aligned, 640-class, then native-size. This lets older Voodoo/P96
  drivers keep their working hardware overlay when they reject a desktop-
  sized destination with `PIPERR_CROPPED`.
- P96 private-screen selection now prefers `VideoCompatible` modes but
  also tests ordinary P96 modes when none are advertised. Real Voodoo3/
  P96 2.x hardware reports `VideoCompatible=0` on a public mode that
  nevertheless opens a working MemoryWindow overlay.
- If a relaxed private P96 screen opens but refuses the MemoryWindow (WinUAE
  reports `PIPERR_OUTOFPENS` in this case), fullscreen now closes that screen
  and retries on the public screen before falling back to CGX. Public-screen
  retries exhaust every destination size even when the driver reports a
  non-geometry-specific error.
- Keep the public-screen fallback's borderless host window at the full screen
  size when P96 accepts only a smaller centred overlay. The overlay's
  right/bottom gaps are now passed with P96's relative-margin tags, avoiding
  the WinUAE/P96 behaviour that shrank a requested 1024x768 window to 736x462.
- WinUAE can still clamp that PIP-owned window to 640x552 even with relative
  margins. Public-screen fullscreen therefore uses a separate borderless black
  1024x768 Intuition window, centres the accepted PIP above it, and keeps both
  in front of Workbench instead of marking the PIP as a backdrop window.
- After opening that safe host, fullscreen now live-resizes the PIP window to
  the public screen. WinUAE proved this invokes P96-side scaling while MintVID
  continues uploading only the native 640x360 frame, so a 1024x576 picture has
  no ongoing CPU scaling or 1024x768 copy cost. Dedicated borderless and true-
  black P96 fill paths also remove the stray title bar and grey letterbox.

### Performance

- **Faster H.264 on 16-bit P96 screens.** When the P96 overlay isn't
  available, P96 plays on a 16-bit screen. H.264 pictures are now
  converted straight to that screen's 16-bit format and copied a row at
  a time. Before, every pixel was converted twice and written
  separately. On a WinUAE 720p YouTube stream that step took about 34 ms
  of every frame. The video queue also needs a third less memory.
- **Faster AGA colour conversion.** Converting each H.264 or MPEG-1/2
  picture to the 256-colour AGA palette now takes about 20 68k
  instructions per pixel instead of about 56. Output is identical. On
  BBC One's 192x108 stream on an A1200 with a 68060/50 this step cost
  about 28 ms per picture; expect roughly a third of that, but that is
  not yet measured on the machine.
  The same speedup now applies to the 32- and 16-colour ECS/OCS palettes
  (ECS screens and Window mode on a shallow Workbench): about 53
  instructions per pixel down to about 20. EHB and HAM use other
  converters and are unchanged.
- **Faster HAM6/HAM8.** HAM encoding is now hand-written 68k assembly,
  for both the plain and Dither modes. Converting an H.264 or MPEG-1/2
  picture to HAM8 takes about 61 68k instructions per pixel instead of
  about 87, and HAM6 about 73 instead of about 107. Output is identical,
  byte for byte. Not yet timed on real hardware.
- **Faster MPEG-1/MPEG-2 decoding.** Motion compensation now handles four
  pixels at a time instead of one, and the inverse DCT skips the work that
  is always zero in sparse blocks. Picture output is unchanged, byte for
  byte. On VCD-style 352x240 clips, decoding takes 19-29% fewer 68k
  instructions. Not yet timed on a real 68060.
- Reworked the shared YUV420->RGB24/BGR24 conversion tables (used by
  every RTG display path, not just the new overlay format): the luma
  table is now indexed directly by the raw Y byte with the limited-range
  clamp folded in, and each channel's rounding bias is folded into a
  single chroma table instead of being added per pixel. About 14.7%
  faster on a 640x360 host benchmark; the same reduction was applied to
  the hand-written m68k kernel.
- YUV->RGB24 for RTG: channel clipping is a table lookup instead of two
  compares and branches, and the m68k kernel reads all its coefficients
  through one base register. Measured on a PiStorm 600: 57 ms -> 11.7 ms
  per 640x360 frame. The half-size converter used by RTG (Half) got the
  same table.
- H.264 motion compensation for Fast/Turbo filters two samples per 32-bit
  register (luma bilinear and chroma). Turbo decode takes 16-21% fewer
  instructions on high-motion video, 5-8% on calm video.
- H.264 Turbo no longer runs the per-macroblock deblocking pass on pictures
  it has already told libavc not to filter, and the planar chroma split is
  faster. YouTube-style Baseline H.264 takes 9-13% fewer instructions.
  Output is byte-identical.
- AAC with a halved or quartered output rate (above 28 kHz, or Audio: Low)
  now decodes with a smaller IMDCT at the lower rate directly, instead of
  decoding at full rate and dropping samples: 31-47% less AAC decode work
  on a 68040 and 41-63% on a 68060, with no aliasing.
- Faster CGX downscaling for wide windows, and two-multiply chroma motion
  compensation for half-sample H.264 vectors.

## 1.3.2 - 2026-09-19

### Added

- New Extra Half-Brite (EHB) display mode for ECS/OCS systems, selectable
  alongside AGA/HAM6/HAM8/CGX in both GUIs, with an exact two-cube nearest-
  colour quantizer and its own Kalms 6-bit-depth C2P path.
- New DV (IEC 61834/SMPTE 314M) video decoder, covering both PAL 4:2:0 and
  NTSC/DVCPRO 4:1:1 camcorder footage, built on a decode-only subset of
  libdv (LGPL-2.1-or-later; see THIRD-PARTY-LICENSES.txt). Adds a Fast
  (DC-only coefficients) speed mode for roughly 1.9x faster decode on slow
  targets.
- New MPEG-1/2 Fast speed mode that skips B-picture decode entirely
  (B pictures are never referenced by later pictures in this format, so
  this cannot corrupt the I/P chain).
- The existing H.264 performance chooser in both GUIs is now a general
  Video Quality (VQ) control: Quality selects each codec's own full-quality
  mode, every other setting (Auto included) selects the fast mode for
  H.264, DV and MPEG-1/2 alike.
- CGX now gets the same native-resolution-or-downscale fullscreen policy
  P96 already had, instead of always scaling to the public screen.

### Fixed

- `iptvgui`/`ytgui` failed to launch ("invalid playback option") once the
  main controller started emitting `--dv-speed=`/`--mpeg2-speed=` in its
  playback argument string, because the browsers' own argument parser
  didn't recognise either flag yet.
- A real-hardware Guru `8000000B` (CPU exception, FPU emulator trap) on
  pressing Play, on any file, on any display mode - traced to `mrplay`
  linking `-lm` for no code that actually needed it; on this toolchain, a
  linked-but-uncalled libm/soft-float reference was enough to make the
  linker resolve an unrelated shared runtime helper to an FPU-dependent
  variant for the whole binary. `-lm` is no longer linked at all.
  GadTools's `update_file_info()` label crashing the same way while just
  formatting an integer size, from the same root cause on the GUI
  binaries, is fixed alongside it.
- Fixed P96 PIP fullscreen/geometry handling: a video-compatible private
  screen is used for fullscreen instead of the public screen, windowed
  geometry is preserved correctly when leaving fullscreen with no prior
  saved size, and per-frame geometry is no longer rebuilt unnecessarily.
- Fixed a real toolchain link failure (`EXTRAHALFBRITE` vs. the NDK's own
  `EXTRA_HALFBRITE`) and a Kalms C2P selection bug for EHB, plus a
  ReAction GUI startup issue.
- Fixed the default `CPU=68060 mrplay` build never actually linking
  MintAMP's hand-tuned polyphase asm (`ASM60_GROUPS`'s default
  `lowrate060`/`poly060` groups were missing their own source-file
  entry), so 68060 MP3/AAC decode was silently running the portable
  fallback instead of the accelerated kernel.
- Source changes for building with newer host GCC (16.2) toolchains
  (`dos.h`/`alib` compatibility).

### Performance

- H.264 explicit weighted prediction is now skipped when a slice's parsed
  weights are all trivial (the common case for High-profile encoders that
  set the capability flag but never use a non-default weight) - measured
  12-31% fewer decode instructions on affected streams, bit-exact against
  the previous output.
- Replaced EHB's 64-way brute-force colour quantizer with an exact
  two-cube nearest-colour search.
- The local-disk video queue can now grow with free RAM the same way the
  network/HLS queue already did, instead of staying fixed at 16 frames -
  fixes a real-hardware report of smooth playback for a few seconds
  followed by permanent stepping once the fixed cushion drained.

## 1.3.1 - 2026-09-15

### Added

- New `amiga/display_p96pip.c` RTG display backend built on
  Picasso96API.library's PIP (Picture-In-Picture) API. `display_open()`
  tries it first whenever P96 mode is selected: it requests a real
  hardware overlay window (`PIPT_VideoWindow`) on boards that support one
  - offloading scaling and colourspace conversion to the graphics card -
  and falls back to a software-composited PIP (`PIPT_MemoryWindow`), then
  the older direct screen-bitmap-lock P96 backend, if the board refuses.
  Confirmed working on real Voodoo3 hardware.
- P96 opens windowed by default now that the PIP backend removes the
  older backend's "must start fullscreen" restriction; `--fullscreen`/F
  still switch to fullscreen, retrying the hardware overlay on every
  toggle before falling back to software.
- New `amiga/mr_saved_options.h`: both controller GUIs now persist
  display mode, C2P, H.264 speed, audio rate/mono/no-audio, fast buffer,
  scale/lace and the Skip Frames toggle to `ENVARC:MintVID.settings` on
  every change, and restore them on the next launch. A magic value plus
  the exact `mr_play_options` size the writer was built with guards
  against a mismatched layout after an upgrade - any mismatch, or no
  file at all, falls back to today's defaults exactly as before.

### Fixed

- The YouTube-GT (GadTools) browser's Quality and Log controls changed
  the active setting correctly but never visibly updated their own label
  - they were plain `BUTTON_KIND` gadgets manually relabelled with
  `GT_SetGadgetAttrs(GTTX_Text, ...)`, which GadTools doesn't reliably
  redraw. Converted both to `CYCLE_KIND`, matching every other multi-state
  control in the codebase.
- The GadTools controller's "Copper 2x" Scale label wasn't visible - its
  gadget box was too narrow. Moved the Scale cycle onto its own row and
  widened it.
- The ReAction controller's Scale chooser wasn't reliably greying out on
  RTG (P96) displays.
- `make release` was packaging a stale root-level guide icon instead of
  the current one in `player/icons/`.
- Both controllers already auto-selected an RTG display mode when one
  was detected, but picked plain WritePixel instead of the faster P96
  overlay path - a one-off-in-intent index bug in each GUI's own default
  computation, not a hardware-detection issue. Fixed to prefer P96, then
  WritePixel, then AGA/HAM.

### Changed

- H.264 **TurboGT** is retired: its policy has been identical to
  **Turbo**'s since the mixed-degrade deblocking fix in 1.2.x forced
  every degrading H.264 mode onto the same all-or-nothing filtering
  policy, so it no longer selected anything different from Turbo. Turbo
  is now the default and TurboGT's entries are gone from both GUI
  choosers; `--h264-speed=turbogt`/`turbo-gt` remain accepted on the
  command line and in saved settings, aliased to Turbo, for anyone with
  the old name in a script.

## 1.3.0 - 2026-09-12

### Performance

- Simplify the MP2 IDCT's Q15 multiply rounding to a sign-dependent bias
  and unsigned shift, preserving half-away-from-zero results. Add rounding
  residue and full-transform equivalence tests to the audio and m68k suites.
  Playback speed has not yet been measured for this change.

- Select the indexed YUV dithering palette kernel once per conversion,
  removing repeated per-pixel mode branches while retaining the compact
  4 KB quantizer. Complete calls sampled in Copperline used about 13.6%
  fewer instructions; this is not a whole-playback timing result.
- Accumulate MP2 synthesis one output lane at a time, retaining signed
  64-bit products and the original tap order. Copperline traces confirm
  eight instructions per inner-loop tap versus twelve previously. Exact
  regression checks cover all 16 synthesis phases and run in the host audio
  and m68k suites. Real 68060 timing remains unverified; cache behavior can
  affect the benefit of the changed access order.


### Added

- The ReAction and GadTools YouTube browsers now include a Hashtags search
  type. It accepts one tag with or without a leading `#`, opens YouTube's
  dedicated `/hashtag/<tag>` page, and lists both normal video and Shorts
  renderers through the existing bounded result parser.
- The AmigaGuide manual now uses a fixed 74-column reading width with centred,
  underlined page headings instead of stretching paragraphs across the viewer
  window.
- The 1.3.0 controller pass now has a compact transport strip in both GUI
  editions, volume down/up controls, and a MintAMP-style playlist window.
  Playlists hold up to 128 video paths and support multi-select Add, Remove,
  Clear, Play, and M3U load/save. The playlist uses the same playback options
  as the main controller and does not duplicate the decoder/player process.

- Every GUI's title-bar **MintVID** menu gained a **Guide...** item, opening
  `MintVID.guide` by launching the standard `AmigaGuide` command as a
  subprocess (the same launch mechanism already used for mrplay/iptvgui/
  ytgui), alongside the existing About/Quit items - the release target
  already copies this file into each packaged build, but nothing ever
  actually opened it. `MintVID.guide` itself also gained four nodes the
  existing manual didn't have: Audio, Live streaming and networking,
  Command line (mrplay), and an explicit per-codec support list. Falls back
  to an EasyRequest telling the user where to find the plain-text file if
  the AmigaGuide command or the guide itself isn't available. An earlier
  version of this called amigaguide.library directly; it compiled and
  passed CI but did not actually open the guide on real hardware, so it was
  replaced with this subprocess approach - see CLAUDE.md.
- Both the ReAction and GadTools main controllers now remember the local
  file browser's last-used drawer (`ENVARC:MintVID.lastdir`, so it survives
  a reboot) and reopen there next time, instead of always starting fresh.
- `make check-audio` gained an MPEG-2.5 MP3 fixture (11.025 kHz stereo in AVI),
  which covers both the newly reachable Helix path and MintVID's own
  `mp3_frame_bytes()`, whose MPEG-2.5 frame-length arithmetic had never run.
- `make check-audio` gained `mr_mp2_check`, which decodes a .mpg through the
  MPEG-1 program-stream source - the path `play_mpeg1()` uses, and the only
  audio path in the player that does not go through the MintAMP adapter - and
  diffs its PCM against ffmpeg's decode of the same track. `make check-m68k`
  runs it too, where `mr_mpeg1_audio()`'s explicit little-endian output can
  actually be checked. The bar is relative rather than absolute, because
  pl_mpeg's fixed-point Layer II synthesis runs about 2% quieter than ffmpeg's
  float decode on MPEG-1 and MPEG-2 streams alike; silence, a slipped frame or
  a wrong bit-allocation table are all far outside it. The check also holds the
  `--audio-mono` and `--audio-rate=low` runs against the normal one.
- `make check` gained five H.263 conformance paths against ffmpeg, where it
  previously had none: version 1 sub-QCIF, the same bitstream remuxed into a
  3GP/QuickTime track as `s263`, version 1 with GOB headers, H.263+ with a
  custom 68x52 picture format and custom picture clock, and H.263+ with
  unrestricted motion vectors and several slices per picture. `make check-m68k`
  runs the first and fourth of those on real big-endian m68k. The four defects
  above all sat in code the suite never executed.
- Mono sound mode: `--audio-mono`, and a **Mono audio** tickbox beside **No
  audio** in both GUI editions. Paula's output has always been a single 8-bit
  channel, so this is not a change of what the machine plays - it moves the
  fold from "decode both channels, then average them per sample" to "ask the
  codec for one channel", which is where the saving is. MP3 uses MintAMP's
  `MP3SetOutputMono()`/`MP3SetMonoMSSideSkip()`, so on mid/side frames the side
  channel's Huffman decode, dequant, IMDCT and subband synthesis are skipped
  outright and the coded mid channel is used as-is (it already carries the
  1/sqrt(2) scale, so it *is* (L+R)/2). MP2 gains `plm_audio_set_mono()` in
  pl_mpeg, which runs the polyphase synthesis - the dominant cost of Layer II
  decode - once per frame instead of twice and emits channel 0. AC-3 asks
  liba52 for `A52_MONO`, which folds the channels in the frequency domain and
  so runs one IMDCT per block instead of one per channel. Helix AAC has no mono
  mode, so there the second channel is dropped after decode: the downmix and
  the decimation copy get cheaper, the decode itself does not.
- `make check-audio` gained stereo MP3, MP2 and AC-3 fixtures and checks the
  mono runs against the stereo ones: same rate and same frame count (mono
  changes channels per frame, never the timeline), single-channel buffers at
  the sink, and PCM that matches either the left channel or the (L+R)/2
  average of the stereo run - the two folds a decoder can legitimately hand
  back. The stereo fixtures are the point: with the previous mono-source
  fixtures, "kept one channel" and "kept both" look identical.

### Fixed

- The ReAction and GadTools playlist Add requesters now reopen in the last
  drawer that was visible when they closed, including after Cancel, and share
  the controller's persistent `ENVARC:MintVID.lastdir` setting.
- **Guide...** now loads the command explicitly from `C:AmigaGuide`, because
  `LoadSeg()` does not search the Shell command path. The detached child also
  receives the already-resolved absolute path to `MintVID.guide`, rather than
  an invalid process-local `PROGDIR:` path.
- MPEG-2 video in `.mpg`/MPEG-PS files stopped after the first picture while
  audio continued. At the very small resolutions useful on a classic Amiga,
  one PES packet can contain several complete pictures; the adapter only had
  two RGB return buffers and treated a third picture as corrupt input. The PS
  demuxer now feeds picture-sized chunks and the libmpeg2 adapter keeps a
  reusable FIFO for the occasional pair of display-order outputs caused by
  B-frame reordering. MPEG-2 PS samples at 50p through 360p now decode all 125
  frames of each five-second test clip.
- MPEG-1 video could drift progressively behind its MP2 audio whenever decode
  and display exceeded the frame budget. Its separate legacy player displayed
  every late picture, unlike the main player scheduler, so it could never
  recover. MPEG-1 pacing now uses pl_mpeg's frame timestamps against the played
  Paula audio clock and drops a picture only after it is more than one frame
  late, keeping sound and the pictures that are shown on the same timeline.
- MP3 at 8, 11.025 or 12 kHz decoded to silence. Below 16 kHz, Layer III is
  MPEG-2.5 - a third header version - and the vendored Helix decoder shipped
  with the 12-bit syncword, which matches only MPEG-1 and MPEG-2 frames. An
  MPEG-2.5 frame's second header byte is `0xe2`/`0xe3`, so `MP3FindSyncWord()`
  never found one and every frame was rejected: no error, no samples. Fixed in
  MintAMP (boingball/MintAMP#498, submodule bumped here) by enabling the 11-bit
  syncword the decoder's own tables were always ready for; MPEG-1 and MPEG-2
  streams decode byte-for-byte as before. This is the same shape as the MP2
  defect below, in the other of the two Layer decoders.
- `mr_audio_check` required the low-rate run's output to be exactly half the
  normal run's. The decoder divides integers, so an odd rate reports 5512 Hz
  against 11025 and the check failed on a correct decode - which is exactly the
  rate an MPEG-2.5 fixture has.
- MPEG-1 files with 16, 22.05 or 24 kHz audio played silently, and `.mpg`
  clips encoded for Paula land on exactly those rates. Below 32 kHz, Layer II
  is MPEG-2 audio (ISO/IEC 13818-3, "low sampling frequency"), and pl_mpeg's
  header decoder refused any frame that was not MPEG-1 - so `plm_get_samplerate()`
  returned 0, `mr_mpeg1_samplerate()` reported no audio track, and
  `play_mpeg1()` never opened Paula at all (it also fell back to pacing video
  on a timer rather than on the audio clock). MPEG-2 Layer II is now decoded:
  it halves the three MPEG-1 sample rates, has its own bitrate list, and uses
  one fixed bit-allocation table instead of choosing between 3-B.2a..d. The
  tables for all of that were already vendored - only the version gate kept
  them out of reach - so the fix is the gate, the index offsets into the second
  half of the rate and bitrate tables, and selecting the fixed allocation table
  for MPEG-2. MPEG-1 Layer II decodes byte-for-byte as before. This also
  reaches the general audio adapter, so MP2 at those rates now works in MPEG-TS,
  Matroska and AVI too, not just in `.mpg`.
- While in that header: a free-format Layer II frame (bitrate index 0) read
  `PLM_AUDIO_BIT_RATE[-1]`. Both the free and the forbidden index are now
  rejected before the lookup.
- `mr_decode` reports a `.mpg`'s audio track and how much of it decoded. It
  pulled video only, so "no audio" and "audio that decodes to nothing" looked
  identical in the harness - which is how the defect above stayed invisible on
  the dev host.
- H.263 files carrying an extended PTYPE (H.263+/H.263-1998) played as a black
  window: the decoder stopped at the first picture with `H.263+: unsupported
  feature extended PTYPE`. Anything `ffmpeg -c:v h263p` writes lands there,
  because that encoder signals a custom picture format for any non-standard
  size and a custom picture clock for any frame rate that is not 30000/1001 -
  a 68x52 25 fps clip needs both. The picture layer now decodes PLUSPTYPE
  (UFEP/OPPTYPE/MPPTYPE), custom picture formats and pixel aspect ratios, the
  custom picture clock and its extended temporal reference, the slice-structured
  headers of Annex K, unrestricted motion vectors (Annex D), and the rounding
  type that an encoder flip-flops between P pictures. A picture whose size
  disagrees with the container is still refused, since the frame buffers are
  sized when the decoder is opened.
- H.263 escape-coded coefficients were decoded with MPEG-4's three-form escape
  instead of the single H.263 one, so every escape consumed two bits too many
  and desynchronised the rest of the picture. The same file also mis-handled
  `INTRADC`: 255 means 1024, not "invalid", and 0 is not a synonym for 128.
  Both had gone unnoticed because no fixture had ever driven this decoder -
  `make check` only checked that the FourCCs routed to it.
- Motion vectors wrapped modulo the wrong range (+-64 rather than the +-32
  half-pel range an f_code of 1 gives), which corrupted any macroblock whose
  predictor and difference straddled the wrap. Macroblock stuffing codes
  (`MCBPC` 9-bit escape) are now skipped rather than decoded as an intra
  macroblock, and GOB headers are accepted with the zero stuffing bits that
  precede them when an encoder byte-aligns the header.
- H.263 in QuickTime/3GP (`s263`) had no decoder: the demuxer named the codec
  but the FourCC was missing from the registry, so those files stopped with
  "no decoder for this fourcc" despite the documented MOV support.
- Local playback now bounds the audio cushion by the decoded-video queue's
  time span. This prevents fast low-resolution codecs such as Cinepak from
  filling the default 16-frame queue, discarding subsequent pictures while
  buffering 2.5 seconds of audio, and presenting visible gaps. At 25 fps the
  default cushion is now 560 ms.
- AC-3 played 6 dB hot on every target, the Amiga included: `feed_ac3()` asks
  liba52 for `LEVEL(0.25)` output, which puts a full-scale sample at `1<<28`,
  but shifted it down by 12 rather than 13. Anything but quiet material spent
  its peaks clamped at the rails - distortion, not loudness. With the shift
  corrected the decoder matches ffmpeg's own decode to a worst-case 2 LSB and a
  mean of 0.50.
- The **host** build decoded AC-3 to full-scale noise. It compiled MintAMP's
  vendored Rockbox FFT - which liba52's IMDCT calls through `ff_fft_calc_c` -
  with `-DAMIGA_M68K`. MintAMP supports that define on a non-m68k host so its
  decoders exercise the same C backend the Amiga runs, but
  `decoders/wma/platform.h` also derives `ROCKBOX_BIG_ENDIAN` from it, and
  `codeclib_misc.h`'s `MULT32` - the multiply in every FFT butterfly - takes
  the high half of a 64-bit product through a union whose field order follows
  that. On a little-endian host it therefore returned the *low* half, and every
  AC-3 IMDCT came back as hash. Those two translation units now follow the
  host's real byte order (`WMA_FFT_FLAGS`). The Amiga and m68k builds define it
  truthfully and were never affected - only the test oracle was, which is why
  this went unnoticed.
- `make check-audio` had no oracle for decoded audio at all: it asserted that a
  plausible number of non-silent samples came out, which full-scale hash passes
  as readily as music. `mr_ac3_check` now decodes through the real adapter and
  compares against ffmpeg's PCM sample by sample, thinning the reference by the
  same Paula decimation ratio the decoder applies rather than resampling it. It
  fails on both defects above (worst 4249 and 37010 respectively, against a
  budget of 64). `make check-m68k` runs it too, built without the demuxer so it
  needs no container or H.264 cross-build - that run is what actually
  substantiates the endianness claim, since m68k is where the define is true.
  With AC-3 decoding correctly, mono mode's fold check no longer has to skip
  it either: liba52's `A52_MONO` output now measures within 1 LSB of the
  (L+R)/2 average of the stereo decode, as it always should have.

- H.264 Balanced, Fast and Turbo asked libavc to degrade only *some* pictures
  (`i4_degrade_pics` 1 and 3). libavc skips `ih264d_set_deblocking_parameters()`
  and `pf_compute_bs()` per macroblock on a degraded picture, but the
  per-macroblock deblocking descriptor array they fill in persists across
  pictures - so the next undegraded picture was deblocked against the previous
  pictures' stale `MB_DISABLE_FILTERING` flags, boundary strengths and QPs.
  The result was both wrong output and far more edges filtered than the
  picture contains: measured on a 320x180 CABAC stream, Fast spent 51% of the
  entire decode inside `ih264d_deblock_mb_nonmbaff()` and ran ~47% *slower*
  than Quality, which deblocks every picture properly. Every degrading mode
  now uses the all-or-nothing policy that Turbo+ and TurboGT already used.

### Improved

- Cinepak on a compatible native indexed display now decodes its reusable V1
  and V4 codebook tiles directly to the final 4-, 5- or 8-plane palette
  indices. The previous AGA path wrote a three-byte RGB framebuffer and then
  read and dithered that entire frame into a second one-byte queue buffer;
  direct indexed output removes both the RGB traffic and the per-frame dither
  loop while remaining byte-identical to it. RTG, HAM and resized modes retain
  the established RGB24 path.
- Local media files now use a 64 KiB fully-buffered stdio window instead of
  libnix's 1 KiB default, reducing the number of small AmigaDOS reads needed
  for interleaved AVI video and audio packets. Allocation failure safely keeps
  the original libc buffer.
- Both shared YUV420-to-RGB converters now walk the picture a row *pair* at a
  time. 4:2:0 gives one chroma sample per 2x2 luma quad, so the three
  chroma-derived addends are shared by four output pixels; stepping single
  rows recomputed them for the second row of every pair, doubling the chroma
  work for output that was identical either way. This applies to the portable
  C (`mr_yuv.c`, where `emit_pixel()` is now also force-inlined - GCC had been
  emitting an indirect call twice per pixel) and to the hand-written m68k
  kernel (`mr_yuv_m68k.S`), which was restructured to emit the whole quad,
  streaming row 0 through the postincrement path and reaching row 1 from the
  same pointers with the strides in `d3`/`d7`. Measured under qemu-m68k on
  352x288, the C form is 27% faster than before. Every codec that reaches the
  display through RGB24 benefits, MPEG-1 and MPEG-2 included.
- `make -f Makefile.amiga YUV_ASM=0` now builds that one converter from
  portable C while leaving every other hand-asm path enabled, so the two can
  be A/B'd on real hardware. They are bit-identical, so it only ever changes
  speed. The switch exists because the answer is genuinely open: the
  assembly was written when GCC was not inlining `emit_pixel()`, which is no
  longer true, and under qemu-m68k the C now measures about 23% faster - but
  qemu costs instructions rather than cycles and models neither the 68030's
  memory system nor its lack of branch prediction, which is most of what that
  kernel is tuned around.
- MPEG-1 keeps pl_mpeg's own colour converter rather than moving to the shared
  one like every other codec. Moving it was tried and measured worse: GCC
  strength-reduces pl_mpeg's constant multiplies into shift/add chains, so
  both are multiply-free and both step 2x2 quads, but on 352x288 under
  qemu-m68k pl_mpeg's costs 649ms/300 iterations against the shared
  converter's 821ms with the assembly active, and its output is marginally
  closer to the ffmpeg reference too. `core/mr_mpeg1.c` now records that,
  including the condition under which the switch becomes worth making.
- AGA HAM playback of H.264 can now convert straight from the decoder's
  YUV420P planes to HAM pixel bytes (`core/mr_yuv_ham.c`), where previously
  HAM was the one display mode still materialising a full-resolution RGB24
  frame per picture. Hold-and-modify resets at every scanline start, so the
  greedy encoder fuses with the YUV->RGB pass exactly as the ordered dither
  already does for the indexed modes, and the HAM bytes it produces are
  chunky bytes reaching the screen through the same C2P and blit as palette
  indices.

  This is enabled for the exact vertical-downscale geometry only - the
  640x360-into-a-640x180-non-laced-screen shape an AGA fit normally produces -
  and that restriction is a measured result rather than a structural limit.
  Removing the RGB24 intermediate is worth less than it looks, because the
  three-stage path's YUV->RGB stage is hand-written m68k assembly and the
  fused encoder is portable C: at 1:1 the two are a wash, swinging either way
  by more with a change of inlining than the fusion itself is worth. What
  does not depend on out-coding that assembly is converting fewer samples,
  and on a vertical downscale the old path converted every source row to RGB
  before throwing half of them away. Measured under qemu-m68k on a 640x360
  HAM8 frame, the whole conversion drops 45%, consistently across every code
  layout tried. The other HAM geometries stay on the proven three-stage path;
  a hand-written assembly fused encoder, as `mr_yuv_dither_m68k.S` already is
  for the indexed modes, is what would open them up.
- `tests/mr_yuv_ham_check.c` checks the fused encoder sample-for-sample
  against the real `mr_yuv420_to_rgb24()` -> `mr_scale_resize_rgb24()` ->
  `mr_ham_encode()` composition, for HAM6 and HAM8 across seven geometries,
  padded and unpadded plane strides, and random and extreme content. It runs
  in both `make check` and `make check-m68k`, the latter comparing against
  the accelerated assembly pipeline on real big-endian m68k.
- The inter-prediction half of libavc's degrade control was dead code:
  `i4_degrade_type` bits 2 and 3 ("faster"/"fastest inter prediction filters")
  set `ps_dec->i4_mv_frac_mask`, and nothing in the vendored decoder reads that
  field - `ih264d_form_mb_part_info_*()` extracts the fractional motion vector
  with a hardcoded `& 0x3`. Fast, Turbo, Turbo+ and TurboGT were therefore only
  ever getting the deblocking half of what they requested. MintVID now supplies
  the missing filters itself, in `vendor/libavc_port/ih264_mc_degrade.c`,
  selected the same way the rest of the port swaps in m68k assembly - by
  rewriting `apf_inter_pred_luma[]` / `pf_inter_pred_chroma`, with the vendored
  submodule untouched. Fast and below now interpolate quarter-pel luma
  bilinearly instead of with the separable six-tap filter.
- Chroma motion compensation - previously the single hottest function in an
  H.264 decode at 21% of executed instructions - now takes exact shortcuts when
  `dx` or `dy` is zero. Substituting into spec equation (8-266) collapses those
  cases to a block copy or a two-tap average with no rounding difference, and
  the `CLIP_U8` can never fire, so this is bit-identical and applies to every
  speed mode including Quality. Chroma inherits the luma motion vector, so the
  zero-motion background most streams are largely made of takes the copy path.
- Measured on a 320x180 High Profile CABAC stream, cross-built for m68k and run
  under qemu-m68k with the hand-written assembly active: Quality -7%
  (bit-identical output), Balanced -30%, Fast -52%, Turbo -48%, TurboGT -8%.
  At 640x360 the same modes are -9%, -29%, -56%, -54% and -11%.
- `tests/mr_h264_mc_degrade_check.c` checks the exact filter set sample-for-
  sample against Ittiam's reference for every `dx`/`dy` and block geometry, and
  the bilinear set against a direct transcription of its documented formula.
  It runs in both `make check` and `make check-m68k`, the latter covering the
  unaligned longword loads the packed paths make on real big-endian m68k.

### Changed

- Turbo and TurboGT are now the same setting. TurboGT previously differed only
  by disabling deblocking on keyframes as well, and every mode from Balanced
  down now does that unconditionally - see the fix above. The obvious
  replacement lever, truncating motion vectors to whole samples so prediction
  becomes a block copy, was implemented and measured at 3-4% for a 17 dB PSNR
  loss (23.1 dB against bilinear's 40.5 dB, and 17.8 dB on low-detail content),
  so it is not shipped. TurboGT remains selectable everywhere it was - GUI
  choosers, `--h264-speed=turbogt`, saved settings - and is both faster and
  cleaner than the TurboGT of 1.2.0.
- Balanced now means "in-loop deblocking off, motion compensation exact",
  and Fast means "Balanced plus bilinear interpolation". Both descriptions are
  what the modes actually do; the previous per-picture wording described a
  policy the decoder was not carrying out.

## 1.2.0 - 2026-09-05

### Improved

- H.264 m68k inverse-quantisation, inverse-transform and reconstruction hot
  loops inline their tiny coefficient/pixel helpers, removing up to 64
  `BSR`/`RTS` pairs from an 8x8 block while retaining bit-exact truncation,
  rounding and clipping.
- The 68060 H.264 luma deblocking path replaces unpredictable sign branches
  with an exact branchless absolute-difference sequence. The existing compact
  implementation remains selected for 68030 and 68040 builds.
- MintVID now enables MintAMP's CPU-aware AAC Huffman, dequantisation, stereo
  and IMDCT helpers by default. The 68030/040 builds use hardware full-result
  multiplication; the 68060 uses a bit-exact partial-product implementation
  and avoids software emulation of register-pair `MULS.L`.
- H.263, MPEG-2, MPEG-4 Part 2, Microsoft MP42/DIV2, WMV1 and WMV2 now share
  MintVID's validated YUV420-to-RGB converter. Amiga builds consequently use
  the existing hand-written m68k output loop rather than six scalar,
  multiply-heavy private implementations.
- CI exercises one million random and edge-case 68060 AAC multiply pairs and
  retains host plus big-endian m68k codec conformance coverage.
- Release metadata, Aminet text, AmigaGuide and licence index are refreshed
  for 1.2.0.

### Real-hardware validation

- Stereo AAC/AAC+ playback was confirmed clean through MintAMP on a real
  68060, and the same embedded AAC path remained stable alongside H.264 in
  MintVID.
- On the tested A1200 68060 with AGA/HAM8, the lowest-resolution BBC One HLS
  stream approached real time with audio. Turbo+ maintained continuous audio
  with keyframe/slideshow video when full decoding could not keep pace.
- These results do not promise real-time H.264 at higher resolutions or on
  every accelerator; CPU clock, memory, stream profile and display mode remain
  significant.

### Compatibility

- Use the release matching a real 68030, 68040 or 68060. The 030/040 AAC
  full-result multiply path is deliberately not suitable for a real 68060,
  where that instruction form is software-emulated. PiStorm/Emu68 continues
  to use MintVID040.
- `AACASM=0` remains available for portable-C A/B and troubleshooting builds.

## 1.1.1 - 2026-09-03

### Added

- Native WMV1 / Windows Media Video 7 decoding for AVI files, including the
  codec's selectable run/level, DC and motion-vector VLC tables, coded-block
  prediction and adaptive escape coding.
- Native WMV2 / Windows Media Video 8 decoding for AVI files, including its
  extension header, bitplane skip coding, adaptive motion prediction, MSPEL,
  adaptive block transforms and in-loop deblocking.
- WMV1 and WMV2 decoder coverage in the portable and big-endian m68k/QEMU
  conformance suites against ffmpeg-generated reference output.

### Fixed

- Live HLS ESC/Stop shutdown is stabilised by restoring the released 1.0.0
  single-next-segment lookahead policy. This removes the aggressive three-
  segment scheduling introduced late in 1.1.0 while retaining the hard worker
  join/no-abandon shutdown protection, preventing the `MintVID HLS fetch`
  `#80000004` worker failure seen on real A1200/WinUAE testing.
- H.264 Turbo+ now applies TurboGT's all-picture degradation (disabling
  I-frame deblocking) to the keyframes it still fully decodes, instead of
  keeping them at Fast's non-key-only degrade policy. Turbo+ skips every P-
  and B-frame, so the keyframe decode is the one blocking call left between
  displayed frames; on a slow CPU (reported on a stock 66 MHz 68060 A1200)
  that call could run long enough to drain Paula's hardware buffer with no
  audio service in between, heard as a laggy half-rate echo. Shortening the
  keyframe decode keeps audio fed through it.

### Improved

- The shared GUI About requester now calls out local/HLS/IPTV/YouTube playback
  and the WMV7/WMV8 additions alongside the existing MPEG/H.264 codec family.
- Release metadata, Aminet text and licence index are refreshed for 1.1.1.

### Compatibility notes

- WMV1's low-bitrate spatial intra/inter prediction mode is deliberately
  rejected rather than decoded approximately.
- WMV2 IntraX8 (J-frame) coding is not supported and is likewise rejected
  cleanly. Normal WMV2 I/P streams remain supported.
- The HLS worker still contains the newer lifecycle hardening from 1.1.0; only
  the number of future compressed segments actively hinted by HLS is returned
  to one for release stability.

## 1.1.0 - 2026-09-02

### Added

- Separate **TurboGT** H.264 performance mode. TurboGT keeps Turbo's B-frame
  skip policy and P-frame reference chain, but applies the strongest practical
  libavc degradation policy to every decoded picture.
- CPU-aware Kalms C2P selection: the 68030 release keeps the 030 kernel, while
  the 68040 and 68060 releases use Kalms' kernel designed for those CPUs.
- Fused Kalms 2x2 scaling and C2P for eligible eight-plane display geometry.
- Direct H.264 YUV420P-to-indexed input for the fused Kalms 2x2 path, avoiding
  both the RGB24 intermediate and a separate RGB-to-indexed pass.
- Direct six-plane Kalms HAM6 output in the 68040 and 68060 releases.
- AmigaOS `$VER:` identities for every shipped executable.

### Changed defaults

- TurboGT is now the default H.264 policy in the GUIs and for bare `mrplay`
  Auto mode. Explicit Quality, Balanced, Fast, Turbo, and Turbo+ choices remain
  available.
- CPU-matched Kalms conversion is now the default AGA/HAM C2P path. Unsupported
  geometry or bitmap layouts still fall back safely to `WritePixelArray8`;
  RTG playback ignores the C2P setting.

### Improved

- H.264 decoding now uses libavc shared display buffers, decoding luma directly
  into the display picture and avoiding one full-frame luma copy per output.
- Kalms conversion now processes only dirty row bands instead of converting
  the entire persistent chunky frame for every update.
- Kalms input buffers are explicitly 16-byte aligned.
- ReAction and GadTools GUIs expose the supported Kalms paths consistently;
  040/060 builds permit AGA, HAM8, and HAM6, while 030 correctly excludes the
  040-only HAM6 kernel.
- `--time` identifies the active implementation as `kalms-030`, `kalms-040`,
  `kalms-2x2`, or `kalms-ham6`.
- YouTube requests for 720p/1080p/Best continue searching other clients after
  an early 360p-only response, retaining 360p as a final fallback.
- General AGA H.264 upscaling reuses each repeated source pixel's YUV-to-RGB
  result while retaining destination-specific dithering; 256-to-640 fitting
  now performs 256 colour conversions per row instead of 640.
- Live HLS playback can buffer several compressed segments ahead instead of
  only one. This provides substantially more network-jitter margin per byte
  than storing the same duration as decoded RGB frames.
- Network playback grows its decoded-frame queue from available RAM while
  retaining the existing safety limits for large frames or tight systems.
- H.264 frames already more than one frame period late can skip their expensive
  RGB conversion/display output while still decoding reference state, allowing
  demux and audio work to catch up.
- Live resync now aims to return about 2.5 seconds behind the live edge, trading
  a little latency for useful margin against the next segment-fetch stall.
- Paula hardware requests grow from 100 ms to 200 ms per buffer, and the audio
  rescue entry, target, and time budget are retuned to match.
- The P96 RTG backend's direct-lock fast path now covers 16-bit RGB565 and
  32-bit ARGB as well as 24-bit BGR, and tries depths in 16/24/32 preference
  order when opening its private screen.
- The CGX RTG backend gains an equivalent direct-lock fast path for its own
  private fullscreen screen through cybergraphics.library, including genuine
  CyberGraphX-only boards without Picasso96API.library.

### Fixed

- P96 fullscreen mode selection now prefers a screen with the video's aspect
  ratio before the smallest spare area, so 854x480 no longer selects a 4:3
  1024x768 scanout when a 16:9 1280x720 mode is available.
- P96 presentation now rebuilds its fitted rectangle from live decoded-frame
  dimensions when an HLS segment changes size, preventing stale metadata from
  stretching a 16:9 frame to 4:3.
- ESC/Stop now joins the in-process HLS fetch worker before `mrplay` exits,
  preventing the worker from continuing in an unloaded code segment and
  raising an `#80000004` illegal-instruction alert. Pending lookahead is no
  longer promoted during shutdown.
- AmiSSL shutdown no longer calls both `CleanupAmiSSL()` and `CloseAmiSSL()`
  for a session opened with `AmiSSL_InitAmiSSL=TRUE`, avoiding duplicate TLS
  cleanup when the HLS worker exits.

### Compatibility

- The public feature set remains available in the 68030, 68040, and 68060
  release drawers; performance-specific assembly is selected at build time.
- Both new RTG direct-lock paths fail closed onto the existing
  `WritePixelArray` path for any unrecognised screen format or geometry
  (windowed mode, or a shared Workbench screen), never onto garbled output.
- Turbo+ remains available for last-resort keyframe-only playback, but TurboGT
  is the normal aggressive setting because it preserves the P-frame chain.

## 1.0.0 - 2026-08-23

- Initial public MintVID release.
