#!/bin/sh
# Disassembly-level CI gate for every 68060 hot path this player has - not
# just MP2/MPEG-1 (see CLAUDE.md's "MPEG-1/2 (libmpeg2) notes"). Builds the
# real 68060 objects with the same flags Makefile.amiga uses and inspects
# their emitted machine code with m68k-linux-gnu-objdump/nm, not their C/asm
# source - a hand kernel or a compiler-generated fallback can look correct
# in source and still emit the extended-result MULS.L/MULU.L, an extended
# 64-bit-dividend divide, or a __muldi3/__divdi3/__udivdi3 libgcc call, any
# of which either traps on a real 68060 or defeats the point of avoiding the
# trap in the first place. See tests/scan_m68060_forbidden.py for exactly
# what "forbidden" means at the instruction-encoding level and why (the
# 32-bit-dividend DIVS.L/DIVU.L form is not forbidden - same mnemonic and
# operand count as the trapping 64-bit form, distinguished only by whether
# the remainder/quotient registers differ; an ordinary two-operand
# muls.l/mulu.l is real 68060 hardware and is never flagged either).
#
# Eight things are checked:
#   1. The two standalone MP2 kernels (core/plm_audio_idct36_m68k_060.S,
#      core/plm_audio_synth_window_m68k_060.S) - the whole object, since
#      each file contains only the one hand-tuned function (plus, for
#      idct36, its own local multiply subroutine).
#   2. core/mr_mpeg1.c built with the real production flags
#      (-DMR_M68K_ASM=1 -mcpu=68060) - but only the specific functions the
#      MP2 hot path actually reaches (plm_audio_decode_frame,
#      plm_audio_idct36, plm_decode_audio, plm_audio_decode, mr_mpeg1_audio), not the whole
#      translation unit. mr_mpeg1.c carries the *entire* pl_mpeg.h
#      implementation (PL_MPEG_IMPLEMENTATION), including video/seek/HTTP
#      code this player never calls and was never claimed trap-free on
#      68060 - scanning the whole object would flag real but irrelevant
#      dead code and make this check useless as a gate.
#   3. H.264 (vendor/libavc_port): every vendor/libavc_port/*.S/*.c file
#      (the hand asm plus its C dispatch/wrap glue, including
#      ih264d_update_qp_wrap.c - see that file for the per-macroblock
#      DIVSL.L it replaces) - whole objects, built with the real
#      Makefile.amiga LIBAVC_FLAGS/-DMR_M68K_ASM=1.
#   4. H.264 (vendor/libavc itself): unlike every other vendored submodule
#      here, libavc's own reachable-and-fixable holes are now fixed at the
#      source, directly in boingball/libavc (a fork of the real, actively
#      developed AOSP libavc - not read-only upstream) - see
#      vendor/libavc_port/ih264_m68k_divmod.h for the technique and why it
#      was needed (GCC fuses a MOD+DIV, or even a remainder-only
#      expression, of the same runtime divisor into the forbidden extended
#      DIVSL.L/DIVUL.L, and a plain "split the C expression" rewrite gets
#      re-fused right back). Scoped (--symbols) to the specific functions
#      fixed: ih264d_start_of_pic/ih264d_parse_decode_slice
#      (ih264d_parse_slice.c), ih264d_recon_deblk_slice
#      (ih264d_thread_compute_bs.c), ih264d_decode_slice_thread
#      (ih264d_thread_parse_decode.c) - not the whole libavc tree, which
#      still carries three confirmed-but-deliberately-unfixed holes this
#      gate does not scan for: ih264d_parse_pslice.c's
#      ih264d_mark_err_slice_skip (only reached on detected slice loss/
#      corruption - error recovery, not the normal decode path),
#      ih264d_sei.c's ih264d_parse_mdcv (Mastering Display Color Volume
#      SEI - HDR metadata essentially never present in broadcast SD/low-
#      res content), and ih264d_utils.c's ih264d_decode_pic_order_cnt's
#      POC TYPE 1 branch (real-world encoders default to POC type 0; type
#      1 additionally needs a nonzero reference-frame-cycle count to even
#      reach this code, and the __muldi3 there is a genuine 64x64-bit
#      multiply no register-pair-avoidance trick can fix on any m68k
#      tier). Whole-object scanning any of ih264d_parse_pslice.c/
#      ih264d_sei.c/ih264d_utils.c would flag these on purpose-documented,
#      not-worth-it findings and make the gate a permanent false alarm.
#      A second, separate --symbols scan below covers the *per-macroblock*
#      CABAC hot path this player's own mbinfo_us/mbparse_us/intramb_us/
#      terminate_us/mbtype_us profiling (CLAUDE.md's whole "A fourth
#      CABAC-profile bucket after all" chain) measured as real cost on a
#      real A1200 - the one place the same class of DIVSL.L/DIVUL.L trap
#      the per-slice fix above found could plausibly still be hiding,
#      since it was never itself scanned (only OUR asm replacements for
#      pieces of it were, via check #3): ih264d_parse_pmb_cabac/
#      ih264d_update_nnz_for_skipmb/ih264d_parse_inter_slice_data_cabac
#      (ih264d_parse_pslice.c), ih264d_parse_bmb_cabac
#      (ih264d_parse_bslice.c), ih264d_parse_imb_cabac
#      (ih264d_parse_islice.c), ih264d_get_mb_info_cabac_nonmbaff
#      (ih264d_mb_utils.c), ih264d_parse_mb_type_cabac/
#      ih264d_parse_mb_type_intra_cabac (ih264d_parse_mb_header.c),
#      ih264d_decode_bin/ih264d_decode_bins/ih264d_decode_terminate
#      (ih264d_cabac.c - dead code on a real m68k link since every call
#      site is --wrapped to the hand-asm version, but still built and
#      scanned here for completeness and because host/68060-fallback
#      builds do call it), ih264d_parse_residual4x4_cabac/
#      ih264d_read_coeff4x4_cabac (ih264d_parse_cabac.c), and
#      ih264d_mvpred_nonmbaff/ih264d_mvpred_nonmbaffB (ih264d_mvpred.c).
#      Clean on first scan - no hidden trap found here, unlike the
#      per-slice case - but the gap in coverage was real and is now
#      closed permanently rather than left as a one-off manual check.
#   5. AAC: MintAMP's decoders/aac/*.c (excluding sbr*.c, which this
#      player's build excludes too), built with the real AACASM=1
#      production flags (-include audio/mr_aac_m68k_config.h). pns.c and
#      tns.c are included: both used to reference __muldi3 on 68060
#      (raac_PNS's MULSHIFT32 call had no amiga_m68k_aac.h override;
#      raac_TNSFilter hand-inlined `long long` arithmetic with no macro to
#      redirect at all) - real, per-frame AAC-LC decode cost (PNS/TNS are
#      standard tools many broadcast encoders enable). Fixed upstream in
#      decoders/esp8266audio (boingball/ESP8266Audio) and wired in via
#      AMIGA_M68K_ASM_AAC_PNS/_TNS (audio/mr_aac_m68k_config.h) - see the
#      MintAMP submodule bump that landed this.
#   6. AC-3: MintAMP's decoders/wma/fft-ffmpeg.c (liba52's IMDCT calls its
#      ff_fft_calc_c) built with -DAMIGA_M68K_WMA_ASM, exactly as
#      Makefile.amiga's LIBA52_FFT_CPPFLAGS wires it in for CPU=68060 only
#      (see the note above LIBA52_SRC there). Without that define this
#      object references __muldi3 from every FFT butterfly's MULT32() -
#      confirmed while diagnosing the hole this gate now guards against.
#   7. AGA direct-planar C2P (mr_c2p_mode MR_C2P_DIRECT):
#      core/mr_yuv_dither_planar_m68k.S (the runtime dispatcher - a plain
#      flag test and two jumps, no arithmetic of its own),
#      core/mr_yuv_dither_planar_direct_m68k.S (the actual dither+C2P
#      kernel - hand-written, not compiler-generated, but still checked the
#      same way: source review is not proof of the emitted encoding), and
#      core/mr_yuv_planar_queue.c (pure geometry/state bookkeeping, no
#      per-pixel arithmetic, included for completeness). Each is a whole
#      object, like the standalone MP2 kernels - each file contains exactly
#      one exported function. This experiment (Makefile.fused,
#      display_aga_fused.c) predated this whole audit methodology and had
#      never been through it before landing as a real runtime option.
#   8. MPEG-1/2 video: every vendor/libmpeg2/libmpeg2/*.c object whole
#      (parser, VLC, the sparse-block IDCT and the word-at-a-time motion
#      compensation in motion_comp_swar.c) - the decode path is portable C,
#      so this is the only check that the compiler emitted nothing trapping.
#   9. HAM6/HAM8 encoding: core/mr_ham_m68k.S (the hand-written rows),
#      core/mr_ham.c (tables and dispatch) and core/mr_yuv_ham.c (the
#      YUV420 entry point that feeds those rows), whole objects.
set -e
cd "$(dirname "$0")/.."

M68K_CC=${M68K_CC:-m68k-linux-gnu-gcc}

if ! command -v "$M68K_CC" >/dev/null 2>&1; then
    echo "ERROR: $M68K_CC not found. On Debian/Ubuntu:"
    echo "  apt-get install gcc-m68k-linux-gnu binutils-m68k-linux-gnu"
    exit 1
fi
if ! command -v m68k-linux-gnu-objdump >/dev/null 2>&1 || \
   ! command -v m68k-linux-gnu-nm >/dev/null 2>&1; then
    echo "ERROR: m68k-linux-gnu-objdump/nm not found (package binutils-m68k-linux-gnu)."
    exit 1
fi
if ! command -v python3 >/dev/null 2>&1; then
    echo "ERROR: python3 not found (needed by tests/scan_m68060_forbidden.py)."
    exit 1
fi
test -f vendor/libavc/decoder/ih264d.h || {
    echo "ERROR: initialise the libavc submodule first:"
    echo "  git submodule update --init player/vendor/libavc"; exit 1; }
test -f vendor/MintAMP/decoders/aac/aacdec.h || {
    echo "ERROR: initialise the MintAMP submodule first:"
    echo "  git submodule update --init player/vendor/MintAMP"; exit 1; }

BUILD=/tmp/mr_m68060_asm_check_build
mkdir -p "$BUILD/h264" "$BUILD/aac"

echo "== building the two standalone MP2 kernels =="
$M68K_CC -mcpu=68060 -c -o "$BUILD/idct36_060.o" core/plm_audio_idct36_m68k_060.S
$M68K_CC -mcpu=68060 -c -o "$BUILD/synth_060.o" core/plm_audio_synth_window_m68k_060.S

echo "== building core/mr_mpeg1.c with the real 68060 production flags =="
$M68K_CC -O2 -std=c99 -mcpu=68060 -static -DMR_M68K_ASM=1 \
    -DMR_PL_MPEG_SKIP_AUDIO_TIME=1 -c -o "$BUILD/mr_mpeg1_060.o" core/mr_mpeg1.c

echo "== building H.264 (vendor/libavc_port) at the real 68060 production flags =="
LIBAVC_PORT=vendor/libavc_port
LIBAVC_ROOT=vendor/libavc
H264_FLAGS="-mcpu=68060 -O2 -std=c99 -fomit-frame-pointer -DAMIGA_M68K \
    -DMR_HAVE_H264 -DMR_M68K_ASM=1 -I$LIBAVC_PORT -I$LIBAVC_ROOT/common \
    -I$LIBAVC_ROOT/decoder -include $LIBAVC_PORT/compat.h \
    -fno-strict-aliasing -fwrapv -w"
H264_OBJS=""
for f in $LIBAVC_PORT/ih264_m68k_interp.S $LIBAVC_PORT/ih264_m68k_deblk.S \
         $LIBAVC_PORT/ih264_m68k_cabac.S $LIBAVC_PORT/ih264_m68k_chroma_mc.S \
         $LIBAVC_PORT/ih264_m68k_weighted_pred.S $LIBAVC_PORT/ih264_m68k_mvpred.S \
         $LIBAVC_PORT/ih264_m68k_cabac_coeff.S $LIBAVC_PORT/ih264_m68k_cabac_coeff8x8.S \
         $LIBAVC_PORT/ih264_m68k_iquant_itrans_recon.S $LIBAVC_PORT/ih264_m68k_intra_pred.S \
         $LIBAVC_PORT/ih264_m68k_bs.S $LIBAVC_PORT/ih264_m68k_optim.c \
         $LIBAVC_PORT/ih264d_function_selector_port.c $LIBAVC_PORT/ih264_mc_degrade.c $LIBAVC_PORT/ih264_pad_wpred_port.c \
         $LIBAVC_PORT/ih264d_stage_profile.c $LIBAVC_PORT/ih264d_cabac_wrap.c \
         $LIBAVC_PORT/ih264d_mvpred_dispatch_port.c \
         $LIBAVC_PORT/ih264d_parse_cabac_coeff_port.c \
         $LIBAVC_PORT/ih264d_mbinfo_wrap_port.c \
         $LIBAVC_PORT/ih264d_intramb_wrap_port.c \
         $LIBAVC_PORT/ih264d_terminate_wrap_port.c \
         $LIBAVC_PORT/ih264d_mbtype_wrap_port.c \
         $LIBAVC_PORT/ih264d_update_qp_wrap.c \
         $LIBAVC_PORT/ithread_port.c $LIBAVC_PORT/compat.c; do
    base=$(basename "$f"); base=${base%.*}
    $M68K_CC $H264_FLAGS -c -o "$BUILD/h264/$base.o" "$f"
    H264_OBJS="$H264_OBJS $BUILD/h264/$base.o"
done

echo "== building H.264 (vendor/libavc itself, the fixed sites) at the real 68060 production flags =="
$M68K_CC $H264_FLAGS -c -o "$BUILD/h264/dec_parse_slice.o" "$LIBAVC_ROOT/decoder/ih264d_parse_slice.c"
$M68K_CC $H264_FLAGS -c -o "$BUILD/h264/dec_thread_compute_bs.o" "$LIBAVC_ROOT/decoder/ih264d_thread_compute_bs.c"
$M68K_CC $H264_FLAGS -c -o "$BUILD/h264/dec_thread_parse_decode.o" "$LIBAVC_ROOT/decoder/ih264d_thread_parse_decode.c"

echo "== building H.264 (vendor/libavc itself, the per-macroblock CABAC hot path) at the real 68060 production flags =="
$M68K_CC $H264_FLAGS -c -o "$BUILD/h264/dec_parse_pslice.o" "$LIBAVC_ROOT/decoder/ih264d_parse_pslice.c"
$M68K_CC $H264_FLAGS -c -o "$BUILD/h264/dec_parse_bslice.o" "$LIBAVC_ROOT/decoder/ih264d_parse_bslice.c"
$M68K_CC $H264_FLAGS -c -o "$BUILD/h264/dec_parse_islice.o" "$LIBAVC_ROOT/decoder/ih264d_parse_islice.c"
$M68K_CC $H264_FLAGS -c -o "$BUILD/h264/dec_mb_utils.o" "$LIBAVC_ROOT/decoder/ih264d_mb_utils.c"
$M68K_CC $H264_FLAGS -c -o "$BUILD/h264/dec_parse_mb_header.o" "$LIBAVC_ROOT/decoder/ih264d_parse_mb_header.c"
$M68K_CC $H264_FLAGS -c -o "$BUILD/h264/dec_cabac.o" "$LIBAVC_ROOT/decoder/ih264d_cabac.c"
$M68K_CC $H264_FLAGS -c -o "$BUILD/h264/dec_parse_cabac.o" "$LIBAVC_ROOT/decoder/ih264d_parse_cabac.c"
$M68K_CC $H264_FLAGS -c -o "$BUILD/h264/dec_mvpred.o" "$LIBAVC_ROOT/decoder/ih264d_mvpred.c"

echo "== building AAC (vendor/MintAMP/decoders/aac, AACASM=1 production flags) =="
MINTAMP_ROOT=vendor/MintAMP
AAC_FLAGS="-mcpu=68060 -std=gnu89 -O3 -fomit-frame-pointer -DAMIGA_M68K \
    -DARDUINO -DESP8266 -DAAC_ENABLE_DECIM -I$MINTAMP_ROOT/pub -I$MINTAMP_ROOT/real \
    -I$MINTAMP_ROOT/decoders/aac -I$MINTAMP_ROOT/decoders/aac-arduino-shim \
    -I$MINTAMP_ROOT/decoders -include audio/mr_aac_m68k_config.h -w"
AAC_OBJS=""
for f in $(printf '%s\n' "$MINTAMP_ROOT"/decoders/aac/*.c | grep -v -e /sbr); do
    base=$(basename "$f" .c)
    aac_stage_flags=""
    case "$base" in dct4|imdct|tns) aac_stage_flags="-DMINTAMP_AAC_060_REG5";; esac
    $M68K_CC $AAC_FLAGS $aac_stage_flags -c -o "$BUILD/aac/$base.o" "$f"
    AAC_OBJS="$AAC_OBJS $BUILD/aac/$base.o"
done

echo "== building AC-3 FFT (vendor/MintAMP/decoders/wma/fft-ffmpeg.c) with the real CPU=68060 fix =="
$M68K_CC -mcpu=68060 -std=gnu89 -O3 -fomit-frame-pointer -DAMIGA_M68K \
    -DARDUINO -DESP8266 -I$MINTAMP_ROOT/pub -I$MINTAMP_ROOT/real \
    -I$MINTAMP_ROOT/decoders/aac -I$MINTAMP_ROOT/decoders/aac-arduino-shim \
    -Ivendor/liba52 -DAMIGA_M68K_WMA_ASM \
    -c -o "$BUILD/fft-ffmpeg_060.o" "$MINTAMP_ROOT/decoders/wma/fft-ffmpeg.c"

echo "== scanning the two standalone MP2 kernels (whole object) =="
python3 tests/scan_m68060_forbidden.py "$BUILD/idct36_060.o" "$BUILD/synth_060.o"

echo "== scanning the MP2 hot path inside mr_mpeg1.c (scoped functions only) =="
python3 tests/scan_m68060_forbidden.py --symbols \
    plm_audio_decode_frame,plm_audio_idct36,plm_decode_audio,plm_audio_decode,mr_mpeg1_audio \
    "$BUILD/mr_mpeg1_060.o"

echo "== scanning H.264 (vendor/libavc_port, whole objects) =="
python3 tests/scan_m68060_forbidden.py $H264_OBJS

echo "== scanning H.264 (vendor/libavc, fixed sites only - see header for the three deliberately-unscanned exceptions) =="
python3 tests/scan_m68060_forbidden.py --symbols \
    ih264d_start_of_pic,ih264d_parse_decode_slice \
    "$BUILD/h264/dec_parse_slice.o"
python3 tests/scan_m68060_forbidden.py --symbols \
    ih264d_recon_deblk_slice \
    "$BUILD/h264/dec_thread_compute_bs.o"
python3 tests/scan_m68060_forbidden.py --symbols \
    ih264d_decode_slice_thread \
    "$BUILD/h264/dec_thread_parse_decode.o"

echo "== scanning H.264 (vendor/libavc, per-macroblock CABAC hot path) =="
python3 tests/scan_m68060_forbidden.py --symbols \
    ih264d_parse_pmb_cabac,ih264d_update_nnz_for_skipmb,ih264d_parse_inter_slice_data_cabac \
    "$BUILD/h264/dec_parse_pslice.o"
python3 tests/scan_m68060_forbidden.py --symbols \
    ih264d_parse_bmb_cabac \
    "$BUILD/h264/dec_parse_bslice.o"
python3 tests/scan_m68060_forbidden.py --symbols \
    ih264d_parse_imb_cabac \
    "$BUILD/h264/dec_parse_islice.o"
python3 tests/scan_m68060_forbidden.py --symbols \
    ih264d_get_mb_info_cabac_nonmbaff \
    "$BUILD/h264/dec_mb_utils.o"
python3 tests/scan_m68060_forbidden.py --symbols \
    ih264d_parse_mb_type_cabac,ih264d_parse_mb_type_intra_cabac \
    "$BUILD/h264/dec_parse_mb_header.o"
python3 tests/scan_m68060_forbidden.py --symbols \
    ih264d_decode_bin,ih264d_decode_bins,ih264d_decode_terminate \
    "$BUILD/h264/dec_cabac.o"
python3 tests/scan_m68060_forbidden.py --symbols \
    ih264d_parse_residual4x4_cabac,ih264d_read_coeff4x4_cabac \
    "$BUILD/h264/dec_parse_cabac.o"
python3 tests/scan_m68060_forbidden.py --symbols \
    ih264d_mvpred_nonmbaff,ih264d_mvpred_nonmbaffB \
    "$BUILD/h264/dec_mvpred.o"

echo "== scanning AAC (vendor/MintAMP/decoders/aac, whole objects) =="
python3 tests/scan_m68060_forbidden.py $AAC_OBJS

echo "== scanning AC-3 FFT (whole object) =="
python3 tests/scan_m68060_forbidden.py "$BUILD/fft-ffmpeg_060.o"

echo "== building AGA direct-planar C2P (mr_c2p_mode MR_C2P_DIRECT) at the real 68060 production flags =="
$M68K_CC -mcpu=68060 -O2 -std=c99 -DMR_M68K_ASM=1 \
    -c -o "$BUILD/mr_yuv_dither_planar_m68k_060.o" core/mr_yuv_dither_planar_m68k.S
$M68K_CC -mcpu=68060 -O2 -std=c99 -DMR_M68K_ASM=1 \
    -c -o "$BUILD/mr_yuv_dither_planar_direct_m68k_060.o" \
    core/mr_yuv_dither_planar_direct_m68k.S
$M68K_CC -mcpu=68060 -O2 -std=c99 -DMR_M68K_ASM=1 \
    -c -o "$BUILD/mr_yuv_planar_queue_060.o" core/mr_yuv_planar_queue.c

echo "== scanning AGA direct-planar C2P (whole objects) =="
python3 tests/scan_m68060_forbidden.py "$BUILD/mr_yuv_dither_planar_m68k_060.o" \
    "$BUILD/mr_yuv_dither_planar_direct_m68k_060.o" \
    "$BUILD/mr_yuv_planar_queue_060.o"

echo "== building MPEG-1/2 video (vendor/libmpeg2) at the real 68060 production flags =="
mkdir -p "$BUILD/mpeg2"
MPEG2_OBJS=""
for f in vendor/libmpeg2/libmpeg2/*.c; do
    base=$(basename "$f" .c)
    $M68K_CC -mcpu=68060 -O2 -std=c99 -DMR_M68K_ASM=1 -Ivendor/libmpeg2 \
        -Ivendor/libmpeg2/include -Ivendor/libmpeg2/libmpeg2 -w \
        -c -o "$BUILD/mpeg2/$base.o" "$f"
    MPEG2_OBJS="$MPEG2_OBJS $BUILD/mpeg2/$base.o"
done

echo "== scanning MPEG-1/2 video (vendor/libmpeg2, whole objects) =="
python3 tests/scan_m68060_forbidden.py $MPEG2_OBJS

echo "== building HAM6/HAM8 encoder at the real 68060 production flags =="
for f in core/mr_ham_m68k.S core/mr_ham.c core/mr_yuv_ham.c; do
    base=$(basename "$f")
    $M68K_CC -mcpu=68060 -O2 -std=c99 -DMR_M68K_ASM=1 -Iinclude -Icore \
        -c -o "$BUILD/${base%.*}_060.o" "$f"
done

echo "== scanning HAM6/HAM8 encoder (whole objects) =="
python3 tests/scan_m68060_forbidden.py "$BUILD/mr_ham_m68k_060.o" \
    "$BUILD/mr_ham_060.o" "$BUILD/mr_yuv_ham_060.o"

echo "68060 disassembly check: OK"
