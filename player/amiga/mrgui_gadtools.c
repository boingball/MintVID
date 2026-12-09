/* MintVID-GT: OS 3.0 GadTools controller for the shared mrplay engine. */
#include "../core/mr_play_options.h"
#include "mr_twitch_gui.h"
#include "../iptv/mr_iptv.h"
#include "mr_akiko.h"
#include "mr_ahi.h"
#include "mr_videocore.h"
#include "mr_gui_menu.h"
#include "mr_last_dir.h"
#include "mr_master_options.h"
#include "mr_player_status.h"
#include "mr_playlist.h"
#include "mr_saved_options.h"

MINTVID_DECLARE_VERSION(mintvid_gt_version_tag, "MintVID-GT");

#include <cybergraphx/cybergraphics.h>
#include <devices/timer.h>
#include <dos/dos.h>
#include <dos/dostags.h>
#include <graphics/displayinfo.h>
#include <graphics/gfxbase.h>
#include <graphics/text.h>
#include <intuition/intuition.h>
#include <libraries/asl.h>
#include <libraries/gadtools.h>
#include <proto/asl.h>
#include <proto/cybergraphics.h>
#include <proto/dos.h>
#include <proto/exec.h>
#include <proto/gadtools.h>
#include <proto/graphics.h>
#include <proto/intuition.h>
#include <stdio.h>
#include <string.h>

#define MRPLAY_STACK_SIZE 320000UL
/* Keep the OS3 GadTools controller inside a standard 640-pixel A1200
 * Workbench.  The long display cycle still gets enough room for the RTG
 * label, while related controls are grouped across two option rows. */
#define WIN_W 632
#define WIN_H 204

#if defined(__GNUC__)
static const char mrgui_gt_stack_cookie[] __attribute__((used))="$STACK:131072";
#endif

struct IntuitionBase *IntuitionBase;
struct GfxBase *GfxBase;
struct Library *AslBase;
struct Library *CyberGfxBase;
extern struct Library *GadToolsBase;

enum {
    G_FILE = 1, G_BROWSE, G_MODE, G_C2P, G_H264, G_LACE, G_SCALE,
    G_AUDIO_RATE, G_FAST_BUFFER, G_NO_AUDIO, G_MONO_AUDIO, G_VIDEO_MODE,
    G_PLAY, G_PAUSE, G_STOP, G_FAST, G_IPTV, G_YOUTUBE, G_VOLUME, G_INFO,
    G_PLAYLIST, G_SKIP_AFTER, G_AUDIO_OUT, G_VIDEOCORE, G_TWITCH, G_SMOOSH
};

typedef struct gt_app {
    struct Screen *screen;
    struct Window *window;
    APTR visual;
    struct Gadget *gadgets;
    struct Gadget *file, *mode, *c2p, *h264, *lace, *scale, *info;
    struct Gadget *audio_rate, *fast_buffer, *no_audio, *mono_audio;
    struct Gadget *video_mode, *volume, *skip_after, *smoosh;
    /* "VideoCore decoding": only when videocodec.library opens. */
    struct Gadget *videocore;
    /* Audio output cycle: only when ahi.device opens (NULL otherwise, and
     * Paula plays). Row i plays to audio_outs[i]. */
    struct Gadget *audio_out;
    mr_audio_output audio_outs[1 + MR_AUDIO_OUT_AHI_UNITS];
    STRPTR audio_out_labels[2 + MR_AUDIO_OUT_AHI_UNITS];
    char audio_out_text[1 + MR_AUDIO_OUT_AHI_UNITS][24];
    unsigned audio_out_count;
    struct Gadget *iptv;
    /* Scale row after the last update_mode_controls(): tells a forward
     * click on the cycle gadget from a backward (shift) one. */
    ULONG scale_prev;
    struct Window *plWin;
    struct Gadget *plGadgets, *plGadContext, *plGadList;
    APTR plVisual;
    struct List plList;
    struct Node plNodes[MR_PLAYLIST_MAX];
    mr_playlist playlist;
    /* iptvgui-GT's own process exists (LoadSeg()/CreateNewProcTags() has
     * returned) long before its window is actually open - it still has to
     * load/refresh its channel cache first. Polled on the same timer tick
     * as poll_status() below; see start_iptv_launch()/poll_iptv_launch(). */
    int iptv_launch_pending;
    ULONG iptv_launch_ticks;
    struct FileRequester *requester;
    mr_master_options_port *master;
    mr_gui_menu menu;
    mr_display_mode modes[20];
    STRPTR mode_labels[21];
    unsigned mode_count;
    mr_c2p_mode c2p_modes[8];
    STRPTR c2p_labels[9];
    unsigned c2p_count;
    char path[512];
    struct MsgPort *timer_port;
    struct timerequest *timer_io;
    int timer_open, timer_running;
    ULONG status_seq;
    int status_live;
    int external_launch_pending;
    unsigned external_launch_ticks;
} gt_app;

/* "VQ" (Video Quality), not "H.264" - see mrgui.c's own h264_label comment:
 * still H.264's own speed dial internally (h264_performance/G_H264/
 * MR_H264_PERF_*, unrenamed), now also driving DV's mr_dv_set_speed_mode()
 * generically via mr_video_quality_prefers_fast() (core/mr_play_options.c).
 * Every label here is no longer than its "H.264: " predecessor, so the
 * existing 144px gadget width (add_gadget() below) needs no resize. */
static STRPTR h264_labels[] = {(STRPTR)"VQ: Auto", (STRPTR)"VQ: Quality",
                              (STRPTR)"VQ: Balanced", (STRPTR)"VQ: Fast",
                              (STRPTR)"VQ: Turbo", (STRPTR)"VQ: Turbo+",
                              (STRPTR)"VQ: Smoosh", (STRPTR)"VQ: Adaptive", NULL};
/* Fixed, unlike mode_labels/c2p_labels - no value-array indirection needed:
 * read_options()/update_mode_controls() both hard-code 0=None, 1=2x,
 * 2=Copper 2x to match this exact order. GadTools cycle gadgets don't
 * support swapping their label list at runtime, unlike mrgui.c's ReAction
 * Chooser, so unlike that file this can't remove "Copper 2x" from the list
 * when it wouldn't do anything - update_mode_controls() instead snaps the
 * active index back to 1 (2x) when the current c2p/mode doesn't qualify,
 * the same GTCY_Active correction it already does for the c2p cycle. */
static STRPTR scale_labels[] = {(STRPTR)"Scale: None", (STRPTR)"Scale: 2x",
                               (STRPTR)"Scale: Copper 2x", NULL};
/* Rows match MR_SMOOSH_* (mr_play_options.h). */
static STRPTR smoosh_labels[] = {(STRPTR)"Smoosh: Smear", (STRPTR)"Smoosh: Clean",
                                 (STRPTR)"Smoosh: Deblock", NULL};
static STRPTR audio_rate_labels[] = {(STRPTR)"Audio: Normal",
                                    (STRPTR)"Audio: Low", NULL};
/* Fixed, like scale_labels above: 0=All Frames (throughput on, the default -
 * never skip a decoded frame purely for falling behind the playback clock,
 * see mr_play_options.h's own throughput field), 1=Skip Frames (restores
 * that lateness check). read_options() hard-codes this exact order. Audio
 * only is the Display cycle's "No Video" row. See
 * CLAUDE.md's "Live HLS playback stall notes" for the real-hardware
 * regression All Frames fixes. */
static STRPTR video_labels[] = {(STRPTR)"Video: All Frames",
                               (STRPTR)"Video: Skip Frames", NULL};
/* "Skip after": how far a "Video: Skip Frames" session may fall behind
 * before it starts skipping (--skip-trigger=). Row i is skip_after_ms[i];
 * 0.7s (row 2) is mrplay's long-standing default. Only meaningful with
 * Skip Frames, so update_skip_after() greys it out otherwise. */
static STRPTR skip_after_labels[] = {(STRPTR)"Skip after: 0.2s",
                                    (STRPTR)"Skip after: 0.5s",
                                    (STRPTR)"Skip after: 0.7s",
                                    (STRPTR)"Skip after: 1.0s",
                                    (STRPTR)"Skip after: 1.5s",
                                    (STRPTR)"Skip after: 2.0s", NULL};
static const unsigned skip_after_ms[] = {200, 500, 700, 1000, 1500, 2000};
#define SKIP_AFTER_ROWS (sizeof skip_after_ms / sizeof skip_after_ms[0])

static ULONG skip_after_row(unsigned ms)
{
    ULONG i, best = 2;
    unsigned best_diff = ~0u;
    for (i = 0; i < SKIP_AFTER_ROWS; i++) {
        unsigned diff = ms > skip_after_ms[i] ? ms - skip_after_ms[i]
                                              : skip_after_ms[i] - ms;
        if (diff < best_diff) { best_diff = diff; best = i; }
    }
    return best;
}

static STRPTR fast_buffer_labels[] = {(STRPTR)"Fast buffer: Auto",
                                     (STRPTR)"Fast buffer: Off",
                                     (STRPTR)"Fast buffer: 4 MB",
                                     (STRPTR)"Fast buffer: 8 MB",
                                     (STRPTR)"Fast buffer: 16 MB",
                                     (STRPTR)"Fast buffer: 32 MB",
                                     (STRPTR)"Fast buffer: 64 MB", NULL};
static const struct TextAttr topaz = {(STRPTR)"topaz.font", 8, 0, 0};

static int aga(void)
{
    return GfxBase && (GfxBase->ChipRevBits0 & GFXF_AA_LISA) != 0;
}

static int ecs(void)
{
    return GfxBase && (GfxBase->ChipRevBits0 & GFXF_HR_DENISE) != 0;
}

static void add_c2p_mode(gt_app *app, STRPTR label, mr_c2p_mode value)
{
    if (app->c2p_count >= sizeof app->c2p_modes / sizeof app->c2p_modes[0])
        return;
    app->c2p_labels[app->c2p_count] = label;
    app->c2p_modes[app->c2p_count++] = value;
    app->c2p_labels[app->c2p_count] = NULL;
}

static ULONG c2p_row(const gt_app *app, mr_c2p_mode value)
{
    unsigned i;
    for (i = 0; i < app->c2p_count; i++)
        if (app->c2p_modes[i] == value)
            return (ULONG)i;
    return 0;
}

/* Unlike c2p_row(), returns -1 rather than a fallback row: a saved display
 * mode from a previous, differently-equipped session (e.g. RTG on that
 * launch, plain AGA on this one) should leave the caller's own
 * hardware-detected default alone, not force row 0. */
static int mode_row(const gt_app *app, mr_display_mode value)
{
    unsigned i;
    /* The separate Paula PiStorm entry is gone: every PiStorm display
     * plays through Paula now. */
    if (value == MR_DISPLAY_PISTORM_PAULA) value = MR_DISPLAY_PISTORM;
    for (i = 0; i < app->mode_count; i++)
        if (app->modes[i] == value)
            return (int)i;
    return -1;
}

static int screen_is_rtg(struct Screen *screen)
{
    ULONG id;
    if (!screen || !CyberGfxBase)
        return 0;
    id = GetVPModeID(&screen->ViewPort);
    return id != (ULONG)INVALID_ID && IsCyberModeID(id);
}

static void set_info(gt_app *app, const char *text)
{
    if (app->window && app->info)
        GT_SetGadgetAttrs(app->info, app->window, NULL,
                         GTTX_Text, (ULONG)(text ? text : ""), TAG_DONE);
    if (app->window && app->info)
        RefreshGList(app->info, app->window, NULL, 1);
}

/* Mirrors the separate mrplay process's codec/position/error status (the
 * same mechanism the IPTV-GT and YouTube-GT browsers already use) onto
 * Info:, including the "| H:MM:SS"/"| M:SS" playhead mrplay folds on about
 * once a second - see mrplay.c's player_update_position(). Leaves Info:
 * alone once no player is running, so it keeps showing whatever file/type
 * text set_info() last set from play_file(). */
static struct Task *find_player(void);
static int launch(const char *program, const char *task_name,
                  const char *arguments);

/* PiStorm window -> full screen.  F in mrberry's window saves the spot in
 * <film>.t and ends the player with the status text "Fullscreen"; the GUI
 * then starts the same film full screen from there (R W=C).  The path and
 * options of the last PiStorm launch are kept for that. */
static char handover_path[512];
static mr_play_options handover_options;
static int handover_window;
/* mrberry plays through Paula, and with Paula a pause stops the player at
 * the spot (saved in <film>.t, status text "Paused").  Play, or Pause
 * again, then starts the same film with R to continue from there. */
static int pistorm_paused;
/* The last Play started mrberry (not mrplay): a "No VideoCore decoder"
 * refusal then offers software decoding once. */
static int pistorm_last_launch;

static void pistorm_software_fallback(gt_app *app, const char *codec)
{
    char args[1600];
    int guard;
    pistorm_last_launch = 0;
    if (!mr_gui_ask_software_decode(app->window, codec)) return;
    for (guard = 0; guard < 250 && find_player(); guard++)
        Delay(1);
    if (find_player()) {
        set_info(app, "The PiStorm player did not close; try Play again.");
        return;
    }
    mr_player_status_clear_snapshot();
    app->status_seq = 0;
    /* PiStorm options build "mrplay --p96": an RTG window. */
    if (!mr_build_player_arguments(args, sizeof(args), &handover_options,
                                   handover_path, NULL, NULL) ||
        !launch("mrplay", "MintVID player", args))
        set_info(app, "Could not start mrplay (keep it beside MintVID-GT).");
    else
        set_info(app, "Starting software playback...");
}

static void pistorm_fullscreen_handover(gt_app *app)
{
    static char args[1600];
    int guard;

    handover_window = 0;
    for (guard = 0; guard < 250 && find_player(); guard++)
        Delay(1);
    if (find_player()) {
        set_info(app, "The PiStorm window did not close; full screen cancelled.");
        return;
    }
    mr_player_status_clear_snapshot();
    app->status_seq = 0;
    if (!mr_build_external_fullscreen_arguments(args, sizeof(args),
                                                &handover_options,
                                                handover_path) ||
        !launch("mrberry", "MintVID player", args)) {
        set_info(app, "Could not start mrberry full screen.");
        return;
    }
    app->external_launch_pending = 1;
    app->external_launch_ticks = 0;
    set_info(app, "Switching the PiStorm film to full screen...");
}

static void poll_status(gt_app *app)
{
    mr_player_status ps;
    char line[300];
    int live = mr_player_status_read(&ps);
    if (!live && !mr_player_status_read_final(&ps)) {
        app->status_seq = 0;
        if (app->external_launch_pending) {
            ++app->external_launch_ticks;
            if ((app->external_launch_ticks >= 8 && !find_player()) ||
                app->external_launch_ticks >= 240) {
                set_info(app, "mrberry gave no status; see " MR_EXTERNAL_PLAYER_LOG);
                app->external_launch_pending = 0;
            }
        }
        return;
    }
    app->external_launch_pending = 0;
    /* Port and file have independent sequence counters. */
    if (ps.seq == app->status_seq && live == app->status_live) return;
    app->status_seq = ps.seq;
    app->status_live = live;
    if (ps.state == MR_PLAYER_STATE_PLAYING)
        snprintf(line, sizeof(line), "Playing%s%s%s%s", ps.codec[0] ? " (" : "",
                 ps.codec, ps.codec[0] ? "): " : "", ps.text);
    else if (ps.state == MR_PLAYER_STATE_UNSUPPORTED && pistorm_last_launch &&
             !strncmp(ps.text, MR_GUI_NO_VIDEOCORE_TEXT,
                      sizeof(MR_GUI_NO_VIDEOCORE_TEXT) - 1)) {
        snprintf(line, sizeof(line), "Not supported: %s", ps.text);
        set_info(app, line);
        pistorm_software_fallback(app, ps.codec);
        return;
    }
    else if (ps.state == MR_PLAYER_STATE_UNSUPPORTED)
        snprintf(line, sizeof(line), "Not supported: %s", ps.text);
    else if (ps.state == MR_PLAYER_STATE_ERROR)
        snprintf(line, sizeof(line), "Player error: %s", ps.text);
    else if (ps.state == MR_PLAYER_STATE_ENDED && !live && handover_window &&
             !strcmp(ps.text, "Fullscreen")) {
        pistorm_fullscreen_handover(app);
        return;
    }
    else if (ps.state == MR_PLAYER_STATE_ENDED && !live && handover_path[0] &&
             !strcmp(ps.text, "Paused")) {
        pistorm_paused = 1;
        snprintf(line, sizeof(line), "Paused (Play continues)");
    }
    else if (ps.state == MR_PLAYER_STATE_ENDED)
        snprintf(line, sizeof(line), "Playback ended");
    else if (ps.state == MR_PLAYER_STATE_OPENING)
        snprintf(line, sizeof(line), "%s", ps.text);
    else
        return; /* STARTING/OPENING: leave whatever Info: already shows */
    set_info(app, line);
}

/* ~60s at the 250ms/4Hz status_timer tick above. Bounded so a launch that
 * never completes (missing binary, crash) doesn't leave the IPTV button
 * disabled and the busy pointer up forever.
 *
 * Was 60 ticks (~15s), which real A1200/68060 hardware confirmed was too
 * short - see the matching comment in mrgui.c's own IPTV_LAUNCH_TIMEOUT_TICKS
 * for the real-hardware report: a cold channel-directory load plus a slow/
 * network-backed cache refresh can legitimately take longer than that, and
 * this watchdog fired before iptvgui-GT's window ever opened, showing
 * "IPTV browser did not open (missing binary or crash?)" for a launch that
 * was still genuinely in progress. Quadrupled to 240 ticks (~60s) rather
 * than removed outright - a launch that is genuinely missing/crashed
 * should still be reported eventually, just not this early. */
#define IPTV_LAUNCH_TIMEOUT_TICKS 240UL

/* Called on the same status_timer tick as poll_status() while an
 * iptvgui-GT launch is pending. Clears the busy indicator once its window
 * is open (MR_IPTV_GUI_PORT appears) or, failing that, once the bounded
 * timeout elapses. */
static void poll_iptv_launch(gt_app *app)
{
    int ready;

    if (!app->iptv_launch_pending)
        return;
    Forbid();
    ready = FindPort((CONST_STRPTR)MR_IPTV_GUI_PORT) != NULL;
    Permit();
    if (!ready && ++app->iptv_launch_ticks < IPTV_LAUNCH_TIMEOUT_TICKS)
        return;
    app->iptv_launch_pending = 0;
    SetWindowPointer(app->window, TAG_DONE);
    if (app->iptv)
        GT_SetGadgetAttrs(app->iptv, app->window, NULL,
                         GA_Disabled, FALSE, TAG_DONE);
    set_info(app, ready ? "" : "IPTV browser did not open "
                              "(missing binary or crash?).");
}

/* Immediate feedback for the button click - iptvgui-GT's own process
 * exists as soon as launch() returns, but its window can take a real
 * moment to appear (channel cache load/refresh) with nothing else visible
 * changing in the meantime. */
static void start_iptv_launch(gt_app *app)
{
    if (app->iptv)
        GT_SetGadgetAttrs(app->iptv, app->window, NULL,
                         GA_Disabled, TRUE, TAG_DONE);
    SetWindowPointer(app->window, WA_BusyPointer, TRUE, TAG_DONE);
    set_info(app, "Opening IPTV browser...");
    app->iptv_launch_pending = 1;
    app->iptv_launch_ticks = 0;
}

static int status_timer_open(gt_app *app)
{
    app->timer_port = CreateMsgPort();
    if (!app->timer_port) return 0;
    app->timer_io = (struct timerequest *)
        CreateIORequest(app->timer_port, sizeof(*app->timer_io));
    if (!app->timer_io || OpenDevice((CONST_STRPTR)"timer.device", UNIT_VBLANK,
                                     (struct IORequest *)app->timer_io, 0))
        return 0;
    app->timer_open = 1;
    return 1;
}

static void status_timer_start(gt_app *app)
{
    app->timer_io->tr_node.io_Command = TR_ADDREQUEST;
    app->timer_io->tr_time.tv_secs = 0;
    app->timer_io->tr_time.tv_micro = 250000; /* 4 Hz */
    SendIO((struct IORequest *)app->timer_io);
    app->timer_running = 1;
}

static void status_timer_close(gt_app *app)
{
    if (app->timer_io) {
        if (app->timer_running && !CheckIO((struct IORequest *)app->timer_io))
            AbortIO((struct IORequest *)app->timer_io);
        if (app->timer_running)
            WaitIO((struct IORequest *)app->timer_io);
        if (app->timer_open)
            CloseDevice((struct IORequest *)app->timer_io);
        DeleteIORequest((struct IORequest *)app->timer_io);
    }
    if (app->timer_port)
        DeleteMsgPort(app->timer_port);
}

static ULONG gad_value(gt_app *app, struct Gadget *gadget, ULONG tag)
{
    ULONG value = 0;
    GT_GetGadgetAttrs(gadget, app->window, NULL, tag, (ULONG)&value, TAG_DONE);
    return value;
}

static void read_options(gt_app *app, mr_play_options *options)
{
    ULONG mode = gad_value(app, app->mode, GTCY_Active);
    ULONG c2p = gad_value(app, app->c2p, GTCY_Active);
    ULONG h264 = gad_value(app, app->h264, GTCY_Active);
    ULONG audio_rate = gad_value(app, app->audio_rate, GTCY_Active);
    ULONG fast_buffer = gad_value(app, app->fast_buffer, GTCY_Active);
    mr_play_options_default(options);
    options->display = mode < app->mode_count ? app->modes[mode]
                                               : MR_DISPLAY_AGA;
    options->c2p = c2p < app->c2p_count
                 ? app->c2p_modes[c2p] : MR_C2P_STANDARD;
    options->h264_performance = h264 <= MR_H264_PERF_ADAPTIVE
                              ? (mr_h264_performance)h264
                              : MR_H264_PERF_AUTO;
    options->laced = gad_value(app, app->lace, GTCB_Checked) != 0;
    {
        ULONG scale_sel = gad_value(app, app->scale, GTCY_Active);
        options->scale_2x = scale_sel >= 1;
        options->copper_vdouble = scale_sel == 2;
    }
    options->audio_rate = audio_rate == 1
                        ? MR_AUDIO_RATE_LOW : MR_AUDIO_RATE_NORMAL;
    options->fast_buffer = fast_buffer <= MR_FAST_BUFFER_64MB
                         ? (mr_fast_buffer_mode)fast_buffer
                         : MR_FAST_BUFFER_AUTO;
    options->no_audio = gad_value(app, app->no_audio, GTCB_Checked) != 0;
    options->mono_audio = gad_value(app, app->mono_audio, GTCB_Checked) != 0;
    {
        ULONG row = gad_value(app, app->smoosh, GTCY_Active);
        options->smoosh_style = row <= MR_SMOOSH_DEBLOCK ? (int)row
                                                         : MR_SMOOSH_SMEAR;
    }
    if (app->videocore)
        options->no_videocore =
            gad_value(app, app->videocore, GTCB_Checked) == 0;
    if (app->audio_out) {
        ULONG row = gad_value(app, app->audio_out, GTCY_Active);
        options->audio_out = row < app->audio_out_count ? app->audio_outs[row]
                                                       : MR_AUDIO_OUT_PAULA;
    }
    {
        ULONG video = gad_value(app, app->video_mode, GTCY_Active);
        options->throughput = video != 1;
        options->no_video = options->display == MR_DISPLAY_NONE;
    }
    {
        ULONG row = gad_value(app, app->skip_after, GTCY_Active);
        options->skip_trigger_ms = row < SKIP_AFTER_ROWS
                                 ? skip_after_ms[row]
                                 : MR_SKIP_TRIGGER_DEFAULT_MS;
    }
    mr_saved_options_save(options);
}

/* "Skip after" applies to the standard Video: Skip Frames policy. Adaptive
 * and Smoosh have their own thresholds. Display: No Video disables VQ. */
static void update_skip_after(gt_app *app)
{
    ULONG selected = gad_value(app, app->mode, GTCY_Active);
    /* The frame and VQ choices mean nothing without video, or to the
     * external PiStorm player, which plays every frame on the VideoCore. */
    ULONG no_video = selected < app->mode_count &&
                     (app->modes[selected] == MR_DISPLAY_NONE ||
                      mr_display_uses_external_player(app->modes[selected]))
                     ? TRUE : FALSE;
    ULONG not_skipping = gad_value(app, app->video_mode, GTCY_Active) != 1;
    ULONG vq = gad_value(app, app->h264, GTCY_Active);
    GT_SetGadgetAttrs(app->video_mode, app->window, NULL,
                     GA_Disabled, no_video, TAG_DONE);
    GT_SetGadgetAttrs(app->h264, app->window, NULL,
                     GA_Disabled, no_video, TAG_DONE);
    GT_SetGadgetAttrs(app->skip_after, app->window, NULL,
                     GA_Disabled, (no_video || not_skipping ||
                                   vq == MR_H264_PERF_SMOOSH || vq == MR_H264_PERF_ADAPTIVE)
                                  ? TRUE : FALSE,
                     TAG_DONE);
}

static void publish_options(gt_app *app)
{
    mr_play_options options;
    read_options(app, &options);
    mr_master_options_publish(app->master, &options);
}

/* Copper 2x (scale row 2) is only honoured for a plain c2p/riva-c2p/Akiko
 * geometry - see update_mode_controls(). */
static int copper_allowed(gt_app *app)
{
    ULONG row = gad_value(app, app->c2p, GTCY_Active);
    mr_c2p_mode mode = row < app->c2p_count ? app->c2p_modes[row]
                                            : MR_C2P_STANDARD;
    return mode == MR_C2P_WPA || mode == MR_C2P_RIVA || mode == MR_C2P_AKIKO;
}

/* A click on the Scale cycle gadget. It steps None -> 2x -> Copper 2x ->
 * None. Where Copper 2x is not allowed, update_mode_controls() would snap it
 * back to 2x, so a forward click from 2x could never reach None again. Skip
 * the row instead, in whichever direction the click went. */
static void scale_clicked(gt_app *app)
{
    if (gad_value(app, app->scale, GTCY_Active) == 2 && !copper_allowed(app))
        GT_SetGadgetAttrs(app->scale, app->window, NULL,
                         GTCY_Active, app->scale_prev == 1 ? 0 : 1, TAG_DONE);
}

static void update_mode_controls(gt_app *app, int output_changed)
{
    ULONG selected = gad_value(app, app->mode, GTCY_Active);
    ULONG disabled = selected < app->mode_count &&
                     !mr_display_has_screen_options(app->modes[selected]);
    ULONG selected_c2p = gad_value(app, app->c2p, GTCY_Active);
    mr_c2p_mode selected_c2p_mode = selected_c2p < app->c2p_count
                                  ? app->c2p_modes[selected_c2p]
                                  : MR_C2P_STANDARD;
    int kalms_available;
    int direct_available;
    int copper_ok;

    /* HAM8 uses the normal eight-plane Kalms converter. CPU-specific 040/060
     * GUI builds also keep Kalms selected for the linked HAM6 bitmap kernel.
     * Lower-depth indexed modes snap back to Standard; disabled RTG mode keeps
     * the selection so returning to AGA restores the faster default. */
    kalms_available = selected < app->mode_count &&
                      ((app->modes[selected] == MR_DISPLAY_AGA && aga()) ||
                       mr_display_ham_bits(app->modes[selected]) == 8
#ifdef MR_KALMS_040
                       || mr_display_ham_bits(app->modes[selected]) == 6
                       || app->modes[selected] == MR_DISPLAY_AGA_EHB
#endif
                      );
    /* Direct only ever targets the plain 1:1 8-plane AGA case (no HAM, no
     * resize) - see display_aga.c's aga_supports_yuv_indexed() - so unlike
     * Kalms it is never available for HAM6/HAM8. Only listed at all on a
     * 040/060 build (see add_c2p_mode() below). */
    direct_available = 0;
#ifdef MR_KALMS_040
    direct_available = selected < app->mode_count &&
                       app->modes[selected] == MR_DISPLAY_AGA && aga();
#endif

    /* Restore the fast default after an unsupported output forced Standard.
     * A manual Standard choice remains valid until the output is changed, and
     * an explicit CD32/Akiko selection is never overwritten. Direct is never
     * auto-selected this way - it stays a deliberate, manual opt-in, not a
     * new default over the established Kalms path. */
    if (output_changed && kalms_available &&
        selected_c2p_mode == MR_C2P_STANDARD) {
        GT_SetGadgetAttrs(app->c2p, app->window, NULL,
                         GTCY_Active, c2p_row(app, MR_C2P_KALMS), TAG_DONE);
        selected_c2p_mode = MR_C2P_KALMS;
    }
    if (selected_c2p_mode == MR_C2P_KALMS &&
        !disabled && !kalms_available) {
        GT_SetGadgetAttrs(app->c2p, app->window, NULL,
                         GTCY_Active, c2p_row(app, MR_C2P_STANDARD), TAG_DONE);
        selected_c2p_mode = MR_C2P_STANDARD;
    }
    if (selected_c2p_mode == MR_C2P_DIRECT &&
        !disabled && !direct_available) {
        GT_SetGadgetAttrs(app->c2p, app->window, NULL,
                         GTCY_Active, c2p_row(app, MR_C2P_STANDARD), TAG_DONE);
        selected_c2p_mode = MR_C2P_STANDARD;
    }

    GT_SetGadgetAttrs(app->c2p, app->window, NULL,
                     GA_Disabled, disabled, TAG_DONE);
    GT_SetGadgetAttrs(app->lace, app->window, NULL,
                     GA_Disabled, disabled, TAG_DONE);
    GT_SetGadgetAttrs(app->scale, app->window, NULL,
                     GA_Disabled, disabled, TAG_DONE);
    if (disabled) {
        GT_SetGadgetAttrs(app->scale, app->window, NULL,
                         GTCY_Active, 0, TAG_DONE);
        app->scale_prev = 0;
        return;
    }

    /* Copper 2x (scale index 2) only ever does anything for a plain c2p/
     * riva-c2p/Akiko geometry - see display_aga.c's own eligibility check in
     * aga_open(). Kalms/Standard(WPA)/Direct all silently no-op it at
     * runtime instead of erroring, which is exactly what let a real-hardware
     * test "succeed" against plain --2x without the copper path ever
     * actually running - so snap back to index 1 (2x) here instead of
     * leaving a selection that looks chosen but was never honoured.
     * Re-checked on every mode/c2p/scale change (all three call this
     * function) so no ordering of clicks can leave Copper selected under an
     * incompatible combination.
     *
     * HAM6/HAM8 no longer disqualify Copper here (EXPERIMENTAL - see
     * display_aga.c's file header comment for the correctness argument and
     * its unconfirmed-on-real-hardware status): aga_open() downgrades HAM8
     * to HAM6 on a non-AGA chipset before its own copper eligibility check
     * runs, so either HAM selection here always resolves to something the
     * backend can actually honour - there is no chipset case this GUI needs
     * to pre-filter that aga_open() doesn't already handle. */
    copper_ok = selected_c2p_mode == MR_C2P_WPA ||
                selected_c2p_mode == MR_C2P_RIVA ||
                selected_c2p_mode == MR_C2P_AKIKO;
    if (!copper_ok && gad_value(app, app->scale, GTCY_Active) == 2)
        GT_SetGadgetAttrs(app->scale, app->window, NULL,
                         GTCY_Active, 1, TAG_DONE);
    app->scale_prev = gad_value(app, app->scale, GTCY_Active);
}

static struct Task *find_player(void)
{
    struct Task *task;
    Forbid();
    task = FindTask((STRPTR)"MintVID player");
    Permit();
    return task;
}

static void signal_player(ULONG mask)
{
    struct Task *task;
    Forbid();
    task = FindTask((STRPTR)"MintVID player");
    if (task)
        Signal(task, mask);
    Permit();
}

static void stop_player(void)
{
    unsigned guard;
    signal_player(SIGBREAKF_CTRL_F);
    for (guard = 0; guard < 250 && find_player(); guard++)
        Delay(1);
}

/* The PiStorm display mode is only offered when its external player,
 * mrberry, sits beside MintVID (see docs/EXTERNAL_PLAYER.md). */
#define MR_PISTORM_PLAYER "mrberry"

/* ...and only on a PiStorm: Emu68 (the PiStorm's 68k) publishes
 * devicetree.resource, which no real 68k Amiga or UAE has.  Without this the
 * PiStorm modes showed on every machine the release was unpacked on. */
static int running_on_pistorm(void)
{
    return OpenResource((CONST_STRPTR)"devicetree.resource") != NULL;
}

static int pistorm_player_available(void)
{
    BPTR lock;

    if (!running_on_pistorm()) return 0;
    lock = Lock((CONST_STRPTR)"PROGDIR:" MR_PISTORM_PLAYER, ACCESS_READ);
    if (!lock) return 0;
    UnLock(lock);
    return 1;
}

static int launch(const char *program, const char *task_name,
                  const char *arguments)
{
    char path[64];
    BPTR seglist;
    BPTR log = 0;
    struct Process *process;
    snprintf(path, sizeof(path), "PROGDIR:%s", program);
    seglist = LoadSeg((CONST_STRPTR)path);
    if (!seglist)
        seglist = LoadSeg((CONST_STRPTR)program);
    if (!seglist)
        return 0;
    if (!strcmp(program, MR_PISTORM_PLAYER)) {
        log = Open((CONST_STRPTR)MR_EXTERNAL_PLAYER_LOG, MODE_NEWFILE);
        if (!log) { UnLoadSeg(seglist); return 0; }
    }
    process = CreateNewProcTags(NP_Seglist, seglist, NP_FreeSeglist, TRUE,
        NP_Arguments, (ULONG)(arguments ? arguments : ""),
        log ? NP_Output : TAG_IGNORE, (ULONG)log,
        log ? NP_CloseOutput : TAG_IGNORE, TRUE,
        NP_StackSize, MRPLAY_STACK_SIZE, NP_Cli, TRUE,
        NP_CommandName, (ULONG)program, NP_Name, (ULONG)task_name, TAG_END);
    if (!process) {
        if (log) Close(log);
        UnLoadSeg(seglist);
    }
    return process != NULL;
}

static void play_file(gt_app *app)
{
    mr_play_options options;
    char args[1600];
    STRPTR entered = NULL;
    GT_GetGadgetAttrs(app->file, app->window, NULL,
                     GTST_String, (ULONG)&entered, TAG_DONE);
    if (entered) {
        strncpy(app->path, (const char *)entered, sizeof(app->path) - 1);
        app->path[sizeof(app->path) - 1] = 0;
    }
    if (!app->path[0]) {
        set_info(app, "Choose a video first.");
        return;
    }
    if (mr_path_is_audio_only(app->path)) {
        set_info(app, "Audio-only file: use MintAMP instead.");
        return;
    }
    if (find_player()) {
        set_info(app, "A MintVID player is already running; stop it first.");
        return;
    }
    read_options(app, &options);
    if (mr_twitch_gui_is_url(app->path))
        mr_twitch_apply(&options, mr_twitch_quality);
    mr_player_status_clear_snapshot();
    app->status_seq = 0;
    app->external_launch_pending = 0;
    /* An external player (PiStorm: mrberry) runs under the same task name
     * as mrplay and answers the same signals and status port, so Pause,
     * Stop and the status line need no special case. */
    handover_window = options.display == MR_DISPLAY_PISTORM_WINDOW;
    if (mr_display_uses_external_player(options.display)) {
        int resume = pistorm_paused && !strcmp(app->path, handover_path);
        pistorm_paused = 0;
        strncpy(handover_path, app->path, sizeof(handover_path) - 1);
        handover_path[sizeof(handover_path) - 1] = 0;
        handover_options = options;
        pistorm_last_launch = 1;
        if (!(resume ? mr_build_external_resume_arguments(args, sizeof(args),
                                                          &options, app->path)
                     : mr_build_external_player_arguments(args, sizeof(args),
                                                          &options, app->path)) ||
            !launch(MR_PISTORM_PLAYER, "MintVID player", args))
            set_info(app, "Could not start mrberry (keep it beside MintVID-GT).");
        else {
            app->external_launch_pending = 1;
            app->external_launch_ticks = 0;
            set_info(app, "Starting PiStorm playback...");
        }
        return;
    }
    pistorm_last_launch = 0;
    if (!mr_build_player_arguments(args, sizeof(args), &options, app->path,
                                   NULL, NULL) ||
        !launch("mrplay", "MintVID player", args))
        set_info(app, "Could not start mrplay (keep it beside MintVID-GT).");
    else
        set_info(app, "Starting playback...");
}


#define GT_PL_LIST 200
#define GT_PL_ADD 201
#define GT_PL_REMOVE 202
#define GT_PL_CLEAR 203
#define GT_PL_PLAY 204
#define GT_PL_LOAD 205
#define GT_PL_SAVE 206

static void gt_playlist_rebuild(gt_app *app)
{
    int i;
    struct Node *node;
    mr_playlist_list_init(&app->plList);
    for (i = 0; i < app->playlist.count; i++) {
        node = &app->plNodes[i];
        node->ln_Name = app->playlist.names[i];
        node->ln_Type = NT_USER;
        node->ln_Pri = 0;
        AddTail(&app->plList, node);
    }
}

static void gt_playlist_refresh(gt_app *app)
{
    gt_playlist_rebuild(app);
    if (app->plWin && app->plGadList)
        GT_SetGadgetAttrs(app->plGadList, app->plWin, NULL,
            GTLV_Labels, (ULONG)&app->plList,
            GTLV_Selected, app->playlist.selected >= 0 ?
                           (ULONG)app->playlist.selected : (ULONG)~0,
            TAG_DONE);
}

static void gt_playlist_close(gt_app *app)
{
    struct IntuiMessage *msg;
    struct MsgPort *port;
    if (!app->plWin)
        goto free_resources;
    port = app->plWin->UserPort;
    if (port)
        while ((msg = GT_GetIMsg(port)) != NULL)
            GT_ReplyIMsg(msg);
    ModifyIDCMP(app->plWin, 0);
    if (app->plGadgets)
        RemoveGList(app->plWin, app->plGadgets, -1);
    CloseWindow(app->plWin);
    app->plWin = NULL;
free_resources:
    if (app->plGadgets) {
        FreeGadgets(app->plGadgets);
        app->plGadgets = NULL;
        app->plGadContext = NULL;
        app->plGadList = NULL;
    }
    if (app->plVisual) {
        FreeVisualInfo(app->plVisual);
        app->plVisual = NULL;
    }
}

static void gt_playlist_add_files(gt_app *app)
{
    struct FileRequester *req;
    char initial_drawer[256];
    int accepted;

    if (mr_last_dir_load(initial_drawer, sizeof(initial_drawer)))
        req = (struct FileRequester *)AllocAslRequestTags(ASL_FileRequest,
            ASLFR_TitleText, (ULONG)"Add videos to playlist",
            ASLFR_DoMultiSelect, TRUE, ASLFR_DoPatterns, TRUE,
            ASLFR_InitialPattern, (ULONG)MR_VIDEO_FILE_PATTERN,
            ASLFR_InitialDrawer, (ULONG)initial_drawer, TAG_DONE);
    else
        req = (struct FileRequester *)AllocAslRequestTags(ASL_FileRequest,
            ASLFR_TitleText, (ULONG)"Add videos to playlist",
            ASLFR_DoMultiSelect, TRUE, ASLFR_DoPatterns, TRUE,
            ASLFR_InitialPattern, (ULONG)MR_VIDEO_FILE_PATTERN, TAG_DONE);
    if (!req)
        return;

    accepted = AslRequestTags(req, ASLFR_Window, (ULONG)app->plWin,
                              ASLFR_SleepWindow, TRUE, TAG_DONE);
    /* fr_Drawer reflects the drawer visible when the requester closes, even
     * after Cancel. Save it before freeing this one-shot requester so the
     * next Add starts in the same place. */
    if (req->fr_Drawer && req->fr_Drawer[0])
        mr_last_dir_save((const char *)req->fr_Drawer);
    if (accepted) {
        char path[MR_PLAYLIST_PATH_MAX];
        int i;
        if (req->fr_NumArgs > 0 && req->fr_ArgList) {
            for (i = 0; i < (int)req->fr_NumArgs; i++) {
                strncpy(path, req->fr_Drawer ? (const char *)req->fr_Drawer : "",
                        sizeof(path) - 1);
                path[sizeof(path) - 1] = 0;
                if (req->fr_ArgList[i].wa_Name &&
                    AddPart((STRPTR)path, req->fr_ArgList[i].wa_Name,
                            sizeof(path)))
                    mr_playlist_add(&app->playlist, path);
            }
        } else if (req->fr_File && req->fr_File[0]) {
            strncpy(path, req->fr_Drawer ? (const char *)req->fr_Drawer : "",
                    sizeof(path) - 1);
            path[sizeof(path) - 1] = 0;
            if (AddPart((STRPTR)path, req->fr_File, sizeof(path)))
                mr_playlist_add(&app->playlist, path);
        }
    }
    FreeAslRequest(req);
    gt_playlist_refresh(app);
}

static void gt_playlist_load_m3u(gt_app *app)
{
    struct FileRequester *req;
    char m3u[MR_PLAYLIST_PATH_MAX], drawer[MR_PLAYLIST_PATH_MAX];
    char line[MR_PLAYLIST_PATH_MAX];
    FILE *file;
    req = (struct FileRequester *)AllocAslRequestTags(ASL_FileRequest,
        ASLFR_TitleText, (ULONG)"Load M3U Playlist",
        ASLFR_DoPatterns, TRUE, ASLFR_InitialPattern, (ULONG)"#?.m3u",
        TAG_DONE);
    if (!req)
        return;
    if (!AslRequestTags(req, ASLFR_Window, (ULONG)app->plWin,
                       ASLFR_SleepWindow, TRUE, TAG_DONE)) {
        FreeAslRequest(req);
        return;
    }
    strncpy(m3u, req->fr_Drawer ? (const char *)req->fr_Drawer : "", sizeof(m3u) - 1);
    m3u[sizeof(m3u) - 1] = 0;
    if (req->fr_File && req->fr_File[0])
        AddPart((STRPTR)m3u, req->fr_File, sizeof(m3u));
    FreeAslRequest(req);
    if (!m3u[0] || !(file = fopen(m3u, "r")))
        return;
    mr_last_dir_from_path(m3u, drawer, sizeof(drawer));
    while (fgets(line, sizeof(line), file)) {
        char path[MR_PLAYLIST_PATH_MAX];
        char *eol = strpbrk(line, "\r\n");
        if (eol) *eol = 0;
        if (!line[0] || line[0] == '#')
            continue;
        if (strchr(line, ':') || line[0] == '/') {
            strncpy(path, line, sizeof(path) - 1);
            path[sizeof(path) - 1] = 0;
        } else {
            strncpy(path, drawer, sizeof(path) - 1);
            path[sizeof(path) - 1] = 0;
            if (!AddPart((STRPTR)path, (STRPTR)line, sizeof(path)))
                continue;
        }
        mr_playlist_add(&app->playlist, path);
    }
    fclose(file);
    gt_playlist_refresh(app);
}

static void gt_playlist_save_m3u(gt_app *app)
{
    struct FileRequester *req;
    char m3u[MR_PLAYLIST_PATH_MAX];
    FILE *file;
    int i;
    req = (struct FileRequester *)AllocAslRequestTags(ASL_FileRequest,
        ASLFR_TitleText, (ULONG)"Save M3U Playlist",
        ASLFR_DoSaveMode, TRUE, ASLFR_InitialFile, (ULONG)"playlist.m3u",
        TAG_DONE);
    if (!req)
        return;
    if (!AslRequestTags(req, ASLFR_Window, (ULONG)app->plWin,
                       ASLFR_SleepWindow, TRUE, TAG_DONE)) {
        FreeAslRequest(req);
        return;
    }
    strncpy(m3u, req->fr_Drawer ? (const char *)req->fr_Drawer : "", sizeof(m3u) - 1);
    m3u[sizeof(m3u) - 1] = 0;
    if (req->fr_File && req->fr_File[0])
        AddPart((STRPTR)m3u, req->fr_File, sizeof(m3u));
    FreeAslRequest(req);
    if (!m3u[0] || !(file = fopen(m3u, "w")))
        return;
    fprintf(file, "#EXTM3U\n");
    for (i = 0; i < app->playlist.count; i++)
        fprintf(file, "%s\n", app->playlist.paths[i]);
    fclose(file);
}

static int gt_playlist_open(gt_app *app)
{
    struct NewWindow nw;
    struct NewGadget ng;
    struct Gadget *gad;
    int bx, bw;
    if (!app->window || app->plWin)
        return 0;
    app->plVisual = GetVisualInfoA(app->window->WScreen, NULL);
    if (!app->plVisual)
        return 0;
    if (!CreateContext(&app->plGadgets))
        goto fail;
    app->plGadContext = app->plGadgets;
    gt_playlist_rebuild(app);
    memset(&ng, 0, sizeof(ng));
    ng.ng_LeftEdge = 8; ng.ng_TopEdge = 20;
    ng.ng_Width = 444; ng.ng_Height = 168;
    ng.ng_Flags = 0;
    ng.ng_VisualInfo = app->plVisual; ng.ng_GadgetID = GT_PL_LIST;
    app->plGadList = gad = CreateGadget(LISTVIEW_KIND, app->plGadgets, &ng,
        GTLV_Labels, (ULONG)&app->plList,
        GTLV_Selected, app->playlist.selected >= 0 ?
                       (ULONG)app->playlist.selected : (ULONG)~0,
        GTLV_ShowSelected, (ULONG)NULL,
        GA_RelVerify, TRUE, TAG_DONE);
    if (!gad) goto fail;
    bx = 8; bw = 108;
    ng.ng_TopEdge = 194; ng.ng_Width = bw; ng.ng_Height = 18;
    ng.ng_GadgetText = (UBYTE *)"Add"; ng.ng_GadgetID = GT_PL_ADD;
    ng.ng_LeftEdge = bx;
    gad = CreateGadget(BUTTON_KIND, gad, &ng, TAG_DONE); if (!gad) goto fail;
    bx += bw + 4; ng.ng_LeftEdge = bx;
    ng.ng_GadgetText = (UBYTE *)"Remove"; ng.ng_GadgetID = GT_PL_REMOVE;
    gad = CreateGadget(BUTTON_KIND, gad, &ng, TAG_DONE); if (!gad) goto fail;
    bx += bw + 4; ng.ng_LeftEdge = bx;
    ng.ng_GadgetText = (UBYTE *)"Clear"; ng.ng_GadgetID = GT_PL_CLEAR;
    gad = CreateGadget(BUTTON_KIND, gad, &ng, TAG_DONE); if (!gad) goto fail;
    bx += bw + 4; ng.ng_LeftEdge = bx;
    ng.ng_GadgetText = (UBYTE *)"Play"; ng.ng_GadgetID = GT_PL_PLAY;
    gad = CreateGadget(BUTTON_KIND, gad, &ng, TAG_DONE); if (!gad) goto fail;
    bx = 8; bw = 164; ng.ng_TopEdge = 218; ng.ng_LeftEdge = bx;
    ng.ng_GadgetText = (UBYTE *)"Load M3U"; ng.ng_GadgetID = GT_PL_LOAD;
    gad = CreateGadget(BUTTON_KIND, gad, &ng, TAG_DONE); if (!gad) goto fail;
    bx += bw + 4; ng.ng_LeftEdge = bx;
    ng.ng_GadgetText = (UBYTE *)"Save M3U"; ng.ng_GadgetID = GT_PL_SAVE;
    gad = CreateGadget(BUTTON_KIND, gad, &ng, TAG_DONE); if (!gad) goto fail;
    memset(&nw, 0, sizeof(nw));
    nw.LeftEdge = app->window->LeftEdge + 16;
    nw.TopEdge = app->window->TopEdge + 16;
    nw.Width = 476; nw.Height = 252;
    nw.IDCMPFlags = IDCMP_GADGETUP | IDCMP_CLOSEWINDOW | IDCMP_REFRESHWINDOW;
    nw.Flags = WFLG_CLOSEGADGET | WFLG_DRAGBAR | WFLG_DEPTHGADGET |
               WFLG_SMART_REFRESH;
    nw.Title = (UBYTE *)"MintVID Playlist";
    nw.MinWidth = nw.Width; nw.MaxWidth = nw.Width;
    nw.MinHeight = nw.Height; nw.MaxHeight = nw.Height;
    /* AddGList() below owns installation of this secondary window's
     * gadgets.  Do not also pass them as FirstGadget: MintAMP leaves this
     * field NULL for its playlist window, and installing the same list twice
     * corrupts Intuition's gadget chain on real AmigaOS. */
    nw.FirstGadget = NULL; nw.Screen = app->screen;
    nw.Type = CUSTOMSCREEN;
    app->plWin = OpenWindowTags(&nw, TAG_DONE);
    if (!app->plWin) goto fail;
    AddGList(app->plWin, app->plGadgets, (UWORD)-1, -1, NULL);
    RefreshGList(app->plGadgets, app->plWin, NULL, -1);
    GT_RefreshWindow(app->plWin, NULL);
    return 1;
fail:
    gt_playlist_close(app);
    return 0;
}

static void gt_playlist_handle(gt_app *app)
{
    struct IntuiMessage *msg;
    struct MsgPort *port;
    if (!app->plWin || !(port = app->plWin->UserPort))
        return;
    while ((msg = GT_GetIMsg(port)) != NULL) {
        ULONG cls = msg->Class;
        UWORD code = msg->Code;
        struct Gadget *gad = (struct Gadget *)msg->IAddress;
        UWORD id = gad ? gad->GadgetID : 0;
        GT_ReplyIMsg(msg);
        if (cls == IDCMP_CLOSEWINDOW) {
            gt_playlist_close(app);
            return;
        }
        if (cls == IDCMP_REFRESHWINDOW) {
            GT_BeginRefresh(app->plWin);
            GT_EndRefresh(app->plWin, TRUE);
            continue;
        }
        if (cls != IDCMP_GADGETUP)
            continue;
        switch (id) {
        case GT_PL_LIST: app->playlist.selected = (int)code; break;
        case GT_PL_ADD: gt_playlist_add_files(app); break;
        case GT_PL_REMOVE:
            mr_playlist_remove(&app->playlist, app->playlist.selected);
            gt_playlist_refresh(app);
            break;
        case GT_PL_CLEAR:
            mr_playlist_clear(&app->playlist);
            gt_playlist_refresh(app);
            break;
        case GT_PL_PLAY:
            if (app->playlist.selected >= 0 &&
                app->playlist.selected < app->playlist.count) {
                app->playlist.current = app->playlist.selected;
                strncpy(app->path, app->playlist.paths[app->playlist.selected],
                        sizeof(app->path) - 1);
                app->path[sizeof(app->path) - 1] = 0;
                GT_SetGadgetAttrs(app->file, app->window, NULL,
                                  GTST_String, (ULONG)app->path, TAG_DONE);
                play_file(app);
            }
            break;
        case GT_PL_LOAD: gt_playlist_load_m3u(app); break;
        case GT_PL_SAVE: gt_playlist_save_m3u(app); break;
        }
    }
}

static void browse(gt_app *app)
{
    /* Seed the requester's starting drawer from the last one used (saved
     * below on a successful pick) only when allocating it for the first
     * time - a live requester already remembers its own current drawer
     * across repeated browse() calls within the same run, so re-passing
     * ASLFR_InitialDrawer on every call would just be redundant. static so
     * the buffer outlives this call, matching AllocAslRequestTags()'s own
     * apparent expectation that ASLFR_InitialDrawer/ASLFR_InitialPattern
     * strings remain valid - unconfirmed against the real NDK on this dev
     * host, see CLAUDE.md's "Validate against ffmpeg" section. */
    static char last_dir[256];
    if (!app->requester) {
        if (mr_last_dir_load(last_dir, sizeof(last_dir)))
            app->requester = AllocAslRequestTags(ASL_FileRequest,
                ASLFR_TitleText, (ULONG)"Choose a video",
                ASLFR_DoSaveMode, FALSE, ASLFR_RejectIcons, TRUE,
                ASLFR_DoPatterns, TRUE,
                ASLFR_InitialPattern, (ULONG)MR_VIDEO_FILE_PATTERN,
                ASLFR_InitialDrawer, (ULONG)last_dir, TAG_DONE);
        else
            app->requester = AllocAslRequestTags(ASL_FileRequest,
                ASLFR_TitleText, (ULONG)"Choose a video",
                ASLFR_DoSaveMode, FALSE, ASLFR_RejectIcons, TRUE,
                ASLFR_DoPatterns, TRUE,
                ASLFR_InitialPattern, (ULONG)MR_VIDEO_FILE_PATTERN, TAG_DONE);
    }
    if (!app->requester ||
        !AslRequestTags(app->requester, ASLFR_Window, (ULONG)app->window,
                        TAG_DONE))
        return;
    strncpy(app->path, (const char *)app->requester->fr_Drawer,
            sizeof(app->path) - 1);
    app->path[sizeof(app->path) - 1] = 0;
    mr_last_dir_save((const char *)app->requester->fr_Drawer);
    if (!AddPart((STRPTR)app->path, app->requester->fr_File,
                 sizeof(app->path))) {
        set_info(app, "The selected path is too long.");
        return;
    }
    GT_SetGadgetAttrs(app->file, app->window, NULL,
                     GTST_String, (ULONG)app->path, TAG_DONE);
    set_info(app, app->path);
}

static void open_browser(gt_app *app, int youtube)
{
    mr_play_options options;
    char args[512];
    const char *program = youtube ? "ytgui-GT" : "iptvgui-GT";
    const char *task = youtube ? "MintVID YouTube GT" : "MintVID IPTV GT";
    read_options(app, &options);
    publish_options(app);
    if (!youtube)
        start_iptv_launch(app);
    if (!mr_build_iptv_arguments(args, sizeof(args), &options) ||
        !launch(program, task, args)) {
        set_info(app, youtube ? "Could not start ytgui-GT."
                              : "Could not start iptvgui-GT.");
        if (!youtube) {
            app->iptv_launch_pending = 0;
            SetWindowPointer(app->window, TAG_DONE);
            if (app->iptv)
                GT_SetGadgetAttrs(app->iptv, app->window, NULL,
                                 GA_Disabled, FALSE, TAG_DONE);
        }
    }
}

static struct Gadget *add_gadget(gt_app *app, struct Gadget *previous,
                                 ULONG kind, UWORD id, int x, int y, int w,
                                 int h, const char *label, ULONG tag1,
                                 ULONG data1)
{
    struct NewGadget ng;
    memset(&ng, 0, sizeof(ng));
    ng.ng_LeftEdge = x;
    ng.ng_TopEdge = y;
    ng.ng_Width = w;
    ng.ng_Height = h;
    ng.ng_GadgetText = (STRPTR)label;
    ng.ng_TextAttr = (struct TextAttr *)&topaz;
    ng.ng_GadgetID = id;
    ng.ng_VisualInfo = app->visual;
    ng.ng_Flags = kind == BUTTON_KIND ? PLACETEXT_IN :
                  kind == CHECKBOX_KIND ? PLACETEXT_RIGHT : PLACETEXT_LEFT;
    if (kind == TEXT_KIND)
        return CreateGadget(kind, previous, &ng, tag1, data1,
                            GTTX_Border, TRUE, TAG_DONE);
    return CreateGadget(kind, previous, &ng, tag1, data1, TAG_DONE);
}

static struct Gadget *add_slider(gt_app *app, struct Gadget *previous,
                                 UWORD id, int x, int y, int w, int h)
{
    struct NewGadget ng;
    memset(&ng, 0, sizeof(ng));
    ng.ng_LeftEdge = x;
    ng.ng_TopEdge = y;
    ng.ng_Width = w;
    ng.ng_Height = h;
    ng.ng_GadgetText = (STRPTR)"";
    ng.ng_TextAttr = (struct TextAttr *)&topaz;
    ng.ng_GadgetID = id;
    ng.ng_VisualInfo = app->visual;
    return CreateGadget(SLIDER_KIND, previous, &ng,
                        GTSL_Min, 0, GTSL_Max, 64, GTSL_Level, 64,
                        TAG_DONE);
}

static int build_window(gt_app *app)
{
    struct Gadget *g;
    struct NewWindow nw;
    int default_mode = 0;
    mr_play_options saved_options;
    int have_saved_options;
    ULONG initial_c2p, initial_h264, initial_laced, initial_scale;
    ULONG initial_audio_rate, initial_fast_buffer, initial_no_audio;
    ULONG initial_mono_audio, initial_video_mode, initial_skip_after;
    ULONG initial_smoosh;
    ULONG initial_audio_out;

    app->screen = LockPubScreen(NULL);
    if (!app->screen)
        return 0;
    app->visual = GetVisualInfoA(app->screen, NULL);
    if (!app->visual || !CreateContext(&app->gadgets))
        return 0;

    if (aga()) {
        app->mode_labels[app->mode_count] = (STRPTR)"Display: AGA (256)";
        app->modes[app->mode_count++] = MR_DISPLAY_AGA;
        app->mode_labels[app->mode_count] = (STRPTR)"Display: ECS (32)";
        app->modes[app->mode_count++] = MR_DISPLAY_AGA_ECS32;
        app->mode_labels[app->mode_count] = (STRPTR)"Display: ECS (16)";
        app->modes[app->mode_count++] = MR_DISPLAY_AGA_ECS16;
        app->mode_labels[app->mode_count] = (STRPTR)"Display: ECS (EHB)";
        app->modes[app->mode_count++] = MR_DISPLAY_AGA_EHB;
    } else {
        app->mode_labels[app->mode_count] = ecs() ? (STRPTR)"Display: ECS" :
                                                     (STRPTR)"Display: OCS";
        app->modes[app->mode_count++] = MR_DISPLAY_AGA;
        app->mode_labels[app->mode_count] = (STRPTR)"Display: ECS (EHB)";
        app->modes[app->mode_count++] = MR_DISPLAY_AGA_EHB;
    }
    app->mode_labels[app->mode_count] = (STRPTR)"Display: HAM6";
    app->modes[app->mode_count++] = MR_DISPLAY_HAM6;
    app->mode_labels[app->mode_count] = (STRPTR)"Display: HAM6 (Dither)";
    app->modes[app->mode_count++] = MR_DISPLAY_HAM6_DITHER;
    if (aga()) {
        app->mode_labels[app->mode_count] = (STRPTR)"Display: HAM8";
        app->modes[app->mode_count++] = MR_DISPLAY_HAM8;
        app->mode_labels[app->mode_count] = (STRPTR)"Display: HAM8 (Dither)";
        app->modes[app->mode_count++] = MR_DISPLAY_HAM8_DITHER;
    }
    if (!screen_is_rtg(app->screen)) {
        /* Video in a Workbench window with shared pens, full or half size.
         * Only offered on a native-chipset (AGA/ECS/OCS) Workbench: an RTG
         * one has RTG (WritePixel) and RTG (Half). */
        app->mode_labels[app->mode_count] =
            aga() ? (STRPTR)"Display: AGA Window" :
            ecs() ? (STRPTR)"Display: ECS Window" :
                    (STRPTR)"Display: OCS Window";
        app->modes[app->mode_count++] = MR_DISPLAY_AGA_WINDOW;
        app->mode_labels[app->mode_count] =
            aga() ? (STRPTR)"Display: AGA Win Half" :
            ecs() ? (STRPTR)"Display: ECS Win Half" :
                    (STRPTR)"Display: OCS Win Half";
        app->modes[app->mode_count++] = MR_DISPLAY_AGA_WINDOW_HALF;
    }
    if (screen_is_rtg(app->screen)) {
        app->mode_labels[app->mode_count] = (STRPTR)"Display: RTG (WritePixel)";
        app->modes[app->mode_count++] = MR_DISPLAY_CGX;
        /* Half-resolution WritePixel for boards with no working P96
         * overlay (PiStorm): a quarter of the YUV->RGB and blit work. */
        app->mode_labels[app->mode_count] = (STRPTR)"Display: RTG (Half)";
        app->modes[app->mode_count++] = MR_DISPLAY_RTG_HALF;
        app->mode_labels[app->mode_count] = (STRPTR)"Display: P96 (Windowed)";
        app->modes[app->mode_count++] = MR_DISPLAY_P96;
        app->mode_labels[app->mode_count] = (STRPTR)"Display: P96 (Fullscreen)";
        app->modes[app->mode_count++] = MR_DISPLAY_P96_FULLSCREEN;
        /* P96 (with its own hardware-overlay-first backend chain - see
         * amiga/display_p96pip.c) is the fastest choice when available,
         * ahead of plain WritePixel and AGA/HAM - default to it rather
         * than WritePixel. */
        default_mode = (int)app->mode_count - 1;
    }
    /* PiStorm VideoCore playback, only when the external player is here.
     * Never the default. Sound always goes through Paula (MintVID's
     * decoders), so a stock Emu68 kernel is enough. */
    if (pistorm_player_available()) {
        app->mode_labels[app->mode_count] = (STRPTR)"Display: PiStorm";
        app->modes[app->mode_count++] = MR_DISPLAY_PISTORM;
        app->mode_labels[app->mode_count] = (STRPTR)"Display: PiStorm (Window)";
        app->modes[app->mode_count++] = MR_DISPLAY_PISTORM_WINDOW;
    }
    /* Audio only, listed last so it never becomes the hardware default.
     * It sits here rather than under Video so it is easy to find; Video,
     * Skip after and VQ grey out under it (update_skip_after()). */
    app->mode_labels[app->mode_count] = (STRPTR)"Display: No Video";
    app->modes[app->mode_count++] = MR_DISPLAY_NONE;
    app->mode_labels[app->mode_count] = NULL;

    add_c2p_mode(app, (STRPTR)"C2P: Standard", MR_C2P_STANDARD);
    if (mr_akiko_available())
        add_c2p_mode(app, (STRPTR)"C2P: CD32", MR_C2P_AKIKO);
    add_c2p_mode(app, (STRPTR)"C2P: Kalms", MR_C2P_KALMS);
    /* The only other --2x-and-scale_2x-independent backend besides Kalms -
     * i.e. the one non-CD32 choice that actually qualifies for Copper 2x
     * (display_aga.c's copper_vdouble excludes Kalms/WPA/Standard
     * entirely). Was never exposed here before, silently leaving Copper 2x
     * with no reachable qualifying c2p choice on a non-CD32 machine. */
    add_c2p_mode(app, (STRPTR)"C2P: Portable", MR_C2P_WPA);
    add_c2p_mode(app, (STRPTR)"C2P: Shadow", MR_C2P_SHADOW);
    add_c2p_mode(app, (STRPTR)"C2P: Fused32", MR_C2P_FUSED32);
#ifdef MR_KALMS_040
    add_c2p_mode(app, (STRPTR)"C2P: Direct", MR_C2P_DIRECT);
#endif

    /* Restore the last-saved controller settings (mr_saved_options.h),
     * falling back to today's hardware-detected defaults field by field
     * when there's nothing saved yet, or a saved value no longer fits this
     * session (e.g. a saved display mode that isn't in app->modes[] this
     * run - mode_row() reports that with -1 rather than a fallback row,
     * unlike c2p_row()). update_mode_controls(), called once the window is
     * open, already clamps any combination that isn't actually eligible
     * (Copper 2x needing a qualifying c2p/mode, etc.) - the same safety
     * net a manual click through these controls relies on. */
    /* Defaults first: gcc cannot see that every field is only read when
     * the load succeeded. */
    mr_play_options_default(&saved_options);
    have_saved_options = mr_saved_options_load(&saved_options);
    if (have_saved_options) {
        /* Settings saved by the old Video: Off row have no_video set with
         * an ordinary display; they now mean the No Video display. */
        int saved_mode_row = mode_row(app, saved_options.no_video
                                           ? MR_DISPLAY_NONE
                                           : saved_options.display);
        if (saved_mode_row >= 0)
            default_mode = saved_mode_row;
    }
    initial_c2p = have_saved_options ? c2p_row(app, saved_options.c2p)
                                     : c2p_row(app, MR_C2P_KALMS);
    initial_h264 = have_saved_options &&
                   saved_options.h264_performance <= MR_H264_PERF_ADAPTIVE
                 ? (ULONG)saved_options.h264_performance
                 : (ULONG)MR_H264_PERF_ADAPTIVE;
    initial_laced = have_saved_options && saved_options.laced ? TRUE : FALSE;
    initial_scale = have_saved_options
                  ? (saved_options.copper_vdouble ? 2 :
                     saved_options.scale_2x ? 1 : 0)
                  : 0;
    initial_audio_rate = have_saved_options &&
                         saved_options.audio_rate == MR_AUDIO_RATE_LOW ? 1 : 0;
    initial_fast_buffer = have_saved_options &&
                          saved_options.fast_buffer <= MR_FAST_BUFFER_64MB
                        ? (ULONG)saved_options.fast_buffer
                        : (ULONG)MR_FAST_BUFFER_AUTO;
    initial_no_audio = have_saved_options && saved_options.no_audio
                      ? TRUE : FALSE;
    initial_mono_audio = have_saved_options && saved_options.mono_audio
                        ? TRUE : FALSE;
    initial_video_mode = have_saved_options && !saved_options.throughput
                       ? 1 : 0;
    initial_smoosh = have_saved_options &&
                     saved_options.smoosh_style <= MR_SMOOSH_DEBLOCK
                   ? (ULONG)saved_options.smoosh_style : 0;
    initial_skip_after = skip_after_row(have_saved_options
                                        ? saved_options.skip_trigger_ms
                                        : MR_SKIP_TRIGGER_DEFAULT_MS);
    /* Cycle labels can't change once the gadget exists, so the rows are
     * fixed here: Paula, then AHI's four units when the device opens. */
    app->audio_out = NULL;
    app->audio_out_count = 0;
    if (mr_ahi_available()) {
        mr_audio_output out;
        for (out = MR_AUDIO_OUT_PAULA;
             out < MR_AUDIO_OUT_AHI0 + MR_AUDIO_OUT_AHI_UNITS;
             out = (mr_audio_output)(out + 1)) {
            unsigned n = app->audio_out_count++;
            snprintf(app->audio_out_text[n], sizeof app->audio_out_text[n],
                     "Output: %s", mr_audio_output_name(out));
            app->audio_out_labels[n] = (STRPTR)app->audio_out_text[n];
            app->audio_outs[n] = out;
        }
        app->audio_out_labels[app->audio_out_count] = NULL;
    }
    initial_audio_out = 0;
    if (have_saved_options) {
        ULONG row;
        for (row = 0; row < app->audio_out_count; row++)
            if (app->audio_outs[row] == saved_options.audio_out)
                initial_audio_out = row;
    }

    g = app->gadgets;
    app->file = g = add_gadget(app, g, STRING_KIND, G_FILE, 8, 20, 535, 15,
        "", GTST_MaxChars, sizeof(app->path));
    g = add_gadget(app, g, BUTTON_KIND, G_BROWSE, 549, 20, 74, 15,
                   "Browse...", TAG_IGNORE, 0);

    /* Primary video options: keep C2P right beside Display, followed by H.264. */
    app->mode = g = add_gadget(app, g, CYCLE_KIND, G_MODE, 8, 44, 218, 16,
        "", GTCY_Labels, (ULONG)app->mode_labels);
    app->c2p = g = add_gadget(app, g, CYCLE_KIND, G_C2P, 232, 44, 128, 16,
        "", GTCY_Labels, (ULONG)app->c2p_labels);
    app->h264 = g = add_gadget(app, g, CYCLE_KIND, G_H264, 366, 44, 144, 16,
        "", GTCY_Labels, (ULONG)h264_labels);
    app->lace = g = add_gadget(app, g, CHECKBOX_KIND, G_LACE, 516, 45, 68, 14,
        "Laced", GTCB_Checked, initial_laced);

    /* Secondary audio/source options. */
    app->audio_rate = g = add_gadget(app, g, CYCLE_KIND, G_AUDIO_RATE, 8, 68,
        135, 16, "", GTCY_Labels, (ULONG)audio_rate_labels);
    app->fast_buffer = g = add_gadget(app, g, CYCLE_KIND, G_FAST_BUFFER,
        149, 68, 190, 16, "", GTCY_Labels, (ULONG)fast_buffer_labels);
    app->no_audio = g = add_gadget(app, g, CHECKBOX_KIND, G_NO_AUDIO, 345, 69,
        94, 14, "No audio", GTCB_Checked, initial_no_audio);
    app->mono_audio = g = add_gadget(app, g, CHECKBOX_KIND, G_MONO_AUDIO, 445,
        69, 110, 14, "Mono audio", GTCB_Checked, initial_mono_audio);
    /* Own row: --throughput/--no-throughput (see mr_play_options.h's
     * throughput field and CLAUDE.md's "Live HLS playback stall notes").
     * Index 0 ("All Frames") is both this cycle gadget's default GTCY_Active
     * and mr_play_options_default()'s throughput=1 - a freshly created
     * gadget already agrees with the struct default when there is no saved
     * setting, same as audio_rate/fast_buffer/scale below; all four get
     * their real initial GTCY_Active pushed once the window is open,
     * mirroring how app->mode/c2p/h264 already need to. */
    app->video_mode = g = add_gadget(app, g, CYCLE_KIND, G_VIDEO_MODE, 8, 92,
        180, 16, "", GTCY_Labels, (ULONG)video_labels);
    /* Replaces the old separate 2x checkbox (was on the Mode/Laced row) and
     * Copper checkbox (was on the audio row) with one None/2x/Copper 2x
     * cycle - update_mode_controls() snaps it back to 2x when the current
     * c2p/mode doesn't support Copper. A real-hardware report found the
     * previous placement (70px on the audio row, squeezed in after Mono
     * audio) too narrow to actually show "Copper 2x" - moved onto its own
     * row beside Video Mode, where there is ample free width (196..632),
     * and widened to fit "Scale: Copper 2x" comfortably. */
    app->scale = g = add_gadget(app, g, CYCLE_KIND, G_SCALE, 196, 92, 180, 16,
        "", GTCY_Labels, (ULONG)scale_labels);
    /* Same row, in the free space after Scale (384..624): the Skip Frames
     * trigger. "Skip after: 2.0s" is 16 topaz characters (128px) plus the
     * cycle glyph, so 176px leaves the same margin the 180px cycles above
     * give their longest labels. */
    app->skip_after = g = add_gadget(app, g, CYCLE_KIND, G_SKIP_AFTER, 384, 92,
        176, 16, "", GTCY_Labels, (ULONG)skip_after_labels);
    /* Audio output, only when ahi.device opens: the free row below the
     * media buttons (where IPTV/YouTube used to be). "Output: AHI unit 3"
     * is 18 topaz characters plus the cycle glyph. */
    if (app->audio_out_count)
        app->audio_out = g = add_gadget(app, g, CYCLE_KIND, G_AUDIO_OUT, 8,
            140, 176, 16, "", GTCY_Labels, (ULONG)app->audio_out_labels);
    /* The free row below the media buttons (where IPTV/YouTube used to
     * be), right of where an audio output cycle would go. */
    app->videocore = NULL;
    if (mr_videocore_available())
        app->videocore = g = add_gadget(app, g, CHECKBOX_KIND, G_VIDEOCORE,
            200, 141, 26, 14, "VideoCore decoding", GTCB_Checked,
            !(have_saved_options && saved_options.no_videocore));

    /* Right of VideoCore decoding (200..~370) on the bottom row: how Smoosh
     * treats the pictures after one it dropped. "Smoosh: Deblock" is 15
     * topaz characters plus the cycle glyph. */
    app->smoosh = g = add_gadget(app, g, CYCLE_KIND, G_SMOOSH, 448, 140,
        176, 16, "", GTCY_Labels, (ULONG)smoosh_labels);

    /* VLC-style lower strip: media buttons stay flush left, the volume
     * slider follows them, and IPTV/YouTube sit before Playlist in the
     * remaining space. */
    g = add_gadget(app, g, BUTTON_KIND, G_PLAY, 8, 116, 32, 18, ">",
                   TAG_IGNORE, 0);
    g = add_gadget(app, g, BUTTON_KIND, G_PAUSE, 44, 116, 32, 18, "||",
                   TAG_IGNORE, 0);
    g = add_gadget(app, g, BUTTON_KIND, G_STOP, 80, 116, 32, 18, "[]",
                   TAG_IGNORE, 0);
    g = add_gadget(app, g, BUTTON_KIND, G_FAST, 116, 116, 40, 18, ">>",
                   TAG_IGNORE, 0);
    app->volume = g = add_slider(app, g, G_VOLUME, 166, 116, 150, 18);
    if (!app->volume)
        return 0;

    app->iptv = g = add_gadget(app, g, BUTTON_KIND, G_IPTV, 326, 116, 66, 18,
                              "IPTV...", TAG_IGNORE, 0);
    g = add_gadget(app, g, BUTTON_KIND, G_YOUTUBE, 396, 116, 84, 18,
                   "YouTube...", TAG_IGNORE, 0);
    g = add_gadget(app, g, BUTTON_KIND, G_TWITCH, 484, 116, 66, 18,
                   "Twitch", TAG_IGNORE, 0);
    g = add_gadget(app, g, BUTTON_KIND, G_PLAYLIST, 554, 116, 72, 18,
                   "Playlist", TAG_IGNORE, 0);
    app->info = g = add_gadget(app, g, TEXT_KIND, G_INFO, 8, 164, 615, 16,
        "", GTTX_Text, (ULONG)"No file selected");
    if (!g)
        return 0;

    memset(&nw, 0, sizeof(nw));
    nw.LeftEdge = (app->screen->Width - WIN_W) / 2;
    nw.TopEdge = (app->screen->Height - WIN_H) / 2;
    nw.Width = WIN_W;
    nw.Height = WIN_H;
    nw.DetailPen = 0;
    nw.BlockPen = 1;
    nw.IDCMPFlags = IDCMP_GADGETUP | IDCMP_CLOSEWINDOW | IDCMP_REFRESHWINDOW |
                    IDCMP_MENUPICK;
    nw.Flags = WFLG_CLOSEGADGET | WFLG_DRAGBAR | WFLG_DEPTHGADGET |
               WFLG_ACTIVATE | WFLG_SMART_REFRESH;
    nw.FirstGadget = app->gadgets;
    nw.Title = (UBYTE *)"MintVID Control-GT";
    nw.Screen = app->screen;
    nw.Type = CUSTOMSCREEN;
    app->window = OpenWindow(&nw);
    if (app->window) {
        GT_SetGadgetAttrs(app->mode, app->window, NULL,
                         GTCY_Active, default_mode, TAG_DONE);
        GT_SetGadgetAttrs(app->c2p, app->window, NULL,
                         GTCY_Active, initial_c2p, TAG_DONE);
        GT_SetGadgetAttrs(app->h264, app->window, NULL,
                         GTCY_Active, initial_h264, TAG_DONE);
        GT_SetGadgetAttrs(app->scale, app->window, NULL,
                         GTCY_Active, initial_scale, TAG_DONE);
        GT_SetGadgetAttrs(app->audio_rate, app->window, NULL,
                         GTCY_Active, initial_audio_rate, TAG_DONE);
        GT_SetGadgetAttrs(app->fast_buffer, app->window, NULL,
                         GTCY_Active, initial_fast_buffer, TAG_DONE);
        GT_SetGadgetAttrs(app->video_mode, app->window, NULL,
                         GTCY_Active, initial_video_mode, TAG_DONE);
        GT_SetGadgetAttrs(app->skip_after, app->window, NULL,
                         GTCY_Active, initial_skip_after, TAG_DONE);
        GT_SetGadgetAttrs(app->smoosh, app->window, NULL,
                         GTCY_Active, initial_smoosh, TAG_DONE);
        if (app->audio_out)
            GT_SetGadgetAttrs(app->audio_out, app->window, NULL,
                             GTCY_Active, initial_audio_out, TAG_DONE);
        update_skip_after(app);
    }
    return app->window != NULL;
}

static void cleanup(gt_app *app)
{
    status_timer_close(app);
    mr_gui_menu_close(&app->menu, app->window);
    mr_master_options_close(&app->master);
    if (app->window)
        CloseWindow(app->window);
    if (app->gadgets)
        FreeGadgets(app->gadgets);
    if (app->requester)
        FreeAslRequest(app->requester);
    if (app->visual)
        FreeVisualInfo(app->visual);
    if (app->screen)
        UnlockPubScreen(NULL, app->screen);
}

int main(void)
{
    gt_app app;
    ULONG mask, timermask = 0;
    int done = 0, rc = RETURN_FAIL;
    memset(&app, 0, sizeof(app));
    IntuitionBase = (struct IntuitionBase *)OpenLibrary(
        (CONST_STRPTR)"intuition.library", 37);
    GfxBase = (struct GfxBase *)OpenLibrary((CONST_STRPTR)"graphics.library", 37);
    AslBase = OpenLibrary((CONST_STRPTR)"asl.library", 37);
    GadToolsBase = OpenLibrary((CONST_STRPTR)"gadtools.library", 37);
    CyberGfxBase = OpenLibrary((CONST_STRPTR)"cybergraphics.library", 40);
    if (!IntuitionBase || !GfxBase || !AslBase || !GadToolsBase ||
        !build_window(&app))
        goto out;
    mr_playlist_init(&app.playlist);
    mr_playlist_list_init(&app.plList);
    app.master = mr_master_options_open();
    update_mode_controls(&app, TRUE);
    publish_options(&app);
    mr_gui_menu_open(&app.menu, app.window);
    mask = 1UL << app.window->UserPort->mp_SigBit;
    if (status_timer_open(&app)) {
        timermask = 1UL << app.timer_port->mp_SigBit;
        status_timer_start(&app);
    }
    while (!done) {
        struct IntuiMessage *msg;
        ULONG playlist_mask = (app.plWin && app.plWin->UserPort) ?
            (1UL << app.plWin->UserPort->mp_SigBit) : 0;
        ULONG signals = Wait(mask | playlist_mask | timermask | SIGBREAKF_CTRL_C);
        if (signals & SIGBREAKF_CTRL_C)
            break;
        if (timermask && (signals & timermask)) {
            while (GetMsg(app.timer_port)) /* remove the replied request */
                ;
            app.timer_running = 0;
            poll_status(&app);
            poll_iptv_launch(&app);
            status_timer_start(&app);
        }
        while ((msg = GT_GetIMsg(app.window->UserPort)) != NULL) {
            ULONG cls = msg->Class;
            UWORD code = msg->Code;
            struct Gadget *gadget = (struct Gadget *)msg->IAddress;
            UWORD id = gadget ? gadget->GadgetID : 0;
            GT_ReplyIMsg(msg);
            if (cls == IDCMP_CLOSEWINDOW)
                done = 1;
            else if (cls == IDCMP_REFRESHWINDOW) {
                GT_BeginRefresh(app.window);
                GT_EndRefresh(app.window, TRUE);
            } else if (cls == IDCMP_MENUPICK) {
                int action = mr_gui_menu_action(&app.menu, code);
                if (action == MR_GUI_MENU_ABOUT)
                    mr_gui_show_about(app.window, "GadTools edition (OS 3.0)");
                else if (action == MR_GUI_MENU_GUIDE)
                    mr_gui_open_guide(&app.menu, app.window);
                else if (action == MR_GUI_MENU_QUIT)
                    done = 1;
            } else if (cls == IDCMP_GADGETUP) {
                switch (id) {
                case G_BROWSE: browse(&app); break;
                case G_PLAY: play_file(&app); break;
                case G_TWITCH: {
                    const char *why = NULL;
                    char url[64];
                    if (mr_twitch_dialog(app.window, url, sizeof(url), &why)) {
                        strncpy(app.path, url, sizeof(app.path) - 1);
                        app.path[sizeof(app.path) - 1] = 0;
                        GT_SetGadgetAttrs(app.file, app.window, NULL,
                                          GTST_String, (ULONG)app.path, TAG_DONE);
                        play_file(&app);
                    } else if (why)
                        set_info(&app, why);
                    break;
                }
                case G_PAUSE:
                    if (pistorm_paused && !find_player()) play_file(&app);
                    else signal_player(SIGBREAKF_CTRL_D);
                    break;
                case G_STOP: stop_player(); break;
                case G_FAST: signal_player(SIGBREAKF_CTRL_E); break;
                case G_VOLUME: {
                    ULONG level = 64;
                    if (app.volume)
                        GT_GetGadgetAttrs(app.volume, app.window, NULL,
                                          GTSL_Level, (ULONG)&level, TAG_DONE);
                    mr_player_control_set_volume(level);
                    break;
                }
                case G_PLAYLIST:
                    if (app.plWin) {
                        gt_playlist_close(&app);
                    } else {
                        gt_playlist_open(&app);
                    }
                    break;
                case G_IPTV: open_browser(&app, 0); break;
                case G_YOUTUBE: open_browser(&app, 1); break;
                case G_MODE:
                    update_mode_controls(&app, TRUE);
                    update_skip_after(&app);
                    publish_options(&app);
                    break;
                case G_C2P:
                    update_mode_controls(&app, FALSE);
                    publish_options(&app);
                    break;
                case G_SCALE:
                    scale_clicked(&app);
                    /* Re-validate here too (not just on G_MODE/G_C2P): picking
                     * an incompatible c2p/mode first and only then Copper 2x
                     * must snap back just as reliably as the reverse order. */
                    update_mode_controls(&app, FALSE);
                    publish_options(&app);
                    break;
                case G_H264: case G_VIDEO_MODE:
                    update_skip_after(&app);
                    publish_options(&app); break;
                case G_LACE:
                case G_AUDIO_RATE: case G_FAST_BUFFER:
                case G_NO_AUDIO: case G_MONO_AUDIO:
                case G_SKIP_AFTER: case G_AUDIO_OUT: case G_VIDEOCORE:
                case G_SMOOSH:
                    publish_options(&app); break;
                default: break;
                }
            }
        }
        /* MintAMP's secondary-window pattern: poll the playlist every loop.
         * The signal only wakes us; the current UserPort is always read
         * through the live window pointer, so opening/closing a window cannot
         * leave a stale signal mask behind. */
        gt_playlist_handle(&app);
    }
    rc = RETURN_OK;
    stop_player();
out:
    gt_playlist_close(&app);
    cleanup(&app);
    if (CyberGfxBase) CloseLibrary(CyberGfxBase);
    if (GadToolsBase) { CloseLibrary(GadToolsBase); GadToolsBase = NULL; }
    if (AslBase) CloseLibrary(AslBase);
    if (GfxBase) CloseLibrary((struct Library *)GfxBase);
    if (IntuitionBase) CloseLibrary((struct Library *)IntuitionBase);
    return rc;
}
