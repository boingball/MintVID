# MintVID portable core - host build (for development & codec validation).
# The Amiga build uses a separate toolchain (vbcc / bebbo-gcc); this Makefile
# only proves the portable core on the dev host.

CC      ?= cc
CFLAGS  ?= -O2 -Wall -Wextra -std=c99 -g
.DEFAULT_GOAL := all
include vendor/libavc_port/libavc.mk
LIBMPEG2_ROOT = vendor/libmpeg2
LIBMPEG2_FLAGS = -I$(LIBMPEG2_ROOT) -I$(LIBMPEG2_ROOT)/include \
                 -I$(LIBMPEG2_ROOT)/libmpeg2
LIBMPEG2_SRC = $(LIBMPEG2_ROOT)/libmpeg2/alloc.c \
               $(LIBMPEG2_ROOT)/libmpeg2/cpu_accel.c \
               $(LIBMPEG2_ROOT)/libmpeg2/cpu_state.c \
               $(LIBMPEG2_ROOT)/libmpeg2/decode.c \
               $(LIBMPEG2_ROOT)/libmpeg2/header.c \
               $(LIBMPEG2_ROOT)/libmpeg2/idct.c \
               $(LIBMPEG2_ROOT)/libmpeg2/motion_comp.c \
               $(LIBMPEG2_ROOT)/libmpeg2/motion_comp_swar.c \
               $(LIBMPEG2_ROOT)/libmpeg2/slice.c
# -Wno-unused-but-set-parameter: vendored libavc leaves a handful of output
# pointer parameters (e.g. ih264d_cabac_parse_8x8block's pi2_coeff_block)
# incremented but never dereferenced in the caller-visible frame - dead
# arithmetic on a local pointer copy, not a correctness bug (the real
# coefficient writes happen elsewhere), confirmed by reading the vendored
# source rather than assumed. GCC 16 warns on this; not touching vendor/
# libavc or its mechanically-mirrored vendor/libavc_port/*.c files to
# silence a compiler-version-specific warning on dead code that isn't ours.
CFLAGS  += -DMR_HAVE_H264 $(LIBAVC_FLAGS) $(LIBAVC_GCC_FLAGS) \
           $(LIBMPEG2_FLAGS) \
           -Wno-unused-parameter -Wno-unused-variable -Wno-unused-function \
           -Wno-unused-but-set-variable -Wno-unused-but-set-parameter \
           -Wno-sign-compare \
           -Wno-implicit-fallthrough -Wno-maybe-uninitialized -Wno-type-limits
CORE     = core/mr_codec.c core/mr_source.c core/mr_http.c core/mr_hls.c \
           core/mr_youtube.c core/mr_twitch.c \
           core/mr_avc.c core/mr_demux.c core/mr_latm.c core/mr_mkv.c core/mr_avi.c core/mr_mov.c \
           core/mr_ts.c core/mr_fmp4.c core/mr_dash.c core/mr_ps.c \
           core/mr_raw_mjpeg.c core/mr_raw_mpeg4.c \
           core/mr_cinepak.c core/mr_dither.c core/mr_ham.c core/mr_ham_m68k.S core/mr_scale.c \
           core/mr_c2p.c core/mr_mjpeg.c core/picojpeg.c core/mr_mpeg1.c \
           core/mr_mpeg2.c $(LIBMPEG2_SRC) \
           core/mr_mpeg4.c core/mr_msmpeg4v2.c core/mr_wmv.c core/mr_wmv2.c core/mr_h263.c core/mr_h264.c \
           core/mr_msvideo1.c core/mr_rle.c \
           core/mr_rawvideo.c core/mr_yuv.c core/mr_yuv_m68k.S \
           core/mr_dv.c $(LIBDV_SRC) \
           $(LIBAVC_SRC)
LIBDV_ROOT = vendor/libdv
LIBDV_SRC = $(LIBDV_ROOT)/dv.c $(LIBDV_ROOT)/parse.c $(LIBDV_ROOT)/place.c \
            $(LIBDV_ROOT)/weighting.c $(LIBDV_ROOT)/quant.c \
            $(LIBDV_ROOT)/idct_248.c $(LIBDV_ROOT)/dct.c \
            $(LIBDV_ROOT)/bitstream.c $(LIBDV_ROOT)/vlc.c \
            $(LIBDV_ROOT)/audio.c $(LIBDV_ROOT)/YV12.c $(LIBDV_ROOT)/YUY2.c
TESTSRC  = tests/mr_decode.c
MINTAMP_ROOT ?= vendor/MintAMP
MINTAMP_MP3 = $(MINTAMP_ROOT)/mp3dec.c $(MINTAMP_ROOT)/mp3tabs.c \
              $(wildcard $(MINTAMP_ROOT)/real/*.c)
MINTAMP_AAC_ALL = $(wildcard $(MINTAMP_ROOT)/decoders/aac/*.c)
MINTAMP_AAC = $(filter-out $(wildcard $(MINTAMP_ROOT)/decoders/aac/sbr*.c), \
                           $(MINTAMP_AAC_ALL))
MINTAMP_INCLUDES = -I$(MINTAMP_ROOT)/pub -I$(MINTAMP_ROOT)/real \
                   -I$(MINTAMP_ROOT)/decoders/aac \
                   -I$(MINTAMP_ROOT)/decoders/aac-arduino-shim
# AAC_ENABLE_DECIM: Helix's reduced-size IMDCT (AACSetOutputDecimation), used
# by audio/mr_audio_decode.c whenever it decimates AAC output.
MINTAMP_FLAGS = -DAMIGA_M68K -DMR_HOST_BUILD -DARDUINO -DESP8266 -DAAC_ENABLE_DECIM \
                $(MINTAMP_INCLUDES)
# The same flags without -DAMIGA_M68K, for MintAMP's vendored Rockbox FFT.
# MintAMP supports building its decoders with AMIGA_M68K on a non-m68k host to
# exercise the same C backend the Amiga runs, but decoders/wma/platform.h keys
# ROCKBOX_BIG_ENDIAN off that same define - and codeclib_misc.h's MULT32, the
# multiply in every FFT butterfly, takes the high half of a 64-bit product
# through a union whose field order follows it. Claiming big-endian on this
# little-endian host makes MULT32 return the *low* half, which turns liba52's
# IMDCT (it calls ff_fft_calc_c) into noise: AC-3 decoded to full-scale hash
# here for as long as the fixture existed, while the real Amiga build - where
# the define is true - decoded correctly. So these two units follow the host's
# actual byte order. Verified both ways in tests/mr_ac3_check.c.
WMA_FFT_FLAGS = -DMR_HOST_BUILD -DARDUINO -DESP8266 $(MINTAMP_INCLUDES)
LIBA52_ROOT = vendor/liba52
LIBA52_FLAGS = -I$(LIBA52_ROOT)
LIBA52_SRC = $(LIBA52_ROOT)/bit_allocate.c $(LIBA52_ROOT)/bitstream.c \
             $(LIBA52_ROOT)/downmix.c $(LIBA52_ROOT)/imdct.c \
             $(LIBA52_ROOT)/parse.c
# Built separately, with WMA_FFT_FLAGS - see the note there.
HOSTOBJ = .hostobj
WMA_FFT_OBJ = $(HOSTOBJ)/fft-ffmpeg.o $(HOSTOBJ)/mdct_lookup.o
HEADERS  = core/mr_codec.h core/mr_source.h core/mr_http.h core/mr_hls.h \
           core/mr_youtube.h \
           core/mr_demux.h core/mr_latm.h core/mr_mkv.h core/mr_avi.h core/mr_mov.h \
           core/mr_ts.h core/mr_ps.h \
           core/mr_raw_mjpeg.h core/mr_raw_mpeg4.h \
           core/mr_dither.h core/mr_ham.h core/mr_scale.h core/mr_c2p.h \
           core/mr_mpeg1.h core/mr_mpeg2.h \
           core/mr_mpeg4.h core/mr_mpeg4_tables.inc \
           core/mr_msmpeg4v2.h core/mr_wmv.h core/mr_wmv_tables.inc \
           core/mr_wmv2.h core/mr_wmv2_tables.inc \
           core/mr_h263.h core/mr_h264.h core/mr_types.h
HEADERS  += core/mr_msvideo1.h core/mr_rle.h
HEADERS  += core/mr_rawvideo.h core/mr_yuv.h
HEADERS  += core/mr_dv.h
HEADERS  += amiga/mintvid_version.h

all: mr_decode

mr_decode: $(TESTSRC) $(CORE) $(HEADERS) | check-libavc
	$(CC) $(CFLAGS) -o $@ $(TESTSRC) $(CORE) -lm

# Optional host HTTPS build used by the local TLS integration test. The Amiga
# build uses AmiSSL instead; this only validates the shared HTTP/TLS parser and
# response lifecycle on the development host.
mr_decode_ssl: $(TESTSRC) $(CORE) $(HEADERS) | check-libavc
	$(CC) $(CFLAGS) -DMR_HTTP_HAVE_OPENSSL \
	    -o $@ $(TESTSRC) $(CORE) -lm -lssl -lcrypto

mr_scale_check: tests/mr_scale_check.c core/mr_scale.c core/mr_scale.h \
                core/mr_types.h
	$(CC) $(CFLAGS) -o $@ tests/mr_scale_check.c core/mr_scale.c

mr_yuv_check: tests/mr_yuv_check.c core/mr_yuv.c core/mr_yuv.h
	$(CC) $(CFLAGS) -o $@ tests/mr_yuv_check.c core/mr_yuv.c

mr_rgb565_check: tests/mr_rgb565_check.c core/mr_yuv.c core/mr_yuv.h \
                 core/mr_scale.c core/mr_scale.h
	$(CC) $(CFLAGS) -o $@ tests/mr_rgb565_check.c core/mr_yuv.c core/mr_scale.c

mr_c2p_check: tests/mr_c2p_check.c core/mr_c2p.c core/mr_c2p.h \
              core/mr_types.h
	$(CC) $(CFLAGS) -o $@ tests/mr_c2p_check.c core/mr_c2p.c

mr_ham_check: tests/mr_ham_check.c core/mr_ham.c core/mr_ham.h core/mr_types.h
	$(CC) $(CFLAGS) -o $@ tests/mr_ham_check.c core/mr_ham.c core/mr_ham_m68k.S

mr_dither_check: tests/mr_dither_check.c core/mr_dither.c core/mr_dither.h \
                 core/mr_types.h
	$(CC) $(CFLAGS) -o $@ tests/mr_dither_check.c core/mr_dither.c

mr_yuv_dither_check: tests/mr_yuv_dither_check.c core/mr_yuv_dither.c \
                     core/mr_yuv_dither.h core/mr_yuv.c core/mr_yuv.h \
                     core/mr_scale.c core/mr_scale.h core/mr_dither.c \
                     core/mr_dither.h core/mr_types.h
	$(CC) $(CFLAGS) -o $@ tests/mr_yuv_dither_check.c core/mr_yuv_dither.c \
	    core/mr_yuv.c core/mr_scale.c core/mr_dither.c

mr_yuv_planar_queue_check: tests/mr_yuv_planar_queue_check.c \
                          core/mr_yuv_dither.c core/mr_yuv_dither.h \
                          core/mr_yuv_planar_queue.c core/mr_yuv_planar_queue.h \
                          core/mr_c2p.c core/mr_c2p.h core/mr_yuv.c \
                          core/mr_scale.c core/mr_dither.c
	$(CC) $(CFLAGS) -o $@ tests/mr_yuv_planar_queue_check.c \
	    core/mr_yuv_dither.c core/mr_yuv_planar_queue.c core/mr_c2p.c \
	    core/mr_yuv.c core/mr_scale.c core/mr_dither.c

mr_yuv_ham_check: tests/mr_yuv_ham_check.c core/mr_yuv_ham.c \
                  core/mr_yuv_ham.h core/mr_yuv.c core/mr_yuv.h \
                  core/mr_scale.c core/mr_scale.h core/mr_ham.c \
                  core/mr_ham.h core/mr_types.h
	$(CC) $(CFLAGS) -o $@ tests/mr_yuv_ham_check.c core/mr_yuv_ham.c \
	    core/mr_yuv.c core/mr_scale.c core/mr_ham.c core/mr_ham_m68k.S

mr_mpeg1_probe_check: tests/mr_mpeg1_probe_check.c core/mr_mpeg1.c \
                      core/mr_mpeg1.h core/pl_mpeg.h core/mr_types.h
	$(CC) $(CFLAGS) -o $@ tests/mr_mpeg1_probe_check.c core/mr_mpeg1.c

mr_mpeg1_timing_check: tests/mr_mpeg1_timing_check.c core/mr_mpeg1.c \
                       core/mr_mpeg1.h core/pl_mpeg.h core/mr_types.h
	$(CC) $(CFLAGS) -o $@ tests/mr_mpeg1_timing_check.c core/mr_mpeg1.c

mr_mpeg2_yuv_check: tests/mr_mpeg2_yuv_check.c core/mr_mpeg2.c core/mr_ps.c \
                    core/mr_yuv.c core/mr_mpeg2.h core/mr_ps.h core/mr_yuv.h \
                    core/mr_codec.h core/mr_types.h
	$(CC) $(CFLAGS) -o $@ tests/mr_mpeg2_yuv_check.c core/mr_mpeg2.c \
	    core/mr_ps.c core/mr_yuv.c $(LIBMPEG2_SRC)

mr_mpeg2_mc_check: tests/mr_mpeg2_mc_check.c \
                   $(LIBMPEG2_ROOT)/libmpeg2/motion_comp.c \
                   $(LIBMPEG2_ROOT)/libmpeg2/motion_comp_swar.c
	$(CC) $(CFLAGS) -o $@ tests/mr_mpeg2_mc_check.c \
	    $(LIBMPEG2_ROOT)/libmpeg2/motion_comp.c \
	    $(LIBMPEG2_ROOT)/libmpeg2/motion_comp_swar.c

mr_mpeg2_idct_check: tests/mr_mpeg2_idct_check.c tests/mr_mpeg2_idct_reference.h \
                     $(LIBMPEG2_ROOT)/libmpeg2/idct.c
	$(CC) $(CFLAGS) -o $@ tests/mr_mpeg2_idct_check.c \
	    $(LIBMPEG2_ROOT)/libmpeg2/idct.c

mr_mpeg2_bskip_check: tests/mr_mpeg2_bskip_check.c $(CORE) $(HEADERS) | check-libavc
	$(CC) $(CFLAGS) -o $@ tests/mr_mpeg2_bskip_check.c $(CORE) -lm

mr_h264_smoosh_check: tests/mr_h264_smoosh_check.c $(CORE) $(HEADERS) | check-libavc
	$(CC) $(CFLAGS) -o $@ tests/mr_h264_smoosh_check.c $(CORE) -lm

mr_mjpeg_yuv_check: tests/mr_mjpeg_yuv_check.c $(CORE) $(HEADERS) | check-libavc
	$(CC) $(CFLAGS) -o $@ tests/mr_mjpeg_yuv_check.c $(CORE) -lm

mr_ps_check: tests/mr_ps_check.c core/mr_ps.c core/mr_ps.h \
             core/mr_demux.h core/mr_types.h
	$(CC) $(CFLAGS) -o $@ tests/mr_ps_check.c core/mr_ps.c

mr_ps_pts_check: tests/mr_ps_pts_check.c core/mr_ps.c core/mr_ps.h \
             core/mr_demux.h core/mr_types.h
	$(CC) $(CFLAGS) -o $@ tests/mr_ps_pts_check.c core/mr_ps.c

mr_ts_mp2_check: tests/mr_ts_mp2_check.c core/mr_ts.c core/mr_ts.h \
                 core/mr_latm.c core/mr_latm.h
	$(CC) $(CFLAGS) -o $@ tests/mr_ts_mp2_check.c core/mr_ts.c core/mr_latm.c

mr_ts_video_pes_check: tests/mr_ts_video_pes_check.c core/mr_ts.c core/mr_ts.h \
                       core/mr_latm.c core/mr_latm.h
	$(CC) $(CFLAGS) -o $@ tests/mr_ts_video_pes_check.c core/mr_ts.c core/mr_latm.c

mr_mkv_check: tests/mr_mkv_check.c core/mr_mkv.c core/mr_mkv.h
	$(CC) $(CFLAGS) -o $@ tests/mr_mkv_check.c core/mr_mkv.c

mr_mkv_seek_check: tests/mr_mkv_seek_check.c core/mr_mkv.c core/mr_mkv.h
	$(CC) $(CFLAGS) -o $@ tests/mr_mkv_seek_check.c core/mr_mkv.c

mr_mov_seek_check: tests/mr_mov_seek_check.c core/mr_mov.c core/mr_mov.h \
                   core/mr_rawvideo.c core/mr_demux.h core/mr_types.h
	$(CC) $(CFLAGS) -o $@ tests/mr_mov_seek_check.c core/mr_mov.c core/mr_rawvideo.c

mr_audio_check: tests/mr_audio_check.c audio/mr_audio_decode.c audio/mr_pcm.c \
                audio/mr_audio_decode.h $(CORE) $(WMA_FFT_OBJ)
	@test -f $(MINTAMP_ROOT)/pub/mp3dec.h -a \
	      -f $(MINTAMP_ROOT)/decoders/aac/aacdec.h || { \
	  echo "ERROR: initialise the MintAMP submodule first:"; \
	  echo "  git submodule update --init --recursive"; exit 1; }
	$(CC) $(CFLAGS) $(MINTAMP_FLAGS) $(LIBA52_FLAGS) -o $@ \
	    tests/mr_audio_check.c audio/mr_audio_decode.c audio/mr_pcm.c $(CORE) \
	    $(MINTAMP_MP3) $(MINTAMP_AAC) $(LIBA52_SRC) $(WMA_FFT_OBJ) -lm
mr_audio_check: | check-libavc

$(HOSTOBJ)/%.o: $(MINTAMP_ROOT)/decoders/wma/%.c
	@mkdir -p $(HOSTOBJ)
	$(CC) $(CFLAGS) $(WMA_FFT_FLAGS) $(LIBA52_FLAGS) -c -o $@ $<

# Decoded AC-3 against an ffmpeg reference. mr_audio_check only ever counted
# non-silent samples, which full-scale hash passes as easily as music.
mr_ac3_check: tests/mr_ac3_check.c audio/mr_audio_decode.c audio/mr_pcm.c \
              audio/mr_audio_decode.h $(CORE) $(WMA_FFT_OBJ)
	$(CC) $(CFLAGS) $(MINTAMP_FLAGS) $(LIBA52_FLAGS) -o $@ \
	    tests/mr_ac3_check.c audio/mr_audio_decode.c audio/mr_pcm.c $(CORE) \
	    $(MINTAMP_MP3) $(MINTAMP_AAC) $(LIBA52_SRC) $(WMA_FFT_OBJ) -lm
mr_ac3_check: | check-libavc

# AAC output decimation (Helix's reduced-size IMDCT) against ffmpeg's decode,
# ideally resampled. Raw ADTS in, so no demuxer is exercised.
mr_aac_decim_check: tests/mr_aac_decim_check.c audio/mr_audio_decode.c \
                    audio/mr_pcm.c audio/mr_audio_decode.h $(CORE) $(WMA_FFT_OBJ)
	$(CC) $(CFLAGS) $(MINTAMP_FLAGS) $(LIBA52_FLAGS) -o $@ \
	    tests/mr_aac_decim_check.c audio/mr_audio_decode.c audio/mr_pcm.c \
	    $(CORE) $(MINTAMP_MP3) $(MINTAMP_AAC) $(LIBA52_SRC) $(WMA_FFT_OBJ) -lm
mr_aac_decim_check: | check-libavc

# AAC mono (Helix skips the right channel's TNS and IMDCT): the mono decode
# must equal the left channel of the stereo one, bit for bit.
mr_aac_mono_check: tests/mr_aac_mono_check.c audio/mr_audio_decode.c \
                   audio/mr_pcm.c audio/mr_audio_decode.h $(CORE) $(WMA_FFT_OBJ)
	$(CC) $(CFLAGS) $(MINTAMP_FLAGS) $(LIBA52_FLAGS) -o $@ \
	    tests/mr_aac_mono_check.c audio/mr_audio_decode.c audio/mr_pcm.c \
	    $(CORE) $(MINTAMP_MP3) $(MINTAMP_AAC) $(LIBA52_SRC) $(WMA_FFT_OBJ) -lm
mr_aac_mono_check: | check-libavc

# Exact window-synthesis comparison across every circular-buffer phase.
mr_mp2_idct_check: tests/mr_mp2_idct_check.c tests/mr_mp2_idct_reference.h core/pl_mpeg.h
	$(CC) $(CFLAGS) -o $@ tests/mr_mp2_idct_check.c

mr_mp2_synth16_check: tests/mr_mp2_synth16_check.c core/pl_mpeg.h
	$(CC) $(CFLAGS) -o $@ tests/mr_mp2_synth16_check.c -lm

mr_mp2_synth_check: tests/mr_mp2_synth_check.c core/pl_mpeg.h
	$(CC) $(CFLAGS) -o $@ tests/mr_mp2_synth_check.c

# amiga/audio_paula.c's session-invariant-divisor multiply/divide helpers -
# portable and host-testable even though their caller isn't.
mr_muldiv64_check: tests/mr_muldiv64_check.c core/mr_muldiv64.h
	$(CC) $(CFLAGS) -o $@ tests/mr_muldiv64_check.c

# vendor/libavc's "macroblock x/y from a linear address" call sites
# (ih264d_parse_slice.c, ih264d_thread_compute_bs.c,
# ih264d_thread_parse_decode.c) - portable and host-testable even though
# the m68k-safety concern the helper exists for is 68060-only.
mr_ih264_divmod_check: tests/mr_ih264_divmod_check.c vendor/libavc_port/ih264_m68k_divmod.h
	$(CC) $(CFLAGS) -Ivendor/libavc/common -o $@ tests/mr_ih264_divmod_check.c

# Decoded MP2 from a .mpg against an ffmpeg reference. The MPEG-1 program
# stream source has its own audio path (pl_mpeg, not the MintAMP adapter), so
# it needs its own oracle; nothing else in the suite reaches it.
mr_mp2_check: tests/mr_mp2_check.c core/mr_mpeg1.c core/mr_mpeg1.h \
              core/pl_mpeg.h core/mr_types.h
	$(CC) $(CFLAGS) -o $@ tests/mr_mp2_check.c core/mr_mpeg1.c

# Proves MR_PL_MPEG_SKIP_AUDIO_TIME (pl_mpeg.h's plm_audio_decode() dead
# per-frame time bookkeeping skip) changes nothing mr_mpeg1.c actually hands
# back: same source built with and without the flag, both decoding the same
# fixture through the real mr_mpeg1_next()/mr_mpeg1_audio() alternation, and
# diffed byte for byte.
mr_mpeg1_audio_time_check_base: tests/mr_mpeg1_audio_time_check.c core/mr_mpeg1.c \
              core/mr_mpeg1.h core/pl_mpeg.h core/mr_types.h
	$(CC) $(CFLAGS) -o $@ tests/mr_mpeg1_audio_time_check.c core/mr_mpeg1.c

mr_mpeg1_audio_time_check_skip: tests/mr_mpeg1_audio_time_check.c core/mr_mpeg1.c \
              core/mr_mpeg1.h core/pl_mpeg.h core/mr_types.h
	$(CC) $(CFLAGS) -DMR_PL_MPEG_SKIP_AUDIO_TIME=1 \
	    -o $@ tests/mr_mpeg1_audio_time_check.c core/mr_mpeg1.c

# Proves plm_audio_set_decim()'s Fast MP2 mode (pl_mpeg.h) is bit-exact:
# decoding at decim=2/4 must match decoding at decim=1 and keeping every
# Nth sample, for every frame, stereo and mono alike. Needs mr_demux (not
# just mr_mpeg1.c) to pull a real MP2 elementary stream out of an existing
# TS fixture, so this links the full $(CORE) like mr_decode does.
mr_mpeg1_decim_check: tests/mr_mpeg1_decim_check.c $(CORE) $(HEADERS) | check-libavc
	$(CC) $(CFLAGS) -o $@ tests/mr_mpeg1_decim_check.c $(CORE) -lm

# Focused synthetic counterpart: plm_audio_synth_window_decim() against
# plm_audio_synth_window() directly, no real bitstream or mr_demux involved -
# see the file header for why this is a distinct check from the one above.
mr_mpeg1_decim_synth_check: tests/mr_mpeg1_decim_synth_check.c core/pl_mpeg.h
	$(CC) $(CFLAGS) -o $@ tests/mr_mpeg1_decim_synth_check.c

mr_mpeg1_audio_time_check: mr_mpeg1_audio_time_check_base mr_mpeg1_audio_time_check_skip
	test -f tests/assets/test_mpeg1_mp2.mpg || sh tests/gen_audio_assets.sh
	./mr_mpeg1_audio_time_check_base tests/assets/test_mpeg1_mp2.mpg \
	    > mr_mpeg1_audio_time_check_base.out
	./mr_mpeg1_audio_time_check_skip tests/assets/test_mpeg1_mp2.mpg \
	    > mr_mpeg1_audio_time_check_skip.out
	diff -u mr_mpeg1_audio_time_check_base.out mr_mpeg1_audio_time_check_skip.out
	@echo "mr_mpeg1 audio-time bookkeeping skip: identical output with/without MR_PL_MPEG_SKIP_AUDIO_TIME"

check-libavc:
	@test -f $(LIBAVC_ROOT)/decoder/ih264d.h || { \
	  echo "ERROR: initialise the libavc submodule first:"; \
	  echo "  git submodule update --init --recursive"; exit 1; }

# OpenAmiSSLTags(AmiSSL_InitAmiSSL=TRUE) makes CloseAmiSSL responsible for
# its implicit cleanup. A direct CleanupAmiSSL call before it is a double
# cleanup and has caused an illegal-instruction crash in the HLS worker.
check-amissl-lifecycle:
	@! grep -Eq '^[[:space:]]*CleanupAmiSSL[[:space:]]*[(]' core/mr_http.c || { \
	  echo "ERROR: mr_http must not call CleanupAmiSSL directly;"; \
	  echo "       CloseAmiSSL performs it for AmiSSL_InitAmiSSL=TRUE"; exit 1; }

# The HLS worker executes inside mrplay's own code segment. A bounded
# "leak and continue" path lets main() unload that segment beneath the live
# task and turns a slow stop into an #80000004 illegal-instruction alert.
check-hls-fetch-scheduling:
	python3 tests/check_hls_fetch_scheduling.py

check-audio-only-diagnostics:
	python3 tests/check_audio_only_diagnostics.py

check-hls-worker-lifecycle: check-hls-fetch-scheduling check-audio-only-diagnostics
	@! grep -Eq 'HLS_FETCH_STOP_BOUND_MS|hls_fetch_wait_busy_bounded|g_poisoned|hls_fetch_leaked' \
	    amiga/hls_fetch.c amiga/hls_fetch.h amiga/mrplay.c || { \
	  echo "ERROR: HLS worker teardown must not retain an abandon path"; exit 1; }
	@grep -q 'static void hls_fetch_wait_busy_forever' amiga/hls_fetch.c || { \
	  echo "ERROR: HLS worker teardown must join the in-process worker"; exit 1; }
	@grep -q 'if (g_stopping || g_busy || g_prefetch_blocked) return;' amiga/hls_fetch.c || { \
	  echo "ERROR: HLS shutdown must suppress queued lookahead promotion"; exit 1; }

# Run the Cinepak conformance check against ffmpeg's own decoder output, for
# both the AVI and MOV containers. Regenerates reference PPMs if not present.
mr_legacy_video_check: tests/mr_legacy_video_check.c \
                       core/mr_msvideo1.c core/mr_rle.c core/mr_dither.c
	$(CC) $(CFLAGS) -o $@ $^

mr_cinepak_indexed_check: tests/mr_cinepak_indexed_check.c \
                          core/mr_avi.c core/mr_rawvideo.c \
                          core/mr_cinepak.c core/mr_dither.c
	$(CC) $(CFLAGS) -o $@ $^

mr_msvideo1_indexed_check: tests/mr_msvideo1_indexed_check.c \
                           core/mr_avi.c core/mr_rawvideo.c \
                           core/mr_msvideo1.c core/mr_dither.c
	$(CC) $(CFLAGS) -o $@ $^

mr_codec_registry_check: tests/mr_codec_registry_check.c core/mr_codec.c \
                         core/mr_mpeg4.c core/mr_msmpeg4v2.c \
                         core/mr_h263.c core/mr_yuv.c core/mr_rle.c
	$(CC) $(CFLAGS) -o $@ $^

mr_avc_check: tests/mr_avc_check.c core/mr_avc.c core/mr_avc.h core/mr_mov.c \
              core/mr_rawvideo.c core/mr_mkv.c core/mr_ts.c core/mr_latm.c
	$(CC) $(CFLAGS) -o $@ tests/mr_avc_check.c core/mr_avc.c core/mr_mov.c \
	    core/mr_rawvideo.c core/mr_mkv.c core/mr_ts.c core/mr_latm.c

mr_hwdec_check: tests/mr_hwdec_check.c core/mr_hwdec.c core/mr_hwdec.h \
                core/mr_avc.c core/mr_codec.c
	$(CC) $(CFLAGS) -o $@ tests/mr_hwdec_check.c core/mr_hwdec.c \
	    core/mr_avc.c core/mr_codec.c

# The registry as the Amiga player builds it with a hardware decoder, against
# fake descriptors (the real one is Amiga-only).
mr_codec_fallback_check: tests/mr_codec_fallback_check.c core/mr_codec.c
	$(CC) $(CFLAGS) -DMR_HAVE_VIDEOCORE -o $@ $^

mr_rawvideo_check: tests/mr_rawvideo_check.c core/mr_rawvideo.c
	$(CC) $(CFLAGS) -o $@ $^

mr_pcm_u8_check: tests/mr_pcm_u8_check.c audio/mr_pcm.c audio/mr_pcm.h \
                 core/mr_demux.h
	$(CC) $(CFLAGS) -o $@ tests/mr_pcm_u8_check.c audio/mr_pcm.c

mr_audio_rate_check: tests/mr_audio_rate_check.c amiga/mr_audio_rate.h
	$(CC) $(CFLAGS) -o $@ tests/mr_audio_rate_check.c

mr_aspect_check: tests/mr_aspect_check.c amiga/mr_aspect.h
	$(CC) $(CFLAGS) -o $@ tests/mr_aspect_check.c

mr_media_clock_check: tests/mr_media_clock_check.c core/mr_media_clock.c \
                      core/mr_media_clock.h
	$(CC) $(CFLAGS) -o $@ tests/mr_media_clock_check.c core/mr_media_clock.c

mr_video_budget_check: tests/mr_video_budget_check.c core/mr_video_budget.h
	$(CC) $(CFLAGS) -o $@ tests/mr_video_budget_check.c

mr_micro_rescue_check: tests/mr_micro_rescue_check.c core/mr_micro_rescue.h
	$(CC) $(CFLAGS) -o $@ tests/mr_micro_rescue_check.c

mr_h264_m68k_check: tests/mr_h264_m68k_check.c \
                     vendor/libavc_port/ih264_m68k_optim.c \
                     vendor/libavc_port/ih264_m68k_optim.h \
                     vendor/libavc_port/ih264_m68k_interp.S \
                     vendor/libavc_port/ih264_m68k_deblk.S \
                     vendor/libavc_port/ih264_m68k_cabac.S \
                     vendor/libavc_port/ih264_m68k_chroma_mc.S \
                     vendor/libavc_port/ih264_m68k_weighted_pred.S \
                     vendor/libavc_port/ih264_m68k_mvpred.S \
                     vendor/libavc_port/ih264_m68k_iquant_itrans_recon.S \
                     vendor/libavc_port/ih264_m68k_intra_pred.S
	$(CC) $(CFLAGS) -o $@ tests/mr_h264_m68k_check.c \
	    vendor/libavc_port/ih264_m68k_optim.c \
	    vendor/libavc_port/ih264_m68k_interp.S \
	    vendor/libavc_port/ih264_m68k_deblk.S \
	    vendor/libavc_port/ih264_m68k_cabac.S \
	    vendor/libavc_port/ih264_m68k_chroma_mc.S \
	    vendor/libavc_port/ih264_m68k_weighted_pred.S \
	    vendor/libavc_port/ih264_m68k_mvpred.S \
	    vendor/libavc_port/ih264_m68k_iquant_itrans_recon.S \
	    vendor/libavc_port/ih264_m68k_intra_pred.S

mr_h264_cabac_coeff_check: tests/mr_h264_cabac_coeff_check.c $(LIBAVC_SRC)
	$(CC) $(CFLAGS) -o $@ tests/mr_h264_cabac_coeff_check.c $(LIBAVC_SRC)

mr_h264_mvpred_dispatch_check: tests/mr_h264_mvpred_dispatch_check.c $(LIBAVC_SRC)
	$(CC) $(CFLAGS) -o $@ tests/mr_h264_mvpred_dispatch_check.c $(LIBAVC_SRC)

mr_h264_mc_degrade_check: tests/mr_h264_mc_degrade_check.c $(LIBAVC_SRC)
	$(CC) $(CFLAGS) -o $@ tests/mr_h264_mc_degrade_check.c $(LIBAVC_SRC)

mr_h264_recon8x8_check: tests/mr_h264_recon8x8_check.c $(LIBAVC_SRC)
	$(CC) $(CFLAGS) -o $@ tests/mr_h264_recon8x8_check.c $(LIBAVC_SRC)

mr_h264_intra8x8_check: tests/mr_h264_intra8x8_check.c $(LIBAVC_SRC)
	$(CC) $(CFLAGS) -o $@ tests/mr_h264_intra8x8_check.c $(LIBAVC_SRC)

mr_h264_intra_chroma_check: tests/mr_h264_intra_chroma_check.c $(LIBAVC_SRC)
	$(CC) $(CFLAGS) -o $@ tests/mr_h264_intra_chroma_check.c $(LIBAVC_SRC)

mr_iptv_check: tests/mr_iptv_check.c iptv/mr_iptv.c iptv/mr_iptv_json.c \
               iptv/mr_iptv_m3u.c iptv/mr_iptv_streaming.c iptv/mr_iptv.h \
               core/mr_play_options.c core/mr_play_options.h core/mr_text.h
	$(CC) $(CFLAGS) -o $@ tests/mr_iptv_check.c iptv/mr_iptv.c \
	    iptv/mr_iptv_json.c iptv/mr_iptv_m3u.c iptv/mr_iptv_streaming.c \
	    core/mr_play_options.c

# Needs the MintAMP submodule, for its LodePNG.
mr_emotes_check: tests/mr_emotes_check.c core/mr_emotes.c core/mr_emotes.h core/mr_lodepng.c
	$(CC) $(CFLAGS) -D_GNU_SOURCE -o $@ tests/mr_emotes_check.c core/mr_emotes.c core/mr_lodepng.c

mr_twitch_chat_check: tests/mr_twitch_chat_check.c core/mr_twitch_chat.c core/mr_twitch_chat.h
	$(CC) $(CFLAGS) -o $@ tests/mr_twitch_chat_check.c core/mr_twitch_chat.c

mr_twitch_check: tests/mr_twitch_check.c core/mr_twitch.c core/mr_twitch.h core/mr_http.c \
                 core/mr_source.c core/mr_hls.c core/mr_youtube.c
	$(CC) $(CFLAGS) -o $@ tests/mr_twitch_check.c core/mr_twitch.c core/mr_youtube.c \
	    core/mr_http.c core/mr_source.c core/mr_hls.c

mr_youtube_check: tests/mr_youtube_check.c core/mr_youtube.c core/mr_twitch.c core/mr_http.c \
                  core/mr_source.c core/mr_hls.c core/mr_youtube.h
	$(CC) $(CFLAGS) -o $@ tests/mr_youtube_check.c core/mr_youtube.c core/mr_twitch.c \
	    core/mr_http.c core/mr_source.c core/mr_hls.c

mr_bench_parse_check: tests/mr_bench_parse_check.c amiga/mr_bench_parse.h
	$(CC) $(CFLAGS) -o $@ tests/mr_bench_parse_check.c

mr_hls_override_check: tests/mr_hls_override_check.c core/mr_hls.c \
                       core/mr_http.c core/mr_source.c core/mr_youtube.c core/mr_twitch.c
	$(CC) $(CFLAGS) -o $@ tests/mr_hls_override_check.c core/mr_hls.c \
	    core/mr_http.c core/mr_source.c core/mr_youtube.c core/mr_twitch.c

mr_source_buffer_check: tests/mr_source_buffer_check.c core/mr_source.c \
                        core/mr_http.c core/mr_hls.c core/mr_youtube.c core/mr_twitch.c
	$(CC) $(CFLAGS) -o $@ tests/mr_source_buffer_check.c core/mr_source.c \
	    core/mr_http.c core/mr_hls.c core/mr_youtube.c core/mr_twitch.c

mr_youtube_search_check: tests/mr_youtube_search_check.c \
                         youtube/mr_youtube_search.c \
                         youtube/mr_youtube_search.h core/mr_text.h
	$(CC) $(CFLAGS) -o $@ tests/mr_youtube_search_check.c \
	    youtube/mr_youtube_search.c

check: check-amissl-lifecycle check-hls-worker-lifecycle mr_decode mr_codec_registry_check mr_codec_fallback_check mr_avc_check mr_hwdec_check mr_scale_check mr_yuv_check mr_rgb565_check mr_c2p_check mr_ham_check mr_dither_check mr_yuv_dither_check mr_yuv_planar_queue_check mr_yuv_ham_check mr_mpeg1_probe_check mr_mpeg1_timing_check mr_mpeg1_audio_time_check mr_mpeg2_yuv_check mr_mpeg2_mc_check mr_mpeg2_idct_check mr_mpeg2_bskip_check mr_h264_smoosh_check mr_mjpeg_yuv_check mr_ps_check mr_ps_pts_check mr_ts_mp2_check mr_ts_video_pes_check mr_mkv_check mr_mkv_seek_check mr_mov_seek_check mr_legacy_video_check mr_cinepak_indexed_check mr_msvideo1_indexed_check mr_rawvideo_check mr_pcm_u8_check mr_audio_rate_check mr_aspect_check mr_media_clock_check mr_micro_rescue_check mr_video_budget_check mr_muldiv64_check mr_ih264_divmod_check mr_h264_m68k_check mr_h264_mc_degrade_check mr_iptv_check mr_youtube_check mr_twitch_check mr_twitch_chat_check mr_youtube_search_check mr_hls_override_check mr_source_buffer_check mr_bench_parse_check
	./mr_source_buffer_check
	./mr_youtube_search_check
	./mr_youtube_check
	./mr_twitch_check
	./mr_twitch_chat_check
	./mr_hls_override_check
	./mr_bench_parse_check
	./mr_iptv_check
	./mr_codec_registry_check
	./mr_codec_fallback_check
	./mr_avc_check
	./mr_hwdec_check
	@mkdir -p tests/assets/ref_annexb
	@for f in test_h264_high.mp4 test_h264_gop.mp4 test_h264_aac.mkv; do \
	    test tests/assets/ref_annexb/$$f.h264 -nt tests/assets/$$f || \
	    ffmpeg -v error -i tests/assets/$$f -c:v copy -bsf:v h264_mp4toannexb \
	        -f h264 -y tests/assets/ref_annexb/$$f.h264 || exit 1; \
	    ./mr_avc_check tests/assets/$$f tests/assets/ref_annexb/$$f.h264 || exit 1; \
	done
	./mr_avc_check tests/assets/test_h264_aac.ts -
	./mr_pcm_u8_check
	./mr_audio_rate_check
	./mr_aspect_check
	./mr_media_clock_check
	./mr_micro_rescue_check
	./mr_video_budget_check
	./mr_muldiv64_check
	./mr_ih264_divmod_check
	./mr_h264_m68k_check
	./mr_h264_mc_degrade_check
	./mr_decode ../testfiles/mov+cinepak+pcm_s8++grosspnt.mov 2>&1 \
	    | grep -F "audio: PCM S8 mono 11025 Hz (twos)"
	./mr_rawvideo_check
	./mr_legacy_video_check
	./mr_scale_check
	./mr_rgb565_check
	./mr_c2p_check
	./mr_ham_check
	./mr_dither_check
	./mr_yuv_dither_check
	./mr_yuv_planar_queue_check
	./mr_yuv_ham_check
	./mr_mpeg1_probe_check
	./mr_mpeg1_timing_check tests/assets/test_mpeg1.mpg
	./mr_mpeg2_yuv_check tests/assets/test_mpeg1_odd.mpg 134 100
	./mr_mpeg2_mc_check
	./mr_mpeg2_idct_check
	./mr_ps_check
	./mr_ps_pts_check tests/assets/test_mpeg1_odd.mpg 540000 40000
	./mr_ps_pts_check tests/assets/test_mpeg1_mp2.mpg 540000 40000 518188
	./mr_ps_pts_check tests/assets/test_mpeg1.mpg 540000 40000
	./mr_ts_mp2_check
	./mr_ts_video_pes_check
	@test -d tests/assets/ref_cinepak && test -d tests/assets/ref_mov \
	    && test -d tests/assets/ref_cinepak_strips \
	    && test -d tests/assets/ref_msvideo1 \
	    && test -d tests/assets/ref_msvideo1_pal8 \
	    && test -d tests/assets/ref_msrle \
	    && test -d tests/assets/ref_dv_pal && test -d tests/assets/ref_dv_ntsc \
	    && test -d tests/assets/ref_mjpeg && test -d tests/assets/ref_raw_mjpeg \
	    && test -d tests/assets/ref_mpeg1 \
	    && test -d tests/assets/ref_mp4v_intra && test -d tests/assets/ref_mp4v_sp \
	    && test -d tests/assets/ref_mp42 && test -f tests/assets/test_div2.avi \
	    && test -d tests/assets/ref_wmv1 && test -d tests/assets/ref_wmv1_q20 \
	    && test -d tests/assets/ref_wmv2 && test -d tests/assets/ref_wmv2_q20 \
	    && test -d tests/assets/ref_h264_high \
	    && test -f tests/assets/test_h264_aac.ts \
	    && test -f tests/assets/test_h264_aac.m2ts \
	    && test -f tests/assets/test_h264_latm.ts \
	    && test -f tests/assets/test_h264_ac3.ts \
	    && test -f tests/assets/test_h264_aac.mkv \
	    && test -f tests/assets/test_h264_seek_nocues.mkv \
	    && test -f tests/assets/test_mpeg2.ts \
	    && test -d tests/assets/ref_mpeg2_ts \
	    && test -d tests/assets/ref_opendivx_legacy \
	    && test -d tests/assets/ref_mp4v_qpel && test -d tests/assets/ref_mp4v_b \
	    && test -d tests/assets/ref_raw_mpeg4 \
	    && test -d tests/assets/ref_h263 && test -d tests/assets/ref_h263_gob \
	    && test -d tests/assets/ref_h263p && test -d tests/assets/ref_h263p_umv \
	    && test -f tests/assets/test_h263.3gp \
	    || sh tests/gen_assets.sh
	./mr_mkv_check tests/assets/test_h264_aac.mkv
	@echo "[MKV seek]"
	./mr_mkv_seek_check tests/assets/test_h264_seek.mkv
	./mr_mkv_seek_check tests/assets/test_h264_seek_nocues.mkv
	./mr_mkv_seek_check tests/assets/test_h264_aac.mkv
	@echo "[Cinepak AVI]"
	./mr_decode tests/assets/test_cinepak.avi --check tests/assets/ref_cinepak
	./mr_cinepak_indexed_check tests/assets/test_cinepak.avi
	@echo "[Cinepak AVI, multi-strip]"
	./mr_decode tests/assets/test_cinepak_strips.avi \
	    --check tests/assets/ref_cinepak_strips
	./mr_cinepak_indexed_check tests/assets/test_cinepak_strips.avi
	@echo "[Microsoft Video 1]"
	./mr_decode tests/assets/test_msvideo1.avi --check tests/assets/ref_msvideo1
	./mr_msvideo1_indexed_check tests/assets/test_msvideo1.avi
	./mr_decode tests/assets/test_msvideo1_pal8.avi \
	    --check tests/assets/ref_msvideo1_pal8
	./mr_msvideo1_indexed_check tests/assets/test_msvideo1_pal8.avi
	@echo "[Microsoft RLE]"
	./mr_decode tests/assets/test_msrle.avi --check tests/assets/ref_msrle
	@echo "[DV/PAL 4:2:0]"
	./mr_decode tests/assets/test_dv_pal.avi --check tests/assets/ref_dv_pal
	@echo "[DV/NTSC 4:1:1]"
	./mr_decode tests/assets/test_dv_ntsc.avi --check tests/assets/ref_dv_ntsc
	@echo "[DV speed-mode separation]"
	./mr_decode tests/assets/test_dv_pal.avi --dv-speed=fast \
	    | grep -F "decoded 25 frames"
	./mr_decode tests/assets/test_dv_ntsc.avi --dv-speed=fast \
	    | grep -F "decoded 30 frames"
	@echo "[Cinepak MOV]"
	./mr_decode tests/assets/test_cinepak.mov --check tests/assets/ref_mov
	@echo "[MOV seek]"
	./mr_mov_seek_check tests/assets/test_cinepak.mov
	@echo "[MJPEG AVI]"
	./mr_decode tests/assets/test_mjpeg.avi --check tests/assets/ref_mjpeg
	@echo "[raw MJPEG]"
	./mr_decode tests/assets/test_raw_mjpeg.mjpeg --check tests/assets/ref_raw_mjpeg
	@echo "[MPEG-1 PS]"
	./mr_decode tests/assets/test_mpeg1.mpg --check tests/assets/ref_mpeg1
	@echo "[MPEG-4 Part 2 intra]"
	./mr_decode tests/assets/test_mp4v_intra.avi --check tests/assets/ref_mp4v_intra
	@echo "[MPEG-4 Part 2 Simple Profile]"
	./mr_decode tests/assets/test_mp4v_sp.avi --check tests/assets/ref_mp4v_sp
	@echo "[Microsoft MPEG-4 v2 / MP42]"
	./mr_decode tests/assets/test_mp42.avi --check tests/assets/ref_mp42
	@echo "[Microsoft MPEG-4 v2 / DIV2]"
	./mr_decode tests/assets/test_div2.avi --check tests/assets/ref_mp42
	@echo "[WMV1 / WMV7 qscale 4]"
	./mr_decode tests/assets/test_wmv1.avi --check tests/assets/ref_wmv1
	@echo "[WMV1 / WMV7 qscale 20]"
	./mr_decode tests/assets/test_wmv1_q20.avi --check tests/assets/ref_wmv1_q20
	@echo "[WMV2 / WMV8 qscale 4, loop filter on]"
	./mr_decode tests/assets/test_wmv2.avi --check tests/assets/ref_wmv2
	@echo "[WMV2 / WMV8 qscale 20, loop filter on]"
	./mr_decode tests/assets/test_wmv2_q20.avi --check tests/assets/ref_wmv2_q20
	@echo "[H.264 High Profile avc1 + B-frames]"
	./mr_decode tests/assets/test_h264_high.mp4 --check tests/assets/ref_h264_high
	@echo "[H.264 borrowed YUV display-buffer lifecycle]"
	./mr_decode tests/assets/test_h264_high.mp4 --h264-yuv \
	    | grep -F "decoded 24 frames"
	@echo "[H.264 speed-mode separation]"
	./mr_decode tests/assets/test_h264_high.mp4 --h264-speed=turbo \
	    | grep -F "decoded 17 frames"
	./mr_decode tests/assets/test_h264_high.mp4 --h264-speed=turbo+ \
	    | grep -F "decoded 2 frames"
	./mr_decode tests/assets/test_h264_high.mp4 --h264-speed=turbogt \
	    | grep -F "decoded 17 frames"
	@echo "[MPEG-TS: H.264 High Profile + ADTS AAC]"
	./mr_decode tests/assets/test_h264_aac.ts --check tests/assets/ref_h264_high
	@echo "[M2TS: H.264 High Profile + ADTS AAC]"
	./mr_decode tests/assets/test_h264_aac.m2ts --check tests/assets/ref_h264_high
	@echo "[MPEG-TS: H.264 High Profile + LATM AAC]"
	./mr_decode tests/assets/test_h264_latm.ts --check tests/assets/ref_h264_high
	@echo "[MPEG-TS: H.264 High Profile + AC-3]"
	./mr_decode tests/assets/test_h264_ac3.ts --check tests/assets/ref_h264_high
	@echo "[Matroska: H.264 High Profile + AAC]"
	./mr_decode tests/assets/test_h264_aac.mkv --check tests/assets/ref_h264_high
	@echo "[MPEG-TS: MPEG-2 Main Profile + B-frames]"
	./mr_decode tests/assets/test_mpeg2.ts --check tests/assets/ref_mpeg2_ts
	@echo "[MPEG-2 B-frame skip (mr_mpeg2_set_speed_mode Fast)]"
	./mr_mpeg2_bskip_check
	./mr_h264_smoosh_check
	./mr_mjpeg_yuv_check
	@echo "[MPEG-4 Part 2 legacy OpenDivX AVI]"
	./mr_decode tests/assets/test_opendivx_legacy.avi --check tests/assets/ref_opendivx_legacy
	@echo "[MPEG-4 Part 2 quarter-pel]"
	./mr_decode tests/assets/test_mp4v_qpel.avi --check tests/assets/ref_mp4v_qpel
	@echo "[MPEG-4 Part 2 B-VOPs]"
	./mr_decode tests/assets/test_mp4v_b.avi --check tests/assets/ref_mp4v_b
	@echo "[raw MPEG-4 Part 2]"
	./mr_decode tests/assets/test_raw_mpeg4.m4v --check tests/assets/ref_raw_mpeg4
	@echo "[H.263 version 1 sub-QCIF]"
	./mr_decode tests/assets/test_h263.avi --check tests/assets/ref_h263
	@echo "[H.263 version 1 in 3GP/QuickTime, 's263']"
	./mr_decode tests/assets/test_h263.3gp --check tests/assets/ref_h263
	@echo "[H.263 version 1 with GOB headers]"
	./mr_decode tests/assets/test_h263_gob.avi --check tests/assets/ref_h263_gob
	@echo "[H.263+ custom picture format, custom clock, slice structured]"
	./mr_decode tests/assets/test_h263p.avi --check tests/assets/ref_h263p
	@echo "[H.263+ unrestricted motion vectors]"
	./mr_decode tests/assets/test_h263p_umv.avi --check tests/assets/ref_h263p_umv

check-audio: mr_emotes_check mr_audio_check mr_ac3_check mr_aac_decim_check mr_aac_mono_check mr_mp2_check mr_mp2_synth_check mr_mp2_synth16_check mr_mp2_idct_check mr_mpeg1_decim_check mr_mpeg1_decim_synth_check
	@test -f tests/assets/test_mp3.avi -a -f tests/assets/test_aac.mp4 \
	    -a -f tests/assets/test_mp3_stereo.avi \
	    -a -f tests/assets/test_mpeg1_mp2.mpg \
	    -a -f tests/assets/ref_mpeg1_mp2.raw \
	    -a -f tests/assets/test_mp3_mpeg25.avi \
	    -a -f tests/assets/test_mp2_stereo.ts \
	    -a -f tests/assets/test_ac3_stereo.mkv \
	    || sh tests/gen_audio_assets.sh
	@test -f tests/assets/test_h264_aac.ts \
	    -a -f tests/assets/test_h264_latm.ts \
	    -a -f tests/assets/test_h264_ac3.mkv \
	    -a -f tests/assets/test_h264_ac3.ts || sh tests/gen_assets.sh
	./mr_emotes_check
	./mr_audio_check tests/assets/test_mp3.avi mp3
	./mr_audio_check tests/assets/test_aac.mp4 aac
	./mr_audio_check tests/assets/test_h264_aac.ts aac
	./mr_audio_check tests/assets/test_h264_latm.ts latm
	./mr_audio_check tests/assets/test_h264_ac3.mkv ac3
	./mr_audio_check tests/assets/test_h264_ac3.ts ac3
	./mr_audio_check tests/assets/test_mp3_stereo.avi mp3
	./mr_audio_check tests/assets/test_mp3_mpeg25.avi mp3
	./mr_audio_check tests/assets/test_mp2_stereo.ts mp2
	./mr_audio_check tests/assets/test_ac3_stereo.mkv ac3
	@test -f tests/assets/ref_ac3_mkv.raw -a -f tests/assets/ref_ac3_ts.raw \
	    -a -f tests/assets/ref_ac3_stereo.raw || sh tests/gen_audio_assets.sh
	./mr_ac3_check tests/assets/test_h264_ac3.mkv tests/assets/ref_ac3_mkv.raw \
	    32000 1
	./mr_ac3_check tests/assets/test_h264_ac3.ts tests/assets/ref_ac3_ts.raw \
	    32000 1
	./mr_ac3_check tests/assets/test_ac3_stereo.mkv \
	    tests/assets/ref_ac3_stereo.raw 44100 2
	@test -f tests/assets/test_aac_decim.aac \
	    -a -f tests/assets/ref_aac_decim.raw || sh tests/gen_audio_assets.sh
	./mr_aac_decim_check tests/assets/test_aac_decim.aac \
	    tests/assets/ref_aac_decim.raw
	./mr_aac_mono_check tests/assets/test_aac_pns.aac 44100 \
	    tests/assets/test_aac_decim.aac 48000
	./mr_mp2_synth_check
	./mr_mp2_idct_check
	./mr_mp2_check tests/assets/test_mpeg1_mp2.mpg \
	    tests/assets/ref_mpeg1_mp2.raw 22050 1
	./mr_mp2_synth16_check tests/assets/test_mpeg1_mp2.mpg 8
	./mr_mpeg1_decim_check tests/assets/test_mp2_stereo.ts
	./mr_mpeg1_decim_synth_check

check-http: mr_decode mr_youtube_check mr_source_buffer_check mr_http_lost_check
	@test -d tests/assets/ref_mpeg2_ts \
	    && test -d tests/assets/ref_h264_high \
	    && test -d tests/assets/ref_mp42 \
	    || sh tests/gen_assets.sh
	sh tests/run_http_check.sh ./mr_decode http
	python3 tests/check_http_range_keep.py ./mr_decode
	python3 tests/check_http_lost.py ./mr_http_lost_check ./mr_decode
	$(MAKE) mr_dash_check mr_dash_check_mrberry
	python3 tests/check_dash_pair.py ./mr_dash_check ./mr_dash_check_mrberry

# The demuxers with separate video and sound streams, MintVID's own and
# mrberry's (its core files over ours, as pistorm/mrberry/build.sh does).
DASH_CHECK_CORE = mr_demux.c mr_mkv.c mr_mov.c mr_fmp4.c mr_dash.c mr_ts.c \
                  mr_ps.c mr_avi.c mr_raw_mjpeg.c mr_raw_mpeg4.c mr_source.c \
                  mr_latm.c mr_mpeg4.c mr_rawvideo.c mr_yuv.c mr_avc.c \
                  mr_http.c mr_hls.c mr_youtube.c mr_twitch.c
DASH_CHECK_CC = $(CC) -O1 -std=gnu99 -Wall -Wextra -Wno-unused-parameter \
                -Wno-unused-function -Wno-sign-compare

mr_dash_check: tests/mr_dash_check.c $(addprefix core/,$(DASH_CHECK_CORE)) $(HEADERS)
	$(DASH_CHECK_CC) -Icore -o $@ tests/mr_dash_check.c \
	    $(addprefix core/,$(DASH_CHECK_CORE)) -lm

mr_http_lost_check: tests/mr_http_lost_check.c core/mr_http.c core/mr_source.c \
                    core/mr_hls.c core/mr_youtube.c core/mr_twitch.c
	$(CC) $(CFLAGS) -o $@ tests/mr_http_lost_check.c core/mr_http.c core/mr_source.c \
	    core/mr_hls.c core/mr_youtube.c core/mr_twitch.c

mr_dash_check_mrberry: tests/mr_dash_check.c $(addprefix core/,$(DASH_CHECK_CORE)) \
                       $(HEADERS) $(wildcard ../pistorm/mrberry/core/*)
	rm -rf build/dash_check_mrberry
	mkdir -p build/dash_check_mrberry/core
	cp core/* build/dash_check_mrberry/core/
	cp ../pistorm/mrberry/core/* build/dash_check_mrberry/core/
	$(DASH_CHECK_CC) -Ibuild/dash_check_mrberry/core -o $@ tests/mr_dash_check.c \
	    $(addprefix build/dash_check_mrberry/core/,$(DASH_CHECK_CORE)) -lm

mr_http_resume_check: tests/mr_http_resume_check.c $(CORE) $(HEADERS) | check-libavc
	$(CC) $(CFLAGS) -DMR_HTTP_HAVE_OPENSSL \
	    -o $@ tests/mr_http_resume_check.c $(CORE) -lm -lssl -lcrypto

mr_http_keep_check: tests/mr_http_keep_check.c $(CORE) $(HEADERS) | check-libavc
	$(CC) $(CFLAGS) -DMR_HTTP_HAVE_OPENSSL \
	    -o $@ tests/mr_http_keep_check.c $(CORE) -lm -lssl -lcrypto

check-http-tls-cache:
	python3 tests/check_http_tls_cache.py

check-https: check-http-tls-cache mr_decode_ssl mr_http_resume_check mr_http_keep_check
	@test -d tests/assets/ref_mpeg2_ts \
	    && test -d tests/assets/ref_h264_high \
	    && test -d tests/assets/ref_mp42 \
	    || sh tests/gen_assets.sh
	sh tests/run_http_check.sh ./mr_decode_ssl https
	python3 tests/check_http_keep.py ./mr_http_keep_check
	python3 tests/check_http_keep.py ./mr_http_keep_check https

# Re-runs the H.264/Cinepak/MPEG-4/MP42 conformance checks and the m68k leaf-
# primitive/YUV checks built for a real m68k target (big-endian, 68030 strict-
# alignment rules) and executed under qemu-m68k, instead of this host's own
# x86-64 CPU. Not the AmigaOS toolchain this project doesn't have on the dev
# host (see CLAUDE.md) - m68k-linux-gnu targets Linux/m68k, so it can't build
# mrplay.c - but it exercises the same CORE + libavc C on real m68k
# instructions, which the plain host build cannot: an endianness or alignment
# bug in a demuxer or in vendor/libavc_port/ih264_m68k_optim.c can pass every
# host check and still be wrong on the hardware this all ships to.
# Requires: apt-get install gcc-m68k-linux-gnu binutils-m68k-linux-gnu qemu-user
check-m68k:
	sh tests/run_m68k_check.sh

clean:
	rm -f mr_decode mr_decode_ssl mr_http_resume_check mr_audio_check mr_scale_check mr_yuv_check mr_rgb565_check mr_c2p_check mr_ham_check \
	      mr_ac3_check mr_aac_decim_check mr_aac_mono_check mr_mp2_synth_check mr_mp2_idct_check \
	      mr_dither_check mr_planar_modes_check mr_yuv_dither_check mr_yuv_planar_queue_check mr_yuv_ham_check mr_mpeg1_probe_check mr_mpeg1_timing_check mr_mpeg2_yuv_check mr_mpeg2_mc_check mr_mpeg2_idct_check mr_mpeg2_bskip_check mr_h264_smoosh_check mr_mjpeg_yuv_check mr_ps_check mr_ps_pts_check mr_ts_mp2_check mr_ts_video_pes_check mr_mkv_check \
	      mr_mkv_seek_check mr_mov_seek_check
	rm -f mr_legacy_video_check mr_cinepak_indexed_check mr_msvideo1_indexed_check
	rm -f mr_rawvideo_check mr_codec_registry_check mr_codec_fallback_check mr_avc_check mr_hwdec_check
	rm -f mr_pcm_u8_check
	rm -f mr_audio_rate_check
	rm -f mr_aspect_check
	rm -f mr_media_clock_check
	rm -f mr_micro_rescue_check mr_video_budget_check
	rm -f mr_muldiv64_check
	rm -f mr_ih264_divmod_check
	rm -f mr_mpeg1_audio_time_check_base mr_mpeg1_audio_time_check_skip \
	      mr_mpeg1_audio_time_check_base.out mr_mpeg1_audio_time_check_skip.out
	rm -f mr_h264_m68k_check
	rm -f mr_h264_mc_degrade_check
	rm -rf mr_http_lost_check mr_dash_check mr_dash_check_mrberry build/dash_check_mrberry
	rm -f mr_iptv_check mr_youtube_check mr_youtube_search_check mr_source_buffer_check
	rm -rf $(HOSTOBJ)

.PHONY: all check check-audio check-http check-https check-libavc check-m68k clean

# Experimental direct five-plane conversion and selective Chip-RAM copies.
mr_planar_modes_check: tests/mr_planar_modes_check.c core/mr_yuv_dither.c core/mr_dither.c core/mr_fused32.c core/mr_c2p.c core/mr_scale.c core/mr_yuv_planar_queue.c core/mr_play_options.c core/mr_yuv_dither.h core/mr_dither.h core/mr_c2p.h core/mr_yuv_planar_queue.h
	$(CC) $(CFLAGS) -o $@ tests/mr_planar_modes_check.c core/mr_yuv_dither.c core/mr_dither.c core/mr_fused32.c core/mr_c2p.c core/mr_scale.c core/mr_yuv_planar_queue.c core/mr_play_options.c

check-planar-modes: mr_planar_modes_check
	./mr_planar_modes_check
	python3 tests/check_reporting_cadence.py
.PHONY: check-planar-modes

.PHONY: check-hls-worker-lifecycle check-hls-fetch-scheduling check-audio-only-diagnostics

.PHONY: check-http-tls-cache
