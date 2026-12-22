/*
 * MintVID - Amiga player.
 *
 * Ties the proven portable core (demux + decoder) to the Amiga display + audio
 * backends: load file -> auto-detect container -> decode frames / enqueue audio
 * -> blit, with audio as the A/V master clock (video frames are held until
 * Paula playback reaches their timestamp). Falls back to frame-rate pacing when
 * there is no audio. ESC or the close gadget quits.
 *
 * AVI, MOV/MP4 and MPEG-TS containers are file-backed: only metadata and the
 * current compressed packet live in RAM. MPEG program streams and raw
 * elementary streams retain the whole-file fallback.
 *
 *   mrplay <file.avi|file.mov>
 */
#include "../core/mr_demux.h"
#include "../core/mr_hls.h"
#include "../core/mr_http.h"
#include "../core/mr_youtube.h"
#include "../core/mr_twitch.h"
#include "chat_task.h"
#include "../core/mr_emotes.h"
#include "hls_fetch.h"
#include "../core/mr_codec.h"
#include "../core/mr_cinepak.h"
#include "../core/mr_msvideo1.h"
#include "../core/mr_rawvideo.h"
#include "../core/mr_h264.h"
#include "../core/mr_mpeg2.h"
#include "../core/mr_dv.h"
#include "../core/mr_dither.h"
#include "../core/mr_media_clock.h"
#include "../core/mr_srt.h"
#include "../core/mr_play_options.h"
#include "../core/mr_micro_rescue.h"
#include "../core/mr_video_budget.h"
#include "../core/mr_muldiv64.h"
#include "../core/mr_yuv.h"
#include "../core/mr_yuv_dither.h"
#include "../core/mr_yuv_planar_queue.h"
#include "../core/mr_yuv_ham.h"
#include "../audio/mr_audio_decode.h"
#include "../iptv/mr_iptv.h"
#include "amiga_display.h"
#include "mr_audio.h"
#include "mr_player_status.h"
#include "mr_resume.h"
#include "mintvid_version.h"
#include "mr_tls_pref.h"
#include "mr_visitor_file.h"

MINTVID_DECLARE_VERSION(mrplay_version_tag, "mrplay");

#include <proto/dos.h>
#include <proto/exec.h>
#include <proto/intuition.h>
#include <proto/timer.h>
#include <clib/alib_protos.h>
#include <devices/timer.h>
#include <dos/dosextens.h>
#include <exec/memory.h>
#include <exec/nodes.h>
#include <exec/ports.h>
#include <intuition/intuition.h>
#include <intuition/screens.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/*
 * libavc's P/B-slice reference-list setup has stack frames above 20 KiB
 * before its callers and the AmigaOS libraries are accounted for.  Classic
 * Shells commonly provide only 4 KiB, which corrupts memory during H.264
 * playback and makes the eventual EOF/ESC teardown appear to crash.  AmigaOS
 * versions with stack-cookie support raise the process stack to this minimum;
 * older systems can use "Stack 320000" before launching mrplay.
 */
static const char mr_min_stack[] __attribute__((used)) = "$STACK:320000";

/*
 * mrplay handles Ctrl-C / Ctrl-F itself: the IPTV controller signals them to
 * ask the player to stop, and the main loop (control_signal_event) turns them
 * into a clean quit that closes the display and Paula. Left to libnix, a
 * pending Ctrl-C during any stdio call - frequent when --time logging is on -
 * fires its "***Break" handler and exit()s the process mid-printf, skipping
 * CloseWindow() and leaving an orphaned RTG window stuck on screen. An empty
 * __chkabort() disables that automatic abort; the break signals still arrive as
 * exec signals and are serviced by our own event loop.
 */
void __chkabort(void) { }

/* Upper ceiling on the decoded-frame ring - the size of the vq[] array only.
 * The ACTIVE ring is video_cap (chosen at runtime from the audio cushion and
 * free RAM, see main), and video_cap is the modulus for all qhead arithmetic,
 * so only video_cap slots are ever touched and the RGB footprint is exactly
 * video_cap * frame_bytes. (Modulo the whole array instead and qhead would cycle
 * every slot, allocating an RGB buffer in each - the footprint would be this
 * ceiling * frame_bytes regardless of video_cap, which once ate all of Fast RAM.)
 * The array structs are tiny; only the lazily-allocated RGB buffers cost. */
#define VIDEO_QUEUE_CAP 48
/* Default decoded-frame depths, clamped to free RAM and raisable by --net-queue.
 * The active audio cushion is bounded by the time span this ring can retain;
 * otherwise filling audio would decode past a full ring, discard the intervening
 * pictures, and leave a visible hole in the video timeline. */
#define VIDEO_QUEUE_NET_DEPTH  16
#define VIDEO_QUEUE_DISK_DEPTH 16
/* Never let the decoded queue eat RAM below this: it must leave room for the
 * segment fetch, decoder and TLS. An over-deep queue once filled Fast RAM to
 * the safety floor and starved playback into an endless reconnect (see the
 * runtime sizing in main). */
#define VIDEO_QUEUE_MEM_FLOOR (8UL * 1024 * 1024)
#define FAST_BUFFER_AUTO_RESERVE (24UL * 1024 * 1024)
#define FAST_BUFFER_FIXED_RESERVE (8UL * 1024 * 1024)
#define STATS_INTERVAL_US 3000000ULL
/* clock-trace fires on every clock-source flip/large-delta/multi-drop frame,
 * which during a genuine overload can mean every single frame. On real Amiga
 * hardware each printf is a DOS Write() that competes with the same 33 ms
 * budget it is trying to diagnose, so cap it to a few lines/second - still
 * enough to see the trend without adding load while --time is capturing it. */
#define CLOCK_TRACE_MIN_INTERVAL_US 200000ULL
#define PRESENTATION_GUARD_US 4000ULL
#define MR_SEEK_STEP_US 10000000LL  /* cursor-left/right: jump 10 s          */
#define AUDIO_REFILL_WARNING_MS 120UL
/* ENTRY/TARGET/ONE_REQUEST are "one request's worth" / "both hardware
 * requests' worth" of buffered audio - defined in terms of Paula's
 * PAULA_REQUEST_MS (audio_paula.c), currently 200ms per request, NBUF=2.
 * Keep these at 1x/2x/1x that value if it ever changes again. */
#define AUDIO_RESCUE_ENTRY_MS 200UL
#define AUDIO_RESCUE_TARGET_MS 400UL
#define AUDIO_RESCUE_FIFO_NEAR_EMPTY_MS 20UL
#define AUDIO_RESCUE_ONE_REQUEST_MS 200UL
#define AUDIO_STARTUP_TARGET_MS 400UL
#define AUDIO_CUSHION_MIN_MS 400UL
/* 2.5 s is the maximum cushion: enough to ride the ~1.7 s stalls seen in
 * hardware logs. The active value is reduced after video_cap is known to
 * roughly (video_cap - 2) frame periods, for both network and local media. */
#define AUDIO_CUSHION_TARGET_MS 2500UL
/* Stop reading packets this far short of a full Paula FIFO (~4 s). Buffered
 * audio also counts the two in-flight 200 ms requests, and one more packet
 * (an AAC/MP3/AC-3 frame is well under 100 ms) must still fit. Kept above
 * AUDIO_CUSHION_TARGET_MS so the cushion top-up is never held back. */
#define AUDIO_FIFO_HEADROOM_MS 1000UL
/* Live-resync (opt-in, --live-resync, network sources only). A multi-second
 * network stall can leave a live stream many seconds behind the wall clock with
 * the audio clock unable to climb back; these bound the catch-up-to-live burst.
 * The trigger is far above any jitter normal playback produces. */
#define LIVE_RESYNC_BEHIND_US 4000000ULL  /* >4 s behind wall clock: catch up  */
#define LIVE_RESYNC_TARGET_US 2500000ULL  /* aim to land ~2.5 s behind the edge:
                                           * a deliberate latency penalty (vs.
                                           * the old ~1 s) buys real margin
                                           * against the next HLS segment-fetch
                                           * stall instead of landing right back
                                           * at the edge with none - a judder-
                                           * free 2-3 s behind live beats a
                                           * tight chase that resyncs again a
                                           * few segments later               */
#define LIVE_RESYNC_MAX_US    3000000ULL  /* hard cap on one catch-up burst     */
#define LIVE_RESYNC_EDGE_US   2000000ULL  /* a read slower than any normal fetch
                                           * means we have caught the frontier   */
#define LIVE_RECONNECT_TRIES  200         /* reopen attempts before giving up;
                                           * with backoff this is ~15 min, enough
                                           * to ride out a flaky mobile link      */
#define LIVE_RECONNECT_STALL_LIMIT 3      /* consecutive reopens with no playback
                                           * before giving up (avoids a spin)     */
/* Micro-rescue: a milder, earlier tier than live-resync above. Catastrophic
 * live-resync (LIVE_RESYNC_BEHIND_US, 4s) only fires once a stall is already
 * severe, and its catch-up burst pays only H.264 core-decode cost (audio
 * packets discarded, RGB/YUV conversion and display skipped entirely via
 * mr_h264_set_skip_output()) - so the instant it exits, every subsequent
 * frame resumes paying core-decode + conversion + display + AAC decode all
 * at once. On hardware where that full stack only marginally fits the frame
 * budget, this produces a "temporarily smooth, then gradually falls behind
 * again" cycle: the queue drains during the burst, then lateness creeps back
 * up at the same steady rate that caused the original stall, eventually
 * re-tripping live-resync.
 *
 * skip_stale_output (see its declaration below) already sheds conversion
 * cost reactively, per frame, but only once a single frame's own PTS is
 * already a full period behind wall-clock - a slow multi-frame drift where
 * no individual frame trips that threshold sails through untouched. Micro-
 * rescue adds a second, persistent condition instead: once a decoded
 * packet's own PTS is found more than MICRO_RESCUE_ENTRY_US behind
 * mono_media_clock_us (comfortably above ordinary jitter and above any
 * single-frame staleness skip_stale_output already handles, comfortably
 * below LIVE_RESYNC_BEHIND_US so it intervenes well before the catastrophic
 * path would even consider firing), fold into the exact same skip_stale_
 * output path used above - decode reference-only, skip conversion+display -
 * and keep doing so for every subsequent frame regardless of that frame's
 * own individual lateness, while leaving audio decode and playback
 * completely untouched (unlike live-resync, no discard, no re-prime, no
 * black screen). This is a sustained absolute-lateness condition checked
 * packet-by-packet, not a rate-of-change/derivative trend detector - it
 * reacts to "still behind by more than X" on each packet, not to "getting
 * later." Exits once a later packet's own lateness recovers under
 * MICRO_RESCUE_EXIT_US, or after MICRO_RESCUE_MAX_US regardless - if
 * shedding conversion/display cost alone hasn't recovered by then, the
 * deficit is bigger than this mechanism can fix, and live-resync remains
 * the backstop once/if lateness keeps climbing to LIVE_RESYNC_BEHIND_US.
 *
 * Both the entry and the lateness-recovery exit are decided in the
 * per-packet H.264 decode section (near skip_stale_output's own
 * declaration), not in the presentation/deadline-drop code below: the
 * first version of this mechanism decided both there, using the
 * audio-clock-preferred late_us computed only when qcount > 0 - which
 * deadlocked, because once micro-rescue itself starts dropping every
 * decoded frame instead of queueing it, qcount stays at 0 and that whole
 * code path (entry, exit, all of it) stops running forever, leaving
 * micro_rescue_active stuck at 1 permanently with a frozen last picture.
 * The per-packet section runs on every decode regardless of queue state,
 * using the same mono_media_clock_us-vs-this-packet's-PTS signal
 * skip_stale_output's own second condition already relies on. The
 * unconditional top-of-loop safety timeout (see mono_media_clock_us's own
 * declaration) is the last-resort backstop for the case no further
 * PTS-bearing packet ever arrives to trigger the recovery-exit check.
 *
 * These starting thresholds are conservative and deliberately not yet tuned
 * from a real 68060 trace (see CLAUDE.md: only real hardware settles which
 * pipeline stage - conversion/display vs AAC decode - actually dominates
 * the recovered headroom); the mechanism itself sheds real per-frame cost
 * regardless of which stage turns out to dominate. */
#define MICRO_RESCUE_ENTRY_US   700000ULL  /* sustained rising lateness: begin
                                             * shedding conversion+display    */
#define MICRO_RESCUE_EXIT_US    200000ULL  /* resume full output once back
                                             * under this                     */
/* The entry threshold is the GUI's "Skip after" choice (--skip-trigger=);
 * keep the recovery exit comfortably below it so a low trigger cannot
 * flap straight back out on the very next packet. */
static uint64_t skip_trigger_exit_us(unsigned long entry_us)
{
    uint64_t half = (uint64_t)entry_us / 2u;
    return half < MICRO_RESCUE_EXIT_US ? half : MICRO_RESCUE_EXIT_US;
}
/* How often the scheduler reads input on its own when no frame is queued -
 * see last_idle_poll_us. */
#define IDLE_EVENT_POLL_US       40000ULL
/* How often a converting decoder's output is checked against the display's
 * size and layout - see last_output_check_us. */
#define OUTPUT_CHECK_US         250000ULL
#define MICRO_RESCUE_MAX_US    2500000ULL  /* bail to the existing catastrophic
                                             * path if shedding output alone
                                             * hasn't recovered within this   */
#define AUDIO_RESCUE_MAX_PACKETS 16U
/* Was 100000 (100ms) - left unscaled when AUDIO_RESCUE_ENTRY_MS/TARGET_MS
 * doubled to match audio_paula.c's PAULA_REQUEST_MS going to 200ms, which
 * was a mistake: a WinUAE log with that mismatch still showed every rescue
 * episode exiting via "limit" (exit(target/limit/eof)=0/26/0, same as
 * before) and hw-starvations climbing just as fast as pre-doubling (~15/s)
 * - widening AUDIO_RESCUE_TARGET_MS to 400ms without widening the time
 * allowed to reach it left rescue no better able to actually fill the
 * bigger buffers; the real buffered-audio level in that log never moved
 * off the old ~100-150ms range. Doubled to match, so one episode has the
 * same proportional chance of reaching the new target it had of reaching
 * the old one. Trade-off: a rescue episode can now hold the CPU for up to
 * 200ms instead of 100ms, competing more with video decode/demux during
 * that window - re-tune here if a real Amiga/WinUAE pass shows that
 * costing more than the starvations it fixes. */
#define AUDIO_RESCUE_MAX_US 200000ULL

static struct MsgPort *timer_port;
static struct timerequest *timer_request;
struct Device *TimerBase;

/* Control port: published on exec's public port list so the IPTV controller can
 * discover this player and signal it (Ctrl-F clean stop, Ctrl-C forced stop)
 * before launching another stream. We never receive messages through it, only
 * signals aimed at mp_SigTask, so it is created PA_IGNORE. The port carries an
 * embedded status block (see mr_player_status.h) so the controller can read
 * back the codec that is playing, or why a stream refused to play. */
static mr_player_control_port *control_block;
static mr_audio *control_audio;
static int control_volume = 64;
static int deferred_player_event;
/* Set once, first thing in main(). service_player_during_io() checks this
 * to refuse to touch display/audio/queue state when called from any task
 * other than this one - see that function's comment for why that check is
 * required, not optional, once the HLS fetch worker exists. */
static struct Task *g_main_task;
static ULONG status_file_seq;
static int status_file_available;
static int final_status_published;
static int playing_status_published;
static char playing_status_codec[MR_PLAYER_CODEC_MAX];
static char playing_status_text[MR_PLAYER_STATUS_TEXT_MAX];
/* Elapsed playback position last folded into the published status text, in
 * the current frame's own timeline (pts_us) - not wall-clock time, so it
 * still tracks correctly under seeks and the Turbo/Turbo+ H.264 speed
 * modes. -1 means "nothing published yet". */
static int64_t position_status_last_pts_us = -1;

/* One-shot high-resolution pipeline breadcrumb. It advances only when a new
 * stage is reached, so diagnostics cannot turn every 1080p frame into DOS I/O. */
static int h264_pipeline_diag_enabled;
static int h264_pipeline_stage;
static int h264_pipeline_width, h264_pipeline_height;

static void h264_pipeline_checkpoint_player(const char *stage, int qcount,
                                            int playback_started)
{
    BPTR fh;
    char buf[256];
    int n;
    ULONG fast_total, fast_largest;

    if (!h264_pipeline_diag_enabled || !stage) return;
    fh = Open((CONST_STRPTR)"RAM:MintVID-H264.pipeline", MODE_NEWFILE);
    if (!fh) return;
    fast_total = AvailMem(MEMF_FAST);
    fast_largest = AvailMem(MEMF_FAST | MEMF_LARGEST);
    n = snprintf(buf, sizeof buf,
                 "stage=%s res=%dx%d qcount=%d playback=%d fast=%lu "
                 "fast_largest=%lu\n",
                 stage, h264_pipeline_width, h264_pipeline_height, qcount,
                 playback_started, (unsigned long)fast_total,
                 (unsigned long)fast_largest);
    if (n > 0) {
        LONG bytes = n < (int)sizeof buf ? (LONG)n : (LONG)(sizeof buf - 1);
        Write(fh, (APTR)buf, bytes);
    }
    Close(fh);
}

static void control_port_close(void)
{
    if (control_block) {
        RemPort(&control_block->port);
        FreeMem(control_block, sizeof *control_block);
        control_block = NULL;
    }
}

static void control_port_open(void)
{
    mr_player_control_port *block;
    /* Only one player should ever be live. If a port already exists another
     * player is still shutting down; skip rather than publish a duplicate. */
    Forbid();
    if (FindPort((CONST_STRPTR)MR_IPTV_PLAYER_PORT)) { Permit(); return; }
    Permit();
    block = (mr_player_control_port *)AllocMem(sizeof *block,
                                               MEMF_PUBLIC | MEMF_CLEAR);
    if (!block) return;
    block->port.mp_Node.ln_Type = NT_MSGPORT;
    block->port.mp_Node.ln_Name = (char *)MR_IPTV_PLAYER_PORT;
    block->port.mp_Flags = PA_IGNORE;
    block->port.mp_SigTask = FindTask(NULL);
    NewList(&block->port.mp_MsgList);
    block->status.state = MR_PLAYER_STATE_STARTING;
    block->status.magic = MR_PLAYER_STATUS_MAGIC;
    AddPort(&block->port);
    control_block = block;
    atexit(control_port_close);
}

static void player_status_file_setup(void)
{
    struct Process *process = (struct Process *)FindTask(NULL);
    APTR window = process->pr_WindowPtr;
    BPTR directory;

    /* A minimal Shell boot may have no T: assign. Keep live port status
     * working and avoid a DOS volume requester for an optional snapshot. */
    process->pr_WindowPtr = (APTR)-1;
    directory = Lock((CONST_STRPTR)"T:", ACCESS_READ);
    if (directory) {
        UnLock(directory);
        status_file_available = 1;
        DeleteFile((CONST_STRPTR)MR_PLAYER_STATUS_FILE);
        DeleteFile((CONST_STRPTR)MR_PLAYER_STATUS_TMP);
    }
    process->pr_WindowPtr = window;
}

/* The live status port also works when there is no snapshot directory. */
static void player_status(LONG state, const char *codec, const char *text)
{
    mr_player_status_snapshot snapshot;
    BPTR file;
    final_status_published = state == MR_PLAYER_STATE_ERROR ||
                             state == MR_PLAYER_STATE_UNSUPPORTED ||
                             state == MR_PLAYER_STATE_ENDED;
    mr_player_status_set(control_block, state, codec, text);
    if (!status_file_available) return;
    memset(&snapshot, 0, sizeof snapshot);
    snapshot.status.magic = MR_PLAYER_STATUS_MAGIC;
    snapshot.status.seq = ++status_file_seq;
    snapshot.status.state = state;
    mr_player_status_copy(snapshot.status.codec,
                          sizeof snapshot.status.codec, codec ? codec : "");
    mr_player_status_copy(snapshot.status.text,
                          sizeof snapshot.status.text, text ? text : "");
    snapshot.trailer_magic = MR_PLAYER_STATUS_MAGIC;
    file = Open((CONST_STRPTR)MR_PLAYER_STATUS_TMP, MODE_NEWFILE);
    if (file) {
        LONG written = Write(file, &snapshot, (LONG)sizeof snapshot);
        Close(file);
        if (written == (LONG)sizeof snapshot) {
            DeleteFile((CONST_STRPTR)MR_PLAYER_STATUS_FILE);
            if (!Rename((CONST_STRPTR)MR_PLAYER_STATUS_TMP,
                        (CONST_STRPTR)MR_PLAYER_STATUS_FILE))
                DeleteFile((CONST_STRPTR)MR_PLAYER_STATUS_TMP);
        } else {
            DeleteFile((CONST_STRPTR)MR_PLAYER_STATUS_TMP);
        }
    }
}

/* Same as player_status() but skips the T: snapshot's Open/Write/Close/
 * Rename - that disk I/O only exists so a terminal state (error/unsupported/
 * ended) survives this process exiting before the controller reads it. A
 * periodic position update while playback is healthy has no such need, and
 * doing that disk round trip once a second during decode is exactly the
 * kind of avoidable tax on a slow floppy/HDD-based Amiga this player is
 * otherwise careful not to add. */
static void player_status_live(const char *codec, const char *text)
{
    mr_player_status_set(control_block, MR_PLAYER_STATE_PLAYING, codec, text);
}

static void player_prepare_playing_status(const char *codec, const char *text)
{
    mr_player_status_copy(playing_status_codec,
                          sizeof playing_status_codec, codec ? codec : "");
    mr_player_status_copy(playing_status_text,
                          sizeof playing_status_text, text ? text : "");
    playing_status_published = 0;
    position_status_last_pts_us = -1;
}

/* Folds an "H:MM:SS"/"M:SS" playhead onto the end of the fixed stream
 * description and republishes it (live only, see player_status_live()) for
 * the IPTV/YouTube/main controllers' status line, and onto the video
 * window's own title bar via display_set_clock() - so the playhead is
 * visible even with the controller window elsewhere. Throttled to about
 * once a second of the video's own timeline, so this is a once-a-second
 * string format plus a Forbid()/Permit() and one SetWindowTitles(), not a
 * per-frame cost. pts_us < 0 means the caller has no usable timestamp here
 * (e.g. the H.264 EOF drain loop, which only ever handles the last frame or
 * two) and just wants the one-time "now playing" latch below. */
static void player_update_position(amiga_display *disp, int64_t pts_us)
{
    int64_t diff;
    unsigned long secs, h, m, s;
    /* Wider than MR_PLAYER_STATUS_TEXT_MAX on purpose: gcc's -Wformat-
     * truncation can't see that m/s are always 0-59, so it sizes its worst
     * case off the full width of an unsigned long - give it enough headroom
     * to prove this can't truncate. player_status_live() -> mr_player_
     * status_set() safely truncates again to the real 208-byte field, same
     * as every other status publish in this file. */
    char line[MR_PLAYER_STATUS_TEXT_MAX + 32];
    char title[48];

    if (pts_us < 0) return;
    diff = pts_us - position_status_last_pts_us;
    if (diff < 0) diff = -diff;
    if (position_status_last_pts_us >= 0 && diff < 1000000) return;
    position_status_last_pts_us = pts_us;

    secs = (unsigned long)(pts_us / 1000000);
    h = secs / 3600; m = (secs / 60) % 60; s = secs % 60;
    if (h) {
        snprintf(line, sizeof line, "%s | %lu:%02lu:%02lu",
                 playing_status_text, h, m, s);
        snprintf(title, sizeof title, "MintVID - %lu:%02lu:%02lu", h, m, s);
    } else {
        snprintf(line, sizeof line, "%s | %lu:%02lu",
                 playing_status_text, m, s);
        snprintf(title, sizeof title, "MintVID - %lu:%02lu", m, s);
    }
    player_status_live(playing_status_codec, line);
    /* A no-op on AGA (no .status hook, and no window title bar to update in
     * the first place) and harmless if a transient message (Buffering...,
     * Seeking...) is showing - this only ever runs right after a frame was
     * actually presented, which by definition means any such stall already
     * cleared, so there is nothing to clobber. Not shown in fullscreen, where
     * it would flash over the picture. */
    display_set_clock(disp, title);
}

static uint64_t monotonic_us(void);
static uint64_t benchmark_first_picture_begin_us, benchmark_first_picture_us;
static uint64_t benchmark_seek_begin_us, benchmark_max_seek_us;
static unsigned benchmark_completed_seeks;
static int benchmark_video;
static uint64_t benchmark_last_present_us, benchmark_present_gap_us;
static uint64_t benchmark_first_pts_us, benchmark_last_pts_us;
static unsigned long benchmark_timed_pictures;
static uint64_t benchmark_subtitle_us, benchmark_subtitle_max_us;
static unsigned long benchmark_subtitle_calls;
static uint64_t benchmark_pcm_sink_us;
static unsigned long benchmark_pcm_frames;
static mr_srt *subtitles;

static void close_subtitles(void)
{
    mr_srt_close(subtitles);
}

static void player_first_frame_presented(amiga_display *disp, int64_t pts_us)
{
    uint64_t shown = benchmark_video ? monotonic_us() : 0;
    if (benchmark_video) {
        uint64_t gap = shown - benchmark_last_present_us;
        if (benchmark_last_present_us && gap > benchmark_present_gap_us)
            benchmark_present_gap_us = gap;
        benchmark_last_present_us = shown;
        if (pts_us >= 0) {
            if (!benchmark_timed_pictures) benchmark_first_pts_us = (uint64_t)pts_us;
            benchmark_last_pts_us = (uint64_t)pts_us;
            benchmark_timed_pictures++;
        }
    }
    if (subtitles && pts_us >= 0) {
        display_show_subtitle(disp, mr_srt_at(subtitles, (uint64_t)pts_us));
        if (benchmark_video) {
            uint64_t elapsed = monotonic_us() - shown;
            benchmark_subtitle_us += elapsed;
            if (elapsed > benchmark_subtitle_max_us) benchmark_subtitle_max_us = elapsed;
            benchmark_subtitle_calls++;
        }
    }
    if (benchmark_first_picture_begin_us) {
        benchmark_first_picture_us = monotonic_us() - benchmark_first_picture_begin_us;
        benchmark_first_picture_begin_us = 0;
    }
    if (benchmark_seek_begin_us) {
        uint64_t elapsed = monotonic_us() - benchmark_seek_begin_us;
        benchmark_seek_begin_us = 0;
        if (elapsed > benchmark_max_seek_us) benchmark_max_seek_us = elapsed;
        benchmark_completed_seeks++;
    }
    if (!playing_status_published) {
        playing_status_published = 1;
        player_status(MR_PLAYER_STATE_PLAYING, playing_status_codec,
                      playing_status_text);
    }
    player_update_position(disp, pts_us);
}

/* Keep a failure status readable by the IPTV controller for a moment before we
 * exit, but bail out promptly if the controller asks us to stop. The controller
 * polls a few times a second, so a short hold is enough to be seen. */
static void status_hold(void)
{
    int i;
    for (i = 0; i < 20; i++) { /* up to ~2 s at 1/10 s ticks */
        if (SetSignal(0, 0) & (SIGBREAKF_CTRL_C | SIGBREAKF_CTRL_F))
            break;
        Delay(5);
    }
}

static void playback_timer_close(void);

static int playback_timer_open(void)
{
    timer_port = CreateMsgPort();
    if (!timer_port) return 0;
    timer_request = (struct timerequest *)CreateIORequest(timer_port,
                                                          sizeof *timer_request);
    if (!timer_request) {
        playback_timer_close();
        return 0;
    }
    if (OpenDevice((CONST_STRPTR)TIMERNAME, UNIT_MICROHZ,
                   (struct IORequest *)timer_request, 0) != 0) {
        playback_timer_close();
        return 0;
    }
    TimerBase = timer_request->tr_node.io_Device;
    return 1;
}

static void playback_timer_close(void)
{
    if (TimerBase && timer_request)
        CloseDevice((struct IORequest *)timer_request);
    TimerBase = NULL;
    if (timer_request) DeleteIORequest((struct IORequest *)timer_request);
    if (timer_port) DeleteMsgPort(timer_port);
    timer_request = NULL; timer_port = NULL;
}

/* Every main() exit, including resolver/stream failures, must release Amiga
 * device and library state explicitly. Repeated failed launches otherwise
 * leave timer.device requests and, on some libnix setups, socket/AmiSSL state
 * behind until reboot. All three shutdowns are idempotent. */
/* --time-only, flushed breadcrumbs: the last completed stage identifies
 * which cleanup call a Guru occurred in, without guessing from a screen. */
static void shutdown_checkpoint(int enabled, const char *stage)
{
    if (!enabled) return;
    printf("shutdown: %s\n", stage);
    Flush(Output());
}

static int mrplay_exit(int code)
{
    playback_timer_close();
    /* Stop and join the fetch worker before releasing this task's own
     * bsdsocket/AmiSSL state. hls_fetch_stop() cannot abandon the worker:
     * its entry point lives in this executable's segment, so main() must not
     * return until that task has acknowledged a complete owner-task cleanup. */
    chat_stop();
    hls_fetch_stop();
    mr_http_net_shutdown();
    control_port_close();
    return code;
}

/* Clamp a signed microsecond value to a non-negative uint64_t. */
static uint64_t s64_to_us(int64_t v) { return v > 0 ? (uint64_t)v : 0; }

typedef struct queued_video {
    unsigned char *rgb;
    size_t capacity;
    int fmt;                 /* a converting decoder's MR_PIX_* layout */
    int width, height, stride, dirty_y0, dirty_y1;
    uint64_t pts_us;
    uint64_t decoded_at_us;
} queued_video;

typedef struct playback_stats {
    uint64_t since_us, network_us, demux_us, audio_decode_us, video_decode_us;
    uint64_t convert_us, scale_us, display_us, sleep_requested_us, sleep_actual_us;
    uint64_t latency_us, refill_block_us, refill_delayed_ready_us;
    unsigned long video_decode_max_us, display_max_us, sleep_max_error_us;
    unsigned decoded, presented, late, dropped, samples;
    /* queued is decoded frames that actually made it into the ring buffer -
     * decoded but not queued (a full-queue/stale-skip/OOM drop, all counted
     * in `dropped` too) and queued but not yet presented (still sitting in
     * the live `qcount`) are the two gaps --live-diag's periodic report
     * exists to make visible. Always maintained (see its increment site by
     * queue_copy_*'s success check), not gated by want_time - it costs one
     * unsigned increment alongside the pre-existing qcount++. */
    unsigned queued;
    /* Which of skip_stale_output's three OR'd conditions actually caused
     * each stale-skip drop (see that site's own comment) - a frame can
     * match more than one, so these are contribution counts, not a
     * partition, and do not sum to the stale-skip share of `dropped`.
     * skip_pts_late is the one to watch on a live/network stream: it is
     * only meaningful once a packet's own PTS is rebased into the same
     * clock as mono_media_clock_us (container_pts_adjust_us), so a stream
     * that falls behind and never catches up will show this climbing
     * while decoded/queued/presented stop moving - see the Live HLS
     * playback stall notes in CLAUDE.md. Always maintained, not gated by
     * want_time. */
    unsigned skip_queue_full, skip_pts_late, skip_micro_rescue;
    uint64_t rtg_prepare_us, rtg_scale_us, rtg_convert_us, rtg_copy_us;
    uint64_t rtg_blit_us, rtg_clip_us, rtg_total_us;
    /* mr_display_timing::service_us's own accumulator - see its declaration
     * for why this exists: the cost of the service callback the backend
     * runs internally (Paula refill / due-frame presentation) was
     * previously invisible in every other rtg_* field despite being fully
     * present in rtg_total_us, making a slow service call look like an
     * unexplained gap in the breakdown instead of a named cost. */
    uint64_t rtg_service_us;
    unsigned long rtg_prepare_max_us, rtg_blit_max_us;
    uint64_t h264_input_us, h264_core_us, h264_output_us;
    unsigned long h264_input_max_us, h264_core_max_us, h264_output_max_us;
    uint64_t h264_mc_us, h264_deblock_us, h264_recon_us, h264_intra_us;
    unsigned long h264_mc_max_us, h264_deblock_max_us, h264_recon_max_us;
    unsigned long h264_intra_max_us;
    uint64_t h264_bin_us, h264_bin_count, h264_coeff_us, h264_coeff_count;
    uint64_t h264_mvpred_us, h264_mvpred_count;
    uint64_t h264_mbinfo_us, h264_mbinfo_count;
    uint64_t h264_mbparse_us, h264_mbparse_count;
    uint64_t h264_intramb_us, h264_intramb_count;
    uint64_t h264_terminate_us, h264_terminate_count;
    uint64_t h264_mbtype_us, h264_mbtype_count;
    uint64_t rescue_us;
    unsigned rescue_entries, rescue_packets, rescue_audio_packets;
    unsigned rescue_video_decoded, rescue_video_queued, rescue_video_skipped;
    unsigned rescue_critical, rescue_noncritical, rescue_video_replaced;
    uint64_t rescue_newest_retained_pts_us;
    int64_t rescue_post_lateness_us;
    unsigned long rescue_max_us;
    unsigned rescue_exit_target, rescue_exit_limit, rescue_exit_eof;
    long rescue_min_margin_ms;
    unsigned rescue_negative_margin, rescue_hw_starvations;
    unsigned dropped_after_scale;
    unsigned long audio_before, audio_after;
    uint64_t frame_pts_us, audio_clock_us;
    int64_t calculated_lateness_us;
    unsigned queue_head, dropped_in_pass, timing_rebases;
    mr_display_timing last_rtg;
    uint64_t yuv_indexed_us;
    unsigned long yuv_indexed_max_us;
    unsigned yuv_indexed_frames;
    uint64_t yuv_rgb_us;
    unsigned long yuv_rgb_max_us;
    unsigned yuv_rgb_frames;
    uint64_t yuv_overlay_us;
    unsigned long yuv_overlay_max_us;
    unsigned yuv_overlay_frames;
    uint64_t micro_rescue_us;
    unsigned long micro_rescue_max_us;
    unsigned micro_rescue_entries, micro_rescue_frames_skipped;
    unsigned micro_rescue_exit_recovered, micro_rescue_exit_timeout;
    /* Packet-interleave diagnostic: how the demuxer is actually alternating
     * audio/video packets, not just how long each one costs to decode.
     * video_packets/audio_packets are this window's raw counts;
     * max_video_run is the longest run of consecutive video packets
     * mr_demux_next_packet() handed back with no audio packet in between
     * (see video_run's own declaration) - a large value here for a
     * container whose audio needs real per-packet decode work (MP2) points
     * straight at the demuxer's own interleaving, rather than at decode or
     * display cost, as the reason the software audio FIFO went short
     * enough to trigger audio-rescue. */
    unsigned video_packets, audio_packets;
    unsigned long max_video_run;
    /* Scheduler-cadence diagnostic: the longest real wall-clock gap between
     * two consecutive calls to mr_demux_next_packet() - see
     * last_packet_call_us's own declaration. A large value here even when
     * max_video_run stays small means the demuxer's own interleaving is
     * fine and something else (can_decode's gating, or the presentation/
     * deadline loop simply not reaching a decode at all for a stretch) is
     * what starved the audio FIFO between packets. */
    unsigned long max_packet_gap_us;
} playback_stats;

/*
 * Present-during-fetch context.
 *
 * The player is single-threaded: while it is parked in a blocking segment fetch
 * (mr_demux_next_packet -> HLS segment open/read) the main loop cannot reach its
 * own presentation path, so without help the picture freezes for the whole
 * fetch. The demux/decoder/display service hooks already pump
 * service_audio_for_display() throughout that stall to keep Paula fed; this
 * struct lets that same callback also advance video, presenting frames from the
 * already-decoded queue as they fall due against the audio clock.
 *
 * This is NOT a second presenter racing the loop. The main loop hands the queue
 * to the callback only for the duration of the blocking read (vp->released) and
 * re-reads qhead/qcount afterwards, so exactly one side ever touches the queue
 * at a time - single task, no lock, nothing to kill on teardown. `presenting`
 * guards the reentrancy a blit's own service pump would otherwise cause. All
 * fields point at the scheduler's live locals so the two paths share one queue.
 */
typedef struct video_presenter {
    int                  released;      /* main loop blocked: callback may present */
    int                  presenting;    /* reentrancy guard (a blit re-enters us)  */
    amiga_display       *disp;
    mr_audio            *audio;
    media_clock         *mc;
    const mr_video_info *vi;
    queued_video        *vq;
    int                  video_cap;        /* ring modulus - see main()'s sizing     */
    int                 *qhead, *qcount;
    int                 *playback_started;
    uint64_t            *mono_base_us;
    int                 *frames;
    playback_stats      *stats;
    int                  want_time;
    int                  verbose_time;
    /* Set once from display_supports_indexed() after display_open(). When set,
     * the queue holds pre-dithered one-byte palette indices (queue_copy_indexed)
     * instead of RGB24, and this presenter must blit them with
     * display_show_indexed() instead of display_show_rgb(). */
    int                  use_indexed;
    /* P96 native BGR queue: present with display_show_bgr24(). */
    int                  use_bgr;
    /* A converting decoder's rows in this MR_PIX_* layout: present with
     * display_show_native(). -1 for every other queue. */
    int                  codec_fmt;
    /* P96 16-bit screen queue: present with display_show_rgb565(). */
    int                  use_rgb565;
    int                  use_yuv422;
} video_presenter;

typedef struct scheduler_trace {
    mr_audio *audio;
    const char *phase, *previous_phase;
    uint64_t phase_started_us, previous_duration_us, last_service_us;
    uint64_t sleep_requested_us, sleep_actual_us;
    uint64_t last_clock_trace_us;
    uint64_t last_rescue_print_us;
    uint64_t last_audio_gap_print_us;
    unsigned long delay_ticks;
    int enabled;
    /* --live-diag: independent of `enabled` (which is want_time). Checked by
     * service_audio_for_display()'s heartbeat - see live_diag_report() and
     * that heartbeat's own CLOCKS_PER_SEC-gated check. live_diag_last_clock
     * is a plain clock() reading (not monotonic_us()'s ReadEClock+64-bit-
     * divide chain), rate-limiting the heartbeat to about once a second
     * regardless of how often service_audio_for_display() itself is called. */
    int live_diag;
    clock_t live_diag_last_clock;
    video_presenter *presenter;        /* NULL until the scheduler wires it up   */
} scheduler_trace;

static uint64_t video_frame_period_us(uint32_t rate, uint32_t scale);

static void trace_phase(scheduler_trace *trace, const char *phase)
{
    uint64_t now;
    /* trace->phase/phase_started_us/previous_phase/previous_duration_us are
     * only ever read by service_audio_for_display's --time audio-gap
     * message - never by real scheduling/pacing logic - so there is no
     * reason to pay for a monotonic_us() (ReadEClock + 64-bit divide) on
     * every one of this function's many per-frame call sites when --time
     * was not requested. */
    if (!trace) return;
    if (!trace->enabled) {
        if (trace->live_diag) trace->phase = phase;
        return;
    }
    now = monotonic_us();
    if (trace->phase) {
        trace->previous_phase = trace->phase;
        trace->previous_duration_us = now - trace->phase_started_us;
    }
    trace->phase = phase;
    trace->phase_started_us = now;
}

static void show_queued_picture(video_presenter *vp, const queued_video *front)
{
    if (vp->use_indexed)
        display_show_indexed(vp->disp, front->rgb, front->width, front->height,
                             front->stride, front->dirty_y0, front->dirty_y1);
    else if (vp->codec_fmt >= 0)
        display_show_native(vp->disp, front->fmt, front->rgb, front->width,
                            front->height, front->stride, front->dirty_y0,
                            front->dirty_y1);
    else if (vp->use_bgr)
        display_show_bgr24(vp->disp, front->rgb, front->width, front->height,
                           front->stride, front->dirty_y0, front->dirty_y1);
    else if (vp->use_rgb565)
        display_show_rgb565(vp->disp, front->rgb, front->width, front->height,
                            front->stride, front->dirty_y0, front->dirty_y1);
    else if (vp->use_yuv422)
        display_show_yuv422(vp->disp, front->rgb, front->width, front->height,
                            front->stride, front->dirty_y0, front->dirty_y1);
    else
        display_show_rgb(vp->disp, front->rgb, front->width, front->height,
                         front->stride, front->dirty_y0, front->dirty_y1);
}

/*
 * Present the queue's front frame if it is due, from inside a service pump.
 *
 * Runs only while the main loop has released the queue (vp->released) for a
 * blocking fetch or decoder call, so it never contends with the loop's own
 * presentation path.
 * It mirrors the scheduler's media-clock derivation and its "drop frames more
 * than a period overdue, keep the newest" policy, so presenting here looks
 * identical to presenting from the loop - it just happens while the one task is
 * otherwise waiting on I/O or decoding. At most one frame is blitted per
 * call. The loop re-reads qhead/qcount on return. `presenting` swallows the nested
 * service call display_show_rgb's own pump triggers.
 */
static void present_service_frame(video_presenter *vp)
{
    media_clock *mc;
    uint64_t period_us, master_clock_us, now;
    int64_t late_us;
    queued_video *front;
    uint64_t display_started = 0;

    if (!vp || !vp->released || vp->presenting) return;
    if (!*vp->playback_started || *vp->qcount <= 0) return;
    vp->presenting = 1;

    mc = vp->mc;
    now = monotonic_us();
    period_us = video_frame_period_us(vp->vi->rate, vp->vi->scale);

    /* Same master clock the scheduler uses: the audio clock when present (with
     * its starvation holdover), the monotonic fallback otherwise. */
    if (vp->audio)
        master_clock_us = current_media_clock_us(mc, 1, audio_starved(vp->audio),
                                                 audio_elapsed_us(vp->audio),
                                                 vp->verbose_time);
    else {
        mc->source = MCLOCK_MONO;
        master_clock_us = now - *vp->mono_base_us;
    }

    front = &vp->vq[*vp->qhead];
    late_us = (int64_t)master_clock_us - (int64_t)front->pts_us;

    /* Front not due yet: leave it for a later service tick or the loop. */
    if (late_us < -(int64_t)PRESENTATION_GUARD_US) { vp->presenting = 0; return; }

    /* Resync to the clock rather than replay a backlog when the stall clears:
     * drop frames a whole period or more overdue, keeping the newest. */
    while (late_us > (int64_t)period_us && *vp->qcount > 1) {
        vp->stats->dropped++;
        *vp->qhead = (*vp->qhead + 1) % vp->video_cap;
        (*vp->qcount)--;
        front = &vp->vq[*vp->qhead];
        late_us = (int64_t)master_clock_us - (int64_t)front->pts_us;
    }
    if (late_us > 0) vp->stats->late++;

    if (h264_pipeline_diag_enabled && h264_pipeline_stage < 4) {
        h264_pipeline_checkpoint_player("pre-display-service",
                                        *vp->qcount, *vp->playback_started);
        h264_pipeline_stage = 4;
    }
    if (vp->want_time) display_started = monotonic_us();
    show_queued_picture(vp, front);
    player_first_frame_presented(vp->disp, (int64_t)front->pts_us);
    if (h264_pipeline_diag_enabled && h264_pipeline_stage < 5) {
        h264_pipeline_checkpoint_player("post-display-service",
                                        *vp->qcount, *vp->playback_started);
        h264_pipeline_stage = 5;
    }
    /* latency_us only ever feeds the --time report's "latency=" figure. */
    if (vp->want_time) {
        unsigned long enc_ms = 0, blit_ms = 0;
        uint64_t finished = monotonic_us();
        uint64_t elapsed = finished - display_started;
        vp->stats->display_us += elapsed;
        if (elapsed > vp->stats->display_max_us)
            vp->stats->display_max_us = (unsigned long)elapsed;
        display_aga_frame_timing(&enc_ms, &blit_ms);
        vp->stats->convert_us += (uint64_t)enc_ms * 1000;
        vp->stats->latency_us += finished - front->decoded_at_us;
    }
    vp->stats->presented++;
    if (vp->frames) (*vp->frames)++;
    *vp->qhead = (*vp->qhead + 1) % vp->video_cap;
    (*vp->qcount)--;
    vp->presenting = 0;
}

/* --live-diag: one state line, printed only when the flag is on. Safe with
 * an incomplete presenter (NULL, or not yet wired up by the scheduler -
 * see video_presenter's own "NULL until the scheduler wires it up" note):
 * every field is read through its own guard, so this can be (and is)
 * called from points in main() that run before playback even starts, as
 * well as from inside service_audio_for_display()'s heartbeat below. */
static void live_diag_report(scheduler_trace *trace, const char *tag)
{
    video_presenter *vp;
    if (!trace || !trace->live_diag) return;
    vp = trace->presenter;
    printf("live-diag: %s phase=%s qcount=%d audio-buffered=%lu ms decoded=%u "
           "queued=%u presented=%u dropped=%u "
           "skip-queue-full=%u skip-pts-late=%u skip-micro-rescue=%u "
           "playback-started=%d\n",
           tag, trace->phase ? trace->phase : "startup",
           vp && vp->qcount ? *vp->qcount : -1,
           trace->audio ? audio_buffered_ms(trace->audio) : 0UL,
           vp && vp->stats ? vp->stats->decoded : 0U,
           vp && vp->stats ? vp->stats->queued : 0U,
           vp && vp->stats ? vp->stats->presented : 0U,
           vp && vp->stats ? vp->stats->dropped : 0U,
           vp && vp->stats ? vp->stats->skip_queue_full : 0U,
           vp && vp->stats ? vp->stats->skip_pts_late : 0U,
           vp && vp->stats ? vp->stats->skip_micro_rescue : 0U,
           vp && vp->playback_started ? *vp->playback_started : -1);
}

static void service_audio_for_display(void *opaque)
{
    scheduler_trace *trace = (scheduler_trace *)opaque;
    /* now/last_service_us only ever feed the --time audio-gap diagnostic
     * below - monotonic_us() is a ReadEClock() call plus a 64-bit tick-to-
     * microsecond divide, and this callback runs from deep inside the YUV
     * conversion loop (about 22 times per decoded frame at 360p), so paying
     * for two of those per call on a normal (non---time) run is a real,
     * pointless tax on a 50 MHz 060. Skip both when nobody is watching. */
    if (trace->enabled) {
        uint64_t now = monotonic_us();
        /* monotonic_us() can land one tick's worth of rounding behind its
         * own previous reading (EClock ticks converted with integer
         * division). Guard the subtraction so that never-quite-monotonic
         * hair does not underflow into an "impossible" multi-day gap - as
         * seen in the field as audio-gap=1271310319 ms, i.e. (uint64_t)-1us
         * truncated to 32 bits. */
        /* This callback runs from inside cgx_show()'s per-strip loop - up to
         * ~22 times per decoded frame at 360p, 4 times even at this file's
         * tiny 134x100 - so an unthrottled printf() here every time the gap
         * exceeds 40ms turns --time itself into the dominant cost once
         * things are already behind (each print competing for the same CPU
         * that's trying to catch audio back up). Confirmed on real hardware:
         * --time measurably slows playback down, which was inflating the
         * very numbers meant to diagnose the slowdown. Rate-limit the print
         * exactly like the other --time diagnostics (clock-trace,
         * audio-rescue) already do, without touching the gap detection
         * itself - last_service_us still updates every call so the *next*
         * gap is measured from a real service point, not from whenever this
         * function last got to print. */
        if (trace->last_service_us && now > trace->last_service_us &&
            now - trace->last_service_us > 40000ULL &&
            now - trace->last_audio_gap_print_us >= CLOCK_TRACE_MIN_INTERVAL_US) {
            trace->last_audio_gap_print_us = now;
            printf("audio-gap=%lu ms phase=%s phase-duration=%lu ms previous-phase=%s "
                   "previous-duration=%lu ms sleep-request=%lu ms "
                   "sleep-actual=%lu ms delay-ticks=%lu\n",
                   (unsigned long)((now - trace->last_service_us) / 1000),
                   trace->phase ? trace->phase : "unknown",
                   (unsigned long)((now - trace->phase_started_us) / 1000),
                   trace->previous_phase ? trace->previous_phase : "none",
                   (unsigned long)(trace->previous_duration_us / 1000),
                   (unsigned long)(trace->sleep_requested_us / 1000),
                   (unsigned long)(trace->sleep_actual_us / 1000),
                   trace->delay_ticks);
        }
        audio_service(trace->audio);
        trace->last_service_us = monotonic_us();
    } else {
        audio_service(trace->audio);
    }
    /* Audio first (it is the master clock), then advance video against it if the
     * scheduler has released the queue for a blocking fetch. */
    if (trace->presenter) present_service_frame(trace->presenter);
    /* --live-diag heartbeat. This function is the one thing still reachable
     * while the main loop itself is parked deep inside a blocking network
     * read (via service_player_during_io() from hls_fetch_wait_busy()'s
     * ~20 ms poll, or via mr_ts.c's own every-16-TS-packet service call) -
     * exactly the case a genuine stall (a hung DNS lookup, a wedged TCP
     * read) needs a periodic report to be visible at all, rather than only
     * ever seeing the state at the moment a blocking call finally returns.
     * clock() (not monotonic_us()) rate-limits this to keep the cost of
     * being on to one cheap libc call per invocation, no EClock/divide
     * chain, and only when a caller actually asked for it. */
    if (trace->live_diag) {
        clock_t now_c = clock();
        if (!trace->live_diag_last_clock ||
            (unsigned long)(now_c - trace->live_diag_last_clock) >=
                (unsigned long)CLOCKS_PER_SEC) {
            trace->live_diag_last_clock = now_c;
            live_diag_report(trace, "tick");
        }
    }
}

/* EClock is per-machine monotonic and normally much finer than the 20 ms DOS
 * tick. Keeping all scheduling in integer microseconds avoids truncating a
 * 25 fps period into alternating/coarse Delay() ticks. */
static uint64_t monotonic_us(void)
{
    struct EClockVal value;
    ULONG frequency = TimerBase ? ReadEClock(&value) : 0;
    uint64_t ticks = ((uint64_t)value.ev_hi << 32) | value.ev_lo;
    /* This is the player's main clock - called from dozens of sites in this
     * file, many unconditional (real scheduling/pacing decisions, not just
     * --time diagnostics). ticks grows for the whole session and frequency
     * is only known at runtime, so plain `ticks * 1000000ULL / frequency`
     * is a 64-bit multiply-then-divide by a runtime value on every call -
     * GCC always routes that through libgcc's __muldi3/__udivdi3 on m68k,
     * on every CPU tier (see core/mr_muldiv64.h and the identical fix
     * already applied to audio_paula.c's own audio_now_us() - this is that
     * same duplicated pattern, just in the player's main clock instead of
     * the Paula backend's, and called far more often). frequency
     * (ReadEClock's tick rate, a few hundred kHz on real Amiga hardware)
     * comfortably fits mr_u64_div_u24's 2^24 bound. The clock() fallback
     * only runs when timer.device is unavailable (uncommon on real Amiga
     * hardware) and still divides by CLOCKS_PER_SEC - a compile-time
     * constant, but m68k-linux-gnu-gcc -S confirms GCC never folds *any*
     * 64-bit divide into a reciprocal multiply on m68k, constant divisor or
     * not (jsr __divdi3 either way) - left as the plain divide since this
     * path is rarely exercised, not because the constant makes it free. */
    return frequency ? mr_u64_div_u24(mr_u64_mul_u32(ticks, 1000000u), frequency) :
           (uint64_t)clock() * 1000000ULL / CLOCKS_PER_SEC;
}

/* vi->rate/vi->scale (fps = rate/scale) are fixed for a stream's whole
 * playback but only known at runtime, and this is recomputed from them on
 * every single main-loop iteration (not gated by --time, not audio-
 * specific: unlike the sites above, this one also runs for video-only
 * playback) at four call sites in this file - same libgcc-call cost as
 * monotonic_us() above, just for the frame period instead of the clock.
 * rate is a real-file frame-rate denominator and every sane value
 * comfortably fits mr_u64_div_u24's 2^24 bound, but unlike a Paula output
 * rate (architecturally bounded by MIN_PERIOD) there is no hardware fact
 * backing that here - only convention - so this falls back to the plain
 * divide instead of trusting the bound blindly for a value that also drives
 * A/V sync correctness, not just speed. */
static uint64_t video_frame_period_us(uint32_t rate, uint32_t scale)
{
    uint32_t num = scale ? scale : 1;
    if (!rate) return 83333ULL;
    if (rate < (1u << 24))
        return mr_u64_div_u24(mr_u64_mul_u32(num, 1000000u), rate);
    return (uint64_t)num * 1000000ULL / rate;
}

static void paced_sleep(uint64_t usec, scheduler_trace *trace,
                        playback_stats *st)
{
    uint64_t begin, end;
    if (!usec) return;
    begin = monotonic_us();
    trace_phase(trace, "paced-sleep");
    trace->sleep_requested_us = usec;
    trace->sleep_actual_us = 0;
    trace->delay_ticks = 0;
    st->sleep_requested_us += usec;
    /* Delay is only the coarse backoff. Recheck the absolute deadline so an
     * oversleep is measured rather than carried into the next frame.
     * service_audio_for_display() calls used to bracket this spin, but
     * presenter.released (the only thing that makes that call do anything
     * beyond a no-op audio_service()) is set only around the one blocking
     * mr_demux_next_packet() call far below - never while pacing a sleep -
     * so they never presented a frame or fed audio here; Paula's own
     * worker task keeps running regardless. See trace_phase()'s own
     * comment for the matching monotonic_us() reasoning. */
    while ((end = monotonic_us()) - begin < usec) {
        uint64_t left = usec - (end - begin);
        /* A one-tick Delay is a forced 20 ms oversleep for short deadlines.
         * Spin on EClock until at least two ticks remain. */
        if (left > 40000) {
            LONG ticks = (LONG)((left - 20000) / 20000);
            uint64_t delay_begin = monotonic_us();
            if (ticks < 1) ticks = 1;
            trace->delay_ticks = (unsigned long)ticks;
            Delay(ticks);
            trace->sleep_actual_us += monotonic_us() - delay_begin;
        }
    }
    end = monotonic_us();
    st->sleep_actual_us += end - begin;
    trace->sleep_actual_us = end - begin;
    if (end - begin > usec && end - begin - usec > st->sleep_max_error_us)
        st->sleep_max_error_us = (unsigned long)(end - begin - usec);
}

static int queue_copy(queued_video *q, const mr_frame *fr, uint64_t pts,
                      uint64_t decoded_at)
{
    size_t bytes = (size_t)fr->stride * fr->height;
    if (q->capacity < bytes) {
        unsigned char *p = (unsigned char *)realloc(q->rgb, bytes);
        if (!p) return 0;
        q->rgb = p; q->capacity = bytes;
    }
    memcpy(q->rgb, fr->data, bytes);
    q->fmt = fr->fmt;
    q->width = fr->width; q->height = fr->height; q->stride = fr->stride;
    q->dirty_y0 = fr->dirty_y0; q->dirty_y1 = fr->dirty_y1;
    q->pts_us = pts; q->decoded_at_us = decoded_at;
    return 1;
}

/* H.264 RGB-display path: convert libavc's borrowed YUV420P planes directly
 * into the queue slot.  The old path converted into mr_h264.c's persistent
 * full-frame RGB buffer and immediately memcpy'd that whole buffer here.
 * Writing the conversion result straight to q->rgb removes that extra RGB
 * framebuffer and one complete RGB24 read+write pass per queued frame while
 * preserving the display-facing queue format and all CGX/P96 code unchanged.
 * It also defers conversion until after the scheduler's retain/drop decision,
 * so an overload frame discarded before queueing never pays RGB conversion.
 * The service hook is the same audio/presenter callback formerly used inside
 * mr_h264.c's conversion and remains safe here: the queue is not published
 * (qcount is not incremented) until this function returns. */
/* queue_copy_yuv_rgb24()'s output layouts. RGB565 is one native uint16_t
 * per pixel for a 16-bit P96 screen: the display then copies rows instead of
 * repacking each pixel, which cost ~34 ms per 720p frame under WinUAE. */
enum { QUEUE_RGB24 = 0, QUEUE_BGR24 = 1, QUEUE_RGB565 = 2 };

static int queue_copy_yuv_rgb24(queued_video *q, const mr_frame *fr,
                                uint64_t pts, uint64_t decoded_at, int layout,
                                int half, mr_yuv_service_fn service,
                                void *service_opaque)
{
    size_t stride, bytes, bpp = layout == QUEUE_RGB565 ? 2u : 3u;
    int out_w, out_h;
    if (!q || !fr || fr->fmt != MR_PIX_YUV420P ||
        !fr->data || !fr->u_data || !fr->v_data ||
        fr->width <= 0 || fr->height <= 0)
        return 0;
    /* RTG Half: one output pixel per 2x2 source block - see
     * mr_yuv420_to_rgb24_half(). */
    out_w = half ? fr->width / 2 : fr->width;
    out_h = half ? fr->height / 2 : fr->height;
    if (out_w <= 0 || out_h <= 0) return 0;
    if ((size_t)out_w > (size_t)-1 / bpp) return 0;
    stride = (size_t)out_w * bpp;
    if ((size_t)out_h > (size_t)-1 / stride) return 0;
    bytes = stride * (size_t)out_h;
    if (q->capacity < bytes) {
        unsigned char *p = (unsigned char *)realloc(q->rgb, bytes);
        if (!p) return 0;
        q->rgb = p; q->capacity = bytes;
    }
    if (layout == QUEUE_RGB565 && half)
        mr_yuv420_to_rgb565_half(q->rgb, (int)stride,
                                 fr->data, fr->stride,
                                 fr->u_data, fr->u_stride,
                                 fr->v_data, fr->v_stride,
                                 fr->width, fr->height, service,
                                 service_opaque);
    else if (layout == QUEUE_RGB565)
        mr_yuv420_to_rgb565(q->rgb, (int)stride,
                            fr->data, fr->stride,
                            fr->u_data, fr->u_stride,
                            fr->v_data, fr->v_stride,
                            fr->width, fr->height, service, service_opaque);
    else if (half && layout == QUEUE_BGR24)
        mr_yuv420_to_bgr24_half(q->rgb, (int)stride,
                                fr->data, fr->stride,
                                fr->u_data, fr->u_stride,
                                fr->v_data, fr->v_stride,
                                fr->width, fr->height, service, service_opaque);
    else if (half)
        mr_yuv420_to_rgb24_half(q->rgb, (int)stride,
                                fr->data, fr->stride,
                                fr->u_data, fr->u_stride,
                                fr->v_data, fr->v_stride,
                                fr->width, fr->height, service, service_opaque);
    else if (layout == QUEUE_BGR24)
        mr_yuv420_to_bgr24(q->rgb, (int)stride,
                           fr->data, fr->stride,
                           fr->u_data, fr->u_stride,
                           fr->v_data, fr->v_stride,
                           fr->width, fr->height, service, service_opaque);
    else
        mr_yuv420_to_rgb24(q->rgb, (int)stride,
                           fr->data, fr->stride,
                           fr->u_data, fr->u_stride,
                           fr->v_data, fr->v_stride,
                           fr->width, fr->height, service, service_opaque);
    q->width = out_w; q->height = out_h; q->stride = (int)stride;
    q->dirty_y0 = half ? fr->dirty_y0 / 2 : fr->dirty_y0;
    q->dirty_y1 = half ? (fr->dirty_y1 + 1) / 2 : fr->dirty_y1;
    if (q->dirty_y1 > out_h) q->dirty_y1 = out_h;
    q->pts_us = pts; q->decoded_at_us = decoded_at;
    return 1;
}

/* P96 overlay path: retain the decoder's luma/chroma values and only repack
 * planar 4:2:0 into RiVA's packed Y4U2V2 surface layout. This is a byte
 * shuffle, not the much more expensive YUV->RGB conversion used by ordinary
 * RTG backends. */
static int queue_copy_yuv422(queued_video *q, const mr_frame *fr,
                             uint64_t pts, uint64_t decoded_at,
                             mr_yuv_service_fn service,
                             void *service_opaque)
{
    size_t stride, bytes;
    if (!q || !fr || fr->fmt != MR_PIX_YUV420P ||
        !fr->data || !fr->u_data || !fr->v_data ||
        fr->width <= 0 || fr->height <= 0 || (fr->width & 1))
        return 0;
    if ((size_t)fr->width > (size_t)-1 / 2u) return 0;
    stride = (size_t)fr->width * 2u;
    if ((size_t)fr->height > (size_t)-1 / stride) return 0;
    bytes = stride * (size_t)fr->height;
    if (q->capacity < bytes) {
        unsigned char *p = (unsigned char *)realloc(q->rgb, bytes);
        if (!p) return 0;
        q->rgb = p; q->capacity = bytes;
    }
    if (!mr_yuv420_to_y4u2v2(q->rgb, (int)stride,
                              fr->data, fr->stride,
                              fr->u_data, fr->u_stride,
                              fr->v_data, fr->v_stride,
                              fr->width, fr->height,
                              service, service_opaque))
        return 0;
    q->width = fr->width; q->height = fr->height; q->stride = (int)stride;
    q->dirty_y0 = fr->dirty_y0; q->dirty_y1 = fr->dirty_y1;
    q->pts_us = pts; q->decoded_at_us = decoded_at;
    return 1;
}

/*
 * Same contract as queue_copy(), but for a display that can accept an
 * indexed frame directly (display_supports_indexed() - see display_backend.h
 * and aga_supports_indexed()). Dithers straight into the queue slot instead
 * of memcpy'ing an RGB24 frame that display_show_rgb's AGA backend would only
 * dither (again) at presentation time - cutting the ~w*h*3-byte RGB24 copy
 * out of this pipeline stage entirely and leaving the display side a cheap
 * per-row byte copy instead of a per-pixel LUT pass.
 *
 * Dithers the whole frame every call, exactly like queue_copy()'s full-buffer
 * memcpy above: fr->data is the decoder's persistent framebuffer (every row
 * holds valid pixel data, not just the dirty ones), and this queue slot is
 * reused by unrelated frames between visits, so dithering only [dirty_y0,
 * dirty_y1) would leave stale rows from whatever frame last occupied it.
 */
static int queue_copy_indexed(queued_video *q, const mr_frame *fr, uint64_t pts,
                              uint64_t decoded_at, int indexed_depth)
{
    size_t bytes = (size_t)fr->width * (size_t)fr->height;
    if (q->capacity < bytes) {
        unsigned char *p = (unsigned char *)realloc(q->rgb, bytes);
        if (!p) return 0;
        q->rgb = p; q->capacity = bytes;
    }
    mr_dither_rgb_indexed(fr->data, fr->width, fr->height, fr->stride,
                          q->rgb, fr->width, 0, indexed_depth);
    q->width = fr->width; q->height = fr->height; q->stride = fr->width;
    q->dirty_y0 = fr->dirty_y0; q->dirty_y1 = fr->dirty_y1;
    q->pts_us = pts; q->decoded_at_us = decoded_at;
    return 1;
}

/*
 * Same contract as queue_copy_indexed(), but for the AGA resize case
 * (display_supports_yuv_indexed() - see display_backend.h and
 * aga_supports_yuv_indexed()): fr must be a MR_PIX_YUV420P frame
 * (mr_h264_set_yuv_output() enabled), and dst_w/dst_h/vscale/ham are
 * display_supports_yuv_indexed()'s own output for this session. Converts
 * straight from the decoder's YUV planes to chunky pixels at the display's
 * fitted size in one pass - no RGB24 buffer, full resolution or resized,
 * ever exists on this path.
 *
 * ham is 0 for palette indices (core/mr_yuv_dither.h) or 6/8 for HAM6/HAM8
 * pixel bytes (core/mr_yuv_ham.h); both fill the same one-byte-per-pixel
 * slot and are presented identically by display_show_indexed(). HAM is only
 * ever reported for the exact vertical downscale.
 *
 * vscale > 0 selects the exact vertical-only downscale (hand-tuned m68k
 * assembly on the indexed side); vscale == 0 selects the general 2D
 * nearest-neighbour path for every other resize shape, including an upscale
 * (e.g. a 192x108 mobile HLS variant fitted up to a 320x180 AGA screen).
 */
/* --ham-dither: HAM (Dither), for the direct YUV->HAM queue path below. The
 * display backend gets the same choice through display_set_ham_dither(). */
static int g_ham_dither = 0;

static int queue_copy_yuv_indexed(queued_video *q, const mr_frame *fr,
                                  uint64_t pts, uint64_t decoded_at,
                                  int dst_w, int dst_h, int vscale,
                                  int indexed_depth, int ham)
{
    size_t bytes = (size_t)dst_w * (size_t)dst_h;
    if (q->capacity < bytes) {
        unsigned char *p = (unsigned char *)realloc(q->rgb, bytes);
        if (!p) return 0;
        q->rgb = p; q->capacity = bytes;
    }
    if (mr_yuv_planar_queue_is_active() && mr_yuv_planar_queue_depth() == 5)
        mr_yuv420_fused32(fr->data, fr->stride, fr->u_data, fr->u_stride,
                         fr->v_data, fr->v_stride, fr->width, fr->height,
                         q->rgb, mr_yuv_planar_queue_visible_width(), dst_h, dst_w, 0);
    else if (ham)
        /* aga_supports_yuv_indexed() only reports ham for the exact vertical
         * downscale, so vscale is always > 1 here - see core/mr_yuv_ham.h for
         * why the other shapes stay on aga_show()'s three-stage path. */
        mr_yuv420_ham_encode_ex(fr->data, fr->stride, fr->u_data,
                                fr->u_stride, fr->v_data, fr->v_stride,
                                fr->width, fr->height, vscale, ham,
                                g_ham_dither, q->rgb, dst_w);
    else if (vscale > 0)
        mr_yuv420_dither_indexed(fr->data, fr->stride, fr->u_data,
                                 fr->u_stride, fr->v_data, fr->v_stride,
                                 fr->width, fr->height, vscale, indexed_depth,
                                 q->rgb, dst_w, 0);
    else
        mr_yuv420_dither_indexed_resize(
            fr->data, fr->stride, fr->u_data, fr->u_stride, fr->v_data,
            fr->v_stride, fr->width, fr->height, indexed_depth, q->rgb,
            dst_w, dst_h, dst_w, 0);
    q->width = dst_w; q->height = dst_h; q->stride = dst_w;
    q->dirty_y0 = 0; q->dirty_y1 = dst_h;
    q->pts_us = pts; q->decoded_at_us = decoded_at;
    return 1;
}

static unsigned long average_hundredths(uint64_t usec, unsigned count)
{
    return count ? (unsigned long)(usec / ((uint64_t)count * 10ULL)) : 0;
}

static unsigned long rate_hundredths(unsigned count, uint64_t elapsed_us)
{
    return elapsed_us
         ? (unsigned long)((uint64_t)count * 100000000ULL / elapsed_us) : 0;
}

static void report_stats(playback_stats *st, mr_audio *audio, mr_demux *demux,
                         scheduler_trace *trace, int depth, uint64_t now)
{
    uint64_t elapsed_us = now - st->since_us;
    unsigned long vd = average_hundredths(st->video_decode_us, st->decoded);
    unsigned long dm = average_hundredths(st->demux_us, st->samples);
    unsigned long ad = average_hundredths(st->audio_decode_us, st->samples);
    unsigned long cv = average_hundredths(st->convert_us, st->presented);
    unsigned long sc = average_hundredths(st->scale_us, st->presented);
    unsigned long yi = average_hundredths(st->yuv_indexed_us,
                                          st->yuv_indexed_frames);
    unsigned long yr = average_hundredths(st->yuv_rgb_us,
                                          st->yuv_rgb_frames);
    unsigned long yo = average_hundredths(st->yuv_overlay_us,
                                          st->yuv_overlay_frames);
    unsigned long ds = average_hundredths(st->display_us, st->presented);
    unsigned long la = average_hundredths(st->latency_us, st->presented);
    unsigned long pf = rate_hundredths(st->presented, elapsed_us);
    unsigned long df = rate_hundredths(st->decoded, elapsed_us);
    mr_source_timing io;
    mr_audio_diagnostics audio_diag;
    mr_demux_timing demux_timing;
    mr_source_timing_get(&io);
    audio_diagnostics(audio, &audio_diag);
    mr_demux_timing_get(demux, &demux_timing, 1);
    printf("rtg timing: vdecode=%lu.%02lu/%lu ms network-blocked=%lu ms "
           "hls-segment=%lu ms demux=%lu.%02lu ms adecode=%lu.%02lu ms "
           "convert=%lu.%02lu ms scale=%lu.%02lu ms "
           "yuv-indexed=%lu.%02lu/%lu ms yuv-rgb=%lu.%02lu/%lu ms "
           "yuv-overlay=%lu.%02lu/%lu ms "
           "display=%lu.%02lu/%lu ms "
           "audio-buffered=%lu ms vqueue=%d late=%u dropped=%u "
           "presented=%lu.%02lu fps decoded=%lu.%02lu fps sleep=%lu/%lu ms "
           "sleep-max-error=%lu us latency=%lu.%02lu ms "
           "refill-blocked=%lu ms ready-delayed-by-refill=%lu ms "
           "vpkts=%u apkts=%u max-video-run=%lu max-packet-gap=%lu ms\n",
           vd / 100, vd % 100, st->video_decode_max_us / 1000,
           (unsigned long)(st->network_us / 1000) + io.network_ms,
           io.hls_segment_ms, dm / 100, dm % 100, ad / 100, ad % 100,
           cv / 100, cv % 100, sc / 100, sc % 100,
           yi / 100, yi % 100, st->yuv_indexed_max_us / 1000,
           yr / 100, yr % 100, st->yuv_rgb_max_us / 1000,
           yo / 100, yo % 100, st->yuv_overlay_max_us / 1000,
           ds / 100, ds % 100, st->display_max_us / 1000,
           audio ? audio_buffered_ms(audio) : 0, depth, st->late, st->dropped,
           pf / 100, pf % 100, df / 100, df % 100,
           (unsigned long)(st->sleep_requested_us / 1000),
           (unsigned long)(st->sleep_actual_us / 1000), st->sleep_max_error_us,
           la / 100, la % 100,
           (unsigned long)(st->refill_block_us / 1000),
           (unsigned long)(st->refill_delayed_ready_us / 1000),
           st->video_packets, st->audio_packets, st->max_video_run,
           st->max_packet_gap_us / 1000);
    if (audio) service_audio_for_display(trace);
    printf("audio diagnostics: hw-starvations=%lu minimum-buffered=%lu ms "
           "minimum-active=%lu ms "
           "longest-service-gap=%lu ms longest-no-active=%lu ms "
           "fifo=%lu fifo-dropped=%lu req0=%u/%lu req1=%u/%lu active=%u\n",
           audio_diag.hardware_starvations, audio_diag.minimum_buffered_ms,
           audio_diag.minimum_active_ms,
           audio_diag.longest_service_gap_ms, audio_diag.longest_no_active_ms,
           audio_diag.fifo_samples, audio_diag.fifo_dropped_samples,
           (unsigned)audio_diag.request_state[0],
           audio_diag.request_samples[0], (unsigned)audio_diag.request_state[1],
           audio_diag.request_samples[1], (unsigned)audio_diag.active_requests);
    if (audio) service_audio_for_display(trace);
    printf("audio timeline: clock=%lu us fifo=%lu ms playing-remain=%lu ms "
           "queued=%lu ms total=%lu ms max-step=%lu us oldest=%lu "
           "startup-max-step=%lu us req0=%u req1=%u\n",
           (unsigned long)audio_diag.audio_clock_us,
           audio_diag.fifo_buffered_ms,
           audio_diag.hardware_playing_remaining_ms,
           audio_diag.hardware_queued_ms, audio_diag.total_buffered_ms,
           (unsigned long)audio_diag.clock_largest_step_us,
           (unsigned long)audio_diag.oldest_request_sequence,
           (unsigned long)audio_diag.startup_clock_largest_step_us,
           (unsigned)audio_diag.request_timeline_state[0],
           (unsigned)audio_diag.request_timeline_state[1]);
    printf("audio hardware: timeline-covered=%u actual-active-requests=%u "
           "actual-no-active-duration=%lu ms\n",
           (unsigned)audio_diag.timeline_covered,
           (unsigned)audio_diag.active_requests,
           audio_diag.longest_no_active_ms);
    if (audio) service_audio_for_display(trace);
    printf("demux timing: calls=%lu max-call=%lu us max-scanned=%lu "
           "service=%lu\n", demux_timing.calls, demux_timing.call_max_us,
           demux_timing.scanned_max, demux_timing.service_calls);
    if (audio) service_audio_for_display(trace);
    if (hls_fetch_active()) {
        unsigned long hits, misses, worst_wait_ms;
        hls_fetch_stats(&hits, &misses, &worst_wait_ms);
        printf("hls fetch: hits=%lu misses=%lu worst-wait=%lu ms\n",
               hits, misses, worst_wait_ms);
    }
    {
        /* Where each network fetch spends its time, all fetches so far:
         * sums in ms, so dividing by the counts gives per-fetch averages. */
        mr_http_timing ht;
        mr_http_timing_get(&ht);
        if (ht.connects)
            printf("http fetches=%lu total=%lu max=%lu ms | connects=%lu "
                   "dns=%lu ms (cached %lu) tcp=%lu ms (retries %lu) | tls=%lu ms "
                   "over %lu (resumed %lu, TLS 1.3 %lu, max %s) | headers=%lu ms "
                   "body=%lu ms\n",
                   ht.fetches, ht.fetch_ms, ht.max_fetch_ms, ht.connects,
                   ht.dns_ms, ht.dns_cached, ht.tcp_ms, ht.tcp_retries, ht.tls_ms,
                   ht.tls_handshakes, ht.tls_resumed, ht.tls13,
                   mr_http_tls_max() == MR_HTTP_TLS_12 ? "1.2" : "1.3",
                   ht.header_ms, ht.body_ms);
    }
    if (audio) service_audio_for_display(trace);
    if (st->decoded) {
#if defined(MR_H264_STAGE_PROFILE)
        printf("h264 stages: input=%lu/%lu us libavc-core=%lu/%lu us "
               "rgb-output=%lu/%lu us mc=%lu/%lu us deblock=%lu/%lu us "
               "recon=%lu/%lu us intra=%lu/%lu us\n",
               (unsigned long)(st->h264_input_us / st->decoded),
               st->h264_input_max_us,
               (unsigned long)(st->h264_core_us / st->decoded),
               st->h264_core_max_us,
               (unsigned long)(st->h264_output_us / st->decoded),
               st->h264_output_max_us,
               (unsigned long)(st->h264_mc_us / st->decoded),
               st->h264_mc_max_us,
               (unsigned long)(st->h264_deblock_us / st->decoded),
               st->h264_deblock_max_us,
               (unsigned long)(st->h264_recon_us / st->decoded),
               st->h264_recon_max_us,
               (unsigned long)(st->h264_intra_us / st->decoded),
               st->h264_intra_max_us);
#else
        /* mc/deblock/recon/intra are only wrapped with per-call timing
         * (ih264d_stage_profile.c) when built with -DMR_H264_STAGE_PROFILE
         * - see ih264d_function_selector_port.c. That instrumentation adds
         * real overhead on this target, so it is opt-in, not part of a
         * normal playback build; without it these four stay at zero and
         * are not worth printing. */
        printf("h264 stages: input=%lu/%lu us libavc-core=%lu/%lu us "
               "rgb-output=%lu/%lu us mc/deblock/recon/intra breakdown "
               "disabled (build with -DMR_H264_STAGE_PROFILE=1)\n",
               (unsigned long)(st->h264_input_us / st->decoded),
               st->h264_input_max_us,
               (unsigned long)(st->h264_core_us / st->decoded),
               st->h264_core_max_us,
               (unsigned long)(st->h264_output_us / st->decoded),
               st->h264_output_max_us);
#endif
#if defined(MR_H264_CABAC_PROFILE)
        /* Independent of MR_H264_STAGE_PROFILE above - see
         * ih264d_cabac_profile.h. us/call (not us/decoded-frame like the
         * line above) is the useful number here: it is what answers "does
         * the wrapper's own register-save/stack-reload overhead actually
         * matter", by comparing it against a rough per-bin instruction-cost
         * estimate. */
        printf("h264 cabac: bin=%lu/%lu us (%lu calls) coeff=%lu/%lu us "
               "(%lu calls) mvpred=%lu/%lu us (%lu calls) mbinfo=%lu/%lu us "
               "(%lu calls) mbparse=%lu/%lu us (%lu calls) intramb=%lu/%lu "
               "us (%lu calls) terminate=%lu/%lu us (%lu calls) "
               "mbtype=%lu/%lu us (%lu calls)\n",
               (unsigned long)(st->h264_bin_us / st->decoded),
               st->h264_bin_count
                   ? (unsigned long)(st->h264_bin_us / st->h264_bin_count)
                   : 0UL,
               (unsigned long)st->h264_bin_count,
               (unsigned long)(st->h264_coeff_us / st->decoded),
               st->h264_coeff_count
                   ? (unsigned long)(st->h264_coeff_us / st->h264_coeff_count)
                   : 0UL,
               (unsigned long)st->h264_coeff_count,
               (unsigned long)(st->h264_mvpred_us / st->decoded),
               st->h264_mvpred_count
                   ? (unsigned long)(st->h264_mvpred_us / st->h264_mvpred_count)
                   : 0UL,
               (unsigned long)st->h264_mvpred_count,
               (unsigned long)(st->h264_mbinfo_us / st->decoded),
               st->h264_mbinfo_count
                   ? (unsigned long)(st->h264_mbinfo_us / st->h264_mbinfo_count)
                   : 0UL,
               (unsigned long)st->h264_mbinfo_count,
               (unsigned long)(st->h264_mbparse_us / st->decoded),
               st->h264_mbparse_count
                   ? (unsigned long)(st->h264_mbparse_us / st->h264_mbparse_count)
                   : 0UL,
               (unsigned long)st->h264_mbparse_count,
               (unsigned long)(st->h264_intramb_us / st->decoded),
               st->h264_intramb_count
                   ? (unsigned long)(st->h264_intramb_us / st->h264_intramb_count)
                   : 0UL,
               (unsigned long)st->h264_intramb_count,
               (unsigned long)(st->h264_terminate_us / st->decoded),
               st->h264_terminate_count
                   ? (unsigned long)(st->h264_terminate_us / st->h264_terminate_count)
                   : 0UL,
               (unsigned long)st->h264_terminate_count,
               (unsigned long)(st->h264_mbtype_us / st->decoded),
               st->h264_mbtype_count
                   ? (unsigned long)(st->h264_mbtype_us / st->h264_mbtype_count)
                   : 0UL,
               (unsigned long)st->h264_mbtype_count);
#endif
        if (audio) service_audio_for_display(trace);
    }
    if (st->rescue_entries) {
        printf("audio rescue: entries=%u critical=%u noncritical=%u packets=%u "
               "audio=%u video=%u retained=%u replaced=%u not-copied=%u "
               "newest-pts=%lu post-late=%ld us duration-avg=%lu us max=%lu us "
               "min-margin=%ld ms negative=%u rescue-starvations=%u "
               "exit(target/limit/eof)=%u/%u/%u\n",
               st->rescue_entries, st->rescue_critical,
               st->rescue_noncritical, st->rescue_packets,
               st->rescue_audio_packets, st->rescue_video_decoded,
               st->rescue_video_queued, st->rescue_video_replaced,
               st->rescue_video_skipped,
               (unsigned long)st->rescue_newest_retained_pts_us,
               (long)st->rescue_post_lateness_us,
               (unsigned long)(st->rescue_us / st->rescue_entries),
               st->rescue_max_us, st->rescue_min_margin_ms,
               st->rescue_negative_margin, st->rescue_hw_starvations,
               st->rescue_exit_target, st->rescue_exit_limit, st->rescue_exit_eof);
        if (audio) service_audio_for_display(trace);
    }
    if (st->micro_rescue_entries) {
        printf("micro rescue: entries=%u frames-skipped=%u duration-avg=%lu ms "
               "max=%lu ms exit(recovered/timeout)=%u/%u\n",
               st->micro_rescue_entries, st->micro_rescue_frames_skipped,
               (unsigned long)(st->micro_rescue_us /
                               st->micro_rescue_entries / 1000ULL),
               st->micro_rescue_max_us / 1000,
               st->micro_rescue_exit_recovered, st->micro_rescue_exit_timeout);
        if (audio) service_audio_for_display(trace);
    }
    if (st->last_rtg.src_w) {
        unsigned n = st->presented ? st->presented : 1;
        printf("rtg src=%ux%u dst=%ux%u srcfmt=%s dstfmt=%s "
               "prepare=%lu us scale=%lu us convert=%lu us copy=%lu us "
               "prepare-max=%lu us cgx-blit=%lu us cgx-blit-max=%lu us "
               "clip=%lu us service=%lu us display-total=%lu us "
               "audio-before=%lu ms audio-after=%lu ms "
               "pixels=%lu bytes=%lu copies=%u displayed=%u "
               "dropped-before-scale=%u dropped-after-scale=%u "
               "frame_pts=%lu audio_clock=%lu lateness=%ld us "
               "queue-head=%u dropped-pass=%u timing-rebases=%u\n",
               st->last_rtg.src_w, st->last_rtg.src_h,
               st->last_rtg.dst_w, st->last_rtg.dst_h,
               st->last_rtg.src_format, st->last_rtg.dst_format,
               (unsigned long)(st->rtg_prepare_us / n),
               (unsigned long)(st->rtg_scale_us / n),
               (unsigned long)(st->rtg_convert_us / n),
               (unsigned long)(st->rtg_copy_us / n),
               st->rtg_prepare_max_us,
               (unsigned long)(st->rtg_blit_us / n),
               st->rtg_blit_max_us,
               (unsigned long)(st->rtg_clip_us / n),
               (unsigned long)(st->rtg_service_us / n),
               (unsigned long)(st->rtg_total_us / n),
               st->audio_before, st->audio_after,
               st->last_rtg.pixels, st->last_rtg.bytes,
               st->last_rtg.copies, st->presented, st->dropped,
               st->dropped_after_scale,
               (unsigned long)st->frame_pts_us,
               (unsigned long)st->audio_clock_us,
               (long)st->calculated_lateness_us, st->queue_head,
               st->dropped_in_pass, st->timing_rebases);
        if (audio) service_audio_for_display(trace);
    }
    memset(st, 0, sizeof *st); st->since_us = now;
    mr_source_timing_reset();
}

static unsigned char *slurp(const char *path, long *out_len)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    unsigned char *b = (unsigned char *)malloc((size_t)n);
    if (b && fread(b, 1, (size_t)n, f) != (size_t)n) { free(b); b = NULL; }
    fclose(f);
    if (out_len) *out_len = n;
    return b;
}

static size_t requested_fast_buffer(mr_fast_buffer_mode mode,
                                    unsigned long *free_fast_out)
{
    unsigned long free_fast = AvailMem(MEMF_FAST);
    unsigned long largest = AvailMem(MEMF_FAST | MEMF_LARGEST);
    unsigned long reserve = mode == MR_FAST_BUFFER_AUTO
                          ? FAST_BUFFER_AUTO_RESERVE
                          : FAST_BUFFER_FIXED_RESERVE;
    size_t wanted = mode == MR_FAST_BUFFER_64MB ? 64UL * 1024 * 1024 :
                    mode == MR_FAST_BUFFER_32MB ? 32UL * 1024 * 1024 :
                    mode == MR_FAST_BUFFER_16MB ? 16UL * 1024 * 1024 :
                    mode == MR_FAST_BUFFER_8MB ? 8UL * 1024 * 1024 :
                    mode == MR_FAST_BUFFER_4MB ? 4UL * 1024 * 1024 : 0;
    size_t budget;

    if (free_fast_out) *free_fast_out = free_fast;
    if (mode == MR_FAST_BUFFER_OFF) return 0;
    budget = free_fast > reserve ? (size_t)(free_fast - reserve) : 0;
    if (budget > (size_t)largest) budget = (size_t)largest;
    if (mode == MR_FAST_BUFFER_AUTO) wanted = 16UL * 1024 * 1024;
    while (wanted > budget && wanted >= 4UL * 1024 * 1024)
        wanted /= 2;
    return wanted >= 4UL * 1024 * 1024 ? wanted : 0;
}

/* Ticks are 1/50 s (dos Delay). frame period = 50*scale/rate, min 1. */
static long frame_ticks(unsigned long rate, unsigned long scale)
{
    long t;
    if (!rate) return 4;
    t = (long)((50UL * scale + rate / 2) / rate);
    return t < 1 ? 1 : t;
}

static void decoded_audio_sink(void *user, const int16_t *pcm,
                               unsigned frames, unsigned channels)
{
    uint64_t start = benchmark_video ? monotonic_us() : 0;
    audio_write_s16((mr_audio *)user, (const short *)pcm, frames,
                    (int)channels);
    if (benchmark_video) {
        benchmark_pcm_sink_us += monotonic_us() - start;
        benchmark_pcm_frames += frames;
    }
}

#define H264_ADAPTIVE (-2)
static mr_adaptive g_adaptive;
static mr_video_budget g_video_budget;
/* What showing one picture took, added to the next decode's cost. */
static unsigned long g_show_us;

static int parse_media_index(const char *value, unsigned *index)
{
    char *end;
    unsigned long n;
    if (*value < '1' || *value > '9') return 0;
    n = strtoul(value, &end, 10);
    if (*end || n > 65535) return 0;
    *index = (unsigned)n;
    return 1;
}

static int chapter_target(const mr_demux *dx, uint64_t current, int forward,
                          uint64_t *target)
{
    uint64_t prior = 0, start;
    unsigned i;
    int found = 0;
    for (i = 0; mr_demux_chapter_time(dx, i, &start); ++i) {
        if (start > current) {
            if (forward) { *target = start; return 1; }
            break;
        }
        if (!forward && (current - start > 750000 || !found)) {
            prior = start;
            found = 1;
        }
    }
    if (found) *target = prior;
    return found;
}

static mr_h264_speed_mode effective_h264_speed(int requested)
{
    if (requested == H264_ADAPTIVE)
        return g_adaptive.level == MR_ADAPTIVE_KEYFRAMES ? MR_H264_SPEED_TURBO_PLUS :
               g_adaptive.level == MR_ADAPTIVE_SMOOSH ? MR_H264_SPEED_SMOOSH :
               g_adaptive.level == MR_ADAPTIVE_TURBO ? MR_H264_SPEED_TURBO :
               g_adaptive.level == MR_ADAPTIVE_FAST ? MR_H264_SPEED_FAST :
                                                      MR_H264_SPEED_QUALITY;
    if (requested == MR_H264_SPEED_QUALITY ||
        requested == MR_H264_SPEED_BALANCED ||
        requested == MR_H264_SPEED_FAST ||
        requested == MR_H264_SPEED_TURBO ||
        requested == MR_H264_SPEED_TURBO_PLUS ||
        requested == MR_H264_SPEED_SMOOSH)
        return (mr_h264_speed_mode)requested;
    /* Auto follows the release's throughput-first default: Turbo preserves
     * the P-frame reference chain, unlike Turbo+, while skipping B pictures
     * and applying libavc's strongest practical degradation policy to every
     * decoded picture. Explicit Fast remains available for users who prefer
     * to keep every frame, and Quality/Balanced remain deliberate opt-ins. */
    return MR_H264_SPEED_TURBO;
}

static int apply_h264_speed(mr_decoder *dec, int requested, int verbose)
{
    mr_h264_speed_mode mode;
    const char *name;
    if (!dec || dec->codec != &mr_codec_h264) return 1;
    mode = effective_h264_speed(requested);
    name = mode == MR_H264_SPEED_SMOOSH ? "Smoosh (Turbo + late P-frames dropped, datamosh)" :
           mode == MR_H264_SPEED_TURBO_PLUS ? "Turbo+ (PB-skip, keyframes only)" :
           mode == MR_H264_SPEED_TURBO ? "Turbo (B-skip, bilinear MC)" :
           mode == MR_H264_SPEED_FAST ? "Fast (bilinear MC)" :
           mode == MR_H264_SPEED_BALANCED ? "Balanced" : "Quality";
    if (!mr_h264_set_speed_mode(dec, mode)) return 0;
    if (verbose || requested == -1)
        printf("H.264 performance: %s%s\n", name,
               requested == -1 ? " (automatic)" :
               requested == H264_ADAPTIVE ? " (Adaptive)" : "");
    return 1;
}

/* DV's own decode-speed lever (see core/mr_dv.h's mr_dv_set_speed_mode()) -
 * libdv's DC-only quality mode, skipping the AC coefficient VLC decode and
 * IDCT for every block. Measured under qemu-m68k/big-endian on the host
 * dev machine (no real-hardware confirmation yet - see CLAUDE.md): roughly
 * 1.9x faster wall time on both the PAL/4:2:0 and NTSC/4:1:1 conformance
 * fixtures, real work removed (fewer VLC bits parsed, fewer IDCT terms),
 * not a memory-footprint trade this file's own qemu-vs-hardware caveat
 * would apply to. mr_dv_set_speed_mode() itself no-ops for any other
 * codec, mirroring apply_h264_speed()'s own guard, so this is always safe
 * to call regardless of what's actually open. Mirrors apply_h264_speed()'s
 * shape: called once at decoder open and again after every
 * mr_decoder_reset() (seek, loop restart), since dv_open() always starts a
 * fresh dv_decoder_t at DV_QUALITY_BEST. */
static void apply_dv_speed(mr_decoder *dec, int fast, int verbose)
{
    if (!dec || dec->codec != &mr_codec_dv) return;
    mr_dv_set_speed_mode(dec, fast ? MR_DV_SPEED_FAST : MR_DV_SPEED_QUALITY);
    if (verbose)
        printf("DV performance: %s\n", fast ? "Fast (DC-only)" : "Quality");
}

/* MPEG-1/2's own decode-speed lever (see core/mr_mpeg2.h's
 * mr_mpeg2_set_speed_mode()) - libmpeg2's own mpeg2_skip() API, which
 * skips a B picture's entire macroblock/slice decode (near-zero cost,
 * never a P/I, so this can never disturb the reference chain - see
 * CLAUDE.md's "MPEG-1/2 B-frame skip" notes for the full safety argument
 * and the real-hardware-under-qemu differential proof). Mirrors
 * apply_dv_speed()'s shape exactly, including its own no-op guard for
 * any other codec: called once at decoder open and again after every
 * mr_decoder_reset(), since mpeg2_open_decoder() always starts a fresh
 * mpeg2_state at MR_MPEG2_SPEED_QUALITY (skip_b=0, zeroed by calloc). */
/* mode: 0 = Quality, 1 = Fast (every B skipped), 2 = Auto. Auto starts like
 * Quality; the main loop then skips B pictures only while playback is behind
 * or audio is short (see mpeg2_auto_late). */
static void apply_mpeg2_speed(mr_decoder *dec, int mode, int verbose)
{
    if (!dec || dec->codec != &mr_codec_mpeg2) return;
    mr_mpeg2_set_speed_mode(dec, mode == 1 ? MR_MPEG2_SPEED_FAST
                                           : MR_MPEG2_SPEED_QUALITY);
    if (verbose)
        printf("MPEG-1/2 performance: %s\n",
              mode == 1 ? "Fast (B-frame skip)" :
              mode == 2 ? "Auto (B-frame skip when behind)" : "Quality");
}

/* Shared by the on-screen Vol -/+ controller commands and the display
 * window's own cursor up/down keys. */
static void apply_volume_set(int volume)
{
    if (volume < 0) volume = 0;
    if (volume > 64) volume = 64;
    control_volume = volume;
    if (control_audio) audio_set_volume(control_audio, control_volume);
    printf("volume: %d%%\n", control_volume * 100 / 64);
}

static void apply_volume_step(int delta)
{
    apply_volume_set(control_volume + delta);
}

/* The ReAction controller uses Ctrl-F for a normal stop so AmigaDOS does not
 * abort the CLI process before display/audio cleanup runs.  Shell Ctrl-C is
 * still accepted when mrplay sees it itself; Ctrl-D toggles pause and Ctrl-E
 * toggles fast-forward. */
static int control_signal_event(amiga_display *disp)
{
    ULONG sig = SetSignal(0, SIGBREAKF_CTRL_C | SIGBREAKF_CTRL_D |
                             SIGBREAKF_CTRL_E | SIGBREAKF_CTRL_F);
    ULONG commands = 0;
    ULONG volume = 64;
    if (sig & (SIGBREAKF_CTRL_C | SIGBREAKF_CTRL_F)) return MR_EV_QUIT;
    if (sig & SIGBREAKF_CTRL_D) return MR_EV_PAUSE;
    if (sig & SIGBREAKF_CTRL_E) {
        if (control_block) {
            Forbid();
            commands = control_block->commands;
            volume = control_block->volume;
            control_block->commands = 0;
            Permit();
        }
        if (commands & MR_PLAYER_COMMAND_FULLSCREEN)
            display_toggle_fullscreen(disp);
        if (commands & MR_PLAYER_COMMAND_VOLUME_SET)
            apply_volume_set((int)volume);
        if (commands & MR_PLAYER_COMMAND_VOLUME_DOWN) apply_volume_step(-8);
        if (commands & MR_PLAYER_COMMAND_VOLUME_UP) apply_volume_step(8);
        if (commands & MR_PLAYER_COMMAND_PAUSE) return MR_EV_PAUSE;
        if (commands & MR_PLAYER_COMMAND_FAST) return MR_EV_SEEK_FWD;
        /* Compatibility with older controllers that used bare Ctrl-E. */
        if (!commands) return MR_EV_SEEK_FWD;
    }
    return MR_EV_NONE;
}

static int chat_cols, chat_rows;      /* 0: no chat on this screen */
static mr_emotes chat_emote_set;
static mr_chat_emotes chat_emote_use;
static unsigned long chat_draws;
static uint64_t chat_draw_us;

/* Runs for every input poll. The chat task lets messages gather for a second,
 * which also limits the redraws; one takes about 20 ms on an emulated 68060. */
static void service_chat(amiga_display *disp)
{
    static mr_chat_log log;
    static mr_chat_row rows[MR_CHAT_ROWS_MAX];
    static unsigned long seen;
    uint64_t start;
    if (!chat_rows || chat_updates == seen) return;
    seen = chat_updates;
    start = monotonic_us();
    chat_read(&log);
    display_show_chat(disp, rows,
                      mr_chat_layout(&log, chat_cols, chat_rows,
                                     &chat_emote_use, rows),
                      &chat_emote_set);
    chat_draws++;
    chat_draw_us += monotonic_us() - start;
}

static int find_chat_emote(const void *set, const char *word, size_t n)
{
    return mr_emotes_find((const mr_emotes *)set, word, n);
}

static int player_poll_event(amiga_display *disp)
{
    int ev = control_signal_event(disp);
    service_chat(disp);
    if (ev == MR_EV_NONE) ev = display_poll_event(disp);
    if (ev == MR_EV_VOLUME_UP) { apply_volume_step(8); return MR_EV_NONE; }
    if (ev == MR_EV_VOLUME_DOWN) { apply_volume_step(-8); return MR_EV_NONE; }
    return ev;
}

static int player_event(amiga_display *disp)
{
    int ev = deferred_player_event;
    deferred_player_event = MR_EV_NONE;
    return ev == MR_EV_NONE ? player_poll_event(disp) : ev;
}

/* IO and refill loops may stop for quit, but only the playback scheduler
 * consumes a pending pause or seek. Quit always takes precedence. */
static int player_defer_event(amiga_display *disp)
{
    int ev = player_poll_event(disp);
    if (ev != MR_EV_NONE &&
        (deferred_player_event == MR_EV_NONE || ev == MR_EV_QUIT))
        deferred_player_event = ev;
    return deferred_player_event == MR_EV_QUIT;
}

/* Minimal service hook for the fetch worker during the very first HLS
 * fetch(es) - before any display/decoder/trace state exists for the full
 * service_player_during_io() below to safely touch (see the call site in
 * main() for why). Only checks for the quit signal, nothing else: no
 * fullscreen/pause/volume handling, no trace dereference. opaque is unused
 * (always NULL here) - the signature matches hls_fetch_service_fn only so
 * it can be installed the same way. */
static int early_quit;

static int service_early_quit_check(void *opaque)
{
    (void)opaque;
    /* Remembered: the emotes are many fetches, and the one the signal ends is
     * not the one that asks next. */
    if (SetSignal(0, SIGBREAKF_CTRL_C | SIGBREAKF_CTRL_F) &
        (SIGBREAKF_CTRL_C | SIGBREAKF_CTRL_F))
        early_quit = 1;
    return early_quit;
}

/* While a stream opens, show the controller what the network code is doing
 * ("Connecting to host...", "Loading video segment 1...", "Downloading from
 * host: 96 KB") instead of a single "Connecting to stream..." that can sit
 * there for many seconds. core/mr_http.c collects the lines from whichever
 * task posts them (the HLS fetch worker does most of the fetching); this
 * publishes the newest one from the main task only, since player_status()
 * also writes the T: snapshot. At most four times a second. */
static unsigned long g_open_progress_seq;
static clock_t       g_open_progress_at;
static void publish_open_progress(void)
{
    char text[MR_PLAYER_STATUS_TEXT_MAX];
    unsigned long seq;
    clock_t now;
    if (FindTask(NULL) != g_main_task) return;
    /* Stopping the fetch worker runs this hook once more. A leftover progress
     * line must not replace the reason the player is exiting. */
    if (final_status_published) return;
    seq = mr_http_progress_read(text, sizeof text);
    if (!seq || seq == g_open_progress_seq || !text[0]) return;
    now = clock();
    if (g_open_progress_seq &&
        (unsigned long)(now - g_open_progress_at) < CLOCKS_PER_SEC / 4)
        return;
    g_open_progress_seq = seq;
    g_open_progress_at = now;
    player_status(MR_PLAYER_STATE_OPENING, "", text);
}

/* The service hook while a stream opens: publish progress, honour a quit.
 * Also installed on core/mr_http.c's own hook, which the HLS worker reaches
 * from its own task: there it does nothing, as before. */
static int service_early_open(void *opaque)
{
    if (FindTask(NULL) != g_main_task) return 0;
    publish_open_progress();
    return service_early_quit_check(opaque);
}

/* The emotes for the chat are fetched before playback, once for each channel
 * (core/mr_emotes.h). Playback waits this long for them at most; what is
 * missing then comes the next time. */
#define EMOTE_DIR       "PROGDIR:Emotes"
#define EMOTE_SECONDS   60
#define EMOTE_REPLY_MAX (256UL * 1024)

typedef struct {
    const mr_http_options *options;
    struct DateStamp start;
} emote_fetch;

static unsigned char *emote_get(void *opaque, const char *url,
                                const char *json, size_t *len)
{
    emote_fetch *f = (emote_fetch *)opaque;
    unsigned char *out = NULL;
    int ok = json ? mr_twitch_query(json, f->options, (char **)&out, len,
                                    EMOTE_REPLY_MAX)
                  : mr_http_fetch_buffer(url, f->options, &out, len,
                                         EMOTE_REPLY_MAX);
    return ok ? out : NULL;
}

static int emote_keep_going(void *opaque, int done, int total)
{
    emote_fetch *f = (emote_fetch *)opaque;
    struct DateStamp now;
    char text[MR_PLAYER_STATUS_TEXT_MAX];
    long seconds;
    if (service_early_quit_check(NULL)) return 0;
    DateStamp(&now);
    seconds = (now.ds_Days - f->start.ds_Days) * 86400L +
              (now.ds_Minute - f->start.ds_Minute) * 60L +
              (now.ds_Tick - f->start.ds_Tick) / 50L;
    if (seconds < 0 || seconds >= EMOTE_SECONDS) return 0;
    if (total)
        snprintf(text, sizeof text, "Getting emotes: %d of %d...", done + 1,
                 total);
    else
        snprintf(text, sizeof text, "Getting emotes...");
    player_status(MR_PLAYER_STATE_OPENING, "", text);
    return 1;
}

static void prepare_chat_emotes(const char *channel,
                                const mr_http_options *options)
{
    emote_fetch fetch;
    mr_emotes_source source;
    struct Process *me = (struct Process *)FindTask(NULL);
    APTR old_window = me->pr_WindowPtr;
    BPTR dir;
    fetch.options = options;
    DateStamp(&fetch.start);
    source.opaque = &fetch;
    source.get = emote_get;
    source.keep_going = emote_keep_going;
    source.today = (unsigned long)fetch.start.ds_Days + 1;  /* 0: unfinished */
    me->pr_WindowPtr = (APTR)-1;     /* a full or protected disk: no emotes */
    dir = Lock((CONST_STRPTR)EMOTE_DIR, ACCESS_READ);
    if (!dir) dir = CreateDir((CONST_STRPTR)EMOTE_DIR);
    if (dir) UnLock(dir);
    /* Our own count of the pictures instead of the name of their server. */
    mr_http_progress_enable(0);
    mr_emotes_prepare(&chat_emote_set, channel, EMOTE_DIR "/", &source);
    mr_http_progress_enable(1);
    me->pr_WindowPtr = old_window;
}

/* HTTP's synchronous reader runs on the player task.  Pump fresh Intuition
 * input while it waits, but leave pause/seek/quit queued for the scheduler to
 * perform at its normal safe point.  Fullscreen is handled immediately by the
 * display backend, so its replacement window starts being drained at once.
 *
 * MUST NOT run on any task but the main one. core/mr_http.c's own internal
 * service hook (mr_http_set_service()) and this file's hls_fetch_set_
 * service() are BOTH set to this same function with the same &trace, but
 * they are consulted from two different tasks once the HLS fetch worker is
 * active: mr_http.c's hook fires from inside whichever task is currently
 * calling into its connect/read code - which, for every HLS fetch, is the
 * worker task, not this one - while hls_fetch_wait_busy() calls it from
 * this (main) task while polling for that same worker's reply. Without this
 * check both tasks could call display_poll_event()/present_service_frame()/
 * service_audio_for_display() concurrently, on state (the video queue in
 * particular) that is explicitly documented as single-task with no lock.
 * Refuse to do any of that unless FindTask(NULL) is the main task; the
 * worker's own calls become a safe no-op instead. */
static int service_player_during_io(void *opaque)
{
    scheduler_trace *trace = (scheduler_trace *)opaque;
    amiga_display *disp;
    int previous_event;
    if (FindTask(NULL) != g_main_task) return 0;
    previous_event = deferred_player_event;
    disp = trace && trace->presenter ? trace->presenter->disp : NULL;
    if (disp && (!trace->presenter || !trace->presenter->presenting))
        player_defer_event(disp);
    if (previous_event != MR_EV_QUIT && deferred_player_event == MR_EV_QUIT)
        live_diag_report(trace, "stop: control received");
    if (trace) {
        if (trace->audio) service_audio_for_display(trace);
        else if (trace->presenter) present_service_frame(trace->presenter);
    }
    return deferred_player_event == MR_EV_QUIT;
}

/* TS scanning and codec sub-calls accept a void service hook, unlike HTTP's
 * cancellable hook. Poll input there as well: a long run of TS packets or
 * decoded pictures can keep the scheduler's top-of-loop ESC check out of
 * reach. The event remains deferred until the current packet returns. */
static void service_player_during_packet(void *opaque)
{
    static unsigned calls_until_poll;
    scheduler_trace *trace = (scheduler_trace *)opaque;
    /* The H.264/YUV service hook can fire dozens of times per frame. Keep
     * Paula serviced on every call without doing Intuition polling on every
     * eight-row conversion strip on a 50 MHz 68060. */
    if (calls_until_poll) {
        calls_until_poll--;
        if (trace && trace->audio) service_audio_for_display(opaque);
        return;
    }
    calls_until_poll = 7;
    (void)service_player_during_io(opaque);
}

/* The codec probes this between libavc sub-calls. Once the service hook has
 * consumed ESC (or the controller's stop signal), it must see the deferred
 * quit as well, rather than decoding the rest of a long access unit first. */
static int player_h264_quit(void *opaque)
{
    (void)opaque;
    return deferred_player_event == MR_EV_QUIT ||
        (SetSignal(0, 0) & (SIGBREAKF_CTRL_C | SIGBREAKF_CTRL_F)) != 0;
}

/*
 * Wait hook for the HLS live-playlist re-fetch loop (mr_hls_set_wait).
 *
 * When playback reaches the live edge the reader must poll the playlist for new
 * segments. That poll used to spin without pause and without servicing anything,
 * so a stalled edge froze the single task for tens of seconds - audio and video
 * stopped and even ESC/Close could not be seen until the spin ended. This paces
 * each poll and, throughout the wait, pumps the same service hook the scheduler
 * uses: audio keeps playing, already-decoded video keeps presenting (the queue
 * is released for the blocking fetch), and a quit request is honoured promptly.
 * opaque is the scheduler_trace, which carries the audio handle and presenter.
 */
static int hls_wait_service(void *opaque, unsigned wait_ms)
{
    scheduler_trace *trace = (scheduler_trace *)opaque;
    amiga_display *disp = trace && trace->presenter ? trace->presenter->disp
                                                    : NULL;
    uint64_t begin = monotonic_us();
    uint64_t target = (uint64_t)wait_ms * 1000ULL;
    for (;;) {
        if (disp && player_defer_event(disp)) return 1;
        if (trace->audio) service_audio_for_display(trace);
        else if (trace->presenter) present_service_frame(trace->presenter);
        if (monotonic_us() - begin >= target) return 0;
        Delay(1);                            /* 20 ms; stay responsive to ESC  */
    }
}

/* ---- --no-video: audio-only playback -------------------------------------
 *
 * For machines too slow for the picture that only want to listen. The file
 * is demuxed as usual, but video packets are dropped unread: no video
 * decoder, no display, no queue. The Paula worker drains the FIFO on its
 * own, so this loop only keeps the FIFO topped up and reads input from a
 * small title-bar window on Workbench (ESC/close, space, cursor keys) and
 * from the controller's signals, exactly as the video window would. */
/* Bounded diagnostic history, allocated only on request. No formatting,
 * console or NAS writes are permitted while playback is running. */
#define AUDIO_DIAG_SNAPSHOTS 128
typedef struct audio_only_snapshot {
    mr_audio_diagnostics audio;
    hls_fetch_diagnostic hls;
    mr_source_timing io;
    mr_http_timing http;
    unsigned long at_ms;
    const char *tag, *phase;           /* static literals only */
} audio_only_snapshot;

typedef struct audio_only_ui {
    struct Window *win;
    int opened_intuition;   /* we opened IntuitionBase; close it again */
    char title[64];
    mr_audio *audio;                  /* cleared before output teardown */
    int diagnostic;
    clock_t last_report_clock, diagnostic_started;
    const char *phase;
    audio_only_snapshot *snapshots;
    unsigned first_snapshot, snapshot_count, overwritten_snapshots;
    int demux_stopped;
    mr_status demux_status;
    char last_source_error[192];
} audio_only_ui;

/* Capture cheaply, including inside serviced network/live-edge waits.
 * The old live printf/Flush stalled feeding PCM on slow NAS/console output,
 * contaminating both starvation counters and worker wait measurements. */
static void audio_only_report(audio_only_ui *ui, const char *tag)
{
    audio_only_snapshot *r;
    unsigned slot;
    clock_t now;
    if (!ui->diagnostic || !ui->audio || !ui->snapshots) return;
    now = clock();
    if (!tag && (unsigned long)(now - ui->last_report_clock) <
                    5UL * CLOCKS_PER_SEC) return;
    if (ui->snapshot_count == AUDIO_DIAG_SNAPSHOTS) {
        slot = ui->first_snapshot;
        ui->first_snapshot = (slot + 1) % AUDIO_DIAG_SNAPSHOTS;
        ui->overwritten_snapshots++;
    } else {
        slot = (ui->first_snapshot + ui->snapshot_count++) % AUDIO_DIAG_SNAPSHOTS;
    }
    r = &ui->snapshots[slot];
    r->tag = tag ? tag : "tick";
    r->phase = ui->phase;
    r->at_ms = (unsigned long)((now - ui->diagnostic_started) * 1000UL /
                               CLOCKS_PER_SEC);
    audio_diagnostics(ui->audio, &r->audio);
    hls_fetch_get_diagnostics(&r->hls);
    mr_source_timing_get(&r->io);
    mr_http_timing_get(&r->http);
    ui->last_report_clock = clock();
}

/* One line per HTTPS connection, oldest first (the last
 * MR_HTTP_CONN_TRACE_MAX): which origin, whether a cached session was offered
 * and taken, the handshake time and whether the session was kept at close.
 * Shows which fetches still pay a full TLS handshake, and why. */
static void print_http_conn_trace(void)
{
    static mr_http_conn_trace t[MR_HTTP_CONN_TRACE_MAX];
    unsigned i, n = mr_http_conn_trace_get(t, MR_HTTP_CONN_TRACE_MAX);
    for (i = 0; i < n; i++)
        printf("tls-trace: #%lu %s:%u offered=%u resumed=%u %s hs=%lu ms "
               "close=%s cached=%u\n", t[i].seq, t[i].host,
               (unsigned)t[i].port, (unsigned)t[i].offered,
               (unsigned)t[i].resumed, t[i].tls13 ? "tls1.3" : "tls1.2",
               t[i].handshake_ms, mr_http_close_name(t[i].close),
               (unsigned)t[i].cached);
}

/* Only called after audio_close(): output latency cannot starve playback or
 * lengthen a measured HLS wait. Keep the previous text fields for comparison. */
static void audio_only_dump(const audio_only_ui *ui)
{
    unsigned i;
    if (!ui->snapshots) return;
    printf("audio-diag: RAM capture, %u snapshots, %u older snapshots overwritten\n",
           ui->snapshot_count, ui->overwritten_snapshots);
    for (i = 0; i < ui->snapshot_count; i++) {
        const audio_only_snapshot *r = &ui->snapshots[
            (ui->first_snapshot + i) % AUDIO_DIAG_SNAPSHOTS];
        const mr_audio_diagnostics *a = &r->audio;
        const hls_fetch_diagnostic *h = &r->hls;
        const mr_source_timing *io = &r->io;
        printf("audio-diag: %s at=%lu ms phase=%s pcm=%lu fifo=%lu hw=%lu+%lu ms "
               "starves=%lu drops=%lu active=%u "
               "hls=%lu/%lu ready=%u pending=%u busy=%d polls=%lu "
               "waits=%lu wait=%lu last=%lu max=%lu total=%lu "
               "segment=%lu playlist=%lu ms\n",
               r->tag, r->at_ms, r->phase,
               a->total_buffered_ms, a->fifo_buffered_ms,
               a->hardware_playing_remaining_ms, a->hardware_queued_ms,
               a->hardware_starvations, a->fifo_dropped_samples,
               (unsigned)a->active_requests, h->hits, h->misses, h->ready, h->pending,
               h->busy, h->polls, h->waits, h->current_wait_ms, h->last_wait_ms,
               h->worst_wait_ms, h->total_wait_ms, io->hls_segment_ms,
               io->hls_playlist_ms);
        printf("audio-net: at=%lu ms fetches=%lu fetch=%lu max=%lu "
               "connects=%lu dns=%lu tcp=%lu retries=%lu tls=%lu resumed=%lu/%lu "
               "header=%lu body=%lu ms\n",
               r->at_ms, r->http.fetches, r->http.fetch_ms,
               r->http.max_fetch_ms, r->http.connects, r->http.dns_ms,
               r->http.tcp_ms, r->http.tcp_retries, r->http.tls_ms, r->http.tls_resumed,
               r->http.tls_handshakes, r->http.header_ms, r->http.body_ms);
    }
    if (ui->demux_stopped)
        printf("audio-diag: demux status=%ld last-source=%s\n",
               (long)ui->demux_status, ui->last_source_error);
    print_http_conn_trace();
    Flush(Output());
}

/* As in the video scheduler, advance compressed lookahead about every 20ms.
 * Kept outside the blocking-I/O callback: a demand wait owns its reply until
 * it can consume it. The playback loop calls this during pause as well. */
static void audio_only_poll_hls(clock_t *last_poll)
{
    if (hls_fetch_active()) {
        clock_t now = clock();
        if ((unsigned long)(now - *last_poll) >=
                (CLOCKS_PER_SEC + 49UL) / 50UL) {
            *last_poll = now;
            hls_fetch_poll();
        }
    }
}

static void audio_only_ui_open(audio_only_ui *ui)
{
    struct Screen *scr;
    ui->win = NULL;
    ui->opened_intuition = 0;
    snprintf(ui->title, sizeof ui->title, "MintVID - audio only");
    printf("no-video: opening control window\n");
    Flush(Output());
    /* IntuitionBase belongs to display.c, which only opens it inside
     * display_open() - and this path never opens a display. Calling
     * LockPubScreen() through the NULL base jumped into low memory and hard-
     * froze the machine (mouse included) on the first real-hardware runs. */
    if (!IntuitionBase) {
        IntuitionBase = (struct IntuitionBase *)
            OpenLibrary((CONST_STRPTR)"intuition.library", 37);
        if (!IntuitionBase) {
            printf("no-video: intuition.library unavailable; "
                   "stop from the controller\n");
            return;
        }
        ui->opened_intuition = 1;
    }
    scr = LockPubScreen(NULL);
    if (!scr) return;
    /* Size the content area and let Intuition add the borders. */
    ui->win = OpenWindowTags(NULL,
        WA_PubScreen, (ULONG)scr,
        WA_Title, (ULONG)ui->title,
        WA_Left, 0, WA_Top, (ULONG)(scr->BarHeight + 1),
        WA_InnerWidth, 320,
        WA_InnerHeight, 8,
        WA_AutoAdjust, TRUE,
        WA_Flags, WFLG_DRAGBAR | WFLG_DEPTHGADGET | WFLG_CLOSEGADGET |
                  WFLG_ACTIVATE | WFLG_RMBTRAP | WFLG_NOCAREREFRESH,
        WA_IDCMP, IDCMP_CLOSEWINDOW | IDCMP_RAWKEY,
        TAG_END);
    UnlockPubScreen(NULL, scr);
    printf("no-video: control window %s\n", ui->win ? "open" : "failed");
    Flush(Output());
    if (!ui->win)
        printf("no-video: could not open the control window; "
               "stop from the controller\n");
}

static void audio_only_ui_close(audio_only_ui *ui)
{
    struct IntuiMessage *msg;
    if (ui->win) {
        while ((msg = (struct IntuiMessage *)GetMsg(ui->win->UserPort)))
            ReplyMsg((struct Message *)msg);
        CloseWindow(ui->win);
        ui->win = NULL;
    }
    if (ui->opened_intuition) {
        CloseLibrary((struct Library *)IntuitionBase);
        IntuitionBase = NULL;
        ui->opened_intuition = 0;
    }
}

static void audio_only_ui_title(audio_only_ui *ui, const char *text)
{
    if (!ui->win) return;
    snprintf(ui->title, sizeof ui->title, "%s", text);
    SetWindowTitles(ui->win, (CONST_STRPTR)ui->title, (CONST_STRPTR)-1);
}

/* Same keys as the video backends' poll functions. Volume is applied here,
 * as player_event() does. */
static int audio_only_event(audio_only_ui *ui)
{
    struct IntuiMessage *msg;
    int ev = MR_EV_NONE;
    if (deferred_player_event != MR_EV_NONE) {
        ev = deferred_player_event;
        deferred_player_event = MR_EV_NONE;
        return ev;
    }
    ev = control_signal_event(NULL);         /* no display: fullscreen no-ops */
    if (ev != MR_EV_NONE || !ui || !ui->win) return ev;
    while ((msg = (struct IntuiMessage *)GetMsg(ui->win->UserPort))) {
        ULONG cls = msg->Class;
        UWORD code = msg->Code;
        ReplyMsg((struct Message *)msg);
        if (cls == IDCMP_CLOSEWINDOW) ev = MR_EV_QUIT;
        else if (cls == IDCMP_RAWKEY && !(code & 0x80) && ev != MR_EV_QUIT) {
            switch (code) {
            case 0x45: ev = MR_EV_QUIT; break;          /* ESC          */
            case 0x40: ev = MR_EV_PAUSE; break;         /* space        */
            case 0x4E: ev = MR_EV_SEEK_FWD; break;      /* cursor right */
            case 0x4F: ev = MR_EV_SEEK_BACK; break;     /* cursor left  */
            case 0x4C: apply_volume_step(8); break;     /* cursor up    */
            case 0x4D: apply_volume_step(-8); break;    /* cursor down  */
            }
        }
    }
    return ev;
}

/* Blocking network reads and the HLS live-edge wait: keep input alive and
 * let a quit through. Main task only, as service_player_during_io(). */
static int audio_only_io_service(void *opaque)
{
    int ev;
    if (FindTask(NULL) != g_main_task) return 0;
    audio_only_report((audio_only_ui *)opaque, NULL);
    ev = audio_only_event((audio_only_ui *)opaque);
    if (ev != MR_EV_NONE &&
        (deferred_player_event == MR_EV_NONE || ev == MR_EV_QUIT))
        deferred_player_event = ev;
    return deferred_player_event == MR_EV_QUIT;
}

static int audio_only_hls_wait(void *opaque, unsigned wait_ms)
{
    audio_only_ui *ui = (audio_only_ui *)opaque;
    const char *previous = ui->phase;
    uint64_t begin = monotonic_us();
    int aborted = 0;
    ui->phase = "live-edge";
    for (;;) {
        if (audio_only_io_service(opaque)) { aborted = 1; break; }
        if (monotonic_us() - begin >= (uint64_t)wait_ms * 1000ULL) break;
        Delay(1);
    }
    ui->phase = previous;
    return aborted;
}

/* Opens the audio decoder and the output the user picked. AHI gets the
 * source's own rate; if that unit cannot be opened, the decoder is reopened
 * under Paula's ceiling and Paula plays instead. Returns the output, or NULL
 * when none could be opened: *dec is then the decoder if only the output
 * failed, NULL if the stream itself was refused. */
static mr_audio *open_audio_output(const mr_audio_info *ai,
                                   mr_audio_output out, int low_rate,
                                   int mono, mr_audio_decoder **dec)
{
    mr_audio *audio = NULL;
    *dec = NULL;
    if (out != MR_AUDIO_OUT_PAULA) {
        *dec = mr_audio_decoder_open(ai, low_rate, mono, 0);
        if (!*dec) return NULL;
        audio = audio_open(out, mr_audio_decoder_rate(*dec),
                           (int)mr_audio_decoder_channels(*dec), 16);
        if (audio) return audio;
        printf("audio: %s could not be opened, using Paula\n",
               mr_audio_output_name(out));
        mr_audio_decoder_close(*dec);
    }
    *dec = mr_audio_decoder_open(ai, low_rate, mono, MR_AUDIO_PAULA_RATE_MAX);
    if (*dec)
        audio = audio_open(MR_AUDIO_OUT_PAULA, mr_audio_decoder_rate(*dec),
                           (int)mr_audio_decoder_channels(*dec), 16);
    return audio;
}

/* Audio packets read before playback starts. If Adaptive finds the CPU too
 * slow, the sound is reopened in mono at the low rate and these are decoded
 * again, so nothing is lost and it stays in step with the picture. */
#define EARLY_AUDIO_BYTES 65536u
#define EARLY_AUDIO_PACKETS 256u
static struct {
    uint8_t *data;
    uint32_t used, count;
    uint32_t length[EARLY_AUDIO_PACKETS];
    int      closed;            /* full, released or already used            */
} early_audio;

static void early_audio_release(void)
{
    free(early_audio.data);
    early_audio.data = NULL;
    early_audio.closed = 1;
}

static void early_audio_keep(const uint8_t *data, uint32_t len)
{
    if (early_audio.closed) return;
    if (!early_audio.data)
        early_audio.data = (uint8_t *)malloc(EARLY_AUDIO_BYTES);
    if (!early_audio.data || early_audio.count == EARLY_AUDIO_PACKETS ||
        len > EARLY_AUDIO_BYTES - early_audio.used) {
        early_audio_release();
        return;
    }
    memcpy(early_audio.data + early_audio.used, data, len);
    early_audio.used += len;
    early_audio.length[early_audio.count++] = len;
}

static int play_audio_only(mr_demux *dx, const mr_audio_info *ai,
                           const char *audio_description, int audio_low_rate,
                           int audio_mono, mr_audio_output audio_out,
                           int loop, int auto_close_eof, int audio_diag)
{
    mr_audio_decoder *adec = NULL;
    mr_audio *audio = NULL;
    /* Static: the service hooks below keep pointing at it until exit, and
     * the fetch worker may still be mid-read when this returns. With the
     * window closed it only relays controller signals. */
    static audio_only_ui ui;
    mr_packet pkt;
    char detail[MR_PLAYER_STATUS_TEXT_MAX];
    int quit = 0, paused = 0, running = 0, eof = 0;
    /* Media time of the first sample queued since the last (re)start, and
     * Paula's played-sample clock at that moment: the position shown is
     * base_pts + (elapsed now - base_elapsed). */
    int64_t base_pts = -1;
    uint64_t base_elapsed = 0;
    unsigned long shown_secs = (unsigned long)-1;
    clock_t last_hls_poll = clock();

    printf("no-video: opening audio decoder\n");
    Flush(Output());
    if (ai->valid &&
        (ai->format_tag == MR_AUDIO_FORMAT_PCM ||
         ai->format_tag == MR_AUDIO_FORMAT_MP2 ||
         ai->format_tag == MR_AUDIO_FORMAT_MP3 ||
         ai->format_tag == MR_AUDIO_FORMAT_AAC ||
         ai->format_tag == MR_AUDIO_FORMAT_AC3))
        audio = open_audio_output(ai, audio_out, audio_low_rate, audio_mono,
                                  &adec);
    if (!audio) {
        char reason[MR_PLAYER_STATUS_TEXT_MAX];
        snprintf(reason, sizeof reason, "video off, and audio %s %s",
                 audio_description,
                 !ai->valid || !strcmp(audio_description, "none detected")
                     ? "is missing" : !adec ? "is not supported"
                     : "could not open the audio output");
        printf("no-video: %s\n", reason);
        player_status(MR_PLAYER_STATE_UNSUPPORTED, "", reason);
        status_hold();
        if (adec) mr_audio_decoder_close(adec);
        return 10;
    }
    printf("audio: %s, %u Hz (%s, %u decoded ch); "
           "video off (--no-video)\n",
           audio_name(audio),
           mr_audio_decoder_rate(adec), mr_audio_decoder_name(adec),
           mr_audio_decoder_channels(adec));
    Flush(Output());
    control_audio = audio;
    audio_set_volume(audio, control_volume);

    audio_only_ui_open(&ui);
    ui.audio = audio;
    ui.diagnostic = audio_diag;
    ui.phase = "buffering";
    ui.first_snapshot = ui.snapshot_count = ui.overwritten_snapshots = 0;
    ui.demux_stopped = 0;
    ui.snapshots = audio_diag ? calloc(AUDIO_DIAG_SNAPSHOTS,
                                      sizeof *ui.snapshots) : NULL;
    if (audio_diag && !ui.snapshots) {
        printf("audio-diag: insufficient RAM; recording disabled\n");
        Flush(Output());
        ui.diagnostic = 0;
    }
    ui.last_report_clock = ui.diagnostic_started = clock();
    hls_fetch_set_diagnostics(ui.diagnostic);
    mr_source_timing_reset();
    mr_source_set_timing_enabled(ui.diagnostic);
    mr_demux_set_service(dx, audio_only_io_service, &ui);
    mr_http_set_service(audio_only_io_service, &ui);
    hls_fetch_set_service(audio_only_io_service, &ui);
    mr_hls_set_wait(audio_only_hls_wait, &ui);
    snprintf(detail, sizeof detail, "audio only (video off); %s",
             audio_description);
    player_prepare_playing_status(mr_audio_decoder_name(adec), detail);
    player_status(MR_PLAYER_STATE_OPENING, mr_audio_decoder_name(adec),
                  "Buffering audio...");
    printf("playing audio only: space=pause, %s, up/down=volume, "
           "ESC=quit%s...\n",
           mr_demux_can_seek(dx) ? "left/right=seek 10s" : "no seeking",
           loop ? ", loop on" : "");
    Flush(Output());

    while (!quit) {
        unsigned long buffered = audio_buffered_ms(audio);
        int ev = audio_only_event(&ui);
        audio_only_poll_hls(&last_hls_poll);
        ui.phase = paused ? "paused" : eof ? "drain" :
                   running ? "play" : "buffering";
        audio_only_report(&ui, NULL);
        if (ev == MR_EV_QUIT) { quit = 1; break; }
        if (ev == MR_EV_PAUSE && running) {
            paused = !paused;
            audio_set_running(audio, !paused);
            if (paused) audio_only_ui_title(&ui, "MintVID - paused");
            shown_secs = (unsigned long)-1;
        }
        if ((ev == MR_EV_SEEK_FWD || ev == MR_EV_SEEK_BACK) &&
            mr_demux_can_seek(dx)) {
            int64_t pos = base_pts >= 0 && running
                ? base_pts + (int64_t)(audio_elapsed_us(audio) - base_elapsed)
                : (base_pts >= 0 ? base_pts : 0);
            int64_t target = pos + (ev == MR_EV_SEEK_FWD ? MR_SEEK_STEP_US
                                                         : -MR_SEEK_STEP_US);
            uint64_t out_us;
            if (target < 0) target = 0;
            if (mr_demux_seek(dx, (uint64_t)target, &out_us) == MR_OK) {
                audio_set_running(audio, 0);
                audio_flush(audio);
                mr_audio_decoder_reset(adec);
                audio_only_ui_title(&ui, "MintVID - seeking...");
                running = paused = eof = 0;
                base_pts = -1;
                shown_secs = (unsigned long)-1;
            }
            continue;
        }
        if (paused) { Delay(2); continue; }

        /* Keep the cushion topped up, never past what the FIFO holds. */
        if (!eof && buffered < AUDIO_CUSHION_TARGET_MS &&
            buffered + AUDIO_FIFO_HEADROOM_MS < audio_capacity_ms(audio)) {
            mr_status st;
            ui.phase = "demux";
            st = mr_demux_next_packet(dx, &pkt);
            if (deferred_player_event == MR_EV_QUIT) { quit = 1; break; }
            if (st != MR_OK) {
                eof = 1;
                audio_set_input_finished(audio, 1);
                if (ui.diagnostic) {
                    audio_only_report(&ui, "demux-stop");
                    ui.demux_stopped = 1;
                    ui.demux_status = st;
                    strncpy(ui.last_source_error, mr_source_last_error(),
                            sizeof ui.last_source_error - 1);
                    ui.last_source_error[sizeof ui.last_source_error - 1] = 0;
                }
            }
            else if (!pkt.is_video && pkt.len) {
                if (base_pts < 0 && pkt.has_pts)
                    base_pts = (int64_t)pkt.pts_us;
                ui.phase = "decode";
                mr_audio_decoder_feed(adec, pkt.data, pkt.len,
                                      decoded_audio_sink, audio);
            }
            /* A video packet is simply dropped: nothing decodes it. */
        }

        if (!running) {
            unsigned long now_buffered = audio_buffered_ms(audio);
            if (now_buffered && (eof || now_buffered >= AUDIO_STARTUP_TARGET_MS)) {
                base_elapsed = audio_elapsed_us(audio);
                audio_set_running(audio, 1);
                running = 1;
                player_first_frame_presented(NULL,
                                             base_pts >= 0 ? base_pts : 0);
            } else if (eof) {
                break;                           /* nothing playable left  */
            }
        } else {
            int64_t pos = (base_pts >= 0 ? base_pts : 0) +
                          (int64_t)(audio_elapsed_us(audio) - base_elapsed);
            unsigned long secs = (unsigned long)(pos / 1000000);
            player_update_position(NULL, pos);
            if (secs != shown_secs) {
                char title[48];
                shown_secs = secs;
                if (secs >= 3600)
                    snprintf(title, sizeof title, "MintVID - audio %lu:%02lu:%02lu",
                             secs / 3600, (secs / 60) % 60, secs % 60);
                else
                    snprintf(title, sizeof title, "MintVID - audio %lu:%02lu",
                             secs / 60, secs % 60);
                audio_only_ui_title(&ui, title);
            }
            if (eof && audio_starved(audio)) {
                if (!loop) break;
                audio_set_running(audio, 0);
                audio_set_input_finished(audio, 0);
                mr_demux_rewind(dx);
                mr_audio_decoder_reset(adec);
                running = eof = 0;
                base_pts = -1;
                continue;
            }
        }
        /* Nothing to read right now: yield instead of spinning. */
        if (eof || audio_buffered_ms(audio) >= AUDIO_CUSHION_TARGET_MS ||
            audio_buffered_ms(audio) + AUDIO_FIFO_HEADROOM_MS >=
                audio_capacity_ms(audio))
            Delay(1);
    }

    audio_only_report(&ui, quit ? "quit" : "ended");
    ui.diagnostic = 0;
    ui.audio = NULL;
    hls_fetch_set_diagnostics(0);
    mr_source_set_timing_enabled(0);
    audio_set_running(audio, 0);
    if (!quit && !auto_close_eof && ui.win) {
        audio_only_ui_title(&ui, "MintVID - ended (ESC to close)");
        while (audio_only_event(&ui) != MR_EV_QUIT) Delay(2);
    }
    player_status(MR_PLAYER_STATE_ENDED, mr_audio_decoder_name(adec),
                  "stream ended");
    control_audio = NULL;
    audio_close(audio);
    mr_audio_decoder_close(adec);
    audio_only_ui_close(&ui);
    audio_only_dump(&ui);
    free(ui.snapshots);
    ui.snapshots = NULL;
    return 0;
}


int main(int argc, char **argv)
{
    g_main_task = FindTask(NULL);
    long len = 0;
    unsigned char *buf = NULL;
    mr_demux *dx;
    const mr_video_info *vi;
    const mr_audio_info *ai;
    const mr_codec *codec;
    mr_decoder dec;
    amiga_display *disp;
    mr_audio *audio = NULL;
    mr_audio_decoder *audio_dec = NULL;
    mr_packet pkt;
    long ticks;
    int frames = 0;
    int want_time = 0, benchmark = 0, loop = 0, paused = 0, quit = 0, fast_forward = 0;
    int fullscreen = 0;
    int raw_diag_printed = 0;
    int hls_low = 0;
    unsigned hls_max_width = 0, hls_max_height = 0, hls_max_fps = 0;
    int net_queue = 0;  /* 0 = built-in default (network depth 1)             */
    int net_preload = 0;
    int live_resync = 0;  /* --live-resync: catch up after a big stall, and
                           * reconnect a live stream that drops out            */
    /* --live-diag: cheap, always-informative state prints (segment requested/
     * completed, queue depth, audio-buffered ms, decoded/queued/presented
     * counts, and the exact point playback stalls or gives up) for
     * diagnosing a live-stream freeze on real hardware without paying
     * --time's own per-frame monotonic_us()/clock() overhead. See
     * live_diag_report() and its call sites below, and the g_verbose wiring
     * into core/mr_hls.c's own segment-open prints just below. */
    int live_diag = 0, audio_diag = 0, h264_trace = 0;
    /* HTTPS version cap: the saved menu preference (amiga/mr_tls_pref.h,
     * TLS 1.2 unless the user picked 1.3), overridable with --tls=. */
    int tls_max = MR_TLS_PREF_HTTP_MAX();
    /* --throughput/--no-throughput: override this session's throughput-mode
     * default (network_source - see its own computation below) instead of
     * following it. -1 means "not overridden, use the default". Throughput
     * mode trades real-time A/V sync for guaranteed forward progress on a
     * source whose decode can't keep up with the live/container PTS clock -
     * see throughput_mode's own declaration below for what it changes and
     * why, and the "Live HLS playback stall notes" section of CLAUDE.md for
     * the real-hardware regression this exists to fix. */
    int throughput_flag = -1;
    int auto_close_eof = 0; /* finite GUI media should release its window      */
    int audio_unavailable = 0;
    const char *audio_failure = NULL;
    int h264_speed = -1; /* automatic: Turbo - see effective_h264_speed() */
    /* --skip-trigger=MS: how far behind (ms) a "Skip Frames" session may
     * fall before micro-rescue starts shedding output and escalates H.264
     * to keyframes-only until the next IDR. MICRO_RESCUE_ENTRY_US is the
     * default; see skip_trigger_exit_us() for the matching exit. */
    unsigned long skip_trigger_us = (unsigned long)MICRO_RESCUE_ENTRY_US;
    /* --rtg-half: H.264 on an RTG window is converted to RGB at half width
     * and half height (mr_yuv420_to_rgb24_half()) and the window opens at
     * that size - a quarter of the conversion and blit work. */
    int rtg_half = 0;
    int dv_speed = 0;    /* 0 = Quality (default, unchanged), 1 = Fast   */
    int mpeg2_speed = 0; /* 0 = Quality (default), 1 = Fast, 2 = Auto     */
    /* --mpeg2-speed=auto: B pictures are skipped only while the last
     * timestamped video packet was more than a frame late, or audio is short.
     * Sticky between timestamps, since MPEG-PS stamps only the packet a
     * picture starts in. */
    int mpeg2_auto_late = 0;
    int audio_low_rate = 0; /* --audio-rate=low: halve the output rate again */
    int no_audio = 0;       /* --no-audio: skip the decoder/Paula entirely   */
    int no_video = 0;       /* --no-video: audio only, no decoder/display    */
    int info_only = 0;
    const char *subtitle_path = NULL;
    unsigned selected_audio = 0, start_chapter = 0;
    int resume_requested = 0, resume_ready = 0;
    mr_resume resume;
    int decoder_opened;     /* a decoder for the stream's fourcc took it     */
    int audio_mono = 0;     /* --audio-mono: decode one channel, not two     */
    mr_audio_output audio_out = MR_AUDIO_OUT_PAULA; /* --audio-out=, --ahi-unit= */
    int audio_out_arg;
    mr_fast_buffer_mode fast_buffer = MR_FAST_BUFFER_OFF;
    int fast_buffer_option_seen = 0;
    size_t fast_buffer_bytes = 0;
    unsigned long free_fast_before = 0;
    const char *media_path = NULL;
    const char *youtube_page_url = NULL;
    const char *user_agent = NULL;
    const char *referer = NULL;
    char youtube_media[MR_HTTP_URL_MAX];
    static char twitch_media[MR_HTTP_URL_MAX];
    /* What logs show for the media: a Twitch playlist URL is signed with
     * a token that carries the viewer's IP, so the channel URL instead. */
    const char *shown_path = NULL;
    int want_chat = 0;                /* --twitch-chat, Twitch channels only */
    int smoosh_clean = 0;             /* --smoosh-clean: no picture after a drop
                                       * until the next keyframe            */
    int want_emotes = 0;              /* --twitch-emotes, with --twitch-chat */
    char chat_channel[MR_CHAT_NAME_MAX] = "";
    char video_description[96], audio_description[96];
    char playing_detail[MR_PLAYER_STATUS_TEXT_MAX];
    mr_youtube_media_kind youtube_kind = MR_YOUTUBE_MEDIA_NONE;
    mr_http_options http_options;
    mr_http_options youtube_resolver_options;
    int have_http_options = 0;
    media_clock mc;
    memset(&mc, 0, sizeof mc);
    int64_t container_pts_adjust_us = 0;
    uint64_t last_container_pts_us = 0;
    int have_container_pts = 0;
    /* Lifetime totals for the final "timing/N frames" summary. These are
     * separate from stats.video_decode_us/display_us, which report_stats()
     * resets every STATS_INTERVAL_US: without an independent accumulator the
     * final summary only ever saw whatever the periodic reset last left
     * behind, printing decode=0 ms/display=0 ms when a report just fired. */
    uint64_t total_decode_us = 0, total_display_us = 0;
    uint64_t benchmark_started_us = 0, benchmark_finished_us = 0;
    int benchmark_user_stop = 0;
    queued_video vq[VIDEO_QUEUE_CAP];
    int qhead = 0, qcount = 0, input_eof = 0;
    int oom_warned = 0; /* set after first queue_copy OOM is logged */
    int rescue_active = 0;
    int rescue_priority = 0;
    mr_micro_rescue_state micro_rescue;
    mr_micro_rescue_init(&micro_rescue);
    /* Tracks whether mr_h264_set_dynamic_skip() currently has the decoder
     * escalated to IVD_SKIP_PB (see its own declaration in mr_h264.h) -
     * mirrors micro_rescue.active with a one-call lag, since the escalate/
     * de-escalate call below only fires on the edge, not every packet. */
    int h264_dynamic_skip_active = 0;
    unsigned long adaptive_skipped = 0;
    int opening_picture_shown = 0;
    unsigned rescue_cooldown = 0;
    unsigned rescue_episode_packets = 0, rescue_episode_audio = 0;
    unsigned rescue_episode_video = 0, rescue_episode_queued = 0;
    unsigned rescue_episode_skipped = 0;
    unsigned rescue_episode_replaced = 0;
    int rescue_episode_critical = 0;
    uint64_t rescue_newest_retained_pts_us = 0;
    unsigned long rescue_buffer_before = 0;
    unsigned long rescue_entry_threshold = 0;
    unsigned long rescue_min_buffer = 0;
    unsigned long rescue_hw_before = 0;
    uint64_t rescue_started_us = 0;
    unsigned long rescue_entry_video_run = 0;
    /* Diagnostic only (see stats.max_packet_gap_us's declaration): the real
     * wall-clock gap since the scheduler last reached mr_demux_next_packet()
     * at all, snapshotted the moment THIS rescue episode began - unlike
     * stats.max_packet_gap_us (a whole reporting window's worst value,
     * which a short clip may never print a second time for), this gives a
     * reading for every single rescue episode regardless of clip length. */
    uint64_t rescue_entry_packet_gap_us = 0;
    /* Diagnostic only (see stats.max_video_run's declaration): how many
     * consecutive video packets mr_demux_next_packet() has handed back
     * since the last audio packet. Persists across the whole session, not
     * reset per --time reporting window, since the run itself can span a
     * window boundary - only the window's worst observed value
     * (stats.max_video_run) resets with the rest of playback_stats. */
    unsigned long video_run = 0;
    /* Diagnostic only (see stats.max_packet_gap_us's declaration): wall-clock
     * timestamp of the last time the scheduler actually reached
     * mr_demux_next_packet(), regardless of packet type or status. Zero
     * means "no call yet" - the very first call has nothing to compare
     * against. */
    uint64_t last_packet_call_us = 0;
    uint64_t decoded_index = 0, mono_base_us = 0;
    /* Bridges the seek origin across the gap a seek itself creates: a
     * successful seek empties the video queue (qcount = 0), so front is
     * NULL until a new frame is decoded and queued - real time, spent on a
     * network fetch plus H.264 decode. A seek key pressed again inside that
     * gap must still originate from where the previous seek actually
     * landed, not from a stale/zero fallback, or repeated presses (holding
     * the key, or just pressing faster than the queue refills) all land on
     * the same target instead of accumulating. front->pts_us is preferred
     * over this the moment it is available again (see cur_pts_us below). */
    int64_t last_seek_pts_us = -1;
    playback_stats stats;
    scheduler_trace trace;

    /* Unbuffered so every diagnostic reaches the shell immediately, even if a
     * later step hangs or crashes (libnix stdout can otherwise block-buffer). */
    setvbuf(stdout, NULL, _IONBF, 0);
    control_port_open();
    player_status_file_setup();
    player_status(MR_PLAYER_STATE_STARTING, "", "Starting player...");
    if (!playback_timer_open())
        printf("warning: timer.device unavailable; pacing timer is coarse\n");

    if (argc < 2) {
        printf("usage: mrplay [--user-agent <value>] [--referer <value>] "
               "<file.avi|file.mov|file.ts|file.m2ts|"
               "file.mjpeg|file.m4v> "
               "[--aga] [--aga-window] [--aga-window-half] [--ham] [--ham6] [--ham-dither] [--p96] "
               "[--shadow|--fused32] [--2x] [--lace] [--ecs-fast] [--ecs32] [--ehb] [--copper-vdouble] "
               "[--loop] "
               "[--wpa|--c2p|--riva-c2p|--kalms-c2p|--direct-c2p] "
               "[--cd32] [--fullscreen] [--hls-low] [--net-queue=N] [--live-resync] "
               "[--fast-buffer=auto|off|4|8|16|32|64] [--net-preload] "
               "[--h264-speed=auto|adaptive|quality|balanced|fast|turbo|turbo+|smoosh] [--smoosh-clean] [--smoosh-deblock] "
               "[--skip-trigger=200..2000] [--rtg-half] "
               "[--dv-speed=quality|fast] "
               "[--mpeg2-speed=quality|fast|auto] "
               "[--audio-rate=normal|low] [--no-audio] [--no-video] [--audio-mono] "
               "[--no-videocore] "
               "[--srt=FILE] "
               "[--audio-track=N] [--chapter=N] [--resume] "
               "[--audio-out=paula|ahi] [--ahi-unit=0..3] "
               "[--info|--time|--benchmark] [--live-diag] [--audio-diag] "
               "[--h264-trace] [--throughput|--no-throughput] "
               "[--tls=1.2|1.3]\n");
        return mrplay_exit(5);
    }
    {   /* display options anywhere on the command line */
        int i;
        for (i = 1; i < argc; i++) {
            if (!strcmp(argv[i], "--user-agent")) {
                if (++i >= argc) {
                    printf("--user-agent requires a value\n");
                    return mrplay_exit(5);
                }
                user_agent = argv[i];
            } else if (!strcmp(argv[i], "--referer")) {
                if (++i >= argc) {
                    printf("--referer requires a value\n");
                    return mrplay_exit(5);
                }
                referer = argv[i];
            }
            else if (!strcmp(argv[i], "--aga"))  display_set_force_aga(1);
            else if (!strcmp(argv[i], "--p96"))  display_set_force_p96(1);
            else if (!strcmp(argv[i], "--rtg-half")) rtg_half = 1;
            else if (!strcmp(argv[i], "--aga-window")) display_set_aga_window(1);
            else if (!strcmp(argv[i], "--aga-window-half")) display_set_aga_window(2);
            else if (!strcmp(argv[i], "--ham"))  display_set_ham(8);
            else if (!strcmp(argv[i], "--ham6")) display_set_ham(6);
            else if (!strcmp(argv[i], "--ham-dither")) {
                display_set_ham_dither(1);
                g_ham_dither = 1;
            }
            else if (!strcmp(argv[i], "--2x"))   display_set_scale(2);
            else if (!strcmp(argv[i], "--wpa"))  display_set_c2p(0);
            else if (!strcmp(argv[i], "--c2p"))  display_set_c2p(1);
            else if (!strcmp(argv[i], "--riva-c2p")) display_set_riva_c2p(1);
            else if (!strcmp(argv[i], "--kalms-c2p")) display_set_kalms_c2p(1);
            else if (!strcmp(argv[i], "--shadow")) display_set_shadow(1);
            else if (!strcmp(argv[i], "--fused32")) display_set_fused32(1);
            else if (!strcmp(argv[i], "--fused32-c")) {
                printf("--fused32-c was retired; use --fused32\n");
                return mrplay_exit(5);
            }
            else if (!strcmp(argv[i], "--direct-c2p")) display_set_direct_c2p(1);
            else if (!strcmp(argv[i], "--loop")) loop = 1;
            else if (!strcmp(argv[i], "--lace")) display_set_lace(1);
            else if (!strcmp(argv[i], "--ecs-fast")) display_set_ecs_fast(1);
            else if (!strcmp(argv[i], "--ecs32")) display_set_ecs32(1);
            else if (!strcmp(argv[i], "--ehb")) display_set_ehb(1);
            else if (!strcmp(argv[i], "--cd32")) display_set_akiko(1);
            else if (!strcmp(argv[i], "--copper-vdouble"))
                display_set_copper_vdouble(1);
            else if (!strcmp(argv[i], "--benchmark")) {
                benchmark = 1;
                want_time = 1;
                display_set_timing_mode(1);
                audio_set_timing_mode(1);
            }
            else if (!strcmp(argv[i], "--time")) {
                want_time = 1;
                display_set_timing_mode(1);
                audio_set_timing_mode(1);
            }
            else if (!strcmp(argv[i], "--fullscreen")) fullscreen = 1;
            else if (!strcmp(argv[i], "--hls-low")) hls_low = 1;
            else if (!strncmp(argv[i], "--hls-max-width=", 16))
                hls_max_width = (unsigned)strtoul(argv[i] + 16, NULL, 10);
            else if (!strncmp(argv[i], "--hls-max-height=", 17))
                hls_max_height = (unsigned)strtoul(argv[i] + 17, NULL, 10);
            else if (!strncmp(argv[i], "--hls-max-fps=", 14))
                hls_max_fps = (unsigned)strtoul(argv[i] + 14, NULL, 10);
            else if (!strncmp(argv[i], "--net-queue=", 12))
                net_queue = (int)strtoul(argv[i] + 12, NULL, 10);
            else if (!strcmp(argv[i], "--live-resync")) live_resync = 1;
            else if (!strcmp(argv[i], "--twitch-chat")) want_chat = 1;
            else if (!strcmp(argv[i], "--smoosh-clean")) smoosh_clean = 1;
            else if (!strcmp(argv[i], "--smoosh-deblock"))
                mr_h264_set_smoosh_deblock(1);
            else if (!strcmp(argv[i], "--twitch-emotes")) want_emotes = 1;
            else if (!strcmp(argv[i], "--live-diag")) live_diag = 1;
            else if (!strcmp(argv[i], "--h264-trace")) h264_trace = 1;
            else if (!strcmp(argv[i], "--audio-diag")) audio_diag = 1;
            else if (!strncmp(argv[i], "--tls=", 6)) {
                const char *ver = argv[i] + 6;
                if (!strcmp(ver, "1.2")) tls_max = MR_HTTP_TLS_12;
                else if (!strcmp(ver, "1.3")) tls_max = MR_HTTP_TLS_AUTO;
                else {
                    printf("invalid --tls version (1.2 or 1.3): %s\n", ver);
                    return mrplay_exit(5);
                }
            }
            else if (!strcmp(argv[i], "--throughput")) throughput_flag = 1;
            else if (!strncmp(argv[i], "--skip-trigger=", 15)) {
                char *end;
                unsigned long ms = strtoul(argv[i] + 15, &end, 10);
                if (*end || ms < MR_SKIP_TRIGGER_MIN_MS ||
                    ms > MR_SKIP_TRIGGER_MAX_MS) {
                    printf("invalid --skip-trigger (%lu..%lu ms): %s\n",
                           (unsigned long)MR_SKIP_TRIGGER_MIN_MS,
                           (unsigned long)MR_SKIP_TRIGGER_MAX_MS,
                           argv[i] + 15);
                    return mrplay_exit(5);
                }
                skip_trigger_us = ms * 1000UL;
            }
            else if (!strcmp(argv[i], "--no-throughput")) throughput_flag = 0;
            else if (!strncmp(argv[i], "--h264-speed=", 13)) {
                const char *mode = argv[i] + 13;
                if (!strcmp(mode, "auto")) h264_speed = -1;
                else if (!strcmp(mode, "adaptive")) h264_speed = H264_ADAPTIVE;
                else if (!strcmp(mode, "quality")) h264_speed = MR_H264_SPEED_QUALITY;
                else if (!strcmp(mode, "balanced")) h264_speed = MR_H264_SPEED_BALANCED;
                else if (!strcmp(mode, "fast")) h264_speed = MR_H264_SPEED_FAST;
                else if (!strcmp(mode, "turbo")) h264_speed = MR_H264_SPEED_TURBO;
                else if (!strcmp(mode, "turbo+") || !strcmp(mode, "turbo-plus"))
                    h264_speed = MR_H264_SPEED_TURBO_PLUS;
                else if (!strcmp(mode, "smoosh"))
                    h264_speed = MR_H264_SPEED_SMOOSH;
                /* TurboGT is a retired name, kept accepted for scripts/saved
                 * settings from before it collapsed onto Turbo's own policy -
                 * see CLAUDE.md's H.264 TurboGT retirement notes. */
                else if (!strcmp(mode, "turbogt") || !strcmp(mode, "turbo-gt"))
                    h264_speed = MR_H264_SPEED_TURBO;
                else {
                    printf("invalid H.264 speed mode: %s\n", mode);
                    return mrplay_exit(5);
                }
            }
            else if (!strncmp(argv[i], "--dv-speed=", 11)) {
                const char *mode = argv[i] + 11;
                if (!strcmp(mode, "quality")) dv_speed = 0;
                else if (!strcmp(mode, "fast")) dv_speed = 1;
                else {
                    printf("invalid DV speed mode: %s\n", mode);
                    return mrplay_exit(5);
                }
            }
            else if (!strncmp(argv[i], "--mpeg2-speed=", 14)) {
                const char *mode = argv[i] + 14;
                if (!strcmp(mode, "quality")) mpeg2_speed = 0;
                else if (!strcmp(mode, "fast")) mpeg2_speed = 1;
                else if (!strcmp(mode, "auto")) mpeg2_speed = 2;
                else {
                    printf("invalid MPEG-1/2 speed mode: %s\n", mode);
                    return mrplay_exit(5);
                }
            }
            else if (!strncmp(argv[i], "--audio-rate=", 13)) {
                const char *mode = argv[i] + 13;
                if (!strcmp(mode, "normal")) audio_low_rate = 0;
                else if (!strcmp(mode, "low")) audio_low_rate = 1;
                else {
                    printf("invalid audio rate mode: %s\n", mode);
                    return mrplay_exit(5);
                }
            }
            else if ((audio_out_arg = mr_parse_audio_output(argv[i],
                                                            &audio_out))) {
                if (audio_out_arg < 0) {
                    printf("invalid audio output: %s\n", argv[i]);
                    return mrplay_exit(5);
                }
            }
            else if (!strcmp(argv[i], "--no-audio")) no_audio = 1;
            else if (!strcmp(argv[i], "--no-video")) no_video = 1;
            else if (!strcmp(argv[i], "--info")) info_only = 1;
            else if (!strncmp(argv[i], "--srt=", 6)) subtitle_path = argv[i] + 6;
            else if (!strcmp(argv[i], "--resume")) resume_requested = 1;
            else if (!strncmp(argv[i], "--audio-track=", 14)) {
                if (!parse_media_index(argv[i] + 14, &selected_audio)) {
                    printf("invalid audio track number\n");
                    return mrplay_exit(5);
                }
            } else if (!strncmp(argv[i], "--chapter=", 10)) {
                if (!parse_media_index(argv[i] + 10, &start_chapter)) {
                    printf("invalid chapter number\n");
                    return mrplay_exit(5);
                }
            }
            /* Software decoding only: hide the hardware decoders. */
            else if (!strcmp(argv[i], "--no-videocore"))
                mr_codec_set_hw_enabled(0);
            else if (!strcmp(argv[i], "--net-preload")) net_preload = 1;
            else if (!strcmp(argv[i], "--audio-mono")) audio_mono = 1;
            else if (!strcmp(argv[i], "--audio-stereo")) audio_mono = 0;
            else if (!strncmp(argv[i], "--fast-buffer=", 14)) {
                const char *mode = argv[i] + 14;
                fast_buffer_option_seen = 1;
                if (!strcmp(mode, "auto")) fast_buffer = MR_FAST_BUFFER_AUTO;
                else if (!strcmp(mode, "off")) fast_buffer = MR_FAST_BUFFER_OFF;
                else if (!strcmp(mode, "4")) fast_buffer = MR_FAST_BUFFER_4MB;
                else if (!strcmp(mode, "8")) fast_buffer = MR_FAST_BUFFER_8MB;
                else if (!strcmp(mode, "16")) fast_buffer = MR_FAST_BUFFER_16MB;
                else if (!strcmp(mode, "32")) fast_buffer = MR_FAST_BUFFER_32MB;
                else if (!strcmp(mode, "64")) fast_buffer = MR_FAST_BUFFER_64MB;
                else {
                    printf("invalid Fast buffer size: %s\n", mode);
                    return mrplay_exit(5);
                }
            }
            else if (argv[i][0] != '-' && !media_path) media_path = argv[i];
        }
    }
    if (!media_path) {
        printf("no media URL or filename supplied\n");
        return mrplay_exit(5);
    }
    if (audio_diag && !no_video) {
        printf("--audio-diag requires --no-video\n");
        return mrplay_exit(10);
    }
    if (benchmark) auto_close_eof = 1;
    if (benchmark && (no_video || info_only)) {
        printf("--benchmark requires video output (omit --info and --no-video)\n");
        return mrplay_exit(5);
    }
    if (benchmark) benchmark_first_picture_begin_us = monotonic_us();
    benchmark_video = benchmark;
    if (subtitle_path && !info_only && !no_video) {
        subtitles = mr_srt_open(subtitle_path);
        if (!subtitles) {
            printf("cannot read SRT subtitles: %s\n", subtitle_path);
            return mrplay_exit(10);
        }
        atexit(close_subtitles);
        display_set_subtitles(1);
    }
    display_set_fullscreen(fullscreen);
    if (!mr_http_options_init(&http_options, user_agent, referer)) {
        printf("invalid HTTP options: %s\n", mr_source_last_error());
        return mrplay_exit(5);
    }
    http_options.hls_low = hls_low;
    http_options.hls_max_width = hls_max_width;
    http_options.hls_max_height = hls_max_height;
    http_options.hls_max_fps = hls_max_fps;
    fast_buffer_bytes = requested_fast_buffer(fast_buffer, &free_fast_before);
    http_options.source_buffer_bytes = fast_buffer_bytes;
    http_options.preload_small = net_preload && !mr_source_is_hls(media_path);
    have_http_options = user_agent || referer || hls_low || hls_max_width ||
                        hls_max_height || hls_max_fps || fast_buffer_bytes ||
                        http_options.preload_small;
    /* Start the background fetch worker before any network call this session
     * might make (including YouTube URL resolution just below) so it is
     * always the first task to open bsdsocket/AmiSSL state, never a second
     * task adopting state another task already opened - see hls_fetch.c's
     * design note. No-op (and harmless) for local files.
     *
     * The playlist/first-segment fetch this can trigger (via mr_youtube_
     * resolve_media() below, or directly once mr_demux_open_file_ex() is
     * reached further down) happens before any display/decoder/trace state
     * exists - service_player_during_io() is not safe to hand a service
     * hook this early (it can reach display_toggle_fullscreen(disp) with a
     * NULL disp, and its scheduler_trace pointer would be dangling before
     * that local is ever initialised). Use the minimal quit-only check
     * below instead, purely so a stuck initial connect can actually be
     * interrupted rather than only ever timing out on its own; the full
     * hook takes over once real playback state exists (see the
     * hls_fetch_set_service() call further down). */
    mr_http_set_tls_max(tls_max);
    if (mr_source_is_url(media_path)) {
        hls_fetch_start(want_time && !benchmark);
        hls_fetch_set_service(service_early_open, NULL);
        mr_http_set_service(service_early_open, NULL);
        mr_http_progress_enable(1);
    }
    if (mr_youtube_is_url(media_path)) {
        mr_http_options youtube_options;
        if (!mr_youtube_http_options_init(&youtube_options, &http_options)) {
            printf("invalid YouTube HTTP options: %s\n",
                   mr_source_last_error());
            return mrplay_exit(5);
        }
        http_options = youtube_options;
        youtube_resolver_options = youtube_options;
        have_http_options = 1;
    }
    if (want_time) {
        printf("HTTP User-Agent: %s\n", http_options.user_agent);
        if (http_options.referer[0])
            printf("HTTP Referer: %s\n", http_options.referer);
        if (hls_low)
            printf("HLS preference: low bandwidth (max %ux%u @ %u fps)\n",
                   hls_max_width, hls_max_height, hls_max_fps);
    }
    if (mr_youtube_is_url(media_path)) {
        printf("YouTube: resolving...\n");
        mr_visitor_load();
        youtube_page_url = media_path;
        player_status(MR_PLAYER_STATE_OPENING, "",
                      "Resolving YouTube media...");
        if (!mr_youtube_resolve_media(media_path,
                                      have_http_options ? &http_options : NULL,
                                      youtube_media, sizeof youtube_media,
                                      &youtube_kind) ||
            !mr_youtube_media_http_options_init(
                &http_options, have_http_options ? &http_options : NULL)) {
            char reason[MR_PLAYER_STATUS_TEXT_MAX];
            const char *why = mr_source_last_error();
            printf("cannot resolve YouTube media: %s\n", why);
            snprintf(reason, sizeof reason, "YouTube: %s", why);
            player_status(MR_PLAYER_STATE_UNSUPPORTED, "", reason);
            status_hold();
            return mrplay_exit(10);
        }
        have_http_options = 1;
        media_path = youtube_media;
        if (youtube_kind == MR_YOUTUBE_MEDIA_HLS)
            printf("YouTube: live HLS manifest found\n");
        else if (youtube_kind == MR_YOUTUBE_MEDIA_HLS_VOD)
            printf("YouTube: recorded muxed HLS found; Low selects its lowest variant\n");
        else if (youtube_kind == MR_YOUTUBE_MEDIA_PROGRESSIVE_720P)
            printf("YouTube: progressive 720p MP4 found\n");
        else if (youtube_kind == MR_YOUTUBE_MEDIA_DASH)
        {
            printf("YouTube: separate video and sound streams found\n");
            mr_visitor_save(mr_youtube_last_visitor());
        }
        else
            printf("YouTube: progressive 360p MP4 found\n");
        /* A recorded YouTube URL is finite. The GUI enables
         * --live-resync for IPTV by default, but carrying that policy into a
         * VOD turns its clean EOF into a bogus "Reconnecting..." cycle. */
        if (youtube_kind != MR_YOUTUBE_MEDIA_HLS) {
            if (live_resync && want_time && !benchmark)
                printf("YouTube: finite video; live reconnect disabled\n");
            live_resync = 0;
            auto_close_eof = 1;
        }
        if (want_time && !benchmark)
            printf("YouTube: source client %s\n",
                   mr_youtube_last_client());
    }
    if (mr_twitch_is_url(media_path)) {
        /* Experimental: a live channel's signed HLS playlist; from here
         * on it is an ordinary live HLS session (quality limits kept). */
        mr_http_options twitch_options;
        printf("Twitch: resolving...\n");
        player_status(MR_PLAYER_STATE_OPENING, "",
                      "Resolving Twitch channel...");
        if (!mr_twitch_http_options_init(&twitch_options,
                                         have_http_options ? &http_options : NULL) ||
            !mr_twitch_resolve(media_path, &twitch_options, twitch_media,
                               sizeof twitch_media)) {
            char reason[MR_PLAYER_STATUS_TEXT_MAX];
            const char *why = mr_source_last_error();
            printf("cannot resolve Twitch channel: %s\n", why);
            snprintf(reason, sizeof reason, "%s", why);
            player_status(MR_PLAYER_STATE_UNSUPPORTED, "", reason);
            status_hold();
            return mrplay_exit(10);
        }
        http_options = twitch_options;
        have_http_options = 1;
        shown_path = media_path;
        media_path = twitch_media;
        printf("Twitch: live HLS playlist found (experimental)\n");
        if (want_chat && !no_video && shown_path)
            mr_twitch_extract_channel(shown_path, chat_channel,
                                      sizeof chat_channel);
        if (want_emotes && chat_channel[0])
            prepare_chat_emotes(chat_channel, &twitch_options);
        if (early_quit) {
            printf("stopped\n");
            player_status(MR_PLAYER_STATE_ENDED, "", "Stopped");
            return mrplay_exit(0);
        }
    }
    /* Resolution (if any) is done, so we now know definitively whether this
     * session is HLS. If it is not, the worker started above (for "any
     * URL", before we could know) is not actually going to be used: stop it
     * now, before mr_demux_open_file_ex() below opens its own connection on
     * this task for progressive/direct playback. Otherwise that connection
     * would adopt whatever bsdsocket/AmiSSL state the worker already opened
     * (e.g. during YouTube resolution above) instead of being this
     * session's sole, fresh owner of it - see hls_fetch.c's design note on
     * why a second task touching that state is unsafe. Safe/idempotent even
     * when the worker was never started (a local file, or mr_source_is_url()
     * was already false). */
    if (!mr_source_is_hls(media_path))
        hls_fetch_stop();

    if (fast_buffer_option_seen) {
        if (fast_buffer_bytes && mr_source_is_hls(media_path) &&
            (mr_http_fetch_override_active() ||
             http_options.hls_buffer_segments))
            printf("Fast buffer: HLS compressed-segment lookahead (%lu MB budget)\n",
                   (unsigned long)(fast_buffer_bytes / (1024UL * 1024UL)));
        else if (fast_buffer_bytes)
            printf("Fast buffer: %lu MB in Fast RAM (%lu MB free before open)\n",
                   (unsigned long)(fast_buffer_bytes / (1024UL * 1024UL)),
                   free_fast_before / (1024UL * 1024UL));
        else if (fast_buffer == MR_FAST_BUFFER_OFF)
            printf("Fast buffer: off\n");
        else
            printf("Fast buffer: disabled to preserve playback memory (%lu MB free)\n",
                   free_fast_before / (1024UL * 1024UL));
    }

    printf("mrplay: opening %s\n", shown_path ? shown_path : media_path);
    player_status(MR_PLAYER_STATE_OPENING, "", "Connecting to stream...");
    /* --live-diag reuses mr_hls.c's existing g_verbose-gated segment-open
     * prints (see open_seg()'s "opening segment N of M" / "ready" / "open
     * failed" lines there) rather than adding a parallel diagnostic path -
     * those prints are already exactly "segment requested/completed", and
     * a real-hardware log where "opening segment N" has no matching
     * completion line before the log goes quiet names the exact segment a
     * stall happened on. */
    mr_hls_set_verbose(!benchmark && (want_time || live_diag));

    dx = mr_demux_open_file_ex(media_path,
                               have_http_options ? &http_options : NULL);
    if (!dx && youtube_kind == MR_YOUTUBE_MEDIA_HLS_VOD &&
        youtube_page_url) {
        printf("YouTube: recorded HLS could not open (%s); retrying muxed 360p MP4\n",
               mr_source_last_error());
        player_status(MR_PLAYER_STATE_OPENING, "", "Trying YouTube 360p fallback...");
        if (mr_youtube_resolve_mp4_fallback(youtube_page_url,
                                             &youtube_resolver_options,
                                             youtube_media, sizeof youtube_media,
                                             &youtube_kind) &&
            mr_youtube_media_http_options_init(&http_options,
                                                &youtube_resolver_options)) {
            /* A progressive MP4 opens on this task; relinquish the HLS
             * worker's socket/TLS ownership before starting the new source. */
            hls_fetch_stop();
            media_path = youtube_media;
            printf("YouTube: falling back to muxed 360p from %s\n",
                   mr_youtube_last_client());
            dx = mr_demux_open_file_ex(media_path, &http_options);
        }
    }
    /* From here on the player's own status lines take over (see
     * publish_open_progress()); later segment fetches stay quiet. */
    mr_http_progress_enable(0);
    g_open_progress_seq = mr_http_progress_read(NULL, 0); /* drop any unshown */
    if (dx) {
        size_t actual_buffer = mr_demux_source_buffer_capacity(dx);
        printf("streaming %s from %s\n", mr_demux_container_name(dx),
               mr_source_is_url(media_path) ? "network" : "disk");
        if (http_options.preload_small &&
            (!strncmp(media_path, "http://", 7) || !strncmp(media_path, "https://", 8)))
            printf("HTTP preload: %s\n",
                   mr_demux_source_is_cached(dx) ? "complete" : "streaming");
        if (http_options.source_buffer_bytes && !mr_source_is_hls(media_path)) {
            if (mr_demux_source_is_cached(dx))
                printf("Fast buffer: whole file cached in Fast RAM (%lu KB)\n",
                       (unsigned long)((actual_buffer + 1023) / 1024));
            else if (actual_buffer < fast_buffer_bytes)
                printf("warning: Fast buffer fell back to %lu MB\n",
                       (unsigned long)(actual_buffer / (1024UL * 1024UL)));
        }
        /* Flush every checkpoint through the rest of the Play sequence, not
         * only the "opening display..." one a few dozen lines down - a real
         * report ("crashes when I press play, any file, any display mode,
         * audio on or off") means the P96-PIP-specific checkpoints added
         * alongside that one flush cannot be where this actually happens
         * (AGA needs none of that code and still crashes), so the crash
         * could equally be here, in demux/codec-probe/decoder-open, before
         * display_open() is ever reached at all. See CLAUDE.md's "mrplay
         * crashes on Play" section for the full retraction of the P96-only
         * hypothesis. */
        Flush(Output());
    } else {
        if (mr_demux_is_file_backed_container(media_path)) {
            char reason[MR_PLAYER_STATUS_TEXT_MAX];
            const char *why = mr_demux_last_open_error();
            /* A "not supported"/"no decoder" reason is a codec/container we
             * can't play (e.g. HEVC); anything else is a connection/read fault.
             * Report them as different states so the browser can distinguish
             * "wrong codec" from "bad link". */
            int unsupported = why && (strstr(why, "not supported") ||
                                      strstr(why, "unsupported") ||
                                      strstr(why, "no decoder"));
            printf("cannot open stream: %s\n",
                   why ? why : "connection failed");
            if (unsupported) {
                snprintf(reason, sizeof reason, "%s", why);
                player_status(MR_PLAYER_STATE_UNSUPPORTED, "", reason);
            } else {
                snprintf(reason, sizeof reason, "cannot open stream: %s",
                         why ? why : "connection failed");
                player_status(MR_PLAYER_STATE_ERROR, "", reason);
            }
            status_hold();
            return mrplay_exit(10);
        }
        /* MPEG program streams and raw elementary streams still require a
         * contiguous input buffer because their demuxers parse it directly. */
        buf = slurp(media_path, &len);
        if (!buf) { printf("cannot read %s\n", media_path);
                    player_status(MR_PLAYER_STATE_ERROR, "",
                                  "cannot read stream data");
                    status_hold(); return mrplay_exit(10); }
        printf("loaded %ld bytes\n", len);
        Flush(Output());

        dx = mr_demux_open(buf, (size_t)len);
        if (!dx) {
            printf("unsupported container (need AVI, MOV/MP4, MKV, "
                   "MPEG-TS/PS or raw MJPEG/M4V)\n");
            player_status(MR_PLAYER_STATE_UNSUPPORTED, "",
                          "unsupported container (not AVI/MOV/MP4/MKV/TS/PS/"
                          "MJPEG/M4V)");
            status_hold();
            free(buf);
            return mrplay_exit(10);
        }
    }

    if (selected_audio && !mr_demux_select_audio_track(dx, selected_audio - 1)) {
        printf("audio track %u unavailable (%u supported tracks)\n",
               selected_audio, mr_demux_audio_track_count(dx));
        mr_demux_close(dx);
        free(buf);
        return mrplay_exit(10);
    }
    vi = mr_demux_video(dx);
    ai = mr_demux_audio(dx);
    mr_demux_describe_video_codec(dx, video_description,
                                  sizeof video_description);
    mr_demux_describe_audio_codec(dx, audio_description,
                                  sizeof audio_description);
    printf("codec probe: container=%s, video=%s, audio=%s\n",
           mr_demux_container_name(dx), video_description, audio_description);
    Flush(Output());
    if (info_only) {
        if (vi->valid) {
            printf("video: %dx%d, frame rate %lu/%lu, registered decoder: %s\n",
                   vi->width, vi->height, (unsigned long)vi->rate,
                   (unsigned long)vi->scale,
                   mr_codec_find(vi->fourcc) ? "yes" : "no");
        }
        if (ai->valid)
            printf("audio: %lu Hz, %u channel(s)\n",
                   (unsigned long)ai->sample_rate, (unsigned)ai->channels);
        printf("audio tracks: %u\n", mr_demux_audio_track_count(dx));
        printf("chapters: %u\n", mr_demux_chapter_count(dx));
        {
            unsigned i;
            uint64_t time_us;
            for (i = 0; mr_demux_chapter_time(dx, i, &time_us); ++i)
                printf("chapter %u: %lu ms\n", i + 1,
                       (unsigned long)(time_us / 1000));
        }
        printf("seekable: %s\n", mr_demux_can_seek(dx) ? "yes" : "no");
        player_status(MR_PLAYER_STATE_ENDED, "", "Media inspection complete");
        mr_demux_close(dx);
        free(buf);
        return mrplay_exit(0);
    }
    if (resume_requested && control_block && !no_video &&
        !mr_source_is_url(media_path) && mr_demux_can_seek(dx))
        resume_ready = mr_resume_open(&resume, media_path);
    {
        uint64_t requested = 0, actual;
        uint64_t period_us = video_frame_period_us(vi->rate, vi->scale);
        int have_target = 0;
        if (start_chapter)
            have_target = mr_demux_chapter_time(dx, start_chapter - 1, &requested);
        else if (resume_ready) {
            requested = mr_resume_load(&resume);
            have_target = requested != 0;
        }
        if (have_target && mr_demux_seek(dx, requested, &actual) == MR_OK) {
            last_seek_pts_us = (int64_t)actual;
            have_container_pts = 1;
            last_container_pts_us = actual;
            decoded_index = period_us ? actual / period_us : 0;
            if (start_chapter)
                printf("chapter %u: landed at %lu ms\n", start_chapter,
                       (unsigned long)(actual / 1000));
            else
                printf("resume: landed at %lu ms\n", (unsigned long)(actual / 1000));
        } else if (start_chapter) {
            printf("chapter %u unavailable or input is not seekable\n", start_chapter);
            mr_demux_close(dx);
            free(buf);
            return mrplay_exit(10);
        }
    }
    /* Audio only: before any video codec lookup, so a clip whose video this
     * build cannot decode still plays its soundtrack. */
    if (no_video) {
        int rc;
        /* Both off would play nothing; the user picked No Video to listen,
         * so an older No audio setting left ticked yields to it. */
        if (no_audio)
            printf("no-video: ignoring --no-audio (nothing would play)\n");
        rc = play_audio_only(dx, ai, audio_description, audio_low_rate,
                                 audio_mono, audio_out, loop, auto_close_eof,
                                 audio_diag);
        mr_demux_close(dx);
        free(buf);
        return mrplay_exit(rc);
    }
    codec = mr_codec_find(vi->fourcc);
    decoder_opened = 0;
    if (!codec) { char reason[MR_PLAYER_STATUS_TEXT_MAX];
                  snprintf(reason, sizeof reason, "%s has no decoder",
                           video_description);
                  printf("no decoder: %s\n", reason);
                  player_status(MR_PLAYER_STATE_UNSUPPORTED, "", reason);
                  status_hold();
                  mr_demux_close(dx);
                  free(buf); return mrplay_exit(10); }

    if (want_time) {
        printf("video fourcc='%c%c%c%c'\n", (int)(vi->fourcc & 255),
               (int)((vi->fourcc >> 8) & 255),
               (int)((vi->fourcc >> 16) & 255),
               (int)((vi->fourcc >> 24) & 255));
        Flush(Output());
    }
    /* Checkpoint before the decoder-open call itself, not only after it
     * returns - mirrors the same "flush before, not just after" fix applied
     * to display_open() below, for the same reason: if this call is what
     * traps, the log needs to already show we got this far. */
    Flush(Output());
    /* A hardware decoder comes first and refuses what it cannot take; the
     * next decoder for the same fourcc then gets the stream. */
    for (;;) {
        const mr_codec *next;
        if (mr_decoder_open_config(&dec, codec, vi->width, vi->height,
                                   vi->config, vi->config_len) == MR_OK) {
            decoder_opened = 1;
            break;
        }
        next = mr_codec_find_next(vi->fourcc, codec);
        if (!next) break;
        printf("decoder %s declined, trying %s\n", codec->name, next->name);
        codec = next;
    }
    if (!decoder_opened) {
        char reason[MR_PLAYER_STATUS_TEXT_MAX];
        printf("decoder init failed\n");
        snprintf(reason, sizeof reason, "%s decoder failed to initialise",
                 codec->name);
        player_status(MR_PLAYER_STATE_ERROR, codec->name, reason);
        status_hold();
        mr_demux_close(dx);
        free(buf); return mrplay_exit(10);
    }
    printf("decoder open: %s\n", codec->name);
    Flush(Output());
    mr_adaptive_init(&g_adaptive, monotonic_us());
    if (!apply_h264_speed(&dec, h264_speed, want_time)) {
        player_status(MR_PLAYER_STATE_ERROR, codec->name,
                      "H.264 performance mode was rejected by decoder");
        status_hold();
        mr_decoder_close(&dec); mr_demux_close(dx);
        free(buf); return mrplay_exit(10);
    }
    /* VQ "Smoosh": decode with Turbo's policy, and additionally never hand
     * libavc an ordinary P/B access unit that is already more than a frame
     * period late (mr_h264_set_drop_nonsync(), core/mr_h264.h). Keyframes
     * are always decoded. The pictures in between then predict from a stale
     * reference - smeared "datamosh" motion that heals at the next
     * keyframe - which on a stream with no B-frames (YouTube 360p) is the
     * only way to keep the picture moving while shedding decode work. */
    int smoosh_mode = dec.codec == &mr_codec_h264 &&
                      effective_h264_speed(h264_speed) == MR_H264_SPEED_SMOOSH;
    unsigned long smoosh_dropped = 0, smoosh_audio_dropped = 0;
    int smoosh_drop_req = 0, smoosh_audio_drop = 0;
    /* When Smoosh last let a video packet through to libavc; see
     * core/mr_video_budget.h. */
    uint64_t smoosh_last_decode_us = 0;
    uint64_t last_idle_poll_us = 0;
    uint64_t last_output_check_us = 0;
    uint64_t last_hls_poll_us = 0;

    /* No-ops for a non-H.264 codec (mr_h264_set_timing_enabled checks
     * dec->codec internally) - only worth turning on when --time is
     * actually going to print the h264-stages breakdown it feeds. */
    mr_h264_set_timing_enabled(&dec, want_time);
    apply_dv_speed(&dec, dv_speed, want_time);
    apply_mpeg2_speed(&dec, mpeg2_speed, want_time);

    h264_pipeline_diag_enabled = want_time && !benchmark && codec == &mr_codec_h264 &&
        (uint64_t)vi->width * (uint64_t)vi->height >= 1280ULL * 720ULL;
    h264_pipeline_width = vi->width;
    h264_pipeline_height = vi->height;
    h264_pipeline_stage = 0;
    if (h264_pipeline_diag_enabled)
        h264_pipeline_checkpoint_player("decoder-open", 0, 0);

    printf("media: file=%s, container=%s, video=%s (%c%c%c%c), "
           "%dx%d, %lu.%03lu fps\n", shown_path ? shown_path : media_path,
           mr_demux_container_name(dx),
           codec->name, (int)(vi->fourcc & 255), (int)((vi->fourcc >> 8) & 255),
           (int)((vi->fourcc >> 16) & 255), (int)((vi->fourcc >> 24) & 255),
           vi->width, vi->height,
           (unsigned long)(vi->rate / (vi->scale ? vi->scale : 1)),
           (unsigned long)(((vi->rate % (vi->scale ? vi->scale : 1)) * 1000) /
                           (vi->scale ? vi->scale : 1)));
    printf("%dx%d, opening display...\n", vi->width, vi->height);
    /* Prepare the eventual first-frame status, but do not claim Playing until
     * a frame has actually reached the display. */
    snprintf(playing_detail, sizeof playing_detail, "%dx%d, %s",
             vi->width, vi->height, mr_demux_container_name(dx));
    player_prepare_playing_status(codec->name, playing_detail);
    {
        char line[MR_PLAYER_STATUS_TEXT_MAX];
        snprintf(line, sizeof line, "Opening display for %dx%d %s...",
                 vi->width, vi->height, codec->name);
        player_status(MR_PLAYER_STATE_OPENING, codec->name, line);
    }
    /* Flush *before* display_open(), not only after it returns (see the
     * Flush() a few lines below, which was the only one here until real
     * hardware showed mrplay itself crashing at Play time with the P96 PIP
     * backend selected - see CLAUDE.md's "mrplay crashes on Play" section):
     * if display_open() itself is what traps (backend_p96pip is new,
     * untested even on WinUAE's own P96 emulation per its own file header),
     * the "opening display..." line above needs to be durable before that
     * call, not stuck in an unflushed stdio buffer the crash never lets run
     * to the flush that used to be the only one on this path. */
    Flush(Output());
    /* RTG Half: open the window at half size up front; the H.264 RGB queue
     * then fills it with mr_yuv420_to_rgb24_half(). Only an RTG backend that
     * takes RGB (CGX, or P96's direct-lock fallback) can use that: a P96
     * overlay takes YUV and scales on the board anyway, and a native AGA
     * screen has its own indexed paths, so either of those is reopened at
     * full size and plays normally. */
    int rtg_half_active = rtg_half && codec == &mr_codec_h264 &&
                          vi->width >= 4 && vi->height >= 4;
    /* A hardware decoder writes the screen's rows itself, so the 68k pays
     * nothing for a deeper screen but a longer row copy: take the colours. */
    display_set_truecolour(mr_codec_is_hw(codec));
    display_set_chat(chat_channel[0] != 0);
    disp = display_open(rtg_half_active ? vi->width / 2 : vi->width,
                        rtg_half_active ? vi->height / 2 : vi->height,
                        "MintVID");
    if (disp && rtg_half_active &&
        (strncmp(display_backend_name(disp), "RTG", 3) != 0 ||
         display_supports_yuv422(disp))) {
        printf("rtg-half: %s display does not use the RGB path; "
               "opening full size\n", display_backend_name(disp));
        display_close(disp);
        rtg_half_active = 0;
        disp = display_open(vi->width, vi->height, "MintVID");
    }
    if (rtg_half && !rtg_half_active && codec != &mr_codec_h264)
        printf("rtg-half: only H.264 has a half-size path; "
               "playing at full size\n");
    if (!disp) { printf("cannot open a display (RTG or AGA)\n");
                 player_status(MR_PLAYER_STATE_ERROR, codec->name,
                               "cannot open a display (RTG or AGA)");
                 status_hold();
                 mr_decoder_close(&dec); mr_demux_close(dx);
                 free(buf); return mrplay_exit(10); }
    printf("display backend: %s\n", display_backend_name(disp));
    if (chat_channel[0]) {
        if (!display_chat_size(disp, &chat_cols, &chat_rows))
            printf("chat: no room beside this picture\n");
        else if (!chat_start(chat_channel)) {
            chat_rows = 0;
            printf("chat: could not start\n");
        } else
            printf("chat: #%s, %d rows of %d, %d emotes\n", chat_channel,
                   chat_rows, chat_cols, chat_emote_set.count);
        /* Without a way to draw them (an 8-bit Workbench under the chat
         * window), emote words stay as text. */
        if (chat_rows && chat_emote_set.count &&
            (chat_emote_use.cols = display_chat_emote_cols(disp)) > 0) {
            chat_emote_use.find = find_chat_emote;
            chat_emote_use.set = &chat_emote_set;
        }
    }
    /* Everything printed so far (codec probe, media info, display backend)
     * is the last known-good state if what follows hangs before the first
     * frame decodes - a real, observed failure mode on some IPTV streams.
     * stdout is already unbuffered (setvbuf() above), but the destination
     * filesystem can still cache Write()s in memory for a few seconds before
     * committing them to the physical device; Flush() forces that commit now
     * rather than leaving this durable only up to whenever the OS next
     * flushes on its own. */
    Flush(Output());
    player_status(MR_PLAYER_STATE_OPENING, codec->name,
                  "Display open; buffering first frame...");
    /* True whenever this (H.264-only) session can go straight from the
     * decoder's YUV420P planes to indexed pixels (aga_supports_yuv_indexed()
     * - core/mr_yuv_dither.h), which now covers three shapes: 1:1 identity
     * (yuv_vscale==1, skips mr_dither_rgb8() entirely - strictly cheaper
     * than decoding through RGB24 first even with no resize needed), the
     * common non-laced-HIRES vertical-only downscale (e.g. 640x360 -> 640x180,
     * yuv_vscale>1, hand-tuned m68k asm), and every other resize shape
     * including an upscale (e.g. 192x108 -> 320x180, yuv_vscale==0, portable
     * C - see queue_copy_yuv_indexed()). Checked first, ahead of
     * use_indexed_queue below: at 1:1 both would otherwise apply, and this
     * is strictly the cheaper of the two. */
    int use_yuv_indexed_queue = 0, yuv_dst_w = 0, yuv_dst_h = 0;
    int yuv_vscale = 1, indexed_depth = 8, yuv_ham = 0;
    /* MPEG-1/2 joins H.264 here: mr_mpeg2_set_yuv_output() lets libmpeg2's
     * adapter hand over its planes instead of converting each displayed
     * picture to RGB24, which on real m68k is about a third of that adapter's
     * decode time - and the RGB->indexed dither this path then skips costs
     * about as much again. */
    /* A decoder that delivers frames in a format asked of it (the
     * VideoCore's, mr_decoder_set_output()) joins them with its YUV420P
     * planes; further down it may be asked for the screen's own rows
     * instead. */
    int codec_converts = codec != &mr_codec_h264 && codec != &mr_codec_mpeg2 &&
        mr_decoder_set_output(&dec, MR_PIX_YUV420P, 0, 0) == MR_OK;
    int codec_planar = codec == &mr_codec_h264 || codec == &mr_codec_mpeg2 ||
                       codec_converts;
    if (codec_planar)
        use_yuv_indexed_queue = display_supports_yuv_indexed(
            disp, vi->width, vi->height, &yuv_dst_w, &yuv_dst_h, &yuv_vscale,
            &indexed_depth, &yuv_ham);
    /* RiVA's P96 2.x-compatible overlay format. Prefer this after AGA's
     * native indexed route and before either RGB queue: H.264/MPEG-2 then
     * need only a 4:2:0 -> packed 4:2:2 byte shuffle. */
    int use_yuv422_queue = !use_yuv_indexed_queue && codec_planar &&
        display_supports_yuv422(disp);
    /* True for a plain 4-, 5- or 8-plane native indexed configuration (see
     * display_backend.h / aga_supports_indexed()) when the YUV path above
     * doesn't already cover this (non-H.264, or an AGA mode
     * aga_supports_yuv_indexed() itself rejects) session. Queried once: the
     * display mode is fixed for the life of this session, so every queue
     * slot below uses the same format throughout. */
    int use_indexed_queue = !use_yuv_indexed_queue && !use_yuv422_queue &&
                            display_supports_indexed(disp, &indexed_depth);
    /* Cinepak's vectors already describe tiny reusable colour tiles. On a
     * native indexed 1:1 display, pre-dither those tiles when their codebook
     * changes and decode straight to one-byte pixels. This preserves the
     * exact existing Bayer output while skipping RGB24 and the subsequent
     * full-frame queue_copy_indexed() pass. */
    int use_cinepak_indexed_queue =
        codec == &mr_codec_cinepak && use_indexed_queue &&
        mr_cinepak_set_indexed_output(&dec, indexed_depth);
    /* MS Video 1 blocks are also native 4x4 colour-selector tiles. Decode
     * those directly into the same persistent indexed framebuffer instead of
     * producing RGB24 merely for queue_copy_indexed() to dither it again. */
    int use_msvideo1_indexed_queue =
        codec == &mr_codec_msvideo1 && use_indexed_queue &&
        mr_msvideo1_set_indexed_output(&dec, indexed_depth);
    /* Every remaining H.264 display path consumes RGB24.  Keep libavc's
     * output planar and convert it directly into each queue slot instead of
     * first allocating/filling the decoder's private RGB framebuffer and
     * immediately copying that full frame into the queue.  This is primarily
     * the RTG CGX/P96 path, but is equally correct for an AGA RGB fallback. */
    int use_yuv_rgb_queue = codec == &mr_codec_h264 &&
                            !use_yuv_indexed_queue && !use_yuv422_queue &&
                            !use_indexed_queue;
    /* The converting decoder on an RGB display does the 68k's work itself.
     * On a P96 screen it delivers rows in the screen's own layout at the size
     * the screen shows the picture (display_native_format(),
     * display_present_size()): the queue and the display then only copy rows.
     * A layout it cannot write is next: a big-endian 16-bit screen gets its
     * planes on the YUV route above, a 32-bit A8R8G8B8 one BGR24 at that size
     * for the display to repack. Elsewhere it delivers RGB24, as the software
     * decoders do. The plain indexed route dithers RGB24. */
    int codec_screen_fmt = -1, codec_screen_w = 0, codec_screen_h = 0;
    if (codec_converts && !use_yuv_indexed_queue && !use_yuv422_queue) {
        int present_w, present_h;
        int presented = display_present_size(disp, vi->width, vi->height,
                                             &present_w, &present_h);
        int native = display_native_format(disp);
        if (use_indexed_queue) {
            /* Refused: its planes go to RGB24 on the 68k, which the AGA
             * backend shows as well. */
            if (mr_decoder_set_output(&dec, MR_PIX_RGB24, 0, 0) != MR_OK) {
                use_indexed_queue = 0;
                use_yuv_rgb_queue = 1;
            }
        } else if (presented && native >= 0 &&
                   mr_decoder_set_output(&dec, (mr_pixfmt)native, present_w,
                                         present_h) == MR_OK) {
            codec_screen_fmt = native;
        } else if (display_supports_rgb565(disp)) {
            use_yuv_rgb_queue = 1;
        } else if (presented && display_supports_bgr24(disp) &&
                   mr_decoder_set_output(&dec, MR_PIX_BGR24, present_w,
                                         present_h) == MR_OK) {
            codec_screen_fmt = MR_PIX_BGR24;
        } else if (codec == &mr_codec_mjpeg ||
                   mr_decoder_set_output(&dec, MR_PIX_RGB24, 0, 0) != MR_OK) {
            /* Motion JPEG decodes on the 68k: its planes and the assembly
             * converter are quicker than its own RGB24. */
            use_yuv_rgb_queue = 1;
        }
        if (codec_screen_fmt >= 0) {
            codec_screen_w = present_w;
            codec_screen_h = present_h;
        }
    }
    if (!use_yuv_rgb_queue || codec != &mr_codec_h264) rtg_half_active = 0;
    /* A 16-bit P96 screen takes RGB565 rows as they are (byte-swapped on a
     * little-endian one); a B8G8R8 one takes BGR24 rows and an R8G8B8 one
     * RGB24 rows as they are. Anything else repacks. */
    int use_yuv_565_queue = use_yuv_rgb_queue &&
                            display_supports_rgb565(disp);
    int use_yuv_bgr_queue = use_yuv_rgb_queue && !use_yuv_565_queue &&
                            display_supports_bgr24(disp) &&
                            display_native_format(disp) != MR_PIX_RGB24;
    if (use_yuv_indexed_queue || use_yuv422_queue || use_yuv_rgb_queue)
        mr_h264_set_yuv_output(&dec, 1);
    /* MPEG-2 exposes planes for either direct display route; ordinary RGB
     * displays remain better served by the adapter's own emit_rgb(). */
    if (use_yuv_indexed_queue || use_yuv422_queue)
        mr_mpeg2_set_yuv_output(&dec, 1);
    if (want_time) {
        int diag_depth, diag_ham, diag_scale, diag_resize, diag_copper, diag_ehb;
        const char *diag_c2p, *diag_chipset;
        display_aga_describe(&diag_depth, &diag_ham, &diag_scale,
                             &diag_resize, &diag_c2p, &diag_chipset,
                             &diag_copper, &diag_ehb);
        if (diag_depth >= 0)
            printf("AGA path: chipset=%s depth=%d ham=%d%s ehb=%d scale=%d "
                   "resize=%d c2p=%s yuv=%s copper=%d%s\n", diag_chipset,
                   diag_depth, diag_ham,
                   diag_ham && g_ham_dither ? " (dither)" : "",
                   diag_ehb, diag_scale, diag_resize,
                   diag_c2p,
                   use_yuv_indexed_queue ? "supported" : "unsupported",
                   diag_copper,
                   diag_copper && diag_ham ? " (HAM, EXPERIMENTAL)" : "");
        if (use_yuv_indexed_queue && yuv_ham)
            printf("video path: YUV420P %dx%d -> HAM%d %dx%d %s\n",
                   vi->width, vi->height, yuv_ham, yuv_dst_w, yuv_dst_h,
                   yuv_vscale > 1 ? "(vscale path)" : "(unexpected shape)");
        else if (use_yuv_indexed_queue)
            printf("video path: YUV420P %dx%d -> INDEX%d %dx%d %s\n",
                   vi->width, vi->height, indexed_depth, yuv_dst_w, yuv_dst_h,
                   yuv_vscale == 1 ? "(1:1 identity)" :
                   yuv_vscale > 1  ? "(vscale asm path)" :
                                     "(general resize path)");
        else if (use_cinepak_indexed_queue)
            printf("video path: Cinepak -> INDEX%d %dx%d "
                   "(direct codebook tiles)\n",
                   indexed_depth, vi->width, vi->height);
        else if (use_msvideo1_indexed_queue)
            printf("video path: MS Video 1 -> INDEX%d %dx%d "
                   "(direct 4x4 blocks)\n",
                   indexed_depth, vi->width, vi->height);
        else if (use_indexed_queue)
            printf("video path: RGB24 %dx%d -> INDEX%d (queue_copy_indexed)\n",
                   vi->width, vi->height, indexed_depth);
        else if (use_yuv422_queue)
            printf("video path: YUV420P %dx%d -> Y4U2V2 "
                   "(P96 overlay direct-to-queue)\n",
                   vi->width, vi->height);
        else if (use_yuv_rgb_queue && rtg_half_active)
            printf("video path: YUV420P %dx%d -> %s %dx%d "
                   "(RTG Half, direct-to-queue)\n", vi->width, vi->height,
                   use_yuv_565_queue ? "RGB565" :
                   use_yuv_bgr_queue ? "BGR24" : "RGB24",
                   vi->width / 2, vi->height / 2);
        else if (codec_screen_fmt >= 0)
            printf("video path: %s %dx%d -> %s %dx%d, scaled and converted "
                   "by the decoder (%s)\n", codec->name,
                   vi->width, vi->height,
                   codec_screen_fmt == MR_PIX_BGRA32 ? "BGRA32" :
                   codec_screen_fmt == MR_PIX_RGB565LE ? "RGB565LE" :
                   codec_screen_fmt == MR_PIX_RGB24 ? "RGB24" : "BGR24",
                   codec_screen_w, codec_screen_h,
                   codec_screen_fmt == display_native_format(disp)
                       ? "row copy; P96 native" : "repacked by the display");
        else if (use_yuv_565_queue)
            printf("video path: YUV420P %dx%d -> RGB565 "
                   "(direct-to-queue; P96 native)\n", vi->width, vi->height);
        else if (use_yuv_bgr_queue)
            printf("video path: YUV420P %dx%d -> BGR24 "
                   "(direct-to-queue; P96 native)\n", vi->width, vi->height);
        else if (use_yuv_rgb_queue)
            printf("video path: YUV420P %dx%d -> RGB24 "
                   "(direct-to-queue)\n", vi->width, vi->height);
        else
            printf("video path: RGB24 %dx%d (queue_copy)\n",
                   vi->width, vi->height);
    }

    /* Every decoder feeds signed S16 to the common audio sink.  In particular,
     * PCM byte signedness is resolved before downmixing (and, for Paula,
     * S16-to-S8 output). */
    {
        if (no_audio) {
            printf("audio: disabled (--no-audio)\n");
        } else if (ai->valid && ai->format_tag == MR_AUDIO_FORMAT_PCM) {
            audio = open_audio_output(ai, audio_out, audio_low_rate,
                                      audio_mono, &audio_dec);
            if (want_time && audio_dec) {
                if (ai->codec_tag > 0xffff)
                    printf("audio: %s %s %lu Hz (%c%c%c%c)\n",
                           mr_audio_decoder_name(audio_dec),
                           ai->channels == 1 ? "mono" : "stereo",
                           (unsigned long)ai->sample_rate,
                           (int)(ai->codec_tag & 255),
                           (int)((ai->codec_tag >> 8) & 255),
                           (int)((ai->codec_tag >> 16) & 255),
                           (int)((ai->codec_tag >> 24) & 255));
                else
                    printf("audio: %s %s %lu Hz\n",
                           mr_audio_decoder_name(audio_dec),
                           ai->channels == 1 ? "mono" : "stereo",
                           (unsigned long)ai->sample_rate);
            }
            if (audio && audio_dec)
                printf("audio: %s, %u Hz (%s, %u decoded ch)\n",
                       audio_name(audio),
                       mr_audio_decoder_rate(audio_dec),
                       mr_audio_decoder_name(audio_dec),
                       mr_audio_decoder_channels(audio_dec));
            else {
                printf("audio: unsupported PCM layout or audio output open "
                       "failed, playing silent\n");
                audio_unavailable = 1;
                audio_failure = !audio_dec ? "decoder rejected stream setup"
                                           : "audio output open failed";
                if (audio_dec) {
                    mr_audio_decoder_close(audio_dec);
                    audio_dec = NULL;
                }
            }
        } else if (ai->valid &&
                   (ai->format_tag == MR_AUDIO_FORMAT_MP2 ||
                    ai->format_tag == MR_AUDIO_FORMAT_MP3 ||
                    ai->format_tag == MR_AUDIO_FORMAT_AAC ||
                    ai->format_tag == MR_AUDIO_FORMAT_AC3)) {
            audio = open_audio_output(ai, audio_out, audio_low_rate,
                                      audio_mono, &audio_dec);
            if (audio && audio_dec)
                printf("audio: %s, %u Hz (%s, %u decoded ch)\n",
                       audio_name(audio),
                       mr_audio_decoder_rate(audio_dec),
                       mr_audio_decoder_name(audio_dec),
                       mr_audio_decoder_channels(audio_dec));
            else {
                printf("audio: unsupported %s setup or audio output open "
                       "failed, playing silent\n",
                       ai->format_tag == MR_AUDIO_FORMAT_MP2 ? "MP2" :
                       ai->format_tag == MR_AUDIO_FORMAT_MP3 ? "MP3" :
                       ai->format_tag == MR_AUDIO_FORMAT_AC3 ? "AC-3" : "AAC");
                audio_unavailable = 1;
                audio_failure = !audio_dec ? "decoder rejected stream setup"
                                           : "audio output open failed";
                if (audio_dec) {
                    mr_audio_decoder_close(audio_dec);
                    audio_dec = NULL;
                }
            }
        } else if (strcmp(audio_description, "none detected")) {
            printf("audio: %s is not supported; playing silent\n",
                   audio_description);
            audio_unavailable = 1;
            audio_failure = "codec unsupported";
        }
    }
    {
        size_t used = strlen(playing_detail);
        if (no_audio)
            snprintf(playing_detail + used, sizeof playing_detail - used,
                     "; audio disabled (--no-audio)");
        else if (audio_unavailable)
            snprintf(playing_detail + used, sizeof playing_detail - used,
                     "; audio %s unavailable: %s (silent)", audio_description,
                     audio_failure ? audio_failure : "initialisation failed");
        else
            snprintf(playing_detail + used, sizeof playing_detail - used,
                     "; audio %s",
                     strcmp(audio_description, "none detected")
                         ? audio_description : "none detected (silent)");
        player_prepare_playing_status(codec->name, playing_detail);
    }
    control_audio = audio;
    if (audio) audio_set_volume(audio, control_volume);

    ticks = frame_ticks(vi->rate, vi->scale);
    memset(&trace, 0, sizeof trace);
    trace.audio = audio; trace.enabled = want_time && !benchmark; trace.live_diag = live_diag && !benchmark;
    trace.phase = "startup"; trace.phase_started_us = monotonic_us();
    display_set_service(disp, audio ? service_audio_for_display : NULL, &trace);
    mr_demux_set_service(dx, service_player_during_io, &trace);
    mr_h264_set_service(&dec, service_player_during_packet, &trace);
    mr_h264_set_quit(&dec, player_h264_quit, NULL);
    if (h264_trace)
        mr_h264_set_diag(&dec, "RAM:MintVID-H264.last", vi->width, vi->height);
    mr_mpeg2_set_service(&dec, service_player_during_packet, &trace);
    /* Off by default: mr_ts_next_packet() (several clock() reads per
     * 188/192-byte TS packet) and mr_source_read_at()/the HLS playlist and
     * segment fetch timers (two clock() reads per source read) only ever
     * feed the --time report. No-ops for any non-TS container / non-network
     * source. */
    mr_demux_set_timing_enabled(dx, want_time);
    mr_source_set_timing_enabled(want_time);
    /* Keep audio/video/UI alive (and quit responsive) while the HLS live path
     * polls for new segments at the edge; see hls_wait_service. */
    mr_hls_set_wait(hls_wait_service, &trace);
    /* Present queued video / feed audio between the socket reads of a blocking
     * segment fetch, so an ordinary ~350 ms download no longer freezes video for
     * its whole duration. Fires while released is set around the demux read. */
    mr_http_set_service(service_player_during_io, &trace);
    /* Same contract, for whichever fetches the background worker performs on
     * our behalf while we wait on it (see hls_fetch_wait_busy()). */
    hls_fetch_set_service(service_player_during_io, &trace);
    {
        unsigned long period = vi->rate ? (1000UL * (vi->scale ? vi->scale : 1)
                                           / vi->rate) : 83;
        if (period < 1) period = 1;

    printf("playing: space=pause, F=fullscreen, %s, ESC=quit%s...\n",
           mr_demux_can_seek(dx) ? "left/right=seek 10s"
                                 : "right=fast (no seek index for this file)",
           loop ? ", loop on" : "");

    memset(vq, 0, sizeof vq);
    memset(&stats, 0, sizeof stats);
    stats.since_us = monotonic_us();
    mr_source_timing_reset();
    {
        struct EClockVal ev;
        ULONG hz = TimerBase ? ReadEClock(&ev) : 0;
        if (want_time)
            {
                unsigned long gran_ns = hz ? 1000000000UL / hz : 0;
                printf("timer: EClock=%lu Hz (%lu.%03lu us nominal), "
                       "DOS tick=20.000 ms\n", (unsigned long)hz,
                       gran_ns / 1000, gran_ns % 1000);
            }
    }

    {
        int playback_started = 0;
        /* Paula was started before the first picture existed, because the
         * FIFO filled first (Turbo+ shows keyframes only, so the first
         * picture can be seconds away). The media clock then already runs
         * from the audio, and the first picture joins it instead of
         * rebasing it. Cleared wherever playback_started is. */
        int audio_early = 0;
        /* Container pts of the first audio packet since the last (re)start,
         * and the media time the clock gave that sample when Paula started
         * early: together they place the first picture on the audio's
         * timeline (the first decoded picture is otherwise anchored to 0). */
        int have_first_audio_pts = 0;
        uint64_t first_audio_pts_us = 0, audio_early_t0_us = 0;
        int network_source = mr_source_is_url(media_path);
        /* Throughput mode: on a network/HLS source, real-time decode
         * throughput is not guaranteed (see CLAUDE.md's "Live HLS playback
         * stall notes" - a real A1200 regression where a stream that fell
         * behind the live PTS clock had every subsequent frame marked
         * skip_stale_output/micro-rescue-shed, decoding reference-only and
         * never reaching the display queue again, forever). Slow-but-moving
         * video is the better failure mode than audio-with-no-video on this
         * target, so on a network source (or whenever --throughput forces
         * it) the packet-scheduling section below never marks a frame
         * skip_stale_output purely for PTS lateness, and never lets PTS
         * lateness enter micro-rescue's frame-shedding state either - only
         * a genuinely full video_cap queue still drops a frame (the one
         * safety check kept unconditionally, so memory cannot grow without
         * bound), and the existing audio service callbacks are entirely
         * unaffected, so Paula keeps being fed exactly as before. Local
         * (non-network) playback is unchanged by default - real-time A/V
         * sync remains the goal there, where decode throughput is not in
         * question the way a live/HLS source's can be - and mr_ps.c's own
         * MPEG-PS PTS fix (see "MPEG-PS timestamps come from the PES
         * header" above) is untouched either way. */
        int throughput_mode = throughput_flag >= 0 ? throughput_flag
                                                    : network_source;
        int frames_at_last_reconnect = 0, reconnects_without_progress = 0;
        int startup_depth = network_source ? 1 : 2;
        /* Network sources default to a single decoded frame (see the comment on
         * the decode gate below). --net-queue=N opts into a read-ahead cushion.
         * A few frames smooth per-frame decode jitter (e.g. a GOP-boundary
         * I-frame); a deep buffer (tens of frames) additionally lets video sit
         * ahead of the audio clock and present in PTS order as frames fall due,
         * keeps the loop demuxing so the audio FIFO stays fed, and carries the
         * picture across a segment-boundary refetch. Clamped to VIDEO_QUEUE_CAP;
         * startup latency is unchanged because startup_depth still gates when
         * playback begins. */
        int net_target = net_queue > 0
            ? (net_queue > VIDEO_QUEUE_CAP ? VIDEO_QUEUE_CAP : net_queue) : 1;
        int target_depth = network_source ? net_target : 3;
        /* Decoded-frame queue depth. As deep as RAM allows: while video runs
         * ahead of the audio clock, topping up the audio cushion decodes past
         * the queue cap and discards those frames, so the presented rate is
         * roughly depth / cushion_seconds - a deeper queue shows more frames
         * before each gap. A stall longer than the queue drains it and flips
         * playback into the smooth present-as-decoded regime (video trailing the
         * clock, no discards); a deeper queue also rides short stalls outright.
         * The clamps below keep the footprint within a safe slice of free RAM,
         * and video_cap is the ring modulus so the queue's footprint is
         * exactly video_cap * frame_bytes (RGB24, indexed or YUV-indexed,
         * whichever this session actually queues - direct YUV->RGB still
         * produces an ordinary RGB24 queue slot; see frame_bytes below). */
        unsigned long cushion_ms;
        /* Must match whichever queue_copy* the copy_ok dispatch below picks
         * for this session (queue_copy_yuv_indexed()/queue_copy_yuv_rgb24()/
         * queue_copy_indexed()/queue_copy() - see their declarations), or this
         * budget either
         * overestimates and needlessly clamps video_cap (RGB24 assumed on an
         * indexed path is a 3x-6x overestimate), or underestimates and lets
         * the queue overrun its RAM budget. A converting decoder's rows are
         * whole 32 pixels (mr_vc.c). */
        size_t frame_bytes = use_yuv_indexed_queue
                            ? (size_t)yuv_dst_w * (size_t)yuv_dst_h
                            : codec_screen_fmt >= 0
                            ? (size_t)((codec_screen_w + 31) & ~31) *
                              (size_t)codec_screen_h *
                              (codec_screen_fmt == MR_PIX_BGRA32 ? 4u :
                               codec_screen_fmt == MR_PIX_RGB565LE ? 2u : 3u)
                            : use_yuv422_queue
                            ? (size_t)vi->width * (size_t)vi->height * 2u
                            : use_indexed_queue
                            ? (size_t)vi->width * (size_t)vi->height
                            : rtg_half_active
                            ? (size_t)(vi->width / 2) * (size_t)(vi->height / 2) *
                              (use_yuv_565_queue ? 2u : 3u)
                            : (size_t)vi->width * (size_t)vi->height *
                              (use_yuv_565_queue ? 2u : 3u);
        ULONG free_any = AvailMem(MEMF_ANY);
        /* Only a third of the (post-floor) free pool is a safety ceiling; the
         * shallow default is far below it, but it protects a tight machine and
         * an explicit --net-queue. video_cap is the ring modulus below, so
         * the queue's footprint is exactly video_cap * frame_bytes. */
        size_t budget = free_any > VIDEO_QUEUE_MEM_FLOOR
                      ? (size_t)(free_any - VIDEO_QUEUE_MEM_FLOOR) / 3 : 0;
        int budget_frames = frame_bytes ? (int)(budget / frame_bytes) : 0;
        int video_cap = network_source ? VIDEO_QUEUE_NET_DEPTH
                                        : VIDEO_QUEUE_DISK_DEPTH;
        /* VIDEO_QUEUE_NET_DEPTH/VIDEO_QUEUE_DISK_DEPTH above are only
         * starting defaults, not floors - the budget_frames clamp below can
         * still pull either under 16 on a tight machine (e.g. a large frame
         * size at 720p+). A live HLS segment fetch can stall for hundreds of
         * ms up to well over a second (observed on YouTube live - one
         * segment of lookahead is all the single-TLS-connection design in
         * hls_fetch.c allows), so 16 frames (~466 ms of cushion at 30fps) is
         * nowhere near enough headroom on a machine with room to spare, and
         * every stall shows up as audio-clock drift that compounds until a
         * hard live-resync jump.
         *
         * A local disk file has no fetch-stall to ride out, but on a real
         * 68060 a clip whose average decode cost sits right at (or a little
         * over) one frame period benefits from exactly the same cushion for
         * a different reason: decode already races ahead to fill the ring
         * whenever qcount < video_cap (queue_full only gates output, not
         * decode - see skip_reason_queue_full below), so a bigger ring
         * banks more of that free head start and rides out per-frame
         * decode-time variance (an expensive keyframe, a CABAC-heavy P
         * slice) for longer before falling into the same lockstep
         * decode-then-present stepping a too-small ring hits immediately.
         * It cannot fix a clip whose *average* decode cost is steadily
         * below real time - a bigger buffer only delays that wall, it does
         * not remove it - but it costs nothing to try, and the RAM is
         * otherwise idle.
         *
         * Let a healthy RAM budget grow the queue past its starting default
         * for both source kinds instead of requiring an explicit
         * --net-queue for every live stream (or having no equivalent knob
         * for disk at all, which is what this file did before) - the
         * budget_frames/VIDEO_QUEUE_CAP clamps below still apply either
         * way, so a tight machine is unaffected. */
        if (budget_frames > video_cap)
            video_cap = budget_frames;
        if (net_queue > 0 && video_cap < net_target) video_cap = net_target;
        if (video_cap < target_depth) video_cap = target_depth;
        if (budget_frames > 0 && video_cap > budget_frames)
            video_cap = budget_frames;
        if (video_cap < 2) video_cap = 2;          /* ring needs >= 2 slots    */
        if (video_cap > VIDEO_QUEUE_CAP) video_cap = VIDEO_QUEUE_CAP;
        {
            uint64_t frame_period_us = video_frame_period_us(vi->rate, vi->scale);
            uint64_t queue_cushion_us =
                (uint64_t)(video_cap - 2) * frame_period_us;
            cushion_ms = (unsigned long)(queue_cushion_us / 1000ULL);
            if (cushion_ms < AUDIO_CUSHION_MIN_MS)
                cushion_ms = AUDIO_CUSHION_MIN_MS;
            if (cushion_ms > AUDIO_CUSHION_TARGET_MS)
                cushion_ms = AUDIO_CUSHION_TARGET_MS;
        }
        int prev_master_source = -1;
        if (want_time && !benchmark)
            printf("video-queue: cap=%d frames (%s, cushion=%lu ms, "
                   "frame=%lu KB, free=%lu KB)\n",
                   video_cap, network_source ? "network" : "disk", cushion_ms,
                   (unsigned long)(frame_bytes / 1024),
                   (unsigned long)(free_any / 1024));
        /* Always printed, not want_time-gated: throughput_mode changes real
         * playback behaviour (whether a slow decoder still shows frames or
         * goes silent-video), not just diagnostics - see its own
         * declaration above. */
        if (throughput_mode)
            printf("throughput mode: on (%s) - frames are never skipped for "
                   "PTS lateness or micro-rescue, only for a full queue\n",
                   throughput_flag >= 0 ? "forced by --throughput"
                                        : "network source");

        /* Wire the present-during-fetch context onto the shared service callback.
         * It touches the queue only while `released` is set around the blocking
         * demux read below, so it can advance video through a segment stall even
         * while the single playback loop is blocked in the synchronous reader. */
        video_presenter presenter;
        presenter.released = 0;
        presenter.presenting = 0;
        presenter.disp = disp;
        presenter.audio = audio;
        presenter.mc = &mc;
        presenter.vi = vi;
        presenter.vq = vq;
        presenter.video_cap = video_cap;   /* same ring modulus the loop uses  */
        presenter.qhead = &qhead;
        presenter.qcount = &qcount;
        presenter.playback_started = &playback_started;
        presenter.mono_base_us = &mono_base_us;
        presenter.frames = &frames;
        presenter.stats = &stats;
        presenter.want_time = want_time;
        presenter.verbose_time = want_time && !benchmark;
        /* present_service_frame() only needs to know whether front->rgb
         * holds indexed data or RGB24 - front->width/height already carry
         * whichever path's real dimensions (source size for
         * use_indexed_queue, the fitted downscaled size for
         * use_yuv_indexed_queue - see queue_copy_indexed()/
         * queue_copy_yuv_indexed()), so one flag covers both. */
        presenter.use_indexed = use_indexed_queue || use_yuv_indexed_queue;
        presenter.use_bgr = use_yuv_bgr_queue;
        presenter.codec_fmt = codec_screen_fmt;
        presenter.use_rgb565 = use_yuv_565_queue;
        presenter.use_yuv422 = use_yuv422_queue;
        trace.presenter = &presenter;

    /* The live-resync term keeps the loop alive on EOF so the reconnect block in
     * the body can run; without it the loop would exit here (empty queue, no
     * --loop) before reconnect ever gets a chance. That block owns its own exits
     * (give-up, mismatch, no-progress backstop). */
    if (benchmark) {
        benchmark_started_us = monotonic_us();
        stats.since_us = benchmark_started_us;
    }
    while (!quit && (!input_eof || qcount || loop ||
                     (network_source && live_resync))) {
        queued_video *front = qcount ? &vq[qhead] : NULL;
        uint64_t now = monotonic_us();
        uint64_t period_us = video_frame_period_us(vi->rate, vi->scale);
        int64_t late_us = 0;
        uint64_t master_clock_us = 0;
        unsigned long audio_ms = 0;
        int startup_refill = 0;
        int have_deadline = 0;
        int starved = 1;
        uint64_t audio_elapsed_raw_us = 0;
        uint64_t audio_media_clock_us = 0;
        uint64_t mono_media_clock_us = now - mono_base_us;

        /* Poll even with an empty queue or a stalled audio clock. */
        if (disp && now - last_idle_poll_us >= IDLE_EVENT_POLL_US) {
            last_idle_poll_us = now;
            if (player_defer_event(disp)) { quit = 1; break; }
        }
        /* A converting decoder writes what the display shows. After a
         * window resize or a fullscreen toggle it is asked again: for the
         * new size in the screen's own layout, or for RGB24 at the source
         * size when the display takes no native rows now. Queued frames
         * keep the size and layout they were made in (queued_video.fmt)
         * and are shown as they are. */
        if (codec_screen_fmt >= 0 && disp &&
            now - last_output_check_us >= OUTPUT_CHECK_US) {
            int out_w = vi->width, out_h = vi->height, source_size = 0;
            int out_fmt = display_native_format(disp);
            last_output_check_us = now;
            if (out_fmt < 0 ||
                !display_present_size(disp, vi->width, vi->height,
                                      &out_w, &out_h)) {
                out_fmt = MR_PIX_RGB24;
                out_w = vi->width;
                out_h = vi->height;
                source_size = 1;
            }
            if ((out_fmt != codec_screen_fmt || out_w != codec_screen_w ||
                 out_h != codec_screen_h) &&
                mr_decoder_set_output(&dec, (mr_pixfmt)out_fmt,
                                      source_size ? 0 : out_w,
                                      source_size ? 0 : out_h) == MR_OK) {
                if (want_time && !benchmark)
                    printf("video path: decoder output now %dx%d %s\n",
                           out_w, out_h,
                           out_fmt == MR_PIX_BGRA32 ? "BGRA32" :
                           out_fmt == MR_PIX_RGB565LE ? "RGB565LE" :
                           out_fmt == MR_PIX_BGR24 ? "BGR24" : "RGB24");
                codec_screen_fmt = out_fmt;
                codec_screen_w = out_w;
                codec_screen_h = out_h;
            }
        }
        /* The worker's replies do not wake the player loop. Reclaim them
         * while decoding so queued segment downloads continue in the
         * background instead of waiting until the next segment boundary. */
        if (hls_fetch_active() && now - last_hls_poll_us >= 20000ULL) {
            last_hls_poll_us = now;
            hls_fetch_poll();
        }

        /* Micro-rescue's unconditional safety timeout - see
         * MICRO_RESCUE_ENTRY_US's declaration above for the full
         * rationale. Runs at the very top of every scheduler iteration,
         * with no dependency on qcount/front/have_deadline or on a video
         * packet actually having been read this pass, so it is the one
         * part of the state machine guaranteed to remain evaluable no
         * matter what else stalls - including the deadlock this fixes,
         * where micro-rescue itself drives qcount to 0 and starves every
         * other check that depends on a non-empty queue. Recovery (the
         * lateness dropping back under MICRO_RESCUE_EXIT_US) is instead
         * detected in the per-packet H.264 decode section below, where a
         * real lateness estimate (this packet's own PTS vs
         * mono_media_clock_us) is actually available; this check exists
         * purely to bound how long the state can stay active if that
         * never happens - e.g. no further packets arrive with a usable
         * PTS. See core/mr_micro_rescue.h for the state machine itself. */
        {
            mr_micro_rescue_result mrr =
                mr_micro_rescue_tick(&micro_rescue, now, MICRO_RESCUE_MAX_US);
            if (mrr.exited_timeout) {
                stats.micro_rescue_us += mrr.episode_us;
                if (mrr.episode_us > stats.micro_rescue_max_us)
                    stats.micro_rescue_max_us = (unsigned long)mrr.episode_us;
                stats.micro_rescue_exit_timeout++;
                if (want_time && !benchmark)
                    printf("micro-rescue: exiting (timeout), duration=%lu ms\n",
                           (unsigned long)(mrr.episode_us / 1000));
            }
        }

        /* Build the startup cushion in the software FIFO before starting
         * Paula; otherwise each small packet starts playing immediately and
         * the prebuffer can never grow to the warning threshold. */
        trace_phase(&trace, "scheduler");
        if (audio) audio_ms = audio_buffered_ms(audio);
        startup_refill = audio && !playback_started &&
                         audio_ms < AUDIO_STARTUP_TARGET_MS;
        if (rescue_cooldown) rescue_cooldown--;
        {
            mr_audio_diagnostics rd;
            int rescue_critical = 0;
            int rescue_needed = 0;
            memset(&rd, 0, sizeof rd);
            if (audio) {
                unsigned long hardware_ms;
                audio_diagnostics(audio, &rd);
                hardware_ms = rd.hardware_playing_remaining_ms +
                              rd.hardware_queued_ms;
                rescue_critical =
                    rd.fifo_buffered_ms < AUDIO_RESCUE_FIFO_NEAR_EMPTY_MS &&
                    hardware_ms < AUDIO_RESCUE_ONE_REQUEST_MS;
                /* With two live requests, a useful FIFO cushion is healthy;
                 * the output task no longer needs scheduler intervention.
                 * Rescue only a genuinely short PCM horizon or a request
                 * queue which has already fallen below two active writes. */
                rescue_needed = rescue_critical ||
                    (audio_ms < AUDIO_RESCUE_ENTRY_MS &&
                     (rd.active_requests < 2 ||
                      rd.fifo_buffered_ms < AUDIO_RESCUE_FIFO_NEAR_EMPTY_MS));
            }
        if (audio && playback_started && !rescue_active && !input_eof &&
            !rescue_cooldown && (rescue_priority || rescue_needed)) {
            rescue_active = 1;
            rescue_priority = 1;
            rescue_episode_critical = rescue_critical;
            rescue_started_us = now;
            rescue_buffer_before = audio_ms;
            rescue_entry_threshold = AUDIO_RESCUE_ENTRY_MS;
            rescue_min_buffer = audio_ms;
            rescue_hw_before = rd.hardware_starvations;
            rescue_entry_video_run = video_run;
            rescue_entry_packet_gap_us = last_packet_call_us && now > last_packet_call_us
                ? now - last_packet_call_us : 0;
            rescue_episode_packets = rescue_episode_audio = 0;
            rescue_episode_video = rescue_episode_queued = 0;
            rescue_episode_skipped = rescue_episode_replaced = 0;
            rescue_newest_retained_pts_us = 0;
            stats.rescue_entries++;
            if (rescue_critical) stats.rescue_critical++;
            else stats.rescue_noncritical++;
        }
        }
        if (rescue_active) {
            const char *reason = NULL;
            uint64_t rescue_elapsed = now - rescue_started_us;
            mr_audio_diagnostics current_audio;
            int quit_requested = player_defer_event(disp);
            memset(&current_audio, 0, sizeof current_audio);
            audio_diagnostics(audio, &current_audio);
            if (audio_ms < rescue_min_buffer) rescue_min_buffer = audio_ms;
            if (quit_requested) { quit = 1; break; }
            if (rescue_episode_audio && current_audio.active_requests == 2 &&
                audio_ms >= AUDIO_RESCUE_ENTRY_MS) {
                reason = "audio"; stats.rescue_exit_target++;
            } else if (audio_ms >= AUDIO_RESCUE_TARGET_MS) {
                reason = "target"; stats.rescue_exit_target++;
            } else if (rescue_episode_packets >= AUDIO_RESCUE_MAX_PACKETS ||
                       rescue_elapsed >= AUDIO_RESCUE_MAX_US ||
                       deferred_player_event == MR_EV_PAUSE) {
                reason = "limit"; stats.rescue_exit_limit++;
            } else if (input_eof) {
                reason = "eof"; stats.rescue_exit_eof++;
            }
            if (reason) {
                long margin_ms = (long)rescue_buffer_before -
                                 (long)(rescue_elapsed / 1000);
                mr_audio_diagnostics rd;
                audio_diagnostics(audio, &rd);
                rescue_active = 0;
                rescue_priority = 0;
                if (reason[0] == 'l') rescue_cooldown = 2;
                stats.rescue_us += rescue_elapsed;
                if (rescue_elapsed > stats.rescue_max_us)
                    stats.rescue_max_us = (unsigned long)rescue_elapsed;
                if (stats.rescue_entries == 1 || margin_ms < stats.rescue_min_margin_ms)
                    stats.rescue_min_margin_ms = margin_ms;
                if (margin_ms < 0) stats.rescue_negative_margin++;
                stats.rescue_hw_starvations +=
                    rd.hardware_starvations - rescue_hw_before;
                stats.rescue_newest_retained_pts_us =
                    rescue_newest_retained_pts_us;
                if (qcount && playback_started) {
                    uint64_t rescue_clock =
                        media_clock_rescue_estimate(&mc,
                                                    audio_elapsed_us(audio));
                    queued_video *new_front = &vq[qhead];
                    int64_t post_late = (int64_t)rescue_clock -
                                        (int64_t)new_front->pts_us;
                    while (post_late > (int64_t)period_us && qcount > 1) {
                        stats.dropped++;
                        qhead = (qhead + 1) % video_cap;
                        qcount--;
                        new_front = &vq[qhead];
                        post_late = (int64_t)rescue_clock -
                                    (int64_t)new_front->pts_us;
                    }
                    stats.rescue_post_lateness_us = post_late;
                }
                front = qcount ? &vq[qhead] : NULL;
                /* One rescue episode is ~200ms by design (AUDIO_RESCUE_MAX_US),
                 * so a machine where rescue keeps failing back-to-back can
                 * produce one of these lines roughly every scheduler pass -
                 * 910 of them in one ~67 s constrained-hardware run. Rate-limit
                 * like clock-trace: still enough samples to see the pattern,
                 * without --time logging adding print overhead on nearly every
                 * iteration of an already CPU-starved playback loop. */
                if (want_time && !benchmark &&
                    now - trace.last_rescue_print_us >= CLOCK_TRACE_MIN_INTERVAL_US) {
                    trace.last_rescue_print_us = now;
                    printf("audio-rescue reason=%s urgency=%s packets=%u audio=%u "
                           "video=%u retained=%u replaced=%u reference-only=%u "
                           "newest-pts=%lu post-late=%ld us duration=%lu us "
                           "buffer=%lu->%lu ms min=%lu ms consumed=%lu ms "
                           "entry-threshold=%lu ms margin=%ld ms "
                           "hw-starvations=%lu video-run-at-entry=%lu "
                           "packet-gap-at-entry=%lu ms\n", reason,
                           rescue_episode_critical ? "critical" : "warning",
                           rescue_episode_packets, rescue_episode_audio,
                           rescue_episode_video, rescue_episode_queued,
                           rescue_episode_replaced, rescue_episode_skipped,
                           (unsigned long)rescue_newest_retained_pts_us,
                           (long)stats.rescue_post_lateness_us,
                           (unsigned long)rescue_elapsed,
                           rescue_buffer_before, audio_ms, rescue_min_buffer,
                           (unsigned long)(rescue_elapsed / 1000),
                           rescue_entry_threshold, margin_ms,
                           rd.hardware_starvations - rescue_hw_before,
                           rescue_entry_video_run,
                           (unsigned long)(rescue_entry_packet_gap_us / 1000));
                }
            }
        }
        if (playback_started && front) {
            starved = audio ? audio_starved(audio) : 1;
            audio_elapsed_raw_us = audio ? audio_elapsed_us(audio) : 0;
            mono_media_clock_us = now - mono_base_us;
            if (audio && input_eof && starved) {
                master_clock_us = media_clock_tail_us(&mc, audio_elapsed_raw_us,
                                                      now, &mono_base_us);
                mono_media_clock_us = master_clock_us;
                audio_media_clock_us = master_clock_us;
            } else if (audio) {
                audio_media_clock_us = current_media_clock_us(
                    &mc, 1, starved, audio_elapsed_raw_us, want_time && !benchmark);
                master_clock_us = audio_media_clock_us;
            } else {
                audio_media_clock_us = 0;
                mc.source = MCLOCK_MONO;
                master_clock_us = mono_media_clock_us;
            }
            late_us = (int64_t)master_clock_us - (int64_t)front->pts_us;
            have_deadline = 1;
        }

        /* Catastrophic fall-behind recovery. A multi-second network stall can
         * leave a live stream many seconds behind the wall clock, the audio
         * clock unable to climb back. Fast-consume the buffered backlog (decode
         * video reference-only, discard audio) up to the download frontier, then
         * flush audio and re-prime exactly like first start - landing near the
         * live edge. Opt-in, network-only; the trigger sits far above the ~1 s
         * lag ordinary boundary stalls produce, so it never fires in normal
         * playback. have_deadline guarantees both clocks are valid here. */
        if (deferred_player_event == MR_EV_NONE &&
            live_resync && network_source && audio && have_deadline &&
            mono_media_clock_us >
                audio_media_clock_us + (uint64_t)LIVE_RESYNC_BEHIND_US) {
            uint64_t behind = mono_media_clock_us - audio_media_clock_us;
            uint64_t want = behind > LIVE_RESYNC_TARGET_US
                          ? behind - LIVE_RESYNC_TARGET_US : behind;
            uint64_t cu_start = monotonic_us();
            uint64_t base_pts = 0;
            int have_base = 0;
            if (want_time && !benchmark)
                printf("live-resync: %lu ms behind live, catching up\n",
                       (unsigned long)(behind / 1000));
            audio_set_running(audio, 0);
            display_set_status(disp, "Buffering...");
            qcount = 0; qhead = 0;               /* stale pictures, far behind */
            mr_h264_set_skip_output(&dec, 1);    /* reference-only: fast/no RGB */
            /* Normally keep every reference intact through the catch-up.
             * Smoosh already accepts smeared pictures, so skip everything
             * but keyframes here too: the fast-forward then costs almost no
             * decode time and the "Buffering..." gap shrinks accordingly. */
            mr_h264_set_drop_nonsync(&dec, smoosh_mode);
            mr_h264_set_drop_disposable(&dec, 0);
            for (;;) {
                uint64_t r0, rdt;
                mr_status ns;
                if (player_defer_event(disp)) { quit = 1; break; }
                r0 = monotonic_us();
                ns = mr_demux_next_packet(dx, &pkt);
                rdt = monotonic_us() - r0;
                if (ns != MR_OK) {
                    input_eof = 1;
                    audio_set_input_finished(audio, 1);
                    break;
                }
                if (pkt.is_video && pkt.len) {
                    mr_h264_set_input_pts(&dec, pkt.has_pts, pkt.pts_us);
                    mr_mpeg2_set_input_pts(&dec, pkt.has_pts, pkt.pts_us);
                    mr_h264_set_input_annexb(&dec, pkt.is_annexb);
                    mr_decoder_set_input(&dec, pkt.has_pts, pkt.pts_us,
                                         pkt.is_annexb);
                    mr_decoder_decode(&dec, pkt.data, pkt.len);
                }
                /* A slow read marks the frontier, but already consumed its
                 * packet. Feed it before leaving so a reference is kept. */
                if (rdt > LIVE_RESYNC_EDGE_US) break;
                /* audio packets are discarded: the FIFO is flushed below */
                if (pkt.has_pts) {
                    if (!have_base) { base_pts = pkt.pts_us; have_base = 1; }
                    else if (pkt.pts_us > base_pts &&
                             pkt.pts_us - base_pts >= want) break;
                }
                if (monotonic_us() - cu_start > LIVE_RESYNC_MAX_US) break;
            }
            mr_h264_set_skip_output(&dec, 0);
            audio_flush(audio);
            /* Re-prime from the new position; the startup path below refills the
             * queue and audio cushion and restarts playback near the edge. */
            playback_started = 0;
            audio_early = 0; have_first_audio_pts = 0;
            decoded_index = 0; mono_base_us = 0; video_run = 0; last_packet_call_us = 0;
            have_container_pts = 0; last_container_pts_us = 0;
            container_pts_adjust_us = 0;
            media_clock_rebase(&mc, audio_elapsed_us(audio), 0);
            stats.timing_rebases++;
            continue;
        }

        /* Presentation used to be gated on !rescue_active, blacking out the
         * screen for the entire duration of every audio-rescue episode. That
         * made sense if rescue reliably fixed the underrun quickly, but on a
         * bandwidth-starved network source it does not: a WinUAE log showed
         * 96% of episodes (393/408) exiting via the AUDIO_RESCUE_MAX_US/
         * AUDIO_RESCUE_MAX_PACKETS timeout ("limit"), not because audio
         * recovered, each one still blanking the screen for up to its ~100ms
         * budget (longer still when it overruns via a blocking demux read -
         * observed rescue durations past 500ms). Because the deadline-drop
         * loop below - the only place that prunes stale queued frames - lived
         * inside this same gated block, the backlog was never trimmed while
         * rescue ran either: post-late (the front frame's lateness after
         * rescue's own catch-up attempt) grew every reporting interval,
         * 7.6ms up to 7.87s over one session, and presented fps collapsed
         * to a fraction of decoded fps even during stretches with negligible
         * network blocking. Letting presentation run unconditionally lets
         * the drop loop keep the queue near-live every iteration regardless
         * of whether a rescue is concurrently in flight, and RTG/CGX blits
         * do not contend with Paula's audio DMA the way a custom-chip
         * blitter would, so there is no hardware reason to hold it back. */
        if (deferred_player_event != MR_EV_NONE ||
            (have_deadline && late_us >= -(int64_t)PRESENTATION_GUARD_US)) {
            int ev;
            trace_phase(&trace, "event-processing");
            ev = player_event(disp);
            if (ev == MR_EV_QUIT) { quit = 1; break; }
            if (ev == MR_EV_PAUSE) {
                paused = 1;
                if (audio) audio_set_running(audio, 0);
            }
            if (ev == MR_EV_SEEK_FWD || ev == MR_EV_SEEK_BACK)
                printf("seek: received %s, can_seek=%d\n",
                       ev == MR_EV_SEEK_FWD ? "FWD" : "BACK",
                       mr_demux_can_seek(dx));
            if ((ev == MR_EV_SEEK_FWD || ev == MR_EV_SEEK_BACK ||
                 ev == MR_EV_CHAPTER_FWD || ev == MR_EV_CHAPTER_BACK) &&
                mr_demux_can_seek(dx)) {
                /* Real offline-file seek: jump the demux index straight to
                 * the nearest keyframe, then re-prime exactly like the
                 * loop-restart/live-reconnect paths above do - same reset
                 * calls, same "let the startup logic re-derive timing from
                 * the next real packet" idiom, just landing mid-file instead
                 * of at 0. Network sources fall through to the old
                 * fast-forward toggle below; they have no keyframe index. */
                uint64_t out_us;
                int64_t cur_pts_us = last_seek_pts_us >= 0 ? last_seek_pts_us : 0;
                if (front) cur_pts_us = (int64_t)front->pts_us;
                else if (audio && (playback_started || audio_early))
                    cur_pts_us = (int64_t)current_media_clock_us(
                        &mc, 1, audio_starved(audio), audio_elapsed_us(audio), 0);
                else if (playback_started)
                    cur_pts_us = (int64_t)mono_media_clock_us;
                int64_t target_us = cur_pts_us +
                    (ev == MR_EV_SEEK_FWD ? MR_SEEK_STEP_US : -MR_SEEK_STEP_US);
                if (ev == MR_EV_CHAPTER_FWD || ev == MR_EV_CHAPTER_BACK) {
                    uint64_t chapter_us;
                    if (!chapter_target(dx, cur_pts_us > 0 ? (uint64_t)cur_pts_us : 0,
                                        ev == MR_EV_CHAPTER_FWD, &chapter_us))
                        continue;
                    target_us = (int64_t)chapter_us;
                    if (want_time) printf("chapter: seeking to %lu ms\n",
                                          (unsigned long)(chapter_us / 1000));
                }
                if (target_us < 0) target_us = 0;
                if (benchmark) benchmark_seek_begin_us = monotonic_us();
                if (mr_demux_seek(dx, (uint64_t)target_us, &out_us) == MR_OK) {
                    last_seek_pts_us = (int64_t)out_us;
                    if (audio) { audio_set_running(audio, 0); audio_flush(audio); }
                    display_set_status(disp, "Seeking...");
                    if (mr_decoder_reset(&dec) != MR_OK ||
                        !apply_h264_speed(&dec, h264_speed, 0)) break;
                    mr_h264_set_timing_enabled(&dec, want_time);
                    apply_dv_speed(&dec, dv_speed, 0);
                    apply_mpeg2_speed(&dec, mpeg2_speed, 0);
                    /* mr_decoder_reset() closes and reopens the codec, so a
                     * fresh h264_state/mpeg2_state comes back with no audio
                     * service hook - reapply, same as every other per-
                     * decoder setting reapplied here. */
                    mr_h264_set_service(&dec, service_player_during_packet, &trace);
                    mr_h264_set_quit(&dec, player_h264_quit, NULL);
                    if (h264_trace)
                        mr_h264_set_diag(&dec, "RAM:MintVID-H264.last", vi->width, vi->height);
                    mr_mpeg2_set_service(&dec, service_player_during_packet, &trace);
                    if (use_yuv_indexed_queue || use_yuv422_queue ||
                        use_yuv_rgb_queue)
                        mr_h264_set_yuv_output(&dec, 1);
                    /* Reapply MPEG-2 planar output for either direct route. */
                    if (use_yuv_indexed_queue || use_yuv422_queue)
                        mr_mpeg2_set_yuv_output(&dec, 1);
                    if (use_cinepak_indexed_queue &&
                        !mr_cinepak_set_indexed_output(&dec, indexed_depth))
                        break;
                    if (use_msvideo1_indexed_queue &&
                        !mr_msvideo1_set_indexed_output(&dec, indexed_depth))
                        break;
                    if (audio_dec) mr_audio_decoder_reset(audio_dec);
                    qcount = 0; qhead = 0;
                    playback_started = 0;
                    audio_early = 0; have_first_audio_pts = 0;
                    /* decoded_index drives synthetic_pts (= decoded_index *
                     * period_us, the same product either way period_us is
                     * derived) below, used whenever a decoded frame's own
                     * container PTS isn't available yet - e.g. while the
                     * H.264 reorder buffer is still refilling right after
                     * mr_decoder_reset() above, which every seek forces.
                     * Resetting it to 0 here (as loop-restart/live-reconnect
                     * correctly do, since those really do restart at time 0)
                     * made those early post-seek frames report a small
                     * near-zero pts even once the have_container_pts fix
                     * below stopped clobbering real container timestamps -
                     * seed it from the seek target instead, same as
                     * last_container_pts_us. */
                    decoded_index = period_us ? out_us / period_us : 0;
                    mono_base_us = 0;
                    /* Unlike a loop-restart/live-reconnect (which genuinely
                     * begins again at container time 0, so a zero baseline is
                     * correct), a seek lands mid-file: seed the discontinuity
                     * baseline at the seek target itself, not 0. Leaving
                     * have_container_pts/last_container_pts_us zeroed here
                     * made the very first frame decoded after a seek look
                     * like a discontinuity against a synthetic zero clock,
                     * which set container_pts_adjust_us = 0 - frame_pts_us -
                     * forcing every displayed pts to 0 - (frame_pts_us) = 0
                     * regardless of where mr_demux_seek() actually landed.
                     * That is what made cur_pts_us (the next seek's origin)
                     * read back near 0 even once front was populated again,
                     * so repeated presses kept retargeting the same ~10s
                     * mark instead of accumulating - last_seek_pts_us above
                     * only covered the gap before front existed at all. */
                    have_container_pts = 1; last_container_pts_us = out_us;
                    container_pts_adjust_us = 0;
                    input_eof = 0;
                    if (audio) media_clock_rebase(&mc, audio_elapsed_us(audio), out_us);
                    else memset(&mc, 0, sizeof mc);
                    stats.timing_rebases++;
                    continue;
                }
                benchmark_seek_begin_us = 0;
                printf("seek: mr_demux_seek() failed for target %lld us "
                       "(container reports seekable but couldn't reposition)\n",
                       (long long)target_us);
                display_set_status(disp, "Seek failed");
            } else if (ev == MR_EV_SEEK_FWD) fast_forward = !fast_forward;
            if (paused) {
                uint64_t paused_at = monotonic_us();
                if (want_time) printf("playback: paused (queued video=%d)\n", qcount);
                while (paused && !quit) {
                    ev = player_event(disp);
                    if (ev == MR_EV_QUIT) quit = 1;
                    else if (ev == MR_EV_PAUSE) paused = 0;
                    else Delay(1);
                }
                if (quit) break;
                /* Keep the existing position. Paula/AHI may finish in-flight
                 * buffers while paused, so retain their actual audio clock. */
                if (mono_base_us) mono_base_us += monotonic_us() - paused_at;
                if (audio && (playback_started || audio_early))
                    audio_set_running(audio, 1);
                if (want_time) printf("playback: resumed\n");
            }
            if (!have_deadline) continue;
            now = monotonic_us();
            trace_phase(&trace, "deadline-drop");
            starved = audio ? audio_starved(audio) : 1;
            audio_elapsed_raw_us = audio ? audio_elapsed_us(audio) : 0;
            mono_media_clock_us = now - mono_base_us;
            if (audio && input_eof && starved) {
                master_clock_us = media_clock_tail_us(&mc, audio_elapsed_raw_us,
                                                      now, &mono_base_us);
                mono_media_clock_us = master_clock_us;
                audio_media_clock_us = master_clock_us;
            } else if (audio) {
                audio_media_clock_us = current_media_clock_us(
                    &mc, 1, starved, audio_elapsed_raw_us, want_time && !benchmark);
                master_clock_us = audio_media_clock_us;
            } else {
                audio_media_clock_us = 0;
                mc.source = MCLOCK_MONO;
                master_clock_us = mono_media_clock_us;
            }
            late_us = (int64_t)master_clock_us - (int64_t)front->pts_us;
            if (late_us < -(int64_t)PRESENTATION_GUARD_US) continue;
            if (late_us > 0) stats.late++;
            stats.dropped_in_pass = 0;
            /* Select once per scheduler pass. Re-evaluate each newer queued
             * PTS against the same audio-clock sample, stopping as soon as it
             * is useful or only the newest decoded frame remains. */
            while (!fast_forward && late_us > (int64_t)period_us && qcount > 1) {
                stats.dropped++; stats.dropped_in_pass++;
                qhead = (qhead + 1) % video_cap; qcount--;
                front = &vq[qhead];
                late_us = (int64_t)master_clock_us - (int64_t)front->pts_us;
            }
            {
                int source_changed = prev_master_source >= 0 &&
                                     prev_master_source != mc.source;
                int64_t delta_clocks_us = (int64_t)audio_media_clock_us -
                                          (int64_t)mono_media_clock_us;
                uint64_t abs_delta_us = delta_clocks_us < 0
                    ? (uint64_t)(-delta_clocks_us) : (uint64_t)delta_clocks_us;
                int big_delta = abs_delta_us > period_us;
                int multi_drop = stats.dropped_in_pass > 1;
                if (want_time && !benchmark && (source_changed || big_delta || multi_drop) &&
                    now - trace.last_clock_trace_us >=
                        CLOCK_TRACE_MIN_INTERVAL_US) {
                    trace.last_clock_trace_us = now;
                    printf("clock-trace src=%c->%c starved=%d "
                           "audio-elapsed=%lu offset=%ld "
                           "audio-clock=%lu mono-clock=%lu delta=%ld "
                           "front-pts=%lu late=%ld qcount=%d drops=%u\n",
                           prev_master_source == MCLOCK_AUDIO ? 'A' :
                               prev_master_source == MCLOCK_HOLDOVER ? 'H' :
                               prev_master_source == MCLOCK_MONO ? 'M' : '?',
                           mc.source == MCLOCK_AUDIO ? 'A' :
                               mc.source == MCLOCK_HOLDOVER ? 'H' : 'M',
                           starved,
                           (unsigned long)audio_elapsed_raw_us,
                           (long)mc.audio_to_media_offset_us,
                           (unsigned long)audio_media_clock_us,
                           (unsigned long)mono_media_clock_us,
                           (long)delta_clocks_us,
                           (unsigned long)(front ? front->pts_us : 0),
                           (long)late_us,
                           qcount,
                           stats.dropped_in_pass);
                }
                prev_master_source = mc.source;
            }
            stats.frame_pts_us = front->pts_us;
            stats.audio_clock_us = master_clock_us;
            stats.calculated_lateness_us = late_us;
            stats.queue_head = (unsigned)qhead;
            /* Micro-rescue's own entry/recovery-exit logic lives in the
             * per-packet H.264 decode section below (near
             * skip_stale_output's declaration), not here - see
             * MICRO_RESCUE_ENTRY_US's declaration above for why this
             * presentation-gated block cannot host it: once micro-rescue
             * starts dropping every decoded frame instead of queueing it,
             * qcount stays at 0, front stays NULL, have_deadline never
             * becomes true again, and this entire block (this line
             * included) stops running - anything living here would then
             * never run again either, leaving micro_rescue_active stuck
             * at 1 forever. The unconditional top-of-loop safety timeout
             * (right after mono_media_clock_us's declaration) is what
             * bounds that regardless of whether this block ever runs
             * again. */
            if (late_us < -(int64_t)PRESENTATION_GUARD_US) continue;
            /* now/audio_before here only ever feed the --time show_us/
             * rtg-timing bookkeeping below - skip both otherwise. */
            now = monotonic_us();
            {
                unsigned long audio_before =
                    want_time && audio ? audio_buffered_ms(audio) : 0;
            trace_phase(&trace, "cgx-prepare/transfer");
            if (h264_pipeline_diag_enabled && h264_pipeline_stage < 4) {
                h264_pipeline_checkpoint_player("pre-display-main",
                                                qcount, playback_started);
                h264_pipeline_stage = 4;
            }
            /* front->width/height already hold whichever path's real
             * dimensions - source size for use_indexed_queue, the fitted
             * downscaled size for use_yuv_indexed_queue (see
             * queue_copy_indexed()/queue_copy_yuv_indexed()) - so both
             * take the same display_show_indexed() call. */
            if (use_indexed_queue || use_yuv_indexed_queue)
                display_show_indexed(disp, front->rgb, front->width, front->height,
                                     front->stride, front->dirty_y0, front->dirty_y1);
            else if (codec_screen_fmt >= 0)
                display_show_native(disp, front->fmt, front->rgb,
                                    front->width, front->height, front->stride,
                                    front->dirty_y0, front->dirty_y1);
            else if (use_yuv_bgr_queue)
                display_show_bgr24(disp, front->rgb, front->width, front->height,
                                   front->stride, front->dirty_y0,
                                   front->dirty_y1);
            else if (use_yuv_565_queue)
                display_show_rgb565(disp, front->rgb, front->width,
                                    front->height, front->stride,
                                    front->dirty_y0, front->dirty_y1);
            else if (use_yuv422_queue)
                display_show_yuv422(disp, front->rgb, front->width,
                                    front->height, front->stride,
                                    front->dirty_y0, front->dirty_y1);
            else
                display_show_rgb(disp, front->rgb, front->width, front->height,
                                 front->stride, front->dirty_y0, front->dirty_y1);
            g_show_us = (unsigned long)(monotonic_us() - now);
            player_first_frame_presented(disp, (int64_t)front->pts_us);
            if (h264_pipeline_diag_enabled && h264_pipeline_stage < 5) {
                h264_pipeline_checkpoint_player("post-display-main",
                                                qcount, playback_started);
                h264_pipeline_stage = 5;
            }
                if (want_time) {
                    mr_display_timing rt;
                    if (display_rtg_frame_timing(disp, &rt)) {
                        stats.rtg_prepare_us += rt.prepare_us;
                        stats.rtg_scale_us += rt.scale_us;
                        stats.rtg_convert_us += rt.convert_us;
                        stats.rtg_copy_us += rt.copy_us;
                        stats.rtg_blit_us += rt.blit_us;
                        stats.rtg_clip_us += rt.clip_us;
                        stats.rtg_total_us += rt.total_us;
                        stats.rtg_service_us += rt.service_us;
                        if (rt.prepare_us > stats.rtg_prepare_max_us)
                            stats.rtg_prepare_max_us = rt.prepare_us;
                        if (rt.blit_us > stats.rtg_blit_max_us)
                            stats.rtg_blit_max_us = rt.blit_us;
                        stats.last_rtg = rt;
                        stats.audio_before = audio_before;
                        stats.audio_after = audio ? audio_buffered_ms(audio) : 0;
                    }
                }
            }
            /* show_us/display_us/display_max_us/convert_us/latency_us only
             * ever feed the --time report (the periodic "rtg timing:" print
             * and the final "timing/N frames:" summary) - skip the
             * monotonic_us() calls and display_aga_frame_timing() query on a
             * normal run. */
            if (want_time) {
                unsigned long show_us = (unsigned long)(monotonic_us() - now);
                unsigned long enc_ms = 0, blit_ms = 0;
                display_aga_frame_timing(&enc_ms, &blit_ms);
                stats.convert_us += (uint64_t)enc_ms * 1000;
                stats.display_us += show_us;
                total_display_us += show_us;
                if (show_us > stats.display_max_us) stats.display_max_us = show_us;
                stats.latency_us += monotonic_us() - front->decoded_at_us;
            }
            stats.presented++; frames++;
            qhead = (qhead + 1) % video_cap; qcount--;
            if (want_time) now = monotonic_us();
            if (want_time && !benchmark && now - stats.since_us >= STATS_INTERVAL_US) {
                int trace_was_enabled = trace.enabled;
                trace_phase(&trace, "scheduler-diagnostics");
                trace.enabled = 0;
                if (audio) service_audio_for_display(&trace);
                report_stats(&stats, audio, dx, &trace, qcount, now);
                if (audio) service_audio_for_display(&trace);
                /* Same reasoning as the startup Flush() above, but as an
                 * ongoing safety net: this is the periodic (every
                 * STATS_INTERVAL_US) --time report, so a hang later in
                 * playback still leaves a log durable up to at most one
                 * report interval before it, not however long the
                 * destination filesystem's own write-back cache happened to
                 * be holding onto. */
                Flush(Output());
                stats.since_us = monotonic_us();
                trace.last_service_us = stats.since_us;
                trace.last_audio_gap_print_us = stats.since_us;
                trace.enabled = trace_was_enabled;
            }
            continue;
        }

        if (have_deadline) {
            int source_changed = prev_master_source >= 0 &&
                                 prev_master_source != mc.source;
            int64_t delta_clocks_us = (int64_t)audio_media_clock_us -
                                      (int64_t)mono_media_clock_us;
            uint64_t abs_delta_us = delta_clocks_us < 0
                ? (uint64_t)(-delta_clocks_us) : (uint64_t)delta_clocks_us;
            int big_delta = abs_delta_us > period_us;
            if (want_time && !benchmark && (source_changed || big_delta) &&
                now - trace.last_clock_trace_us >= CLOCK_TRACE_MIN_INTERVAL_US) {
                trace.last_clock_trace_us = now;
                printf("clock-trace src=%c->%c starved=%d "
                       "audio-elapsed=%lu offset=%ld "
                       "audio-clock=%lu mono-clock=%lu delta=%ld "
                       "front-pts=%lu late=%ld qcount=%d drops=%u\n",
                       prev_master_source == MCLOCK_AUDIO ? 'A' :
                           prev_master_source == MCLOCK_HOLDOVER ? 'H' :
                           prev_master_source == MCLOCK_MONO ? 'M' : '?',
                       mc.source == MCLOCK_AUDIO ? 'A' :
                           mc.source == MCLOCK_HOLDOVER ? 'H' : 'M',
                       starved,
                       (unsigned long)audio_elapsed_raw_us,
                       (long)mc.audio_to_media_offset_us,
                       (unsigned long)audio_media_clock_us,
                       (unsigned long)mono_media_clock_us,
                       (long)delta_clocks_us,
                       (unsigned long)(front ? front->pts_us : 0),
                       (long)late_us,
                       qcount,
                       0U);
            }
            prev_master_source = mc.source;
        }

        if (input_eof && !qcount && loop) {
            if (audio) audio_set_running(audio, 0);
            audio_set_input_finished(audio, 0);
            mr_demux_rewind(dx);
            if (mr_decoder_reset(&dec) != MR_OK ||
                !apply_h264_speed(&dec, h264_speed, 0)) break;
            /* mr_decoder_reset() closes and reopens the codec, so a fresh
             * h264_state comes back with timing_enabled at its default
             * (off) - reapply, same as apply_h264_speed just above. */
            mr_h264_set_timing_enabled(&dec, want_time);
            apply_dv_speed(&dec, dv_speed, 0);
            apply_mpeg2_speed(&dec, mpeg2_speed, 0);
            /* ...and with no audio service hook either - reapply, same as
             * every other per-decoder setting reapplied here. */
            mr_h264_set_service(&dec, service_player_during_packet, &trace);
            mr_h264_set_quit(&dec, player_h264_quit, NULL);
            if (h264_trace)
                mr_h264_set_diag(&dec, "RAM:MintVID-H264.last", vi->width, vi->height);
            mr_mpeg2_set_service(&dec, service_player_during_packet, &trace);
            if (use_yuv_indexed_queue || use_yuv422_queue ||
                use_yuv_rgb_queue)
                mr_h264_set_yuv_output(&dec, 1);
            /* Reapply MPEG-2 planar output for either direct route. */
            if (use_yuv_indexed_queue || use_yuv422_queue)
                mr_mpeg2_set_yuv_output(&dec, 1);
            if (use_cinepak_indexed_queue &&
                !mr_cinepak_set_indexed_output(&dec, indexed_depth))
                break;
            if (use_msvideo1_indexed_queue &&
                !mr_msvideo1_set_indexed_output(&dec, indexed_depth))
                break;
            if (audio_dec) mr_audio_decoder_reset(audio_dec);
            input_eof = 0; decoded_index = 0; mono_base_us = 0; video_run = 0; last_packet_call_us = 0;
            have_container_pts = 0; last_container_pts_us = 0;
            container_pts_adjust_us = 0;
            playback_started = 0;
            audio_early = 0; have_first_audio_pts = 0;
            if (audio)
                media_clock_rebase(&mc, audio_elapsed_us(audio), 0);
            else
                memset(&mc, 0, sizeof mc);
            continue;
        }

        /* A live network stream lost its source: a dropout exhausted the HLS
         * retry budget or the connection dropped, and mr_demux_next_packet
         * reported end of stream. Rather than ending playback, reopen the URL -
         * which resolves to the current live edge - and resume. Bounded, and a
         * mismatched restream stops cleanly. Gated with --live-resync; the
         * default still ends on EOF. */
        if (input_eof && !qcount && !loop && network_source && live_resync) {
            int tries, backoff = 12;                 /* ~0.5 s, grows to ~4 s   */
            const mr_video_info *nvi;
            live_diag_report(&trace, "reconnect-begin");
            /* If an unhealthy TLS drop has disabled HTTPS for this process, no
             * reopen can ever succeed - end cleanly instead of spinning through
             * every retry. (This is the AmiSSL "relaunch to resume" limitation.) */
            if (mr_http_tls_disabled()) {
                display_set_status(disp, "Connection lost - relaunch");
                if (want_time && !benchmark) printf("live-reconnect: HTTPS disabled, ending\n");
                live_diag_report(&trace, "stop: reconnect-tls-disabled");
                if (live_diag) Flush(Output());
                break;
            }
            /* Give up if we keep reopening but never actually play: a stream that
             * reconnects and immediately ends again would otherwise spin on the
             * network. Any presented frame since the last reopen counts as
             * progress and resets the tally. */
            if (frames != frames_at_last_reconnect) {
                reconnects_without_progress = 0;
                frames_at_last_reconnect = frames;
            } else if (++reconnects_without_progress > LIVE_RECONNECT_STALL_LIMIT) {
                live_diag_report(&trace, "stop: reconnect-no-progress");
                if (live_diag) Flush(Output());
                break;
            }
            if (audio) { audio_set_running(audio, 0); audio_flush(audio); }
            display_set_status(disp, "Reconnecting...");
            /* Discard any in-flight/cached fetch for the stream we're leaving
             * before it can be handed to (or cached for) the reopened one. */
            hls_fetch_cancel();
            mr_demux_close(dx);
            dx = NULL;
            for (tries = 0; tries < LIVE_RECONNECT_TRIES && !quit; tries++) {
                int d;
                if (player_defer_event(disp)) { quit = 1; break; }
                if (want_time && !benchmark)
                    printf("live-reconnect: attempt %d/%d\n",
                           tries + 1, LIVE_RECONNECT_TRIES);
                dx = mr_demux_open_file_ex(media_path,
                        have_http_options ? &http_options : NULL);
                if (dx) break;
                /* Back off between attempts so a sustained outage is not hammered
                 * every half second; stay responsive to ESC throughout. */
                for (d = 0; d < backoff && !quit; d++) {
                    if (player_defer_event(disp)) { quit = 1; break; }
                    if (audio) audio_service(audio);
                    Delay(2);
                }
                backoff = backoff < 100 ? backoff * 2 : 100;   /* cap ~4 s */
            }
            if (quit) break;
            if (!dx) {                          /* gave up: end playback */
                live_diag_report(&trace, "stop: reconnect-failed");
                if (live_diag) Flush(Output());
                break;
            }
            nvi = mr_demux_video(dx);
            if (!nvi || !nvi->valid || nvi->width != vi->width ||
                nvi->height != vi->height) {
                live_diag_report(&trace, "stop: reconnect-shape-mismatch");
                if (live_diag) Flush(Output());
                break;                          /* different shape: stop cleanly */
            }
            vi = nvi;
            /* Reopened demuxers do not inherit the TS service hook. */
            mr_demux_set_service(dx, service_player_during_io, &trace);
            mr_demux_set_timing_enabled(dx, want_time);
            /* The decoder's config (avcC) belonged to the demuxer closed
             * above: reopen it from the new one's. */
            dec.config = vi->config;
            dec.config_len = vi->config_len;
            if (mr_decoder_reset(&dec) != MR_OK ||
                !apply_h264_speed(&dec, h264_speed, 0)) break;
            /* mr_decoder_reset() closes and reopens the codec, so a fresh
             * h264_state comes back with timing_enabled at its default
             * (off) - reapply, same as apply_h264_speed just above. */
            mr_h264_set_timing_enabled(&dec, want_time);
            apply_dv_speed(&dec, dv_speed, 0);
            apply_mpeg2_speed(&dec, mpeg2_speed, 0);
            /* ...and with no audio service hook either - reapply, same as
             * every other per-decoder setting reapplied here. */
            mr_h264_set_service(&dec, service_player_during_packet, &trace);
            mr_h264_set_quit(&dec, player_h264_quit, NULL);
            if (h264_trace)
                mr_h264_set_diag(&dec, "RAM:MintVID-H264.last", vi->width, vi->height);
            mr_mpeg2_set_service(&dec, service_player_during_packet, &trace);
            if (use_yuv_indexed_queue || use_yuv422_queue ||
                use_yuv_rgb_queue)
                mr_h264_set_yuv_output(&dec, 1);
            /* Reapply MPEG-2 planar output for either direct route. */
            if (use_yuv_indexed_queue || use_yuv422_queue)
                mr_mpeg2_set_yuv_output(&dec, 1);
            if (use_cinepak_indexed_queue &&
                !mr_cinepak_set_indexed_output(&dec, indexed_depth))
                break;
            if (use_msvideo1_indexed_queue &&
                !mr_msvideo1_set_indexed_output(&dec, indexed_depth))
                break;
            if (audio_dec) mr_audio_decoder_reset(audio_dec);
            input_eof = 0; decoded_index = 0; mono_base_us = 0; video_run = 0; last_packet_call_us = 0;
            have_container_pts = 0; last_container_pts_us = 0;
            container_pts_adjust_us = 0;
            playback_started = 0;
            audio_early = 0; have_first_audio_pts = 0;
            qcount = 0; qhead = 0;
            if (audio) media_clock_rebase(&mc, audio_elapsed_us(audio), 0);
            else memset(&mc, 0, sizeof mc);
            stats.timing_rebases++;
            live_diag_report(&trace, "reconnect-succeeded");
            continue;
        }

        /* At most one packet per scheduler iteration. URL sources default to
         * depth one: without an asynchronous reader, a blocking HLS fetch
         * cannot be allowed to delay a frame already queued for presentation.
         * When --net-queue raises the network depth, read-ahead is instead
         * governed by the same lateness margin the disk path uses, so a frame
         * is only decoded ahead while the queue front is comfortably far from
         * its deadline. */
        {
            int refill_audio = audio && audio_ms < AUDIO_REFILL_WARNING_MS;
            /* With the video queue already full the loop would otherwise sleep,
             * which stops the audio FIFO being refilled - after a long stall the
             * cushion then never rebuilds and playback settles into a degraded
             * state. Keep demuxing to top the cushion back up; the audio lands
             * in the cheap PCM FIFO, and with the video queue shallow the video
             * decoded alongside it is presented as it comes (present-as-decoded)
             * rather than piling into a deep buffer.
             *
         * The cushion rides segment-fetch stalls for audio; it deliberately
         * does not drive the decoded-video queue deep, which previously caused
         * visible judder and excessive RGB memory use. */
            int feed_audio_full = audio && qcount >= target_depth &&
                                  audio_ms < cushion_ms;
            int can_decode = !input_eof && !(!rescue_active && rescue_priority) &&
                             (rescue_active || startup_refill ||
                              qcount < target_depth || feed_audio_full);
            if (can_decode && playback_started && qcount) {
                uint64_t margin = stats.video_decode_max_us +
                                  PRESENTATION_GUARD_US + 2000ULL;
                if (!refill_audio && !feed_audio_full &&
                    ((network_source && target_depth <= 1) ||
                     late_us > -(int64_t)margin))
                    can_decode = 0;
            }
            /* Never read further ahead than the Paula FIFO can hold: audio
             * that does not fit is dropped. With few displayable pictures
             * (Turbo+ shows keyframes only) the video queue stays empty
             * until the next keyframe, so without this the loop read at
             * full speed and threw away everything past ~4 s of audio -
             * about 10 s on a YouTube clip, heard as a jump forward at
             * the first keyframe. Only while Paula is running: before
             * playback starts the FIFO does not drain, and holding reads
             * there could wait forever for a first picture. The start
             * logic below makes sure Paula is running (audio_early) by
             * the time the FIFO gets this full. */
            if (can_decode && audio && (playback_started || audio_early) &&
                audio_ms + AUDIO_FIFO_HEADROOM_MS >= audio_capacity_ms(audio))
                can_decode = 0;
            if (can_decode) {
                int ready_before = qcount > 0;
                int64_t due_before = late_us;
                /* refill_started/a/blocked only ever feed demux_us/
                 * refill_block_us/network_us/refill_delayed_ready_us, all
                 * --time-report-only (see report_stats() and the
                 * ready_before/due_before check below) - skip the
                 * monotonic_us() calls around an ordinary demux read
                 * otherwise. */
                uint64_t refill_started = want_time ? monotonic_us() : 0;
                uint64_t a = 0;
                trace_phase(&trace, "demux-read");
                if (want_time) a = monotonic_us();
                /* Diagnostic only: how long the scheduler went since it last
                 * pulled ANY packet (audio or video) - unlike max_video_run
                 * (which packet TYPE arrives), this catches the loop simply
                 * not reaching this call for a stretch (asleep, or stuck
                 * re-checking a presentation deadline that keeps failing
                 * can_decode's gate above) regardless of which type would
                 * have come next. Persists across the whole session like
                 * video_run - only the window's worst value resets with the
                 * rest of playback_stats. */
                if (want_time) {
                    if (last_packet_call_us && a > last_packet_call_us) {
                        unsigned long gap =
                            (unsigned long)(a - last_packet_call_us);
                        if (gap > stats.max_packet_gap_us)
                            stats.max_packet_gap_us = gap;
                    }
                    last_packet_call_us = a;
                }
                /* Hand the queue to the service callback for the duration of the
                 * fetch: this is the one place the single loop blocks long enough
                 * (a segment boundary can stall ~1.7 s) to freeze video. While
                 * released, the demux service hook presents due frames from the
                 * decode queue - via mr_demux_set_service()'s registered callback,
                 * invoked from deep inside mr_ts.c/mr_http.c during their own
                 * blocking reads, not from any direct call here (this function's
                 * own service_audio_for_display() calls all run outside this
                 * window, before released is set or after it is cleared, so they
                 * were provably no-ops - see present_service_frame()'s released
                 * guard). We reclaim the queue the instant the read returns and
                 * read qhead/qcount fresh below. Network sources only - a local
                 * read never stalls, so nothing is released and behaviour there
                 * is unchanged. */
                if (network_source) presenter.released = 1;
                mr_status next = mr_demux_next_packet(dx, &pkt);
                presenter.released = 0;
                if (deferred_player_event == MR_EV_QUIT) { quit = 1; break; }
                if (want_time) {
                    uint64_t blocked = monotonic_us() - a;
                    stats.demux_us += blocked; stats.refill_block_us += blocked;
                    if (network_source) stats.network_us += blocked;
                }
                stats.samples++;
                if (rescue_active) {
                    rescue_episode_packets++; stats.rescue_packets++;
                }
                if (next != MR_OK) {
                    /* can_decode's own !input_eof term means this branch only
                     * runs once per genuine 0->1 transition - the exact
                     * moment the demuxer stopped delivering packets, whether
                     * that turns out to be a clean end of stream or the
                     * start of a stall/reconnect. */
                    input_eof = 1;
                    audio_set_input_finished(audio, 1);
                    live_diag_report(&trace, "demux-stopped");
                }
                else if (!pkt.is_video) {
                    if (want_time) { video_run = 0; stats.audio_packets++; }
                    if (!have_first_audio_pts && pkt.has_pts) {
                        first_audio_pts_us = pkt.pts_us;
                        have_first_audio_pts = 1;
                    }
                    if (audio && audio_dec) {
                        if (h264_speed == H264_ADAPTIVE) {
                            if (playback_started || audio_early)
                                early_audio_release();
                            else early_audio_keep(pkt.data, pkt.len);
                        }
                        trace_phase(&trace, "audio-decode");
                        /* stats.audio_decode_us only ever feeds the --time
                         * report; skip both monotonic_us() calls (each a
                         * ReadEClock() + 64-bit divide) around every
                         * decoded audio packet when nobody asked for it. */
                        if (want_time) {
                            uint64_t audio_end;
                            a = monotonic_us();
                            mr_audio_decoder_feed(audio_dec, pkt.data, pkt.len,
                                                  decoded_audio_sink, audio);
                            audio_end = monotonic_us();
                            stats.audio_decode_us += audio_end - a;
                        } else {
                            mr_audio_decoder_feed(audio_dec, pkt.data, pkt.len,
                                                  decoded_audio_sink, audio);
                        }
                        if (rescue_active) {
                            rescue_episode_audio++;
                            stats.rescue_audio_packets++;
                        }
                    }
                } else if (pkt.len) {
                    mr_status decode_status;
                    uint64_t decode_end;
                    uint64_t display_before_decode;
                    uint64_t packet_clock_us = mono_media_clock_us;
                    int mpeg_video = codec == &mr_codec_mpeg2;
                    int adaptive_h264 = h264_speed == H264_ADAPTIVE &&
                        codec == &mr_codec_h264;
                    int drop_disposable = 0;
                    int h264_video = codec == &mr_codec_h264;
                    int droppable = 0;
                    uint64_t cost_from_us = 0;
                    int skip_stale_output;
                    int skip_reason_queue_full = 0, skip_reason_pts_late = 0,
                        skip_reason_micro_rescue = 0;
                    int first_decoded_output = 1;
                    if (want_time) {
                        stats.video_packets++;
                        if (++video_run > stats.max_video_run)
                            stats.max_video_run = video_run;
                    }
                    trace_phase(&trace, "h264-decode");
                    /* A local file can run slower than wall time while
                     * keeping its picture in sync with actual Paula/AHI
                     * playback. Live streams also need a low wall-time lag. */
                    if (playback_started && pkt.has_pts && audio && !network_source)
                        packet_clock_us = have_deadline ? master_clock_us :
                            media_clock_rescue_estimate(&mc, audio_elapsed_us(audio));
                    /* A frame decoded into a full queue is dropped (newest-out),
                     * so decode it reference-only: keep the reference chain
                     * intact without spending time producing RGB we discard.
                     * This is what makes the audio-cushion top-up above cheap.
                     *
                     * A network source's queue is deliberately kept shallow
                     * (target_depth as low as 1 - see its declaration above),
                     * so "queue full" alone rarely fires even when the whole
                     * decode+convert+display pipeline is costing more than one
                     * frame period and audio is being starved of CPU time for
                     * it (observed: 854x480 TurboGT averaging ~36-39ms of
                     * decode+yuv-rgb+display against a 33.3ms/30fps budget,
                     * with audio-rescue firing almost continuously as a
                     * result). Falling behind wall-clock by more than one
                     * frame period on this packet's own PTS is a second,
                     * independent signal of the same problem that doesn't
                     * need the queue to be full first. packet_clock_us uses
                     * played samples for local audio/video and the wall
                     * anchor for live playback or video without audio.
                     * Must stay exactly the condition the queue-full check
                     * below uses too - skip_output with no matching drop
                     * would let a stale, un-converted RGB buffer (emit_rgb()
                     * never ran) get copied into the queue as if it were this
                     * frame's real picture.
                     *
                     * micro_rescue.active folds in a third, independent
                     * cause - see MICRO_RESCUE_ENTRY_US's declaration above.
                     * Unlike the two conditions above (which each judge a
                     * single frame against a one-period threshold), this
                     * one persists across many frames once set: a slow
                     * multi-frame drift where no individual frame ever
                     * trips the one-period check above still needs shedding
                     * before it compounds into a live-resync-triggering
                     * stall. Reusing this exact flag gets the correct
                     * drop-not-queue handling below for free, identically to
                     * the other two causes.
                     *
                     * Entry/recovery-exit for micro_rescue itself is decided
                     * right here, on this same packet's PTS against
                     * mono_media_clock_us (identical signal to the check
                     * just above) via core/mr_micro_rescue.h - deliberately
                     * not in the presentation-gated block below, which
                     * stops running entirely once qcount reaches 0 (exactly
                     * what happens once this flag starts dropping every
                     * decoded frame) and so cannot host logic that needs to
                     * keep running to clear it. The top-of-loop safety
                     * timeout (see mono_media_clock_us's declaration above)
                     * is the unconditional backstop for the case no further
                     * PTS-bearing packet arrives to trigger recovery here.
                     *
                     * pkt.pts_us is the packet's raw container timestamp -
                     * for MPEG-PS/TS that is an absolute 90 kHz stream clock
                     * that has no reason to start near zero (unlike AVI,
                     * which carries no per-packet PTS at all and so never
                     * reaches this block, or MP4/MOV, whose media time
                     * conventionally does start near zero). mono_media_clock_us
                     * is anchored to the queue's own pts numbering, which
                     * container_pts_adjust_us already rebases onto a
                     * decoded-index-based clock starting near zero (see its
                     * use in the decode/queue section below). Comparing the
                     * two directly here mixed those numbering spaces: for a
                     * stream whose PTS starts well away from zero, the
                     * unrebased difference could be spuriously large,
                     * falsely tripping skip_stale_output and micro-rescue
                     * and discarding perfectly good, already-decoded frames
                     * downstream (mpeg2 has no mr_h264_set_skip_output()
                     * equivalent to make the decode itself cheaper when
                     * skip_stale_output is set - the frame is decoded in
                     * full either way and simply dropped). Apply the same
                     * offset here so both sides of the comparison are in the
                     * same clock. */
                    /* !throughput_mode: micro-rescue's own entry condition is
                     * PTS lateness (see MICRO_RESCUE_ENTRY_US's declaration
                     * above) - the same signal throughput_mode disables for
                     * skip_stale_output just below, for the same reason (see
                     * throughput_mode's own declaration). Skipping this
                     * whole block leaves micro_rescue.active at whatever it
                     * already was, which is never anything but 0 in
                     * throughput mode since this is the only place it is
                     * ever entered - so the mr_micro_rescue_tick() safety
                     * timeout at the top of the loop has nothing to time
                     * out either. */
                    /* !smoosh_mode as well: Smoosh keeps up by dropping late
                     * P pictures before decode (below), and micro-rescue's
                     * escalation to IVD_SKIP_PB would instead freeze the
                     * picture until the next keyframe - the exact thing
                     * Smoosh exists to avoid. */
                    /* A PES timestamp can describe a different picture from
                     * the one libmpeg2 next returns. Keep MPEG deadline
                     * dropping in the presentation queue, where both the
                     * displayed PTS and a newer replacement are known. */
                    if (!mpeg_video && !throughput_mode && !smoosh_mode &&
                        !adaptive_h264 && playback_started && pkt.has_pts) {
                        int64_t adjusted_pkt_pts_us =
                            (int64_t)pkt.pts_us + container_pts_adjust_us;
                        int64_t pkt_late_us = (int64_t)packet_clock_us -
                                              adjusted_pkt_pts_us;
                        mr_micro_rescue_result mrr = mr_micro_rescue_on_packet(
                            &micro_rescue, pkt_late_us, monotonic_us(),
                            (int64_t)skip_trigger_us,
                            (int64_t)skip_trigger_exit_us(skip_trigger_us));
                        if (mrr.entered) {
                            stats.micro_rescue_entries++;
                            if (want_time && !benchmark)
                                printf("micro-rescue: entering, late=%ld ms\n",
                                       (long)(pkt_late_us / 1000));
                        } else if (mrr.exited_recovered) {
                            stats.micro_rescue_us += mrr.episode_us;
                            if (mrr.episode_us > stats.micro_rescue_max_us)
                                stats.micro_rescue_max_us =
                                    (unsigned long)mrr.episode_us;
                            stats.micro_rescue_exit_recovered++;
                            if (want_time && !benchmark)
                                printf("micro-rescue: exiting (recovered), "
                                       "late=%ld ms duration=%lu ms\n",
                                       (long)(pkt_late_us / 1000),
                                       (unsigned long)(mrr.episode_us / 1000));
                        }
                    }
                    {
                        /* Broken out from the single OR expression this used
                         * to be so a drop can be attributed to exactly which
                         * condition caused it (see the skip_queue_full/
                         * skip_pts_late/skip_micro_rescue counters below) -
                         * no change to the combined skip_stale_output value
                         * or to which frames get skipped. skip_pts_late in
                         * particular is the condition
                         * container_pts_adjust_us made meaningful for a live/
                         * network stream (a raw, un-rebased pkt.pts_us can
                         * never exceed a near-zero mono_media_clock_us by
                         * more than period_us, so before that rebase this
                         * clause was effectively dead for exactly this kind
                         * of source) - if a real-hardware run shows
                         * skip-pts-late dominating drops on a stream that
                         * decodes too slowly to ever catch up, that is the
                         * skip logic correctly doing its job against a
                         * decode-speed problem it did not create, not a bug
                         * in the rebase itself; see the Live HLS notes below
                         * for the investigation this instrumented.
                         *
                         * !throughput_mode guards pts_late here the same way
                         * it guards micro-rescue's entry just above (see
                         * throughput_mode's own declaration): on a network
                         * source, real-time decode throughput is not
                         * guaranteed, and once a stream falls behind, this
                         * clause - now that container_pts_adjust_us makes it
                         * meaningful - would otherwise mark every subsequent
                         * frame skip_stale_output forever, decoding
                         * reference-only and never reaching the display
                         * queue again. queue_full is left unconditional -
                         * the one safety check that must always hold, so a
                         * source that decodes faster than it presents still
                         * cannot grow the video queue without bound. */
                        int queue_full = qcount >= video_cap;
                        /* A late picture is still the only picture we can
                         * show when the queue is empty. Dropping it makes
                         * every later packet late too while audio advances,
                         * leaving a permanent black/frozen video window. */
                        int pts_late = qcount > 0 && !mpeg_video && !throughput_mode &&
                            playback_started && pkt.has_pts &&
                            (int64_t)packet_clock_us -
                                ((int64_t)pkt.pts_us + container_pts_adjust_us) >
                                (int64_t)period_us;
                        int mrescue = qcount > 0 && micro_rescue.active != 0;
                        skip_stale_output = queue_full || pts_late || mrescue;
                        skip_reason_queue_full = queue_full;
                        skip_reason_pts_late = pts_late;
                        skip_reason_micro_rescue = mrescue;
                        /* Escalate to a real libavc-side skip (see
                         * mr_h264_set_dynamic_skip()'s own declaration in
                         * mr_h264.h) only once micro_rescue's hysteresis
                         * says the player is genuinely, persistently behind
                         * - not on every individual late/full-queue frame
                         * the two simpler checks above already catch, which
                         * would thrash the decoder's frame-skip control on
                         * ordinary jitter. mrescue is already never true in
                         * throughput_mode (see micro_rescue's own entry
                         * block just above), so no separate
                         * !throughput_mode guard is needed here. Edge-
                         * triggered - only issue the SETPARAMS control call
                         * (a real libavc round trip) on an actual
                         * escalate/de-escalate transition, not every
                         * packet. */
                        if (mrescue != h264_dynamic_skip_active) {
                            mr_h264_set_dynamic_skip(&dec, mrescue);
                            h264_dynamic_skip_active = mrescue;
                            /* No prior visibility existed into whether this
                             * call actually fired - a real-hardware/WinUAE
                             * report of "didn't seem to do anything" had
                             * nothing in the log to confirm or rule out
                             * escalation itself versus some other cost
                             * dominating. Matches micro-rescue's own
                             * entering/exiting print style and --time
                             * gating just above. */
                            if (want_time && !benchmark)
                                printf("h264-dynamic-skip: %s (IVD_SKIP_PB)\n",
                                       mrescue ? "engaging" : "releasing");
                        }
                    }
                    mr_h264_set_skip_output(&dec, skip_stale_output);
                    /* Smoosh: same lateness signal as pts_late above, but
                     * applied regardless of throughput_mode ("All Frames"
                     * governs showing decoded frames; Smoosh decides which
                     * frames are worth decoding at all). Before
                     * playback_started there is no clock to be late against,
                     * so the startup queue fills normally.
                     *
                     * Audio comes first as well: while audio-rescue is
                     * running, or the Paula cushion is under the rescue entry
                     * level, every droppable video packet is dropped. A real
                     * A1200/68060 BBC One log showed why: rescue kept fully
                     * decoding the video packets it read past (~50 ms each),
                     * most episodes ended on their time limit rather than a
                     * refilled buffer, the audio clock stalled, and after
                     * 4 s of that live-resync fired - the "disconnect,
                     * Buffering..., reconnect" cycle. */
                    mr_h264_set_input_annexb(&dec, pkt.is_annexb);
                    droppable = h264_video &&
                        mr_h264_is_droppable(&dec, pkt.data, pkt.len);
                    /* Wait for a first picture, so a restart below cannot
                     * leave the screen black until the next keyframe. */
                    if (adaptive_h264 && (playback_started || qcount)) {
                        int was_keyframes = g_adaptive.level == MR_ADAPTIVE_KEYFRAMES;
                        int pressure = playback_started &&
                            ((audio && audio_ms < AUDIO_RESCUE_ENTRY_MS) ||
                             (pkt.has_pts && (int64_t)packet_clock_us -
                                 ((int64_t)pkt.pts_us + container_pts_adjust_us) >
                                 500000));
                        if (mr_adaptive_update(&g_adaptive, &g_video_budget,
                                               (unsigned long)period_us, pressure,
                                               monotonic_us())) {
                            if (!apply_h264_speed(&dec, h264_speed,
                                                  want_time || live_diag))
                                break;
                            if (was_keyframes !=
                                    (g_adaptive.level == MR_ADAPTIVE_KEYFRAMES) &&
                                mr_h264_restart(&dec) != MR_OK)
                                break;
                            if (g_adaptive.level >= MR_ADAPTIVE_SMOOSH &&
                                audio && audio_dec && !early_audio.closed &&
                                !playback_started && !audio_early &&
                                (!audio_mono || !audio_low_rate)) {
                                uint32_t k, at = 0;
                                trace.audio = presenter.audio = control_audio = NULL;
                                audio_close(audio);
                                mr_audio_decoder_close(audio_dec);
                                audio_mono = audio_low_rate = 1;
                                audio = open_audio_output(ai, audio_out, 1, 1, &audio_dec);
                                if (!audio || !audio_dec) {
                                    printf("audio: could not reopen for Adaptive\n");
                                    break;
                                }
                                audio_set_volume(audio, control_volume);
                                trace.audio = presenter.audio = control_audio = audio;
                                for (k = 0; k < early_audio.count; k++) {
                                    mr_audio_decoder_feed(audio_dec, early_audio.data + at,
                                                          early_audio.length[k],
                                                          decoded_audio_sink, audio);
                                    at += early_audio.length[k];
                                }
                                early_audio_release();
                                audio_ms = audio_buffered_ms(audio);
                                printf("Adaptive: mono, low-rate sound (%u Hz)\n",
                                       mr_audio_decoder_rate(audio_dec));
                            }
                            smoosh_mode = g_adaptive.level == MR_ADAPTIVE_SMOOSH;
                            if (smoosh_mode) smoosh_last_decode_us = monotonic_us();
                        }
                    }
                    /* Before playback starts there is no lateness, but once
                     * one picture is ready the rest only delay the sound. */
                    smoosh_audio_drop = smoosh_mode && audio &&
                        (playback_started || qcount > 0) &&
                        mr_video_budget_drop(&g_video_budget, audio_ms,
                            audio_capacity_ms(audio),
                            smoosh_last_decode_us
                                ? monotonic_us() - smoosh_last_decode_us : 0);
                    smoosh_drop_req = smoosh_audio_drop ||
                        (smoosh_mode && playback_started && pkt.has_pts &&
                         (int64_t)packet_clock_us -
                            ((int64_t)pkt.pts_us + container_pts_adjust_us) >
                            (int64_t)period_us);
                    /* Lateness alone must not stop the picture: let one
                     * through each second if the sound can afford it. The
                     * budget above insists on one after a longer gap. */
                    if (smoosh_drop_req && !smoosh_audio_drop &&
                        smoosh_last_decode_us &&
                        monotonic_us() - smoosh_last_decode_us > MR_BUDGET_RUN_US)
                        smoosh_drop_req = 0;
                    mr_h264_set_drop_nonsync(&dec, smoosh_drop_req);
                    if (adaptive_h264) {
                        /* Leave reconstruction at Quality. Decoding fewer
                         * disposable pictures buys time for audio without
                         * changing the pixels of retained references. */
                        drop_disposable = !pkt.is_annexb && playback_started &&
                            (rescue_active || skip_reason_pts_late ||
                             skip_reason_queue_full ||
                             (audio && audio_ms < AUDIO_REFILL_WARNING_MS));
                        mr_h264_set_drop_disposable(&dec, drop_disposable);
                    }
                    /* MPEG-1/2 Auto: a B picture is never a reference, so
                     * skipping one costs nothing but that frame. Skip them
                     * while behind - the ones decoded late were dropped
                     * after a full decode anyway, or (All Frames) shown late
                     * while the audio starved - and decode them whenever
                     * playback keeps up. Fixed Fast mode skipped every B,
                     * which on an IBBP VCD shows a third of the frames even
                     * on a CPU that could manage more. */
                    if (mpeg2_speed == 2 && mpeg_video) {
                        int skip_b;
                        if (!playback_started)
                            mpeg2_auto_late = 0;
                        else if (pkt.has_pts)
                            mpeg2_auto_late = (int64_t)packet_clock_us -
                                ((int64_t)pkt.pts_us + container_pts_adjust_us) >
                                (int64_t)period_us;
                        skip_b = mpeg2_auto_late || skip_stale_output ||
                            (playback_started &&
                             (rescue_active ||
                              (audio && audio_ms < AUDIO_RESCUE_ENTRY_MS)));
                        mr_mpeg2_set_speed_mode(&dec, skip_b
                            ? MR_MPEG2_SPEED_FAST : MR_MPEG2_SPEED_QUALITY);
                    }
                    mr_h264_set_input_pts(&dec, pkt.has_pts, pkt.pts_us);
                    mr_mpeg2_set_input_pts(&dec, pkt.has_pts, pkt.pts_us);
                    mr_h264_set_input_annexb(&dec, pkt.is_annexb);
                    mr_decoder_set_input(&dec, pkt.has_pts, pkt.pts_us,
                                         pkt.is_annexb);
                    /* Decoder service hooks can present pictures whose
                     * pixels already belong to the queue. Keep those
                     * deadlines while one access unit is being decoded. */
                    display_before_decode = stats.display_us;
                    presenter.released = 1;
                    cost_from_us = a = monotonic_us();
                    decode_status = mr_decoder_decode(&dec, pkt.data, pkt.len);
                    decode_end = monotonic_us();
                    presenter.released = 0;
                    if (stats.display_us - display_before_decode <= decode_end - a)
                        a += stats.display_us - display_before_decode;
                    /* mr_h264_frame_timing()'s fields only ever feed the
                     * --time stats report below; when timing isn't enabled
                     * h264_decode() never populates them (they read back as
                     * zero), so fetching and accumulating them every frame
                     * is a wasted struct copy plus a dozen adds/compares for
                     * numbers nobody asked for. */
                    if (want_time) {
                        mr_h264_timing ht;
                        mr_h264_frame_timing(&dec, &ht);
                        stats.h264_input_us += ht.input_us;
                        stats.h264_core_us += ht.core_us;
                        stats.h264_output_us += ht.output_us;
                        if (ht.input_us > stats.h264_input_max_us)
                            stats.h264_input_max_us = ht.input_us;
                        if (ht.core_us > stats.h264_core_max_us)
                            stats.h264_core_max_us = ht.core_us;
                        if (ht.output_us > stats.h264_output_max_us)
                            stats.h264_output_max_us = ht.output_us;
                        stats.h264_mc_us += ht.mc_us;
                        stats.h264_deblock_us += ht.deblock_us;
                        stats.h264_recon_us += ht.recon_us;
                        stats.h264_intra_us += ht.intra_us;
                        if (ht.mc_us > stats.h264_mc_max_us)
                            stats.h264_mc_max_us = ht.mc_us;
                        if (ht.deblock_us > stats.h264_deblock_max_us)
                            stats.h264_deblock_max_us = ht.deblock_us;
                        if (ht.recon_us > stats.h264_recon_max_us)
                            stats.h264_recon_max_us = ht.recon_us;
                        if (ht.intra_us > stats.h264_intra_max_us)
                            stats.h264_intra_max_us = ht.intra_us;
                        stats.h264_bin_us += ht.bin_us;
                        stats.h264_bin_count += ht.bin_count;
                        stats.h264_coeff_us += ht.coeff_us;
                        stats.h264_coeff_count += ht.coeff_count;
                        stats.h264_mvpred_us += ht.mvpred_us;
                        stats.h264_mvpred_count += ht.mvpred_count;
                        stats.h264_mbinfo_us += ht.mbinfo_us;
                        stats.h264_mbinfo_count += ht.mbinfo_count;
                        stats.h264_mbparse_us += ht.mbparse_us;
                        stats.h264_mbparse_count += ht.mbparse_count;
                        stats.h264_intramb_us += ht.intramb_us;
                        stats.h264_intramb_count += ht.intramb_count;
                        stats.h264_terminate_us += ht.terminate_us;
                        stats.h264_terminate_count += ht.terminate_count;
                        stats.h264_mbtype_us += ht.mbtype_us;
                        stats.h264_mbtype_count += ht.mbtype_count;
                    }
                    if (decode_status == MR_ENOMEM) {
                        printf("h264-decode-oom: packet %lu len=%lu - "
                               "stopping playback\n",
                               (unsigned long)decoded_index,
                               (unsigned long)pkt.len);
                        display_set_status(disp, "H.264 decoder out of memory");
                        /* libavc marks IVD_MEM_ALLOC_FAILED fatal. Do not keep
                         * demuxing into a dead decoder: take mrplay's existing
                         * quit/cleanup path so RTG, Paula and decoder buffers are
                         * released immediately. */
                        quit = 1;
                        continue;
                    }
                    if (decode_status == MR_ERR) {
                        /* The decoder is gone (the VPU stopped answering,
                         * or libavc lost its display buffers): every later
                         * packet would fail the same way. */
                        printf("video decoder %s failed at packet %lu - "
                               "stopping playback\n", codec->name,
                               (unsigned long)decoded_index);
                        display_set_status(disp, "Video decoder failed");
                        quit = 1;
                        continue;
                    }
                    int picture_skipped = decode_status == MR_SKIPPED;
                    if (picture_skipped) {
                        /*
                         * Turbo deliberately omitted this source picture.
                         * No display frame is queued, but its media-time slot
                         * still existed. Advance the fallback timeline so the
                         * next surviving picture cannot inherit a compressed
                         * synthetic PTS and race ahead of audio.
                         *
                         * MR_EAGAIN is different: it is ordinary libavc
                         * reordering/no-output and consumes no extra fallback
                         * display interval here.
                         */
                        decoded_index++;
                        stats.dropped++;
                        if (drop_disposable) adaptive_skipped++;
                        if (smoosh_drop_req) smoosh_dropped++;
                        if (smoosh_audio_drop) smoosh_audio_dropped++;
                        /* The pictures after a dropped one are built on the
                         * wrong picture until the next keyframe: with
                         * --smoosh-clean, hold the last good one instead. */
                        if (smoosh_clean && smoosh_drop_req)
                            mr_h264_await_keyframe(&dec);
                    } else if (smoosh_mode) {
                        smoosh_last_decode_us = monotonic_us();
                    }
                    if (decode_status == MR_EFORMAT) {
                        printf("h264-decode-error: packet %lu len=%lu\n",
                               (unsigned long)decoded_index,
                               (unsigned long)pkt.len);
                    }
                    while (decode_status == MR_OK) {
                        if (h264_pipeline_diag_enabled && h264_pipeline_stage < 1) {
                            h264_pipeline_checkpoint_player("decoder-return",
                                                            qcount, playback_started);
                            h264_pipeline_stage = 1;
                        }
                        unsigned long decode_us = first_decoded_output
                            ? (unsigned long)(decode_end - a) : 0;
                        /* Same libgcc-call cost as video_frame_period_us()
                         * above, for the same reason - but this multiplies
                         * decoded_index in first and divides only once at
                         * the end (matching the original expression's own
                         * truncation order exactly), not decoded_index times
                         * a separately-rounded period_us, which would round
                         * twice instead of once and drift the synthetic PTS
                         * for large decoded_index. */
                        uint64_t synthetic_pts = vi->rate
                            ? (vi->rate < (1u << 24)
                                ? mr_u64_div_u24(
                                      mr_u64_mul_u32(
                                          mr_u64_mul_u32(decoded_index,
                                              vi->scale ? vi->scale : 1),
                                          1000000u),
                                      vi->rate)
                                : decoded_index *
                                  (uint64_t)(vi->scale ? vi->scale : 1) *
                                  1000000ULL / vi->rate)
                            : decoded_index * 83333ULL;
                        /* The packet's own, unless the decoder's pictures
                         * come out later than their packets and it says
                         * which (mr_frame.has_pts). */
                        uint64_t frame_pts_us = dec.frame.pts_us;
                        int frame_has_pts = dec.frame.has_pts;
                        uint64_t pts = synthetic_pts;
                        /* Libavc emits pictures in display order, which may
                         * differ from the current packet's decode order when
                         * B-frames are present.  Use the PTS mapped from the
                         * decoder's returned AU timestamp.  If that mapping is
                         * unavailable, synthetic output-order timing is safer
                         * than attaching the current packet's wrong PTS. */
                        if (codec == &mr_codec_h264)
                            frame_has_pts = mr_h264_output_pts(
                                &dec, &frame_pts_us);
                        else if (codec == &mr_codec_mpeg2)
                            frame_has_pts = mr_mpeg2_output_pts(
                                &dec, &frame_pts_us);
                        if (frame_has_pts) {
                            int discontinuity = have_container_pts &&
                                (frame_pts_us + period_us * 10 < last_container_pts_us ||
                                 frame_pts_us > last_container_pts_us + period_us * 10);
                            if (!have_container_pts || discontinuity) {
                                container_pts_adjust_us =
                                    (int64_t)synthetic_pts - (int64_t)frame_pts_us;
                                if (have_container_pts) stats.timing_rebases++;
                            }
                            pts = (uint64_t)((int64_t)frame_pts_us +
                                             container_pts_adjust_us);
                            last_container_pts_us = frame_pts_us;
                            have_container_pts = 1;
                        }
                        stats.video_decode_us += decode_us; stats.decoded++;
                        total_decode_us += decode_us;
                        if (decode_us > stats.video_decode_max_us)
                            stats.video_decode_max_us = decode_us;
                        {
                            int retain = !startup_refill ||
                                         qcount < video_cap ||
                                         rescue_active;
                            if (rescue_active) {
                                rescue_episode_video++;
                                stats.rescue_video_decoded++;
                            }
                            if (!retain) {
                                if (rescue_active) {
                                    rescue_episode_skipped++;
                                    stats.rescue_video_skipped++;
                                }
                                stats.dropped++;
                                goto drain_decoded_output;
                            }
                            /* skip_stale_output was decided before this
                             * packet went in, but a hardware decoder can
                             * hand over a burst of pictures for one packet:
                             * the queue is checked again for each, since one
                             * queued past video_cap overwrites the front
                             * slot. */
                            if (skip_stale_output || qcount >= video_cap) {
                                /* Queue full, or this frame already fell more
                                 * than a period behind wall-clock before it
                                 * was even decoded (see skip_stale_output's
                                 * declaration above) - either way emit_rgb()
                                 * never ran for it, so dec.frame still holds
                                 * whatever a previous frame last wrote there.
                                 * Must match mr_h264_set_skip_output()'s
                                 * condition exactly: copying that stale buffer
                                 * into the queue under this frame's own pts
                                 * would show a duplicated/frozen picture. When
                                 * it's specifically the full-queue case, every
                                 * queued frame is also closer to its deadline
                                 * than this freshly decoded one, which sits
                                 * furthest in the future, so keep them and
                                 * drop the newcomer - evicting the oldest
                                 * instead (the previous behaviour) left the
                                 * queue front permanently ahead of the audio
                                 * clock, so presentation stalled and never
                                 * recovered after a long stall. The packet was
                                 * still consumed, so audio rescue makes
                                 * progress regardless. */
                                if (rescue_active) {
                                    rescue_episode_skipped++;
                                    stats.rescue_video_skipped++;
                                }
                                if (micro_rescue.active)
                                    stats.micro_rescue_frames_skipped++;
                                if (skip_reason_queue_full ||
                                    qcount >= video_cap)
                                    stats.skip_queue_full++;
                                if (skip_reason_pts_late) stats.skip_pts_late++;
                                if (skip_reason_micro_rescue)
                                    stats.skip_micro_rescue++;
                                stats.dropped++;
                                goto drain_decoded_output;
                            }
                            queued_video *tail =
                                &vq[(qhead + qcount) % video_cap];
                            trace_phase(&trace, "frame-copy");
                            /* decoded_at_us only ever feeds the --time
                             * latency stat (both readers are want_time-
                             * gated) - skip the monotonic_us() call
                             * otherwise. The three specialised queue modes
                             * are mutually exclusive (see their declarations
                             * above). */
                            uint64_t decoded_at = want_time ? monotonic_us() : 0;
                            int copy_ok;
                            if (use_yuv_indexed_queue) {
                                /* Only the fused YUV420->chunky path gets its
                                 * own timing bucket: it is real per-frame work
                                 * (mr_yuv420_dither8(), or mr_yuv420_ham_
                                 * encode() on a HAM screen), not folded into
                                 * any existing stat, and is the next ASM
                                 * candidate - this is how its cost gets
                                 * measured. */
                                uint64_t yt0 = want_time ? monotonic_us() : 0;
                                copy_ok = queue_copy_yuv_indexed(
                                    tail, &dec.frame, pts, decoded_at,
                                    yuv_dst_w, yuv_dst_h, yuv_vscale,
                                    indexed_depth, yuv_ham);
                                if (want_time) {
                                    unsigned long us =
                                        (unsigned long)(monotonic_us() - yt0);
                                    stats.yuv_indexed_us += us;
                                    stats.yuv_indexed_frames++;
                                    if (us > stats.yuv_indexed_max_us)
                                        stats.yuv_indexed_max_us = us;
                                }
                            } else if (use_cinepak_indexed_queue ||
                                       use_msvideo1_indexed_queue)
                                copy_ok = queue_copy(tail, &dec.frame, pts,
                                                     decoded_at);
                            else if (use_indexed_queue)
                                copy_ok = queue_copy_indexed(tail, &dec.frame,
                                                             pts, decoded_at,
                                                             indexed_depth);
                            else if (use_yuv422_queue) {
                                uint64_t yo0 = want_time ? monotonic_us() : 0;
                                copy_ok = queue_copy_yuv422(
                                    tail, &dec.frame, pts, decoded_at,
                                    audio ? service_audio_for_display : NULL,
                                    &trace);
                                if (want_time) {
                                    unsigned long us =
                                        (unsigned long)(monotonic_us() - yo0);
                                    stats.yuv_overlay_us += us;
                                    stats.yuv_overlay_frames++;
                                    if (us > stats.yuv_overlay_max_us)
                                        stats.yuv_overlay_max_us = us;
                                }
                            }
                            else if (use_yuv_rgb_queue) {
                                uint64_t yr0 = want_time ? monotonic_us() : 0;
                                copy_ok = queue_copy_yuv_rgb24(
                                    tail, &dec.frame, pts, decoded_at,
                                    use_yuv_565_queue ? QUEUE_RGB565 :
                                    use_yuv_bgr_queue ? QUEUE_BGR24 :
                                                        QUEUE_RGB24,
                                    rtg_half_active,
                                    audio ? service_audio_for_display : NULL,
                                    &trace);
                                if (want_time) {
                                    unsigned long us =
                                        (unsigned long)(monotonic_us() - yr0);
                                    stats.yuv_rgb_us += us;
                                    stats.yuv_rgb_frames++;
                                    if (us > stats.yuv_rgb_max_us)
                                        stats.yuv_rgb_max_us = us;
                                }
                            }
                            else
                                copy_ok = queue_copy(tail, &dec.frame, pts,
                                                     decoded_at);
                            if (!copy_ok) {
                                /* Out of RAM for another RGB slot (a backstop -
                                 * the queue is sized to fit; see main). Never
                                 * quit: drop this frame exactly as a full queue
                                 * would and keep recycling the slots we own. The
                                 * cap is the ring modulus so it must not change;
                                 * the slot simply stays empty and is retried.
                                 * Log once so hardware tests can confirm whether
                                 * a grey window is caused by this OOM path. */
                                if (!oom_warned) {
                                    printf("warning: queue_copy OOM - "
                                           "frame %ux%u dropped; "
                                           "further OOM drops will be silent\n",
                                           dec.frame.width, dec.frame.height);
                                    oom_warned = 1;
                                }
                                stats.dropped++;
                                goto drain_decoded_output;
                            }
                            qcount++;
                            stats.queued++;
                            /* Filling the audio buffer can take many more
                             * pictures, which is a long black screen when
                             * each needs seconds to decode. Show the first
                             * one now. It stays queued for its own time. */
                            if (!playback_started && !opening_picture_shown) {
                                opening_picture_shown = 1;
                                presenter.presenting = 1;
                                show_queued_picture(&presenter, tail);
                                presenter.presenting = 0;
                                player_status(MR_PLAYER_STATE_OPENING, codec->name,
                                              "First picture ready; buffering sound...");
                            }
                            if (h264_pipeline_diag_enabled && h264_pipeline_stage < 2) {
                                h264_pipeline_checkpoint_player("queue-copy",
                                                                qcount, playback_started);
                                h264_pipeline_stage = 2;
                            }
                            if (rescue_active) {
                                rescue_episode_queued++;
                                stats.rescue_video_queued++;
                                rescue_newest_retained_pts_us = pts;
                            }
                        }
drain_decoded_output:
                        /* A hardware decoder hands its pictures over in
                         * bursts, a whole copy each: show the one that is due
                         * between them rather than after the burst. */
                        if (playback_started && mr_codec_is_hw(codec)) {
                            int released = presenter.released;
                            presenter.released = 1;
                            present_service_frame(&presenter);
                            presenter.released = released;
                        }
                        decoded_index++;
                        first_decoded_output = 0;
                        decode_status = mr_decoder_drain(&dec);
                    }
                    if (h264_video && !picture_skipped)
                        mr_video_budget_note(&g_video_budget, !droppable,
                            (unsigned long)(monotonic_us() - cost_from_us) +
                            g_show_us);
                }
                if (want_time && ready_before && due_before < 0) {
                    uint64_t refill_elapsed = monotonic_us() - refill_started;
                    if (refill_elapsed > (uint64_t)(-due_before))
                        stats.refill_delayed_ready_us +=
                            refill_elapsed - (uint64_t)(-due_before);
                }
                /* The audio FIFO is about to overflow before startup_depth
                 * pictures exist: in Turbo+ the next picture is the next
                 * keyframe, often seconds away. Waiting would drop audio
                 * (heard as the opening seconds skipping), so start with
                 * the pictures there are, or with audio alone if there
                 * are none yet. */
                int fifo_full = audio && !playback_started &&
                    audio_buffered_ms(audio) + AUDIO_FIFO_HEADROOM_MS >=
                        audio_capacity_ms(audio);
                if (!playback_started &&
                    (qcount >= startup_depth || input_eof ||
                     (qcount > 0 && (fifo_full || audio_early))) &&
                    (!audio || audio_early || fifo_full ||
                     audio_buffered_ms(audio) >= AUDIO_STARTUP_TARGET_MS ||
                     input_eof)) {
                    playback_started = qcount > 0;
                    if (playback_started && audio_early) {
                        /* Paula is already playing: the audio clock is
                         * the timeline, so anchor the wall clock to it
                         * and let the first picture wait for its pts. */
                        uint64_t amc;
                        live_diag_report(&trace, "started");
                        /* The first decoded picture was anchored to
                         * pts 0 (or the seek target), but it really lies
                         * after the first audio sample by the difference
                         * in their container timestamps. Move the video
                         * timeline by that much so the picture shows in
                         * step with the audio already playing. */
                        if (have_first_audio_pts && have_container_pts) {
                            int64_t frame_container =
                                (int64_t)vq[qhead].pts_us -
                                container_pts_adjust_us;
                            int64_t true_pts =
                                (int64_t)audio_early_t0_us +
                                frame_container -
                                (int64_t)first_audio_pts_us;
                            int64_t delta;
                            int k;
                            if (true_pts < 0) true_pts = 0;
                            delta = true_pts - (int64_t)vq[qhead].pts_us;
                            container_pts_adjust_us += delta;
                            for (k = 0; k < qcount; k++) {
                                queued_video *qv =
                                    &vq[(qhead + k) % video_cap];
                                qv->pts_us = (uint64_t)
                                    ((int64_t)qv->pts_us + delta);
                            }
                        }
                        now = monotonic_us();
                        amc = current_media_clock_us(&mc, 1,
                                                     audio_starved(audio),
                                                     audio_elapsed_us(audio),
                                                     want_time && !benchmark);
                        mono_base_us = now - amc;
                        display_set_status(disp, NULL);
                        if (want_time && !benchmark)
                            printf("startup: first picture pts=%lu ms joins "
                                   "audio at %lu ms\n",
                                   (unsigned long)(vq[qhead].pts_us / 1000),
                                   (unsigned long)(amc / 1000));
                    } else if (playback_started) {
                        live_diag_report(&trace, "started");
                        now = monotonic_us();
                        mono_base_us = now - vq[qhead].pts_us;
                        /* Rebase the audio-derived media clock to the same
                         * front-of-queue pts mono_base_us just used, not a
                         * hardcoded 0. This "playback just (re)started"
                         * priming runs after a real session start, a loop
                         * restart, live-reconnect, AND a seek (which reuses
                         * playback_started = 0 on purpose to let this same
                         * logic re-derive timing) - the first three really
                         * do begin at media time 0, where vq[qhead].pts_us
                         * is already ~0 too, so this is a no-op for them.
                         * A seek does not: rebasing to 0 here silently
                         * overwrote the seek's own correct
                         * media_clock_rebase(..., out_us) the moment the
                         * queue refilled past startup_depth, leaving the
                         * audio clock thinking playback was at ~0 while
                         * mono_base_us (and every video frame's real pts)
                         * correctly read the seeked-to position - a
                         * permanent split between the two clocks that Audio,
                         * as the master clock, never recovers from: the
                         * video looked frozen (perpetually "not due yet")
                         * while audio kept playing normally. */
                        if (audio)
                            media_clock_rebase(&mc, audio_elapsed_us(audio),
                                               vq[qhead].pts_us);
                        if (audio) audio_set_running(audio, 1);
                        display_set_status(disp, NULL);  /* clear Buffering... */
                        if (h264_pipeline_diag_enabled && h264_pipeline_stage < 3) {
                            h264_pipeline_checkpoint_player("playback-start",
                                                            qcount, playback_started);
                            h264_pipeline_stage = 3;
                        }
                    }
                }
                /* No picture at all yet and the FIFO is full: play the audio
                 * now. The media clock was already set up for this start
                 * position (zeroed at session start, rebased by every reset
                 * path), so it simply runs from Paula; reads stay gated by
                 * the FIFO headroom check above, and the first picture joins
                 * this clock in the branch above when it arrives. */
                if (!playback_started && !audio_early && fifo_full) {
                    audio_early = 1;
                    audio_early_t0_us = media_clock_rescue_estimate(
                        &mc, audio_elapsed_us(audio));
                    audio_set_running(audio, 1);
                    if (want_time && !benchmark)
                        printf("startup: audio FIFO full (%lu ms) before the "
                               "first picture; starting audio first\n",
                               audio_buffered_ms(audio));
                }
                continue;
            }
        }

        if (audio && audio_buffered_ms(audio) < AUDIO_REFILL_WARNING_MS &&
            !input_eof && qcount < target_depth) {
            /* Do not burn a 20 ms DOS tick while audio is in refill mode. */
            continue;
        } else if (qcount && playback_started) {
            uint64_t wait_us = late_us < -(int64_t)PRESENTATION_GUARD_US
                ? (uint64_t)(-late_us) - PRESENTATION_GUARD_US : 0;
            if (wait_us > 20000) wait_us = 20000;
            paced_sleep(wait_us, &trace, &stats);
        } else {
            if (player_defer_event(disp)) quit = 1;
            {
                uint64_t delay_begin = monotonic_us();
                Delay(1);
                trace.delay_ticks = 1;
                trace.sleep_actual_us = monotonic_us() - delay_begin;
            }
        }
    }
    live_diag_report(&trace, quit ? "stop: quit" : "stop: loop-exit");
    }
    /* `presenter` lived in the scheduler block just closed; the display service
     * hook is still installed and fires during the teardown flush's blits, so
     * drop the now-dangling pointer before any of that can dereference it. */
    benchmark_finished_us = monotonic_us();
    benchmark_user_stop = quit;
    trace.presenter = NULL;
    /* The HLS wait and HTTP service hooks hold &trace too; the teardown flush no
     * longer reads the demux, so retire them here before the scheduler locals
     * die. */
    mr_hls_set_wait(NULL, NULL);
    mr_http_set_service(NULL, NULL);
    hls_fetch_set_service(NULL, NULL);

    /* This drain loop calls display_show_rgb() directly on dec.frame.data,
     * bypassing the queue (and so bypassing queue_copy_yuv_indexed() and
     * queue_copy_yuv_rgb24()) - h264_flush() runs frames through the same
     * emit_rgb() the normal decode path does, so with yuv_output still
     * enabled dec.frame would be MR_PIX_YUV420P and dec.frame.data would
     * be the Y plane alone, which display_show_rgb() would misread as
     * RGB24. Only ever drains the last frame or two at EOF, so falling
     * back to the ordinary (always-correct) RGB24 conversion here costs
     * nothing worth avoiding. */
    if (use_yuv_indexed_queue || use_yuv422_queue || use_yuv_rgb_queue)
        mr_h264_set_yuv_output(&dec, 0);
    /* MPEG-1/2 is not switched the same way: mr_mpeg2_set_yuv_output() drops
     * pictures already decoded and waiting, and at EOF one of those can be
     * the next-to-last frame. Its drained pictures stay YUV420P and are
     * converted to RGB24 below instead. Showing them as they were drew the
     * Y plane as RGB24 - three grey copies of the last picture side by side
     * at the end of almost every MPEG-1 clip on AGA. */
    {
    unsigned char *drain_rgb = NULL;
    size_t drain_rgb_cap = 0;

    /* MPEG-4 B-frame/display reordering holds the final anchor until EOF.
     * Drain it through the same pacing and display path so the player does not
     * silently finish one frame short (e.g. 129/130 on legacy OpenDivX). */
    while (!quit) {
        uint64_t a = monotonic_us();
        mr_status ds = mr_decoder_flush(&dec);
        const unsigned char *show_data;
        int show_stride, show_fmt;
        total_decode_us += monotonic_us() - a;
        if (ds != MR_OK) break;
        show_fmt = dec.frame.fmt;
        show_data = dec.frame.data;
        show_stride = dec.frame.stride;
        if (dec.frame.fmt == MR_PIX_YUV420P) {
            size_t need = (size_t)dec.frame.width * 3u *
                          (size_t)dec.frame.height;
            if (need > drain_rgb_cap) {
                unsigned char *grown = (unsigned char *)realloc(drain_rgb,
                                                                 need);
                if (!grown) break;
                drain_rgb = grown;
                drain_rgb_cap = need;
            }
            mr_yuv420_to_rgb24(drain_rgb, dec.frame.width * 3,
                               dec.frame.data, dec.frame.stride,
                               dec.frame.u_data, dec.frame.u_stride,
                               dec.frame.v_data, dec.frame.v_stride,
                               dec.frame.width, dec.frame.height,
                               NULL, NULL);
            show_data = drain_rgb;
            show_stride = dec.frame.width * 3;
            show_fmt = MR_PIX_RGB24;
        } else if (dec.frame.fmt == MR_PIX_INDEX8) {
            break;          /* nothing else is ever held back for the drain */
        }

        if (audio) {
            /* Target audio raw time for frame N: invert the signed offset.
             * audio_raw = media_target - audio_to_media_offset_us */
            int64_t flush_media_us = (int64_t)frames * (int64_t)(period * 1000UL);
            int64_t flush_audio_us = flush_media_us - mc.audio_to_media_offset_us;
            unsigned long target = (unsigned long)(s64_to_us(flush_audio_us) / 1000ULL);
            while (audio_elapsed_ms(audio) < target &&
                   !audio_starved(audio)) {
                int ev = player_event(disp);
                if (ev == MR_EV_QUIT) { quit = 1; break; }
                audio_service(audio);
                Delay(1);
            }
        } else {
            int ev = player_event(disp);
            if (ev == MR_EV_QUIT) quit = 1;
            Delay(ticks);
        }
        if (quit) break;

        /* total_display_us only ever feeds the --time "timing/N frames:"
         * summary below - skip both monotonic_us() calls otherwise. */
        if (want_time) a = monotonic_us();
        /* RGB24, or a converting decoder's rows (display_show_native()
         * takes either). */
        display_show_native(disp, show_fmt, show_data, dec.frame.width,
                            dec.frame.height, show_stride,
                            dec.frame.dirty_y0, dec.frame.dirty_y1);
        player_first_frame_presented(disp, -1);
        if (want_time) total_display_us += monotonic_us() - a;
        frames++;
    }
    free(drain_rgb);
    }
    }
    /* Let any queued audio drain (bounded, so a wedged clock can't loop). */
    if (audio && !quit) {
        int guard = 0;
        while (!audio_starved(audio) && guard++ < 4000) {
            if (player_event(disp) == MR_EV_QUIT) {
                quit = 1;
                break;
            }
            audio_service(audio);
            Delay(1);
        }
    }
    if (audio) audio_set_running(audio, 0);

    if (benchmark) {
        uint64_t elapsed_us = benchmark_finished_us - benchmark_started_us;
        unsigned long elapsed_ms = (unsigned long)(elapsed_us / 1000);
        unsigned long decoded_fps = rate_hundredths(stats.decoded, elapsed_us);
        unsigned long presented_fps = rate_hundredths(stats.presented, elapsed_us);
        mr_audio_diagnostics audio_diag;

        audio_diagnostics(audio, &audio_diag);
        printf("benchmark: elapsed=%lu ms decoded=%u presented=%u dropped=%u "
               "drain-frames=%u stopped=%s\n", elapsed_ms, stats.decoded,
               stats.presented, stats.dropped,
               frames > (int)stats.presented ? (unsigned)(frames - stats.presented) : 0U,
               benchmark_user_stop ? "user" : "eof");
        printf("benchmark totals: video-decode=%lu ms audio-decode=%lu ms "
               "yuv-indexed=%lu ms/%u frames yuv-rgb=%lu ms/%u frames "
               "display=%lu ms/%u frames\n",
               (unsigned long)(stats.video_decode_us / 1000),
               (unsigned long)(stats.audio_decode_us / 1000),
               (unsigned long)(stats.yuv_indexed_us / 1000), stats.yuv_indexed_frames,
               (unsigned long)(stats.yuv_rgb_us / 1000), stats.yuv_rgb_frames,
               (unsigned long)(stats.display_us / 1000), stats.presented);
        printf("benchmark per-operation: decode=%lu us conversion=%lu us "
               "display=%lu us core=%lu us\n",
               stats.decoded ? (unsigned long)(stats.video_decode_us / stats.decoded) : 0UL,
               stats.yuv_indexed_frames ? (unsigned long)(stats.yuv_indexed_us / stats.yuv_indexed_frames) :
               stats.yuv_rgb_frames ? (unsigned long)(stats.yuv_rgb_us / stats.yuv_rgb_frames) : 0UL,
               stats.presented ? (unsigned long)(stats.display_us / stats.presented) : 0UL,
               stats.decoded ? (unsigned long)(stats.h264_core_us / stats.decoded) : 0UL);
        printf("benchmark rates: decoded=%lu.%02lu fps presented=%lu.%02lu fps\n",
               decoded_fps / 100, decoded_fps % 100,
               presented_fps / 100, presented_fps % 100);
        printf("benchmark cadence: max-picture-gap=%lu us\n",
               (unsigned long)benchmark_present_gap_us);
        if (benchmark_timed_pictures)
            printf("benchmark timeline: first-video=%lu ms last-video=%lu ms "
                   "timed-pictures=%lu\n",
                   (unsigned long)(benchmark_first_pts_us / 1000),
                   (unsigned long)(benchmark_last_pts_us / 1000),
                   benchmark_timed_pictures);
        {
            mr_http_timing ht;
            mr_http_timing_get(&ht);
            if (ht.connects)
                printf("benchmark network: fetches=%lu total=%lu ms max=%lu ms "
                       "connects=%lu kept=%lu tcp=%lu ms tls=%lu ms/%lu "
                       "headers=%lu ms body=%lu ms\n", ht.fetches, ht.fetch_ms,
                       ht.max_fetch_ms, ht.connects, ht.kept, ht.tcp_ms,
                       ht.tls_ms, ht.tls_handshakes, ht.header_ms, ht.body_ms);
        }
        if (chat_draws)
            printf("benchmark chat: draws=%lu total=%lu ms\n", chat_draws,
                   (unsigned long)(chat_draw_us / 1000));
        if (benchmark_subtitle_calls)
            printf("benchmark subtitles: calls=%lu total=%lu us max=%lu us\n",
                   benchmark_subtitle_calls, (unsigned long)benchmark_subtitle_us,
                   (unsigned long)benchmark_subtitle_max_us);
        if (!benchmark_first_picture_begin_us)
            printf("benchmark startup: first-picture=%lu ms\n",
                   (unsigned long)(benchmark_first_picture_us / 1000));
        if (audio)
            printf("benchmark audio: hardware-starvations=%lu fifo-dropped-samples=%lu silent=%lu ms longest=%lu ms\n",
                   audio_diag.hardware_starvations, audio_diag.fifo_dropped_samples,
                   audio_diag.silent_ms, audio_diag.longest_silent_ms);
        if (benchmark_pcm_sink_us)
            printf("benchmark PCM sink: total=%lu ms frames=%lu played=%lu ms\n",
                   (unsigned long)(benchmark_pcm_sink_us / 1000),
                   benchmark_pcm_frames,
                   (unsigned long)(audio_elapsed_us(audio) / 1000));
        if (benchmark_completed_seeks || benchmark_seek_begin_us)
            printf("benchmark seek: completed=%u max-to-picture=%lu ms pending=%u\n",
                   benchmark_completed_seeks,
                   (unsigned long)(benchmark_max_seek_us / 1000),
                   benchmark_seek_begin_us ? 1U : 0U);
        if (h264_speed == H264_ADAPTIVE)
            printf("benchmark adaptive: disposable-skipped=%lu\n",
                   adaptive_skipped);
    }
    if (want_time && frames > 0) {
        unsigned long enc_ms = 0, blit_ms = 0;
        display_aga_timing(&enc_ms, &blit_ms);
        printf("timing/%d frames: decode=%lu ms, display=%lu ms"
               " (encode=%lu ms, blit=%lu ms)\n", frames,
               (unsigned long)(total_decode_us  / 1000),
               (unsigned long)(total_display_us / 1000),
               enc_ms, blit_ms);
        print_http_conn_trace();
        if (smoosh_mode)
            printf("smoosh: %lu P/B access units dropped before decode "
                   "(%lu of them to protect audio)\n",
                   smoosh_dropped, smoosh_audio_dropped);
        if (display_aga_kalms_timing(&blit_ms))
            printf("Kalms conversion: %lu ms\n", blit_ms);
    }

    if (subtitles) display_show_subtitle(disp, NULL);
    if (resume_ready) {
        if (!quit && input_eof) mr_resume_clear(&resume);
        else if (position_status_last_pts_us > 1000000)
            mr_resume_save(&resume, (uint64_t)position_status_last_pts_us);
    }
    if (!quit && !auto_close_eof) {
        printf("played %d frames - press ESC or close the window to exit\n",
               frames);
        while (player_event(disp) != MR_EV_QUIT) {
            if (audio) audio_service(audio);
            Delay(2);
        }
    }

    shutdown_checkpoint(want_time, "begin");
    {
        /* A stream the server stopped serving is not "ended": say why
         * (YouTube cuts some videos off after about a minute). */
        const char *why = !quit ? mr_demux_failure(dx) : NULL;
        if (why) {
            printf("%s\n", why);
            /* This visitor ID gets every video cut off: take a new one next
             * time. */
            if (*mr_youtube_last_visitor() && strstr(why, "403"))
                mr_visitor_forget();
            player_status(MR_PLAYER_STATE_ERROR, codec->name, why);
        } else {
            player_status(MR_PLAYER_STATE_ENDED, codec->name, "stream ended");
        }
    }
    shutdown_checkpoint(want_time, "free video queue");
    { int qi; for (qi = 0; qi < VIDEO_QUEUE_CAP; qi++) free(vq[qi].rgb); }
    shutdown_checkpoint(want_time, "close audio decoder");
    if (audio_dec) mr_audio_decoder_close(audio_dec);
    control_audio = NULL;
    shutdown_checkpoint(want_time, "close audio output");
    if (audio) audio_close(audio);
    shutdown_checkpoint(want_time, "close display/P96 overlay");
    chat_rows = 0;
    display_close(disp);
    shutdown_checkpoint(want_time, "close video decoder");
    mr_decoder_close(&dec);
    shutdown_checkpoint(want_time, "close demux/HLS source");
    mr_demux_close(dx);
    free(buf);
    shutdown_checkpoint(want_time, "join HLS worker and close network");
    {
        int rc = mrplay_exit(0);
        shutdown_checkpoint(want_time, "complete");
        return rc;
    }
}
