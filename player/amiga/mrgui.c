/* MintVID ReAction controller.
 *
 * The GUI stays on Workbench and launches the separate mrplay executable.
 * ReAction classes are opened explicitly, following MintAMP's working setup.
 */
#include <exec/types.h>
#include <exec/libraries.h>
#include <exec/tasks.h>
#include <exec/lists.h>
#include <dos/dos.h>
#include <dos/dostags.h>
#include <devices/timer.h>
#include <intuition/intuition.h>
#include <intuition/screens.h>
#include <graphics/displayinfo.h>
#include <graphics/gfxbase.h>
#include <cybergraphx/cybergraphics.h>
#include <classes/window.h>
#include <gadgets/button.h>
#include <gadgets/checkbox.h>
#include <gadgets/chooser.h>
#include <gadgets/getfile.h>
#include <gadgets/listbrowser.h>
#include <libraries/asl.h>
#include <gadgets/layout.h>
#include <gadgets/string.h>
#include <gadgets/slider.h>
#include <images/label.h>
#include <reaction/reaction.h>
#include <reaction/reaction_macros.h>
#include <proto/asl.h>
#include <proto/dos.h>
#include <proto/exec.h>
#include <proto/intuition.h>
#include <clib/alib_protos.h>
#include <proto/graphics.h>
#include <proto/utility.h>
#include <proto/cybergraphics.h>
#include <proto/button.h>
#include <proto/checkbox.h>
#include <proto/chooser.h>
#include <proto/getfile.h>
#include <proto/listbrowser.h>
#include <proto/label.h>
#include <proto/layout.h>
#include <proto/string.h>
#include <proto/slider.h>
#include <proto/window.h>
#include <stdio.h>
#include <string.h>
#include "../core/mr_play_options.h"
#define MR_TWITCH_OWN_DIALOG   /* twitch_dialog() below is the ReAction one */
#include "mr_twitch_gui.h"
#include "../iptv/mr_iptv.h"
#include "mr_master_options.h"
#include "mr_akiko.h"
#include "mr_ahi.h"
#include "mr_videocore.h"
#include "mr_gui_menu.h"
#include "mr_last_dir.h"
#include "mr_player_status.h"
#include "mr_saved_options.h"
#include "mr_playlist.h"

MINTVID_DECLARE_VERSION(mintvid_version_tag, "MintVID");

#ifndef MRGUI_CLASS_VERSION
#define MRGUI_CLASS_VERSION 44
#endif

#define MRPLAY_STACK_SIZE 320000UL

#if defined(__GNUC__)
static const char mrgui_stack_cookie[] __attribute__((used)) =
    "$STACK:131072";
#endif

/* Runtime library bases.  CyberGfxBase is optional: a planar Workbench must
 * still be able to run the AGA/HAM controller. */
struct IntuitionBase *IntuitionBase;
struct GfxBase *GfxBase;
/* UtilityBase is not ours: the C startup code needs it before main() (newer
 * libnix compares environment names with it), so libnix opens and closes it.
 * Defining it here left it NULL at that point and crashed every GCC 16 build. */
struct Library *AslBase;
struct Library *CyberGfxBase;
struct Library *WindowBase;
struct Library *LayoutBase;
struct Library *ButtonBase;
struct Library *CheckBoxBase;
struct Library *ChooserBase;
struct Library *GetFileBase;
struct Library *ListBrowserBase;
struct Library *StringBase;
struct Library *SliderBase;
struct Library *LabelBase;

enum {
    G_FILE = 1,
    G_PLAY,
    G_PAUSE,
    G_STOP,
    G_FF,
    G_MODE,
    G_C2P,
    G_H264,
    G_LACE,
    G_SCALE,
    G_AUDIO_RATE,
    G_FAST_BUFFER,
    G_NO_AUDIO,
    G_MONO_AUDIO,
    G_VIDEO_MODE,
    G_IPTV,
    G_YOUTUBE,
    G_VOLUME,
    G_PLAYLIST,
    G_SKIP_AFTER,
    G_AUDIO_OUT,
    G_SMOOSH,
    G_VIDEOCORE,
    G_TWITCH
};

/* Chooser rows are chipset-dependent, so never infer a display mode from a
 * hard-coded row number. This map is populated alongside the labels. */
static mr_display_mode mode_values[16];
static unsigned mode_count;
/* "Skip after" chooser (--skip-trigger=). Kept file-level rather than
 * threaded through every read_play_options() caller's argument list, since
 * there is exactly one of it for the life of the window. Row i is
 * skip_after_ms[i]; update_skip_after() greys it out whenever it would have
 * no effect (Video: All Frames, VQ Smoosh or VQ Adaptive). */
static Object *g_skip_after;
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
/* "Audio output" chooser (--audio-out=, --ahi-unit=): created, on a row of
 * its own, only when ahi.device opens - otherwise Paula is the only output
 * and the window stays as it was. Row i plays to audio_out_values[i]. */
static Object *g_audio_out;
static Object *g_smoosh;          /* Smoosh: Smear, Clean, Deblock (rows) */
static mr_audio_output audio_out_values[1 + MR_AUDIO_OUT_AHI_UNITS];
static unsigned audio_out_count;
/* "VideoCore decoding" checkbox (--no-videocore when cleared): created, on a
 * row of its own, only when videocodec.library opens - otherwise there is
 * nothing to switch and the window stays as it was. */
static Object *g_videocore;
static mr_c2p_mode c2p_values[8];
static unsigned c2p_count;
static int add_chooser_node(struct List *list, const char *text);

static int chipset_has_aga(void)
{
    return GfxBase && (GfxBase->ChipRevBits0 & GFXF_AA_LISA) != 0;
}

static int chipset_has_ecs_denise(void)
{
    return GfxBase && (GfxBase->ChipRevBits0 & GFXF_HR_DENISE) != 0;
}

static int add_mode_node(struct List *list, const char *text,
                         mr_display_mode value)
{
    if (mode_count >= sizeof mode_values / sizeof mode_values[0] ||
        !add_chooser_node(list, text))
        return 0;
    mode_values[mode_count++] = value;
    return 1;
}

static int add_c2p_node(struct List *list, const char *text,
                        mr_c2p_mode value)
{
    if (c2p_count >= sizeof c2p_values / sizeof c2p_values[0] ||
        !add_chooser_node(list, text))
        return 0;
    c2p_values[c2p_count++] = value;
    return 1;
}

static ULONG c2p_row(mr_c2p_mode value)
{
    unsigned i;
    for (i = 0; i < c2p_count; i++)
        if (c2p_values[i] == value)
            return (ULONG)i;
    return 0;
}

/* Unlike c2p_row(), returns -1 rather than a fallback row: a saved display
 * mode from a previous, differently-equipped session (e.g. RTG on that
 * launch, plain AGA on this one) should leave the caller's own
 * hardware-detected default alone, not force row 0. */
static int mode_row(mr_display_mode value)
{
    unsigned i;
    /* The separate Amiga-audio PiStorm entry is gone: every PiStorm
     * display plays through Paula now. */
    if (value == MR_DISPLAY_PISTORM_PAULA) value = MR_DISPLAY_PISTORM;
    for (i = 0; i < mode_count; i++)
        if (mode_values[i] == value)
            return (int)i;
    return -1;
}

static int open_reaction_classes(void)
{
    IntuitionBase = (struct IntuitionBase *)OpenLibrary(
        (CONST_STRPTR)"intuition.library", 39);
    GfxBase = (struct GfxBase *)OpenLibrary(
        (CONST_STRPTR)"graphics.library", 39);
    AslBase = OpenLibrary((CONST_STRPTR)"asl.library", 39);

    /* Optional.  Its presence alone does not mean the current Workbench is
     * RTG; default_screen_is_rtg() checks the actual public-screen mode. */
    CyberGfxBase = OpenLibrary((CONST_STRPTR)"cybergraphics.library", 40);

    WindowBase = OpenLibrary((CONST_STRPTR)"window.class",
                             MRGUI_CLASS_VERSION);
    LayoutBase = OpenLibrary((CONST_STRPTR)"gadgets/layout.gadget",
                             MRGUI_CLASS_VERSION);
    ButtonBase = OpenLibrary((CONST_STRPTR)"gadgets/button.gadget",
                             MRGUI_CLASS_VERSION);
    CheckBoxBase = OpenLibrary((CONST_STRPTR)"gadgets/checkbox.gadget",
                               MRGUI_CLASS_VERSION);
    ChooserBase = OpenLibrary((CONST_STRPTR)"gadgets/chooser.gadget",
                              MRGUI_CLASS_VERSION);
    GetFileBase = OpenLibrary((CONST_STRPTR)"gadgets/getfile.gadget",
                              MRGUI_CLASS_VERSION);
    ListBrowserBase = OpenLibrary((CONST_STRPTR)"gadgets/listbrowser.gadget",
                                  MRGUI_CLASS_VERSION);
    StringBase = OpenLibrary((CONST_STRPTR)"gadgets/string.gadget",
                             MRGUI_CLASS_VERSION);
    SliderBase = OpenLibrary((CONST_STRPTR)"gadgets/slider.gadget",
                             MRGUI_CLASS_VERSION);
    LabelBase = OpenLibrary((CONST_STRPTR)"images/label.image",
                            MRGUI_CLASS_VERSION);

    return IntuitionBase && GfxBase && UtilityBase && AslBase &&
           WindowBase && LayoutBase && ButtonBase && CheckBoxBase &&
           ChooserBase && GetFileBase && ListBrowserBase && StringBase &&
           SliderBase && LabelBase;
}

static void close_reaction_classes(void)
{
    if (LabelBase) {
        CloseLibrary(LabelBase);
        LabelBase = NULL;
    }
    if (StringBase) {
        CloseLibrary(StringBase);
        StringBase = NULL;
    }
    if (SliderBase) {
        CloseLibrary(SliderBase);
        SliderBase = NULL;
    }
    if (GetFileBase) {
        CloseLibrary(GetFileBase);
        GetFileBase = NULL;
    }
    if (ListBrowserBase) {
        CloseLibrary(ListBrowserBase);
        ListBrowserBase = NULL;
    }
    if (ChooserBase) {
        CloseLibrary(ChooserBase);
        ChooserBase = NULL;
    }
    if (CheckBoxBase) {
        CloseLibrary(CheckBoxBase);
        CheckBoxBase = NULL;
    }
    if (ButtonBase) {
        CloseLibrary(ButtonBase);
        ButtonBase = NULL;
    }
    if (LayoutBase) {
        CloseLibrary(LayoutBase);
        LayoutBase = NULL;
    }
    if (WindowBase) {
        CloseLibrary(WindowBase);
        WindowBase = NULL;
    }
    if (CyberGfxBase) {
        CloseLibrary(CyberGfxBase);
        CyberGfxBase = NULL;
    }
    if (AslBase) {
        CloseLibrary(AslBase);
        AslBase = NULL;
    }
    if (GfxBase) {
        CloseLibrary((struct Library *)GfxBase);
        GfxBase = NULL;
    }
    if (IntuitionBase) {
        CloseLibrary((struct Library *)IntuitionBase);
        IntuitionBase = NULL;
    }
}

static int default_screen_is_rtg(void)
{
    struct Screen *screen;
    ULONG mode_id;
    int is_rtg;

    if (!CyberGfxBase || !GfxBase || !IntuitionBase)
        return 0;

    screen = LockPubScreen(NULL);
    if (!screen)
        return 0;

    mode_id = GetVPModeID(&screen->ViewPort);
    is_rtg = mode_id != (ULONG)INVALID_ID && IsCyberModeID(mode_id);
    UnlockPubScreen(NULL, screen);
    return is_rtg;
}

static int add_chooser_node(struct List *list, const char *text)
{
    struct Node *node;

    node = AllocChooserNode(CNA_Text, (ULONG)text, TAG_END);
    if (!node)
        return 0;

    AddTail(list, node);
    return 1;
}

static void free_chooser_nodes(struct List *list)
{
    struct Node *node;

    while ((node = RemHead(list)) != NULL)
        FreeChooserNode(node);
}

static struct Task *find_player(void)
{
    struct Task *task;

    Forbid();
    task = FindTask((STRPTR)"MintVID player");
    Permit();
    return task;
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

static void signal_player(ULONG mask)
{
    struct Task *task;

    Forbid();
    task = FindTask((STRPTR)"MintVID player");
    if (task)
        Signal(task, mask);
    Permit();
}

static void stop_player_and_wait(void)
{
    int guard;

    signal_player(SIGBREAKF_CTRL_F);
    for (guard = 0; guard < 250 && find_player(); guard++)
        Delay(1);
}

static void set_info(Object *info, struct Window *window, const char *text);

static void read_play_options(Object *mode, Object *c2p, Object *h264,
                              Object *lace, Object *scale,
                              Object *audio_rate, Object *fast_buffer,
                              Object *no_audio,
                              Object *mono_audio,
                              Object *video_mode,
                              mr_play_options *options)
{
    ULONG selected = 0, selected_c2p = 0, selected_h264 = 0;
    ULONG checked_lace = 0, selected_scale = 0;
    ULONG selected_audio_rate = 0, selected_fast_buffer = 0;
    ULONG checked_no_audio = 0, checked_mono = 0;
    ULONG selected_video_mode = 0;
    mr_play_options_default(options);
    GetAttr(CHOOSER_Selected, mode, &selected);
    GetAttr(CHOOSER_Selected, c2p, &selected_c2p);
    GetAttr(CHOOSER_Selected, h264, &selected_h264);
    GetAttr(CHECKBOX_Checked, lace, &checked_lace);
    GetAttr(CHOOSER_Selected, scale, &selected_scale);
    GetAttr(CHOOSER_Selected, audio_rate, &selected_audio_rate);
    GetAttr(CHOOSER_Selected, fast_buffer, &selected_fast_buffer);
    GetAttr(CHECKBOX_Checked, no_audio, &checked_no_audio);
    GetAttr(CHECKBOX_Checked, mono_audio, &checked_mono);
    GetAttr(CHOOSER_Selected, video_mode, &selected_video_mode);
    options->display = selected < mode_count
                     ? mode_values[selected] : MR_DISPLAY_AGA;
    options->c2p = selected_c2p < c2p_count
                 ? c2p_values[selected_c2p] : MR_C2P_STANDARD;
    options->laced = checked_lace != 0;
    /* Scale rows are fixed and never chipset-dependent - unlike mode/c2p,
     * no value-array indirection is needed: 0=None, 1=2x, 2=Copper 2x (see
     * where scale_modes is built in main()). update_mode_controls() is what
     * keeps row 2 from ever landing here when it wouldn't actually engage. */
    options->scale_2x = selected_scale >= 1;
    options->copper_vdouble = selected_scale == 2;
    options->h264_performance = selected_h264 <= MR_H264_PERF_ADAPTIVE
                              ? (mr_h264_performance)selected_h264
                              : MR_H264_PERF_AUTO;
    options->audio_rate = selected_audio_rate == 1
                        ? MR_AUDIO_RATE_LOW : MR_AUDIO_RATE_NORMAL;
    options->fast_buffer = selected_fast_buffer <= MR_FAST_BUFFER_64MB
                         ? (mr_fast_buffer_mode)selected_fast_buffer
                         : MR_FAST_BUFFER_AUTO;
    options->no_audio = checked_no_audio != 0;
    options->mono_audio = checked_mono != 0;
    if (g_smoosh) {
        ULONG row = 0;
        GetAttr(CHOOSER_Selected, g_smoosh, &row);
        options->smoosh_style = row <= MR_SMOOSH_DEBLOCK ? (int)row
                                                         : MR_SMOOSH_SMEAR;
    }
    if (g_audio_out) {
        ULONG row = 0;
        GetAttr(CHOOSER_Selected, g_audio_out, &row);
        options->audio_out = row < audio_out_count ? audio_out_values[row]
                                                   : MR_AUDIO_OUT_PAULA;
    }
    if (g_videocore) {
        ULONG checked_videocore = 1;
        GetAttr(CHECKBOX_Checked, g_videocore, &checked_videocore);
        options->no_videocore = checked_videocore == 0;
    }
    /* Video rows are fixed, like Scale: 0=All Frames (throughput on), 1=Skip
     * Frames (throughput off) - see where video_modes is built in main().
     * Audio only is the Display chooser's "No Video" row. */
    options->throughput = selected_video_mode != 1;
    options->no_video = options->display == MR_DISPLAY_NONE;
    if (g_skip_after) {
        ULONG row = 2;
        GetAttr(CHOOSER_Selected, g_skip_after, &row);
        options->skip_trigger_ms = row < SKIP_AFTER_ROWS
                                 ? skip_after_ms[row]
                                 : MR_SKIP_TRIGGER_DEFAULT_MS;
    }
    mr_saved_options_save(options);
}

/* "Skip after" only matters under Video: Skip Frames, and Video/VQ/Skip
 * after all do nothing under Display: No Video - see mrgui_gadtools.c's
 * update_skip_after(), which this mirrors. */
static void update_skip_after(Object *mode, Object *h264, Object *video_mode,
                              struct Window *window)
{
    ULONG selected = 0, selected_h264 = 0, selected_video_mode = 0;
    ULONG no_video;
    GetAttr(CHOOSER_Selected, mode, &selected);
    GetAttr(CHOOSER_Selected, h264, &selected_h264);
    GetAttr(CHOOSER_Selected, video_mode, &selected_video_mode);
    /* The frame and VQ choices mean nothing without video, or to the
     * external PiStorm player, which plays every frame on the VideoCore. */
    no_video = selected < mode_count &&
               (mode_values[selected] == MR_DISPLAY_NONE ||
                mr_display_uses_external_player(mode_values[selected]))
               ? TRUE : FALSE;
    SetGadgetAttrs((struct Gadget *)video_mode, window, NULL,
                   GA_Disabled, no_video, TAG_DONE);
    SetGadgetAttrs((struct Gadget *)h264, window, NULL,
                   GA_Disabled, no_video, TAG_DONE);
    if (!g_skip_after) return;
    SetGadgetAttrs((struct Gadget *)g_skip_after, window, NULL,
                   GA_Disabled, (no_video || selected_video_mode != 1 ||
                                 selected_h264 == MR_H264_PERF_SMOOSH ||
                                 selected_h264 == MR_H264_PERF_ADAPTIVE)
                                ? TRUE : FALSE,
                   TAG_DONE);
}

static void publish_play_options(mr_master_options_port *master_options,
                                 Object *mode, Object *c2p, Object *h264,
                                 Object *lace, Object *scale,
                                 Object *audio_rate, Object *fast_buffer,
                                 Object *no_audio,
                                 Object *mono_audio, Object *video_mode)
{
    mr_play_options options;

    read_play_options(mode, c2p, h264, lace, scale, audio_rate, fast_buffer,
                      no_audio, mono_audio, video_mode, &options);
    mr_master_options_publish(master_options, &options);
}

static void open_iptv_browser(Object *mode, Object *c2p, Object *h264,
                              Object *lace, Object *scale,
                              Object *audio_rate, Object *fast_buffer,
                              Object *no_audio,
                              Object *mono_audio, Object *video_mode,
                              Object *info,
                              struct Window *window)
{
    BPTR seglist;
    struct Process *process;
    char arguments[512];
    mr_play_options options;

    read_play_options(mode, c2p, h264, lace, scale, audio_rate, fast_buffer,
                      no_audio, mono_audio, video_mode, &options);
    if (!mr_build_iptv_arguments(arguments, sizeof(arguments), &options)) {
        set_info(info, window, "Could not build IPTV playback options.");
        return;
    }

    seglist = LoadSeg((CONST_STRPTR)"PROGDIR:iptvgui");
    if (!seglist)
        seglist = LoadSeg((CONST_STRPTR)"iptvgui");
    if (!seglist) {
        set_info(info, window,
                 "Could not load iptvgui (keep it beside MintVID).");
        return;
    }

    process = CreateNewProcTags(
        NP_Seglist, seglist,
        NP_FreeSeglist, TRUE,
        NP_Arguments, (ULONG)arguments,
        NP_StackSize, MRPLAY_STACK_SIZE,
        NP_Cli, TRUE,
        NP_CommandName, (ULONG)"iptvgui",
        NP_Name, (ULONG)"MintVID IPTV",
        TAG_END);
    if (!process) {
        UnLoadSeg(seglist);
        set_info(info, window, "Could not create the iptvgui process.");
    }
}

static void open_youtube_browser(Object *mode, Object *c2p, Object *h264,
                                 Object *lace, Object *scale,
                                 Object *audio_rate, Object *fast_buffer,
                                 Object *no_audio,
                                 Object *mono_audio, Object *video_mode,
                                 Object *info,
                                 struct Window *window)
{
    BPTR seglist;
    struct Process *process;
    char arguments[512];
    mr_play_options options;

    read_play_options(mode, c2p, h264, lace, scale, audio_rate, fast_buffer,
                      no_audio, mono_audio, video_mode, &options);
    if (!mr_build_iptv_arguments(arguments, sizeof(arguments), &options)) {
        set_info(info, window, "Could not build YouTube playback options.");
        return;
    }
    seglist = LoadSeg((CONST_STRPTR)"PROGDIR:ytgui");
    if (!seglist)
        seglist = LoadSeg((CONST_STRPTR)"ytgui");
    if (!seglist) {
        set_info(info, window,
                 "Could not load ytgui (keep it beside MintVID).");
        return;
    }
    process = CreateNewProcTags(
        NP_Seglist, seglist,
        NP_FreeSeglist, TRUE,
        NP_Arguments, (ULONG)arguments,
        NP_StackSize, MRPLAY_STACK_SIZE,
        NP_Cli, TRUE,
        NP_CommandName, (ULONG)"ytgui",
        NP_Name, (ULONG)"MintVID YouTube",
        TAG_END);
    if (!process) {
        UnLoadSeg(seglist);
        set_info(info, window, "Could not create the ytgui process.");
    }
}

static void set_info(Object *info, struct Window *window, const char *text)
{
    if (!info || !window)
        return;

    SetGadgetAttrs((struct Gadget *)info, window, NULL,
                   STRINGA_TextVal, (ULONG)(text ? text : ""),
                   STRINGA_BufferPos, 0,
                   STRINGA_DispPos, 0,
                   TAG_DONE);
}

static void update_file_info(Object *file, Object *info,
                             struct Window *window)
{
    static char text[640];
    STRPTR path;
    BPTR lock;
    struct FileInfoBlock fib;
    const char *ext;

    path = NULL;
    GetAttr(GETFILE_FullFile, file, (ULONG *)&path);
    if (!path || !*path)
        return;

    {
        char drawer[256];
        mr_last_dir_from_path((const char *)path, drawer, sizeof(drawer));
        mr_last_dir_save(drawer);
    }

    ext = strrchr((const char *)path, '.');
    lock = Lock(path, ACCESS_READ);
    if (lock && Examine(lock, &fib)) {
        snprintf(text, sizeof(text), "%s | type: %s | %ld bytes", path,
                 ext && ext[1] ? ext + 1 : "unknown",
                 (long)fib.fib_Size);
    } else {
        snprintf(text, sizeof(text), "%s | type: %s", path,
                 ext && ext[1] ? ext + 1 : "unknown");
    }
    if (lock)
        UnLock(lock);

    set_info(info, window, text);
}

static void update_mode_controls(Object *mode, Object *c2p, Object *lace,
                                 Object *scale, struct Window *window,
                                 int output_changed)
{
    ULONG selected;
    ULONG disable_chipset_options;
    ULONG selected_c2p;
    ULONG selected_scale;
    mr_c2p_mode selected_c2p_mode;
    int kalms_available;
    int direct_available;
    int copper_ok;

    selected = 0;
    GetAttr(CHOOSER_Selected, mode, &selected);
    disable_chipset_options = selected < mode_count &&
                              !mr_display_has_screen_options(
                                  mode_values[selected])
                            ? TRUE : FALSE;

    selected_c2p = 0;
    GetAttr(CHOOSER_Selected, c2p, &selected_c2p);
    selected_c2p_mode = selected_c2p < c2p_count
                      ? c2p_values[selected_c2p] : MR_C2P_STANDARD;
    kalms_available = selected < mode_count &&
                      ((mode_values[selected] == MR_DISPLAY_AGA &&
                        chipset_has_aga()) ||
                       mr_display_ham_bits(mode_values[selected]) == 8
#ifdef MR_KALMS_040
                       || mr_display_ham_bits(mode_values[selected]) == 6
                       || mode_values[selected] == MR_DISPLAY_AGA_EHB
#endif
                      );
    direct_available = 0;
#ifdef MR_KALMS_040
    direct_available = selected < mode_count &&
                       mode_values[selected] == MR_DISPLAY_AGA &&
                       chipset_has_aga();
#endif

    if (output_changed && kalms_available &&
        selected_c2p_mode == MR_C2P_STANDARD) {
        SetGadgetAttrs((struct Gadget *)c2p, window, NULL,
                       CHOOSER_Selected, c2p_row(MR_C2P_KALMS), TAG_DONE);
        selected_c2p_mode = MR_C2P_KALMS;
    }
    if (selected_c2p_mode == MR_C2P_KALMS &&
        !disable_chipset_options && !kalms_available) {
        SetGadgetAttrs((struct Gadget *)c2p, window, NULL,
                       CHOOSER_Selected, c2p_row(MR_C2P_STANDARD), TAG_DONE);
        selected_c2p_mode = MR_C2P_STANDARD;
    }
    if (selected_c2p_mode == MR_C2P_DIRECT &&
        !disable_chipset_options && !direct_available) {
        SetGadgetAttrs((struct Gadget *)c2p, window, NULL,
                       CHOOSER_Selected, c2p_row(MR_C2P_STANDARD), TAG_DONE);
        selected_c2p_mode = MR_C2P_STANDARD;
    }

    SetGadgetAttrs((struct Gadget *)c2p, window, NULL,
                   GA_Disabled, disable_chipset_options,
                   TAG_DONE);
    if (disable_chipset_options) {
        SetGadgetAttrs((struct Gadget *)lace, window, NULL,
                       GA_Disabled, TRUE,
                       CHECKBOX_Checked, FALSE,
                       TAG_DONE);
        /* A real-hardware report found Scale not greying out (and not
         * snapping back to None) when switching to P96 - the two attribute
         * changes below were previously combined into one SetGadgetAttrs
         * call, same shape as lace's pair just above. The logic and call
         * site here are otherwise identical to c2p's/lace's own (already
         * working) disable path, so source review alone couldn't pin a root
         * cause; splitting CHOOSER_Selected and GA_Disabled into two
         * separate calls is the conservative fix - it forces two independent
         * attribute-update/redraw passes on chooser.class instead of relying
         * on both tags being applied and rendered correctly from one
         * combined taglist. Unconfirmed until retested on real hardware,
         * same standing limitation as every other Amiga-only GUI fix in this
         * tree (see CLAUDE.md). */
        SetGadgetAttrs((struct Gadget *)scale, window, NULL,
                       CHOOSER_Selected, 0,
                       TAG_DONE);
        SetGadgetAttrs((struct Gadget *)scale, window, NULL,
                       GA_Disabled, TRUE,
                       TAG_DONE);
        return;
    }
    SetGadgetAttrs((struct Gadget *)lace, window, NULL,
                   GA_Disabled, FALSE,
                   TAG_DONE);
    SetGadgetAttrs((struct Gadget *)scale, window, NULL,
                   GA_Disabled, FALSE,
                   TAG_DONE);

    /* Copper 2x (row 2 of the Scale chooser) only ever does anything for a
     * plain c2p/riva-c2p/Akiko geometry - see display_aga.c's own
     * eligibility check in aga_open(). Kalms/Standard(WPA)/Direct all
     * silently no-op it at runtime instead of erroring, which is exactly
     * what let a real-hardware test "succeed" against plain --2x without the
     * copper path ever actually running - so snap back to row 1 (2x) here
     * instead of leaving a selection that looks chosen but was never
     * honoured. Re-checked on every mode/c2p/scale change (all three call
     * this function) so no ordering of clicks can leave Copper selected
     * under an incompatible combination.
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
    if (!copper_ok) {
        selected_scale = 0;
        GetAttr(CHOOSER_Selected, scale, &selected_scale);
        if (selected_scale == 2)
            SetGadgetAttrs((struct Gadget *)scale, window, NULL,
                           CHOOSER_Selected, 1, TAG_DONE);
    }
}

#define STATUS_POLL_MICROS 250000UL
/* iptvgui's own process exists (LoadSeg()/CreateNewProcTags() has already
 * returned) long before its window is actually open and interactive - it
 * still has to load/refresh its channel cache first, which is the real
 * source of the "takes a while to show the window" delay. Polled on the
 * same STATUS_POLL_MICROS tick as poll_player_status() below, so ~60s here
 * is that many ticks, not a separate timer. Bounded so a launch that never
 * completes (missing binary, crash) doesn't leave the button disabled and
 * the busy pointer up forever.
 *
 * Was 60 ticks (~15s), which real A1200/68060 hardware confirmed was too
 * short: a cold channel-directory load (parsing tens of thousands of
 * channels/streams - see iptv/mr_iptv.c) plus a slow/network-backed cache
 * refresh can legitimately take longer than that, and this watchdog fired
 * before iptvgui's window ever opened, showing "IPTV browser did not open
 * (missing binary or crash?)" for a launch that was still genuinely in
 * progress and would have succeeded given more time. Same real-hardware
 * lesson as the live-stream stall this session's CLAUDE.md notes document
 * elsewhere: this target's own network/storage latency is much larger than
 * a desktop-tuned timeout assumes. Quadrupled to 240 ticks (~60s) rather
 * than removed outright - a launch that is genuinely missing/crashed should
 * still be reported eventually, just not this early. */
#define IPTV_LAUNCH_TIMEOUT_TICKS 240UL

static int iptv_launch_pending;
static ULONG iptv_launch_ticks;

static struct MsgPort *status_timer_port;
static struct timerequest *status_timer_io;
static int status_timer_device_open;
static int status_timer_running;
static ULONG player_status_seq;
static int player_status_live;
static int external_launch_pending;
static unsigned external_launch_ticks;

static int status_timer_open(void)
{
    status_timer_port = CreateMsgPort();
    if (!status_timer_port) return 0;
    status_timer_io = (struct timerequest *)
        CreateIORequest(status_timer_port, sizeof(*status_timer_io));
    if (!status_timer_io) return 0;
    if (OpenDevice((CONST_STRPTR)"timer.device", UNIT_VBLANK,
                   (struct IORequest *)status_timer_io, 0) != 0)
        return 0;
    status_timer_device_open = 1;
    return 1;
}

static void status_timer_start(void)
{
    if (!status_timer_io) return;
    status_timer_io->tr_node.io_Command = TR_ADDREQUEST;
    status_timer_io->tr_time.tv_secs = 0;
    status_timer_io->tr_time.tv_micro = STATUS_POLL_MICROS;
    SendIO((struct IORequest *)status_timer_io);
    status_timer_running = 1;
}

static void status_timer_close(void)
{
    if (status_timer_io) {
        if (status_timer_running && !CheckIO((struct IORequest *)status_timer_io))
            AbortIO((struct IORequest *)status_timer_io);
        if (status_timer_running)
            WaitIO((struct IORequest *)status_timer_io);
        status_timer_running = 0;
        if (status_timer_device_open) {
            CloseDevice((struct IORequest *)status_timer_io);
            status_timer_device_open = 0;
        }
        DeleteIORequest((struct IORequest *)status_timer_io);
        status_timer_io = NULL;
    }
    if (status_timer_port) {
        DeleteMsgPort(status_timer_port);
        status_timer_port = NULL;
    }
}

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

static void launch_player(const char *program, const char *args, int external,
                          Object *info, struct Window *window);

/* The last Play started mrberry (not mrplay): a "No VideoCore decoder"
 * refusal then offers software decoding once. */
static int pistorm_last_launch;

static void pistorm_software_fallback(Object *info, struct Window *window,
                                      const char *codec)
{
    static char args[1600];
    int guard;
    pistorm_last_launch = 0;
    if (!mr_gui_ask_software_decode(window, codec)) return;
    for (guard = 0; guard < 250 && find_player(); guard++)
        Delay(1);
    if (find_player()) {
        set_info(info, window, "The PiStorm player did not close; try Play again.");
        return;
    }
    /* PiStorm options build "mrplay --p96": an RTG window. */
    if (!mr_build_player_arguments(args, sizeof(args), &handover_options,
                                   handover_path, NULL, NULL)) {
        set_info(info, window, "Could not build player arguments.");
        return;
    }
    handover_window = 0;
    launch_player("mrplay", args, 0, info, window);
}

static void pistorm_fullscreen_handover(Object *info, struct Window *window)
{
    static char args[1600];
    int guard;

    handover_window = 0;
    for (guard = 0; guard < 250 && find_player(); guard++)
        Delay(1);
    if (find_player()) {
        set_info(info, window, "The PiStorm window did not close; full screen cancelled.");
        return;
    }
    if (!mr_build_external_fullscreen_arguments(args, sizeof(args),
                                                &handover_options,
                                                handover_path)) {
        set_info(info, window, "Could not build player arguments.");
        return;
    }
    launch_player(MR_PISTORM_PLAYER, args, 1, info, window);
}

static void poll_player_status(Object *info, struct Window *window)
{
    mr_player_status ps;
    char line[300];
    int live = mr_player_status_read(&ps);

    if (!live && !mr_player_status_read_final(&ps)) {
        player_status_seq = 0;
        if (external_launch_pending) {
            ++external_launch_ticks;
            if ((external_launch_ticks >= 8 && !find_player()) ||
                external_launch_ticks >= 240) {
                set_info(info, window, "mrberry gave no status; see "
                         MR_EXTERNAL_PLAYER_LOG);
                external_launch_pending = 0;
            }
        }
        return;
    }
    external_launch_pending = 0;
    /* Port and file have independent sequence counters. */
    if (ps.seq == player_status_seq && live == player_status_live) return;
    player_status_seq = ps.seq;
    player_status_live = live;

    if (ps.state == MR_PLAYER_STATE_PLAYING)
        snprintf(line, sizeof(line), "Playing%s%s%s%s", ps.codec[0] ? " (" : "",
                 ps.codec, ps.codec[0] ? "): " : "", ps.text);
    else if (ps.state == MR_PLAYER_STATE_UNSUPPORTED && pistorm_last_launch &&
             !strncmp(ps.text, MR_GUI_NO_VIDEOCORE_TEXT,
                      sizeof(MR_GUI_NO_VIDEOCORE_TEXT) - 1)) {
        snprintf(line, sizeof(line), "Not supported: %s", ps.text);
        set_info(info, window, line);
        pistorm_software_fallback(info, window, ps.codec);
        return;
    }
    else if (ps.state == MR_PLAYER_STATE_UNSUPPORTED)
        snprintf(line, sizeof(line), "Not supported: %s", ps.text);
    else if (ps.state == MR_PLAYER_STATE_ERROR)
        snprintf(line, sizeof(line), "Player error: %s", ps.text);
    else if (ps.state == MR_PLAYER_STATE_ENDED && !live && handover_window &&
             !strcmp(ps.text, "Fullscreen")) {
        pistorm_fullscreen_handover(info, window);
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
        return;
    set_info(info, window, line);
}

/* Called on the same status_timer tick as poll_player_status() while an
 * iptvgui launch is pending. Clears the busy indicator once iptvgui's own
 * window is open (MR_IPTV_GUI_PORT appears) or, failing that, once the
 * bounded timeout elapses. */
static void poll_iptv_launch(Object *info, struct Window *window,
                             Object *iptv_button)
{
    int ready;

    if (!iptv_launch_pending)
        return;
    Forbid();
    ready = FindPort((CONST_STRPTR)MR_IPTV_GUI_PORT) != NULL;
    Permit();
    if (!ready && ++iptv_launch_ticks < IPTV_LAUNCH_TIMEOUT_TICKS)
        return;
    iptv_launch_pending = 0;
    SetWindowPointer(window, TAG_DONE);
    SetGadgetAttrs((struct Gadget *)iptv_button, window, NULL,
                   GA_Disabled, FALSE, TAG_DONE);
    set_info(info, window,
            ready ? NULL
                  : "IPTV browser did not open (missing binary or crash?).");
}

/* Immediate feedback for the button click - iptvgui's own process exists
 * as soon as open_iptv_browser() returns, but its window can take a real
 * moment to appear (channel cache load/refresh) with nothing else visible
 * changing in the meantime. */
static void start_iptv_launch(Object *info, struct Window *window,
                              Object *iptv_button)
{
    SetGadgetAttrs((struct Gadget *)iptv_button, window, NULL,
                   GA_Disabled, TRUE, TAG_DONE);
    SetWindowPointer(window, WA_BusyPointer, TRUE, TAG_DONE);
    set_info(info, window, "Opening IPTV browser...");
    iptv_launch_pending = 1;
    iptv_launch_ticks = 0;
}

/* Load and start the player (mrplay, or mrberry for the PiStorm modes)
 * under the task name the controls signal. */
static void launch_player(const char *program, const char *args, int external,
                          Object *info, struct Window *window)
{
    char seg_path[64];
    BPTR seglist;
    BPTR log = 0;
    struct Process *process;

    snprintf(seg_path, sizeof(seg_path), "PROGDIR:%s", program);
    seglist = LoadSeg((CONST_STRPTR)seg_path);
    if (!seglist)
        seglist = LoadSeg((CONST_STRPTR)program);
    if (!seglist) {
        set_info(info, window, external
                 ? "Could not load mrberry (keep it beside MintVID)."
                 : "Could not load mrplay (keep it beside MintVID or in PATH).");
        return;
    }
    if (external) {
        log = Open((CONST_STRPTR)MR_EXTERNAL_PLAYER_LOG, MODE_NEWFILE);
        if (!log) {
            UnLoadSeg(seglist);
            set_info(info, window, "Could not open " MR_EXTERNAL_PLAYER_LOG);
            return;
        }
    }
    mr_player_status_clear_snapshot();
    player_status_seq = 0;
    external_launch_pending = 0;
    process = CreateNewProcTags(
        NP_Seglist, seglist, NP_FreeSeglist, TRUE,
        NP_Arguments, (ULONG)args, NP_StackSize, MRPLAY_STACK_SIZE,
        log ? NP_Output : TAG_IGNORE, (ULONG)log,
        log ? NP_CloseOutput : TAG_IGNORE, TRUE,
        NP_Cli, TRUE, NP_CommandName, (ULONG)program,
        NP_Name, (ULONG)"MintVID player", TAG_END);
    if (!process) {
        if (log) Close(log);
        UnLoadSeg(seglist);
        set_info(info, window, external
                 ? "Could not create the mrberry process."
                 : "Could not create the mrplay process.");
    } else if (external) {
        external_launch_pending = 1;
        external_launch_ticks = 0;
        set_info(info, window, "Starting PiStorm playback...");
    }
}

static void start_player_path(const char *full_file, Object *mode,
                              Object *c2p, Object *h264,
                              Object *lace, Object *scale,
                              Object *audio_rate, Object *fast_buffer,
                              Object *no_audio,
                              Object *mono_audio, Object *video_mode,
                              Object *info,
                              struct Window *window)
{
    char path[512];
    char args[1600];
    mr_play_options options;
    const char *program;
    int external, resume;

    if (!full_file || !*full_file) {
        set_info(info, window, "Choose a video first.");
        return;
    }
    if (mr_path_is_audio_only(full_file)) {
        set_info(info, window, "Audio-only file: use MintAMP instead.");
        return;
    }
    if (find_player()) {
        set_info(info, window,
                 "A MintVID player is already running; stop it first.");
        return;
    }
    strncpy(path, full_file, sizeof(path) - 1);
    path[sizeof(path) - 1] = 0;
    read_play_options(mode, c2p, h264, lace, scale, audio_rate, fast_buffer,
                      no_audio, mono_audio, video_mode, &options);
    if (mr_twitch_gui_is_url(path))
        mr_twitch_apply(&options, mr_twitch_quality);
    /* An external player (PiStorm: mrberry) runs under the same task name
     * as mrplay and answers the same signals and status port, so Pause,
     * Stop and the status line below need no special case. */
    external = mr_display_uses_external_player(options.display);
    program = external ? MR_PISTORM_PLAYER : "mrplay";
    resume = external && pistorm_paused && !strcmp(path, handover_path);
    pistorm_paused = 0;
    if (!(resume ? mr_build_external_resume_arguments(args, sizeof(args),
                                                      &options, path) :
          external ? mr_build_external_player_arguments(args, sizeof(args),
                                                        &options, path)
                   : mr_build_player_arguments(args, sizeof(args), &options,
                                               path, NULL, NULL))) {
        set_info(info, window, "Could not build player arguments.");
        return;
    }
    if (external) {
        /* Remembered for the PiStorm window -> full screen handover in
         * poll_player_status(). */
        strncpy(handover_path, path, sizeof(handover_path) - 1);
        handover_path[sizeof(handover_path) - 1] = 0;
        handover_options = options;
    }
    handover_window = options.display == MR_DISPLAY_PISTORM_WINDOW;
    pistorm_last_launch = external;
    launch_player(program, args, external, info, window);
}

static void start_player(Object *file, Object *mode, Object *c2p,
                         Object *h264, Object *lace, Object *scale,
                         Object *audio_rate, Object *fast_buffer,
                         Object *no_audio, Object *mono_audio,
                         Object *video_mode, Object *info,
                         struct Window *window)
{
    STRPTR full_file = NULL;
    GetAttr(GETFILE_FullFile, file, (ULONG *)&full_file);
    start_player_path((const char *)full_file, mode, c2p, h264, lace, scale,
                      audio_rate, fast_buffer, no_audio, mono_audio,
                      video_mode, info, window);
}



#define MRG_PL_LIST 200
#define MRG_PL_ADD 201
#define MRG_PL_REMOVE 202
#define MRG_PL_CLEAR 203
#define MRG_PL_PLAY 204
#define MRG_PL_LOAD 205
#define MRG_PL_SAVE 206
#define MRG_PL_CLOSE 207

typedef struct mrg_playlist_window {
    Object *window_object;
    struct Window *window;
    Object *list;
    struct List nodes;
    mr_playlist *playlist;
    ULONG sigmask;
    Object *mode, *c2p, *h264, *lace, *scale;
    Object *audio_rate, *fast_buffer, *no_audio, *mono_audio, *video_mode;
    Object *info;
    struct Window *parent_window;
} mrg_playlist_window;

static void mrg_playlist_free_nodes(mrg_playlist_window *p)
{
    struct Node *node;
    while ((node = RemHead(&p->nodes)) != NULL)
        FreeListBrowserNode(node);
}

static struct Node *mrg_playlist_node_at(mrg_playlist_window *p, int index)
{
    struct Node *node;
    int i = 0;
    for (node = p->nodes.lh_Head; node && node->ln_Succ;
         node = node->ln_Succ) {
        if (i++ == index)
            return node;
    }
    return NULL;
}

static void mrg_playlist_rebuild(mrg_playlist_window *p)
{
    int i;
    mrg_playlist_free_nodes(p);
    for (i = 0; i < p->playlist->count; i++) {
        struct Node *node = AllocListBrowserNode(
            1, LBNA_Column, 0, LBNCA_Text,
            (ULONG)p->playlist->names[i], TAG_END);
        if (!node)
            break;
        AddTail(&p->nodes, node);
    }
}

static void mrg_playlist_refresh(mrg_playlist_window *p)
{
    struct Node *selected;
    mrg_playlist_rebuild(p);
    if (!p->window || !p->list)
        return;
    selected = mrg_playlist_node_at(p, p->playlist->selected);
    SetGadgetAttrs((struct Gadget *)p->list, p->window, NULL,
                   LISTBROWSER_Labels, (ULONG)&p->nodes,
                   LISTBROWSER_SelectedNode, (ULONG)selected, TAG_DONE);
}

static void mrg_playlist_set_selected(mrg_playlist_window *p)
{
    struct Node *selected = NULL;
    struct Node *node;
    int i = 0;
    GetAttr(LISTBROWSER_SelectedNode, p->list, (ULONG *)&selected);
    for (node = p->nodes.lh_Head; node && node->ln_Succ;
         node = node->ln_Succ, i++)
        if (node == selected) {
            p->playlist->selected = i;
            return;
        }
}

static void mrg_playlist_add_files(mrg_playlist_window *p)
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

    accepted = AslRequestTags(req, ASLFR_Window, (ULONG)p->window,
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
                    mr_playlist_add(p->playlist, path);
            }
        } else if (req->fr_File && req->fr_File[0]) {
            strncpy(path, req->fr_Drawer ? (const char *)req->fr_Drawer : "",
                    sizeof(path) - 1);
            path[sizeof(path) - 1] = 0;
            if (AddPart((STRPTR)path, req->fr_File, sizeof(path)))
                mr_playlist_add(p->playlist, path);
        }
    }
    FreeAslRequest(req);
    mrg_playlist_refresh(p);
}

static void mrg_playlist_load_m3u(mrg_playlist_window *p)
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
    if (!AslRequestTags(req, ASLFR_Window, (ULONG)p->window,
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
        mr_playlist_add(p->playlist, path);
    }
    fclose(file);
    mrg_playlist_refresh(p);
}

static void mrg_playlist_save_m3u(mrg_playlist_window *p)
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
    if (!AslRequestTags(req, ASLFR_Window, (ULONG)p->window,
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
    for (i = 0; i < p->playlist->count; i++)
        fprintf(file, "%s\n", p->playlist->paths[i]);
    fclose(file);
}

static void mrg_playlist_close(mrg_playlist_window *p)
{
    if (p->window_object) {
        if (p->window)
            RA_CloseWindow(p->window_object);
        DisposeObject(p->window_object);
    }
    mrg_playlist_free_nodes(p);
    p->window_object = NULL;
    p->window = NULL;
    p->list = NULL;
    p->sigmask = 0;
}

static int mrg_playlist_open(mrg_playlist_window *p, mr_playlist *playlist,
                             Object *mode, Object *c2p, Object *h264,
                             Object *lace, Object *scale,
                             Object *audio_rate, Object *fast_buffer,
                             Object *no_audio, Object *mono_audio,
                             Object *video_mode, Object *info,
                             struct Window *parent)
{
    Object *add, *remove, *clear, *play, *load, *save, *close;
    Object *row1, *row2, *layout;
    memset(p, 0, sizeof(*p));
    mr_playlist_list_init(&p->nodes);
    p->playlist = playlist;
    p->mode = mode; p->c2p = c2p; p->h264 = h264;
    p->lace = lace; p->scale = scale;
    p->audio_rate = audio_rate; p->fast_buffer = fast_buffer;
    p->no_audio = no_audio; p->mono_audio = mono_audio;
    p->video_mode = video_mode; p->info = info;
    p->parent_window = parent;
    mrg_playlist_rebuild(p);
    p->list = (Object *)NewObject(LISTBROWSER_GetClass(), NULL,
        GA_ID, MRG_PL_LIST, GA_RelVerify, TRUE,
        LISTBROWSER_Labels, (ULONG)&p->nodes,
        LISTBROWSER_AutoFit, TRUE, LISTBROWSER_ShowSelected, TRUE,
        LISTBROWSER_MinVisible, 12, TAG_DONE);
    add = (Object *)NewObject(BUTTON_GetClass(), NULL,
        GA_ID, MRG_PL_ADD, GA_Text, (ULONG)"Add", GA_RelVerify, TRUE, TAG_DONE);
    remove = (Object *)NewObject(BUTTON_GetClass(), NULL,
        GA_ID, MRG_PL_REMOVE, GA_Text, (ULONG)"Remove", GA_RelVerify, TRUE, TAG_DONE);
    clear = (Object *)NewObject(BUTTON_GetClass(), NULL,
        GA_ID, MRG_PL_CLEAR, GA_Text, (ULONG)"Clear", GA_RelVerify, TRUE, TAG_DONE);
    play = (Object *)NewObject(BUTTON_GetClass(), NULL,
        GA_ID, MRG_PL_PLAY, GA_Text, (ULONG)"Play", GA_RelVerify, TRUE, TAG_DONE);
    load = (Object *)NewObject(BUTTON_GetClass(), NULL,
        GA_ID, MRG_PL_LOAD, GA_Text, (ULONG)"Load M3U", GA_RelVerify, TRUE, TAG_DONE);
    save = (Object *)NewObject(BUTTON_GetClass(), NULL,
        GA_ID, MRG_PL_SAVE, GA_Text, (ULONG)"Save M3U", GA_RelVerify, TRUE, TAG_DONE);
    close = (Object *)NewObject(BUTTON_GetClass(), NULL,
        GA_ID, MRG_PL_CLOSE, GA_Text, (ULONG)"Close", GA_RelVerify, TRUE, TAG_DONE);
    row1 = (Object *)NewObject(LAYOUT_GetClass(), NULL,
        LAYOUT_Orientation, LAYOUT_ORIENT_HORIZ, LAYOUT_SpaceInner, TRUE,
        LAYOUT_AddChild, (ULONG)add, CHILD_WeightedWidth, 0,
        LAYOUT_AddChild, (ULONG)remove, CHILD_WeightedWidth, 0,
        LAYOUT_AddChild, (ULONG)clear, CHILD_WeightedWidth, 0,
        LAYOUT_AddChild, (ULONG)play, CHILD_WeightedWidth, 0, TAG_DONE);
    row2 = (Object *)NewObject(LAYOUT_GetClass(), NULL,
        LAYOUT_Orientation, LAYOUT_ORIENT_HORIZ, LAYOUT_SpaceInner, TRUE,
        LAYOUT_AddChild, (ULONG)load, CHILD_WeightedWidth, 0,
        LAYOUT_AddChild, (ULONG)save, CHILD_WeightedWidth, 0,
        LAYOUT_AddChild, (ULONG)close, CHILD_WeightedWidth, 0, TAG_DONE);
    layout = (Object *)NewObject(LAYOUT_GetClass(), NULL,
        LAYOUT_Orientation, LAYOUT_ORIENT_VERT, LAYOUT_SpaceOuter, TRUE,
        LAYOUT_SpaceInner, TRUE,
        LAYOUT_AddChild, (ULONG)p->list, CHILD_WeightedHeight, 1,
        LAYOUT_AddChild, (ULONG)row1, CHILD_WeightedHeight, 0,
        LAYOUT_AddChild, (ULONG)row2, CHILD_WeightedHeight, 0, TAG_DONE);
    p->window_object = (Object *)NewObject(WINDOW_GetClass(), NULL,
        WA_Title, (ULONG)"MintVID Playlist", WA_Activate, TRUE,
        WA_DepthGadget, TRUE, WA_DragBar, TRUE, WA_CloseGadget, TRUE,
        WA_IDCMP, IDCMP_GADGETUP | IDCMP_CLOSEWINDOW |
                  IDCMP_REFRESHWINDOW,
        WINDOW_Position, WPOS_CENTERSCREEN,
        WINDOW_ParentGroup, (ULONG)layout, TAG_DONE);
    if (!p->list || !add || !remove || !clear || !play || !load || !save ||
        !close || !row1 || !row2 || !layout || !p->window_object)
        goto fail;
    p->window = (struct Window *)RA_OpenWindow(p->window_object);
    if (!p->window)
        goto fail;
    GetAttr(WINDOW_SigMask, p->window_object, &p->sigmask);
    return 1;
fail:
    mrg_playlist_close(p);
    return 0;
}

static void mrg_playlist_handle(mrg_playlist_window *p)
{
    ULONG result;
    UWORD code;
    if (!p->window_object)
        return;
    while ((result = RA_HandleInput(p->window_object, &code)) != WMHI_LASTMSG) {
        switch (result & WMHI_CLASSMASK) {
        case WMHI_CLOSEWINDOW:
            mrg_playlist_close(p);
            return;
        case WMHI_GADGETUP:
            switch (result & WMHI_GADGETMASK) {
            case MRG_PL_LIST:
                mrg_playlist_set_selected(p);
                break;
            case MRG_PL_ADD: mrg_playlist_add_files(p); break;
            case MRG_PL_REMOVE:
                mr_playlist_remove(p->playlist, p->playlist->selected);
                mrg_playlist_refresh(p);
                break;
            case MRG_PL_CLEAR:
                mr_playlist_clear(p->playlist);
                mrg_playlist_refresh(p);
                break;
            case MRG_PL_PLAY:
                if (p->playlist->selected >= 0 &&
                    p->playlist->selected < p->playlist->count) {
                    p->playlist->current = p->playlist->selected;
                    start_player_path(
                        p->playlist->paths[p->playlist->selected], p->mode,
                        p->c2p, p->h264, p->lace, p->scale, p->audio_rate,
                        p->fast_buffer, p->no_audio, p->mono_audio,
                        p->video_mode, p->info, p->parent_window);
                }
                break;
            case MRG_PL_LOAD: mrg_playlist_load_m3u(p); break;
            case MRG_PL_SAVE: mrg_playlist_save_m3u(p); break;
            case MRG_PL_CLOSE: mrg_playlist_close(p); return;
            }
            break;
        }
    }
}

static void free_twitch_favs(struct List *list)
{
    struct Node *node;
    while ((node = RemHead(list)) != NULL)
        FreeListBrowserNode(node);
}

static void fill_twitch_favs(struct List *list)
{
    int i;
    free_twitch_favs(list);
    for (i = 0; i < mr_twitch_fav_count; i++) {
        struct Node *node = AllocListBrowserNode(1, LBNA_Column, 0,
            LBNCA_Text, (ULONG)mr_twitch_favs[i], TAG_DONE);
        if (!node)
            return;
        AddTail(list, node);
    }
}

/* Ask for a Twitch channel and a quality over parent. 1 (and the URL in url)
 * on Watch, Return or a double-clicked favourite; 0 on Cancel, the close gadget or Esc (which an active
 * string gadget swallows, so only once the channel is left). The GadTools
 * controller's version is mr_twitch_dialog() in mr_twitch_gui.h. */
static int twitch_dialog(struct Window *parent, char *url, size_t url_size,
                         const char **why)
{
    struct List qualities, favs;
    Object *channel, *quality, *watch, *cancel, *fav_list, *add, *remove;
    Object *favs_label, *chat, *emotes, *chat_label;
    Object *edit = NULL, *ticks = NULL;
    Object *channel_label, *quality_label;
    Object *buttons = NULL, *layout = NULL, *winobj = NULL;
    struct Window *w = NULL;
    struct Requester block;
    ULONG sigmask = 0, result;
    UWORD code;
    int i, blocked = 0, accepted = 0, done = 0;

    *why = "Could not open the Twitch window.";
    mr_playlist_list_init(&qualities);
    mr_playlist_list_init(&favs);
    mr_twitch_prefs_load();
    fill_twitch_favs(&favs);
    for (i = 0; i < MR_TWITCH_Q_COUNT; i++)
        if (!add_chooser_node(&qualities,
                              (const char *)mr_twitch_quality_labels[i])) {
            free_chooser_nodes(&qualities);
            free_twitch_favs(&favs);
            return 0;
        }

    channel = (Object *)NewObject(STRING_GetClass(), NULL,
        GA_ID, MR_TW_STRING, GA_RelVerify, TRUE, GA_TabCycle, TRUE,
        STRINGA_TextVal, (ULONG)mr_twitch_channel,
        STRINGA_MaxChars, 80, STRINGA_MinVisible, 26, TAG_DONE);
    quality = (Object *)NewObject(CHOOSER_GetClass(), NULL,
        GA_ID, MR_TW_QUALITY, GA_RelVerify, TRUE,
        CHOOSER_Labels, (ULONG)&qualities,
        CHOOSER_Selected, (ULONG)mr_twitch_quality, TAG_DONE);
    watch = (Object *)NewObject(BUTTON_GetClass(), NULL,
        GA_ID, MR_TW_OK, GA_Text, (ULONG)"Watch",
        GA_RelVerify, TRUE, TAG_DONE);
    cancel = (Object *)NewObject(BUTTON_GetClass(), NULL,
        GA_ID, MR_TW_CANCEL, GA_Text, (ULONG)"Cancel",
        GA_RelVerify, TRUE, TAG_DONE);
    fav_list = (Object *)NewObject(LISTBROWSER_GetClass(), NULL,
        GA_ID, MR_TW_FAVS, GA_RelVerify, TRUE,
        LISTBROWSER_Labels, (ULONG)&favs,
        LISTBROWSER_AutoFit, TRUE, LISTBROWSER_ShowSelected, TRUE,
        LISTBROWSER_MinVisible, 6, TAG_DONE);
    add = (Object *)NewObject(BUTTON_GetClass(), NULL,
        GA_ID, MR_TW_ADD, GA_Text, (ULONG)"Add",
        GA_RelVerify, TRUE, TAG_DONE);
    remove = (Object *)NewObject(BUTTON_GetClass(), NULL,
        GA_ID, MR_TW_REMOVE, GA_Text, (ULONG)"Remove",
        GA_RelVerify, TRUE, TAG_DONE);
    chat = (Object *)NewObject(CHECKBOX_GetClass(), NULL,
        GA_ID, MR_TW_CHAT, GA_RelVerify, TRUE,
        GA_Text, (ULONG)"Under picture",
        CHECKBOX_Checked, (ULONG)mr_twitch_chat, TAG_DONE);
    emotes = (Object *)NewObject(CHECKBOX_GetClass(), NULL,
        GA_ID, MR_TW_EMOTES, GA_RelVerify, TRUE,
        GA_Text, (ULONG)"With emotes",
        CHECKBOX_Checked, (ULONG)mr_twitch_emotes, TAG_DONE);
    if (chat && emotes)
        ticks = (Object *)NewObject(LAYOUT_GetClass(), NULL,
            LAYOUT_Orientation, LAYOUT_ORIENT_HORIZ, LAYOUT_SpaceInner, TRUE,
            LAYOUT_AddChild, (ULONG)chat,
            LAYOUT_AddChild, (ULONG)emotes, TAG_DONE);
    chat_label = (Object *)NewObject(LABEL_GetClass(), NULL,
        LABEL_Text, (ULONG)"Chat", TAG_DONE);
    favs_label = (Object *)NewObject(LABEL_GetClass(), NULL,
        LABEL_Text, (ULONG)"Favourites", TAG_DONE);
    channel_label = (Object *)NewObject(LABEL_GetClass(), NULL,
        LABEL_Text, (ULONG)"Channel", TAG_DONE);
    quality_label = (Object *)NewObject(LABEL_GetClass(), NULL,
        LABEL_Text, (ULONG)"Quality", TAG_DONE);
    if (add && remove)
        edit = (Object *)NewObject(LAYOUT_GetClass(), NULL,
            LAYOUT_Orientation, LAYOUT_ORIENT_HORIZ, LAYOUT_SpaceInner, TRUE,
            LAYOUT_EvenSize, TRUE,
            LAYOUT_AddChild, (ULONG)add,
            LAYOUT_AddChild, (ULONG)remove, TAG_DONE);
    if (channel && quality && watch && cancel && channel_label &&
        quality_label && fav_list && favs_label && ticks && chat_label && edit)
        buttons = (Object *)NewObject(LAYOUT_GetClass(), NULL,
            LAYOUT_Orientation, LAYOUT_ORIENT_HORIZ, LAYOUT_SpaceInner, TRUE,
            LAYOUT_EvenSize, TRUE,
            LAYOUT_AddChild, (ULONG)watch,
            LAYOUT_AddChild, (ULONG)cancel, TAG_DONE);
    if (buttons)
        layout = (Object *)NewObject(LAYOUT_GetClass(), NULL,
            LAYOUT_Orientation, LAYOUT_ORIENT_VERT, LAYOUT_SpaceOuter, TRUE,
            LAYOUT_SpaceInner, TRUE,
            LAYOUT_AddChild, (ULONG)channel,
            CHILD_WeightedHeight, 0, CHILD_Label, (ULONG)channel_label,
            LAYOUT_AddChild, (ULONG)quality,
            CHILD_WeightedHeight, 0, CHILD_Label, (ULONG)quality_label,
            LAYOUT_AddChild, (ULONG)ticks,
            CHILD_WeightedHeight, 0, CHILD_Label, (ULONG)chat_label,
            LAYOUT_AddChild, (ULONG)fav_list,
            CHILD_Label, (ULONG)favs_label,
            LAYOUT_AddChild, (ULONG)edit,
            CHILD_WeightedHeight, 0,
            LAYOUT_AddChild, (ULONG)buttons,
            CHILD_WeightedHeight, 0, TAG_DONE);
    if (layout)
        winobj = (Object *)NewObject(WINDOW_GetClass(), NULL,
            WA_Title, (ULONG)"MintVID Twitch", WA_Activate, TRUE,
            WA_DepthGadget, TRUE, WA_DragBar, TRUE, WA_CloseGadget, TRUE,
            WA_CustomScreen, (ULONG)parent->WScreen,
            WA_IDCMP, IDCMP_GADGETUP | IDCMP_CLOSEWINDOW |
                      IDCMP_REFRESHWINDOW | IDCMP_VANILLAKEY,
            WINDOW_RefWindow, (ULONG)parent,
            WINDOW_Position, WPOS_CENTERWINDOW,
            WINDOW_ParentGroup, (ULONG)layout, TAG_DONE);
    if (winobj)
        w = (struct Window *)RA_OpenWindow(winobj);
    if (w) {
        *why = NULL;
        blocked = mr_twitch_block_parent(parent, &block);
        GetAttr(WINDOW_SigMask, winobj, &sigmask);
        ActivateLayoutGadget((struct Gadget *)layout, w, NULL,
                             (ULONG)channel);
    } else
        done = 1;

    while (!done) {
        Wait(sigmask);
        while (!done &&
               (result = RA_HandleInput(winobj, &code)) != WMHI_LASTMSG) {
            switch (result & WMHI_CLASSMASK) {
            case WMHI_CLOSEWINDOW:
                done = 1;
                break;
            case WMHI_VANILLAKEY:
                if ((result & WMHI_KEYMASK) == 27)
                    done = 1;
                break;
            case WMHI_GADGETUP: {
                ULONG id = result & WMHI_GADGETMASK;
                /* Tab also ends the string gadget (code 9); Return is 0. */
                int play = id == MR_TW_OK ||
                           (id == MR_TW_STRING && code != 9);
                if (id == MR_TW_CANCEL)
                    done = 1;
                else if (id == MR_TW_FAVS) {
                    ULONG event = 0;
                    LONG at = -1;
                    GetAttr(LISTBROWSER_Selected, fav_list, (ULONG *)&at);
                    GetAttr(LISTBROWSER_RelEvent, fav_list, &event);
                    if (at >= 0 && at < mr_twitch_fav_count) {
                        SetGadgetAttrs((struct Gadget *)channel, w, NULL,
                                       STRINGA_TextVal,
                                       (ULONG)mr_twitch_favs[at], TAG_DONE);
                        play = event == LBRE_DOUBLECLICK;
                    }
                } else if (id == MR_TW_ADD || id == MR_TW_REMOVE) {
                    LONG at = -1;
                    int changed;
                    if (id == MR_TW_ADD) {
                        ULONG text = 0;
                        GetAttr(STRINGA_TextVal, channel, &text);
                        at = text ? mr_twitch_fav_add((const char *)text) : -1;
                        changed = at >= 0;
                    } else {
                        GetAttr(LISTBROWSER_Selected, fav_list, (ULONG *)&at);
                        changed = mr_twitch_fav_remove((int)at);
                        at = -1;
                    }
                    if (changed) {
                        SetGadgetAttrs((struct Gadget *)fav_list, w, NULL,
                                       LISTBROWSER_Labels, ~0UL, TAG_DONE);
                        fill_twitch_favs(&favs);
                        SetGadgetAttrs((struct Gadget *)fav_list, w, NULL,
                                       LISTBROWSER_Labels, (ULONG)&favs,
                                       LISTBROWSER_Selected, (ULONG)at,
                                       at >= 0 ? LISTBROWSER_MakeVisible
                                               : TAG_IGNORE, (ULONG)at,
                                       TAG_DONE);
                        mr_twitch_prefs_save();
                    } else
                        DisplayBeep(w->WScreen);
                }
                if (play) {
                    ULONG text = 0, selected = 0, checked = 0, pictures = 0;
                    GetAttr(STRINGA_TextVal, channel, &text);
                    GetAttr(CHOOSER_Selected, quality, &selected);
                    GetAttr(CHECKBOX_Checked, chat, &checked);
                    GetAttr(CHECKBOX_Checked, emotes, &pictures);
                    if (text && mr_twitch_accept((const char *)text,
                                                 (int)selected,
                                                 checked != 0, pictures != 0,
                                                 url, url_size))
                        accepted = done = 1;
                    else {
                        DisplayBeep(w->WScreen);
                        ActivateLayoutGadget((struct Gadget *)layout, w,
                                             NULL, (ULONG)channel);
                    }
                }
                break;
            }
            }
        }
    }

    if (blocked)
        EndRequest(&block, parent);
    /* Each object belongs to the one it was added to. */
    if (winobj)
        DisposeObject(winobj);
    else if (layout)
        DisposeObject(layout);
    else {
        if (buttons)
            DisposeObject(buttons);
        else {
            if (watch) DisposeObject(watch);
            if (cancel) DisposeObject(cancel);
        }
        if (edit)
            DisposeObject(edit);
        else {
            if (add) DisposeObject(add);
            if (remove) DisposeObject(remove);
        }
        if (fav_list) DisposeObject(fav_list);
        if (favs_label) DisposeObject(favs_label);
        if (ticks)
            DisposeObject(ticks);
        else {
            if (chat) DisposeObject(chat);
            if (emotes) DisposeObject(emotes);
        }
        if (chat_label) DisposeObject(chat_label);
        if (channel) DisposeObject(channel);
        if (quality) DisposeObject(quality);
        if (channel_label) DisposeObject(channel_label);
        if (quality_label) DisposeObject(quality_label);
    }
    free_chooser_nodes(&qualities);
    free_twitch_favs(&favs);
    return accepted;
}

static void apply_gui_volume(Object *slider)
{
    ULONG level = 64;
    if (slider) {
        GetAttr(SLIDER_Level, slider, &level);
        mr_player_control_set_volume(level);
    }
}

int main(void)
{
    Object *window_object;
    Object *file;
    Object *mode;
    Object *c2p;
    Object *h264;
    Object *lace;
    Object *scale;
    Object *audio_rate;
    Object *fast_buffer;
    Object *no_audio;
    Object *mono_audio;
    Object *video_mode;
    Object *info;
    Object *layout;
    Object *controls;
    Object *controls_top;
    Object *controls_bottom;
    Object *buttons;
    Object *transport;
    Object *services;
    Object *file_label;
    Object *display_label;
    Object *c2p_label;
    Object *h264_label;
    Object *scale_label;
    Object *audio_rate_label;
    Object *fast_buffer_label;
    Object *video_mode_label;
    Object *play_button;
    Object *pause_button;
    Object *stop_button;
    Object *ff_button;
    Object *iptv_button;
    Object *youtube_button;
    Object *twitch_button;
    Object *volume_slider;
    Object *playlist_button;
    struct Window *window;
    mr_playlist playlist;
    mrg_playlist_window playlist_gui;
    mr_master_options_port *master_options;
    mr_gui_menu app_menu;
    struct List modes;
    struct List c2p_modes;
    struct List h264_modes;
    struct List scale_modes;
    struct List skip_after_modes;
    Object *skip_after_label;
    struct List audio_out_modes;
    struct List smoosh_modes;
    Object *smoosh_label;
    Object *audio_out_label;
    Object *controls_extra;
    struct List audio_rate_modes;
    struct List fast_buffer_modes;
    struct List video_modes;
    ULONG sigmask;
    ULONG result;
    ULONG signals;
    ULONG timermask;
    UWORD code;
    int status;
    int have_rtg;
    int default_mode;
    char initial_drawer[256];
    int have_initial_drawer;
    mr_play_options saved_options;
    int have_saved_options;
    ULONG initial_c2p, initial_h264, initial_laced, initial_scale;
    ULONG initial_audio_rate, initial_fast_buffer, initial_no_audio;
    ULONG initial_mono_audio, initial_video_mode, initial_skip_after;
    ULONG initial_audio_out;
    ULONG initial_smoosh;

    window_object = NULL;
    timermask = 0;
    file = NULL;
    mode = NULL;
    c2p = NULL;
    h264 = NULL;
    lace = NULL;
    scale = NULL;
    scale_label = NULL;
    audio_rate = NULL;
    fast_buffer = NULL;
    no_audio = NULL;
    mono_audio = NULL;
    video_mode = NULL;
    info = NULL;
    layout = NULL;
    controls = NULL;
    controls_top = NULL;
    controls_bottom = NULL;
    buttons = NULL;
    transport = NULL;
    services = NULL;
    file_label = NULL;
    display_label = NULL;
    c2p_label = NULL;
    h264_label = NULL;
    audio_rate_label = NULL;
    fast_buffer_label = NULL;
    video_mode_label = NULL;
    play_button = NULL;
    pause_button = NULL;
    stop_button = NULL;
    ff_button = NULL;
    iptv_button = NULL;
    youtube_button = NULL;
    twitch_button = NULL;
    volume_slider = NULL;
    playlist_button = NULL;
    memset(&playlist_gui, 0, sizeof(playlist_gui));
    mr_playlist_init(&playlist);
    window = NULL;
    master_options = NULL;
    memset(&app_menu, 0, sizeof(app_menu));
    status = RETURN_FAIL;
    have_rtg = 0;
    default_mode = 0;
    mode_count = 0;

    modes.lh_Head = (struct Node *)&modes.lh_Tail;
    modes.lh_Tail = NULL;
    modes.lh_TailPred = (struct Node *)&modes.lh_Head;
    c2p_modes.lh_Head = (struct Node *)&c2p_modes.lh_Tail;
    c2p_modes.lh_Tail = NULL;
    c2p_modes.lh_TailPred = (struct Node *)&c2p_modes.lh_Head;
    h264_modes.lh_Head = (struct Node *)&h264_modes.lh_Tail;
    h264_modes.lh_Tail = NULL;
    h264_modes.lh_TailPred = (struct Node *)&h264_modes.lh_Head;
    scale_modes.lh_Head = (struct Node *)&scale_modes.lh_Tail;
    scale_modes.lh_Tail = NULL;
    scale_modes.lh_TailPred = (struct Node *)&scale_modes.lh_Head;
    skip_after_modes.lh_Head = (struct Node *)&skip_after_modes.lh_Tail;
    skip_after_modes.lh_Tail = NULL;
    skip_after_modes.lh_TailPred = (struct Node *)&skip_after_modes.lh_Head;
    skip_after_label = NULL;
    g_skip_after = NULL;
    audio_out_modes.lh_Head = (struct Node *)&audio_out_modes.lh_Tail;
    audio_out_modes.lh_Tail = NULL;
    audio_out_modes.lh_TailPred = (struct Node *)&audio_out_modes.lh_Head;
    audio_out_label = NULL;
    g_audio_out = NULL;
    audio_out_count = 0;
    smoosh_modes.lh_Head = (struct Node *)&smoosh_modes.lh_Tail;
    smoosh_modes.lh_Tail = NULL;
    smoosh_modes.lh_TailPred = (struct Node *)&smoosh_modes.lh_Head;
    smoosh_label = NULL;
    g_smoosh = NULL;
    g_videocore = NULL;
    controls_extra = NULL;
    audio_rate_modes.lh_Head = (struct Node *)&audio_rate_modes.lh_Tail;
    audio_rate_modes.lh_Tail = NULL;
    audio_rate_modes.lh_TailPred = (struct Node *)&audio_rate_modes.lh_Head;
    fast_buffer_modes.lh_Head = (struct Node *)&fast_buffer_modes.lh_Tail;
    fast_buffer_modes.lh_Tail = NULL;
    fast_buffer_modes.lh_TailPred = (struct Node *)&fast_buffer_modes.lh_Head;
    video_modes.lh_Head = (struct Node *)&video_modes.lh_Tail;
    video_modes.lh_Tail = NULL;
    video_modes.lh_TailPred = (struct Node *)&video_modes.lh_Head;

    if (!open_reaction_classes()) {
        fprintf(stderr, "MintVID: ReAction V%ld classes are not available.\n",
                (long)MRGUI_CLASS_VERSION);
        goto cleanup;
    }

    have_rtg = default_screen_is_rtg();
    if (chipset_has_aga()) {
        if (!add_mode_node(&modes, "AGA (256 colours)", MR_DISPLAY_AGA) ||
            !add_mode_node(&modes, "ECS (32 colours)", MR_DISPLAY_AGA_ECS32) ||
            !add_mode_node(&modes, "ECS (16 colours)", MR_DISPLAY_AGA_ECS16) ||
            !add_mode_node(&modes, "ECS (EHB, 64 colours)", MR_DISPLAY_AGA_EHB))
            goto cleanup;
    } else if (!add_mode_node(&modes,
                              chipset_has_ecs_denise() ? "ECS (32 colours)" :
                                                         "OCS (32 colours)",
                              MR_DISPLAY_AGA) ||
               !add_mode_node(&modes, "ECS (EHB, 64 colours)",
                              MR_DISPLAY_AGA_EHB))
        goto cleanup;
    if (!add_mode_node(&modes, "HAM6", MR_DISPLAY_HAM6) ||
        !add_mode_node(&modes, "HAM6 (Dither)", MR_DISPLAY_HAM6_DITHER) ||
        (chipset_has_aga() &&
         !add_mode_node(&modes, "HAM8", MR_DISPLAY_HAM8)) ||
        (chipset_has_aga() &&
         !add_mode_node(&modes, "HAM8 (Dither)", MR_DISPLAY_HAM8_DITHER)) ||
        /* Video in a Workbench window with shared pens, full or half size.
         * Only offered on a native-chipset (AGA/ECS/OCS) Workbench: an RTG
         * one has RTG (WritePixel) and RTG (Half). */
        (!have_rtg && !add_mode_node(&modes,
             chipset_has_aga() ? "AGA (Window)" :
             chipset_has_ecs_denise() ? "ECS (Window)" : "OCS (Window)",
             MR_DISPLAY_AGA_WINDOW)) ||
        (!have_rtg && !add_mode_node(&modes,
             chipset_has_aga() ? "AGA (Window Half)" :
             chipset_has_ecs_denise() ? "ECS (Window Half)" :
                                        "OCS (Window Half)",
             MR_DISPLAY_AGA_WINDOW_HALF)) ||
        (have_rtg && !add_mode_node(&modes, "RTG (WritePixel)", MR_DISPLAY_CGX)) ||
        /* Half-resolution WritePixel for boards with no working P96
         * overlay (PiStorm): a quarter of the YUV->RGB and blit work. */
        (have_rtg && !add_mode_node(&modes, "RTG (Half)", MR_DISPLAY_RTG_HALF)) ||
        (have_rtg && !add_mode_node(&modes, "P96 (Windowed)", MR_DISPLAY_P96)) ||
        (have_rtg && !add_mode_node(&modes, "P96 (Fullscreen)",
                                    MR_DISPLAY_P96_FULLSCREEN)))
        goto cleanup;
    /* P96 (with its own hardware-overlay-first backend chain - see
     * amiga/display_p96pip.c) is the fastest choice when available, ahead
     * of plain WritePixel and AGA/HAM - default to it rather than
     * WritePixel. */
    if (have_rtg) default_mode = (int)mode_count - 1;
    /* PiStorm VideoCore playback, only when the external player is here.
     * Never the default. Sound always goes through Paula (MintVID's
     * decoders), so a stock Emu68 kernel is enough. */
    if (pistorm_player_available() &&
        (!add_mode_node(&modes, "PiStorm (VideoCore)",
                        MR_DISPLAY_PISTORM) ||
         !add_mode_node(&modes, "PiStorm (VideoCore, window)",
                        MR_DISPLAY_PISTORM_WINDOW)))
        goto cleanup;
    /* Audio only, listed last so it never becomes the hardware default.
     * It sits here rather than under Video so it is easy to find; Video,
     * Skip after and VQ grey out under it (update_skip_after()). */
    if (!add_mode_node(&modes, "No Video (audio only)", MR_DISPLAY_NONE))
        goto cleanup;
    if (!add_c2p_node(&c2p_modes, "Standard", MR_C2P_STANDARD) ||
        (mr_akiko_available() &&
         !add_c2p_node(&c2p_modes, "CD32", MR_C2P_AKIKO)) ||
        !add_c2p_node(&c2p_modes, "Kalms (fastest)", MR_C2P_KALMS) ||
        /* The only other --2x-and-scale_2x-independent backend besides
         * Kalms - i.e. the one non-CD32 choice that actually qualifies for
         * Copper 2x (display_aga.c's copper_vdouble excludes Kalms/WPA/
         * Standard entirely, since only this portable mr_c2p8 kernel,
         * --riva-c2p and Akiko take an arbitrary output stride). Was never
         * exposed here before, silently leaving Copper 2x with no reachable
         * qualifying c2p choice on a non-CD32 machine. */
        !add_c2p_node(&c2p_modes, "Portable", MR_C2P_WPA)
        || !add_c2p_node(&c2p_modes, "Shadow", MR_C2P_SHADOW)
        || !add_c2p_node(&c2p_modes, "Fused32", MR_C2P_FUSED32)
#ifdef MR_KALMS_040
        || !add_c2p_node(&c2p_modes, "Direct", MR_C2P_DIRECT)
#endif
       )
        goto cleanup;
    if (!add_chooser_node(&h264_modes, "Auto") ||
        !add_chooser_node(&h264_modes, "Quality") ||
        !add_chooser_node(&h264_modes, "Balanced") ||
        !add_chooser_node(&h264_modes, "Fast") ||
        !add_chooser_node(&h264_modes, "Turbo") ||
        !add_chooser_node(&h264_modes, "Turbo+") ||
        !add_chooser_node(&h264_modes, "Smoosh") ||
        !add_chooser_node(&h264_modes, "Adaptive"))
        goto cleanup;
    if (!add_chooser_node(&skip_after_modes, "0.2s") ||
        !add_chooser_node(&skip_after_modes, "0.5s") ||
        !add_chooser_node(&skip_after_modes, "0.7s") ||
        !add_chooser_node(&skip_after_modes, "1.0s") ||
        !add_chooser_node(&skip_after_modes, "1.5s") ||
        !add_chooser_node(&skip_after_modes, "2.0s"))
        goto cleanup;
    /* Rows are fixed, unlike mode/c2p - no value-array indirection needed;
     * read_play_options() and update_mode_controls() both hard-code
     * 0=None, 1=2x, 2=Copper 2x to match this exact order. */
    if (!add_chooser_node(&scale_modes, "None") ||
        !add_chooser_node(&scale_modes, "2x") ||
        !add_chooser_node(&scale_modes, "Copper 2x"))
        goto cleanup;
    if (!add_chooser_node(&audio_rate_modes, "Normal") ||
        !add_chooser_node(&audio_rate_modes, "Low"))
        goto cleanup;
    if (mr_ahi_available()) {
        mr_audio_output out;
        for (out = MR_AUDIO_OUT_PAULA;
             out < MR_AUDIO_OUT_AHI0 + MR_AUDIO_OUT_AHI_UNITS;
             out = (mr_audio_output)(out + 1)) {
            if (!add_chooser_node(&audio_out_modes, mr_audio_output_name(out)))
                goto cleanup;
            audio_out_values[audio_out_count++] = out;
        }
    }
    if (!add_chooser_node(&fast_buffer_modes, "Auto") ||
        !add_chooser_node(&fast_buffer_modes, "Off") ||
        !add_chooser_node(&fast_buffer_modes, "4 MB") ||
        !add_chooser_node(&fast_buffer_modes, "8 MB") ||
        !add_chooser_node(&fast_buffer_modes, "16 MB") ||
        !add_chooser_node(&fast_buffer_modes, "32 MB") ||
        !add_chooser_node(&fast_buffer_modes, "64 MB"))
        goto cleanup;
    /* Rows are fixed, like Scale: 0=All Frames, 1=Skip Frames -
     * read_play_options() hard-codes this exact order. All Frames (never
     * skip a decoded frame purely for falling behind the playback clock -
     * see mr_play_options.h's own throughput field) is the default and the
     * real-hardware-confirmed fix for a live/network stream that can't
     * decode in real time; see CLAUDE.md's "Live HLS playback stall
     * notes". */
    if (!add_chooser_node(&video_modes, "All Frames") ||
        !add_chooser_node(&video_modes, "Skip Frames"))
        goto cleanup;

    /* Restore the last-saved controller settings (mr_saved_options.h),
     * falling back to today's hardware-detected defaults field by field
     * when there's nothing saved yet, or a saved value no longer fits this
     * session (e.g. a saved display mode that isn't in modes[] this run -
     * mode_row() reports that with -1 rather than a fallback row, unlike
     * c2p_row()). update_mode_controls(), called once window_open()
     * finishes below, already clamps any combination that isn't actually
     * eligible (Copper 2x needing a qualifying c2p/mode, etc.) - the same
     * safety net a manual click through these controls relies on. */
    have_saved_options = mr_saved_options_load(&saved_options);
    if (have_saved_options) {
        /* Settings saved by the old Video: Off row have no_video set with
         * an ordinary display; they now mean the No Video display. */
        int saved_mode_row = mode_row(saved_options.no_video
                                      ? MR_DISPLAY_NONE
                                      : saved_options.display);
        if (saved_mode_row >= 0)
            default_mode = saved_mode_row;
    }
    initial_c2p = have_saved_options ? c2p_row(saved_options.c2p)
                                     : c2p_row(MR_C2P_KALMS);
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
    initial_skip_after = skip_after_row(have_saved_options
                                        ? saved_options.skip_trigger_ms
                                        : MR_SKIP_TRIGGER_DEFAULT_MS);
    initial_smoosh = have_saved_options &&
                     saved_options.smoosh_style <= MR_SMOOSH_DEBLOCK
                   ? (ULONG)saved_options.smoosh_style : 0;
    initial_audio_out = 0;
    if (have_saved_options) {
        ULONG row;
        for (row = 0; row < audio_out_count; row++)
            if (audio_out_values[row] == saved_options.audio_out)
                initial_audio_out = row;
    }

    /* Seed the embedded file requester's starting drawer from the last one
     * used, saved via mr_last_dir_save() in update_file_info() below.
     * GETFILE_Drawer is a real ReAction getfile.gadget tag, but - like every
     * NDK-only detail in this file - there is no AmigaOS toolchain on this
     * dev host to check its exact behaviour against (see CLAUDE.md's
     * "Validate against ffmpeg" section); the real m68k-amigaos-gcc CI build
     * and a real-hardware run are what actually confirm it. */
    have_initial_drawer = mr_last_dir_load(initial_drawer,
                                           sizeof(initial_drawer));
    file = have_initial_drawer
        ? (Object *)NewObject(GETFILE_GetClass(), NULL,
                              GA_ID, G_FILE,
                              GA_RelVerify, TRUE,
                              GETFILE_TitleText, (ULONG)"Choose a video",
                              GETFILE_Pattern, (ULONG)MR_VIDEO_FILE_PATTERN,
                              GETFILE_DoPatterns, TRUE,
                              GETFILE_ReadOnly, TRUE,
                              GETFILE_DrawersOnly, FALSE,
                              GETFILE_Drawer, (ULONG)initial_drawer,
                              TAG_DONE)
        : (Object *)NewObject(GETFILE_GetClass(), NULL,
                              GA_ID, G_FILE,
                              GA_RelVerify, TRUE,
                              GETFILE_TitleText, (ULONG)"Choose a video",
                              GETFILE_Pattern, (ULONG)MR_VIDEO_FILE_PATTERN,
                              GETFILE_DoPatterns, TRUE,
                              GETFILE_ReadOnly, TRUE,
                              GETFILE_DrawersOnly, FALSE,
                              TAG_DONE);
    mode = (Object *)NewObject(CHOOSER_GetClass(), NULL,
                               GA_ID, G_MODE,
                               GA_RelVerify, TRUE,
                               CHOOSER_Labels, (ULONG)&modes,
                               CHOOSER_Selected, default_mode,
                               TAG_DONE);
    c2p = (Object *)NewObject(CHOOSER_GetClass(), NULL,
                              GA_ID, G_C2P,
                              GA_RelVerify, TRUE,
                              CHOOSER_Labels, (ULONG)&c2p_modes,
                              CHOOSER_Selected, initial_c2p,
                              TAG_DONE);
    h264 = (Object *)NewObject(CHOOSER_GetClass(), NULL,
                               GA_ID, G_H264,
                               GA_RelVerify, TRUE,
                               CHOOSER_Labels, (ULONG)&h264_modes,
                               CHOOSER_Selected, initial_h264,
                               TAG_DONE);
    lace = (Object *)NewObject(CHECKBOX_GetClass(), NULL,
                               GA_ID, G_LACE,
                               GA_Text, (ULONG)"Laced",
                               GA_RelVerify, TRUE,
                               CHECKBOX_Checked, initial_laced,
                               TAG_DONE);
    scale = (Object *)NewObject(CHOOSER_GetClass(), NULL,
                                GA_ID, G_SCALE,
                                GA_RelVerify, TRUE,
                                CHOOSER_Labels, (ULONG)&scale_modes,
                                CHOOSER_Selected, initial_scale,
                                TAG_DONE);
    scale_label = (Object *)NewObject(LABEL_GetClass(), NULL,
                                      LABEL_Text, (ULONG)"Scale",
                                      TAG_DONE);
    audio_rate = (Object *)NewObject(CHOOSER_GetClass(), NULL,
                                     GA_ID, G_AUDIO_RATE,
                                     GA_RelVerify, TRUE,
                                     CHOOSER_Labels, (ULONG)&audio_rate_modes,
                                     CHOOSER_Selected, initial_audio_rate,
                                     TAG_DONE);
    fast_buffer = (Object *)NewObject(CHOOSER_GetClass(), NULL,
                                      GA_ID, G_FAST_BUFFER,
                                      GA_RelVerify, TRUE,
                                      CHOOSER_Labels, (ULONG)&fast_buffer_modes,
                                      CHOOSER_Selected, initial_fast_buffer,
                                      TAG_DONE);
    no_audio = (Object *)NewObject(CHECKBOX_GetClass(), NULL,
                                   GA_ID, G_NO_AUDIO,
                                   GA_Text, (ULONG)"No audio",
                                   GA_RelVerify, TRUE,
                                   CHECKBOX_Checked, initial_no_audio,
                                   TAG_DONE);
    mono_audio = (Object *)NewObject(CHECKBOX_GetClass(), NULL,
                                     GA_ID, G_MONO_AUDIO,
                                     GA_Text, (ULONG)"Mono audio",
                                     GA_RelVerify, TRUE,
                                     CHECKBOX_Checked, initial_mono_audio,
                                     TAG_DONE);
    video_mode = (Object *)NewObject(CHOOSER_GetClass(), NULL,
                                     GA_ID, G_VIDEO_MODE,
                                     GA_RelVerify, TRUE,
                                     CHOOSER_Labels, (ULONG)&video_modes,
                                     CHOOSER_Selected, initial_video_mode,
                                     TAG_DONE);
    g_skip_after = (Object *)NewObject(CHOOSER_GetClass(), NULL,
                                       GA_ID, G_SKIP_AFTER,
                                       GA_RelVerify, TRUE,
                                       CHOOSER_Labels, (ULONG)&skip_after_modes,
                                       CHOOSER_Selected, initial_skip_after,
                                       TAG_DONE);
    skip_after_label = (Object *)NewObject(LABEL_GetClass(), NULL,
                                           LABEL_Text, (ULONG)"Skip after",
                                           TAG_DONE);
    /* Smear/Clean/Deblock rows match MR_SMOOSH_* (mr_play_options.h). */
    if (!add_chooser_node(&smoosh_modes, "Smear") ||
        !add_chooser_node(&smoosh_modes, "Clean") ||
        !add_chooser_node(&smoosh_modes, "Deblock"))
        goto cleanup;
    g_smoosh = (Object *)NewObject(CHOOSER_GetClass(), NULL,
                                   GA_ID, G_SMOOSH,
                                   GA_RelVerify, TRUE,
                                   CHOOSER_Labels, (ULONG)&smoosh_modes,
                                   CHOOSER_Selected, initial_smoosh,
                                   TAG_DONE);
    smoosh_label = (Object *)NewObject(LABEL_GetClass(), NULL,
                                       LABEL_Text, (ULONG)"Smoosh",
                                       TAG_DONE);
    if (!g_smoosh || !smoosh_label)
        goto cleanup;
    if (audio_out_count) {
        g_audio_out = (Object *)NewObject(CHOOSER_GetClass(), NULL,
                                          GA_ID, G_AUDIO_OUT,
                                          GA_RelVerify, TRUE,
                                          CHOOSER_Labels, (ULONG)&audio_out_modes,
                                          CHOOSER_Selected, initial_audio_out,
                                          TAG_DONE);
        audio_out_label = (Object *)NewObject(LABEL_GetClass(), NULL,
                                              LABEL_Text, (ULONG)"Audio output",
                                              TAG_DONE);
        if (!g_audio_out || !audio_out_label)
            goto cleanup;
    }
    if (mr_videocore_available()) {
        g_videocore = (Object *)NewObject(CHECKBOX_GetClass(), NULL,
                                          GA_ID, G_VIDEOCORE,
                                          GA_Text, (ULONG)"VideoCore decoding",
                                          GA_RelVerify, TRUE,
                                          CHECKBOX_Checked,
                                          !(have_saved_options &&
                                            saved_options.no_videocore),
                                          TAG_DONE);
        if (!g_videocore)
            goto cleanup;
    }
    info = (Object *)NewObject(STRING_GetClass(), NULL,
                               GA_ReadOnly, TRUE,
                               STRINGA_TextVal, (ULONG)"No file selected",
                               STRINGA_MaxChars, 640,
                               TAG_DONE);
    file_label = (Object *)NewObject(LABEL_GetClass(), NULL,
                                     LABEL_Text, (ULONG)"File",
                                     TAG_DONE);
    display_label = (Object *)NewObject(LABEL_GetClass(), NULL,
                                        LABEL_Text, (ULONG)"Display",
                                        TAG_DONE);
    c2p_label = (Object *)NewObject(LABEL_GetClass(), NULL,
                                    LABEL_Text, (ULONG)"C2P",
                                    TAG_DONE);
    /* "VQ" (Video Quality), not "H.264" - still H.264's own speed dial
     * internally (h264_performance/G_H264/MR_H264_PERF_*, unrenamed - see
     * CLAUDE.md's "DV decode speed" notes), but now also drives DV's
     * mr_dv_set_speed_mode() generically via mr_video_quality_prefers_fast()
     * (core/mr_play_options.c), so the on-screen label no longer names one
     * specific codec. */
    h264_label = (Object *)NewObject(LABEL_GetClass(), NULL,
                                     LABEL_Text, (ULONG)"VQ",
                                     TAG_DONE);
    audio_rate_label = (Object *)NewObject(LABEL_GetClass(), NULL,
                                           LABEL_Text, (ULONG)"Audio rate",
                                           TAG_DONE);
    fast_buffer_label = (Object *)NewObject(LABEL_GetClass(), NULL,
                                            LABEL_Text, (ULONG)"Fast buffer",
                                            TAG_DONE);
    video_mode_label = (Object *)NewObject(LABEL_GetClass(), NULL,
                                           LABEL_Text, (ULONG)"Video",
                                           TAG_DONE);

    if (!file || !mode || !c2p || !h264 || !lace || !scale ||
        !audio_rate || !fast_buffer || !no_audio || !mono_audio ||
        !video_mode || !g_skip_after || !skip_after_label || !info ||
        !file_label || !display_label || !c2p_label || !h264_label ||
        !scale_label || !audio_rate_label || !fast_buffer_label ||
        !video_mode_label)
        goto cleanup;

    /* Keep the option area comfortably inside a 640-pixel A1200 Workbench.
     * The tightly-related display/C2P/H.264 controls stay together on the
     * first row; audio and buffering live on the second row. Scale (None/
     * 2x/Copper 2x) replaces the old separate 2x and Copper 2x checkboxes -
     * Copper only ever does anything on top of 2x, and only for a c2p/
     * display combination that supports it (update_mode_controls() snaps
     * the selection back to plain 2x otherwise), so one three-way chooser
     * reads better than two checkboxes whose relationship wasn't visible. */
    controls_top = (Object *)NewObject(LAYOUT_GetClass(), NULL,
                                       LAYOUT_Orientation, LAYOUT_ORIENT_HORIZ,
                                       LAYOUT_SpaceInner, TRUE,
                                       LAYOUT_AddChild, (ULONG)mode,
                                       CHILD_Label, (ULONG)display_label,
                                       LAYOUT_AddChild, (ULONG)c2p,
                                       CHILD_Label, (ULONG)c2p_label,
                                       LAYOUT_AddChild, (ULONG)h264,
                                       CHILD_Label, (ULONG)h264_label,
                                       LAYOUT_AddChild, (ULONG)lace,
                                       CHILD_WeightedWidth, 0,
                                       LAYOUT_AddChild, (ULONG)scale,
                                       CHILD_Label, (ULONG)scale_label,
                                       TAG_DONE);
    if (!controls_top)
        goto cleanup;

    controls_bottom = (Object *)NewObject(LAYOUT_GetClass(), NULL,
                                          LAYOUT_Orientation,
                                          LAYOUT_ORIENT_HORIZ,
                                          LAYOUT_SpaceInner, TRUE,
                                          LAYOUT_AddChild, (ULONG)audio_rate,
                                          CHILD_Label, (ULONG)audio_rate_label,
                                          LAYOUT_AddChild, (ULONG)fast_buffer,
                                          CHILD_Label, (ULONG)fast_buffer_label,
                                          LAYOUT_AddChild, (ULONG)no_audio,
                                          CHILD_WeightedWidth, 0,
                                          LAYOUT_AddChild, (ULONG)mono_audio,
                                          CHILD_WeightedWidth, 0,
                                          LAYOUT_AddChild, (ULONG)video_mode,
                                          CHILD_Label, (ULONG)video_mode_label,
                                          LAYOUT_AddChild, (ULONG)g_skip_after,
                                          CHILD_Label, (ULONG)skip_after_label,
                                          TAG_DONE);
    if (!controls_bottom)
        goto cleanup;

    /* Audio output and VideoCore decoding get a third row rather than
     * squeezing the full second one past 640 pixels, at their natural
     * widths on the left; each is there only when its hardware is. */
    {
        controls_extra = (Object *)NewObject(LAYOUT_GetClass(), NULL,
                                             LAYOUT_Orientation,
                                             LAYOUT_ORIENT_HORIZ,
                                             LAYOUT_HorizAlignment, LALIGN_LEFT,
                                             LAYOUT_SpaceInner, TRUE,
                                             LAYOUT_AddChild, (ULONG)g_smoosh,
                                             CHILD_Label, (ULONG)smoosh_label,
                                             CHILD_WeightedWidth, 0,
                                             g_audio_out ? LAYOUT_AddChild
                                                         : TAG_IGNORE,
                                             (ULONG)g_audio_out,
                                             g_audio_out ? CHILD_Label
                                                         : TAG_IGNORE,
                                             (ULONG)audio_out_label,
                                             g_audio_out ? CHILD_WeightedWidth
                                                         : TAG_IGNORE, 0,
                                             g_videocore ? LAYOUT_AddChild
                                                         : TAG_IGNORE,
                                             (ULONG)g_videocore,
                                             g_videocore ? CHILD_WeightedWidth
                                                         : TAG_IGNORE, 0,
                                             TAG_DONE);
        if (!controls_extra)
            goto cleanup;
    }

    controls = (Object *)NewObject(LAYOUT_GetClass(), NULL,
                                    LAYOUT_Orientation, LAYOUT_ORIENT_VERT,
                                    LAYOUT_SpaceInner, TRUE,
                                    LAYOUT_AddChild, (ULONG)controls_top,
                                    CHILD_WeightedHeight, 0,
                                    LAYOUT_AddChild, (ULONG)controls_bottom,
                                    CHILD_WeightedHeight, 0,
                                    controls_extra ? LAYOUT_AddChild : TAG_IGNORE,
                                    (ULONG)controls_extra,
                                    CHILD_WeightedHeight, 0,
                                    TAG_DONE);
    if (!controls)
        goto cleanup;

    play_button = (Object *)NewObject(BUTTON_GetClass(), NULL,
                                      GA_ID, G_PLAY,
                                      GA_Text, (ULONG)">",
                                      GA_RelVerify, TRUE,
                                      TAG_DONE);
    pause_button = (Object *)NewObject(BUTTON_GetClass(), NULL,
                                       GA_ID, G_PAUSE,
                                       GA_Text, (ULONG)"||",
                                       GA_RelVerify, TRUE,
                                       TAG_DONE);
    stop_button = (Object *)NewObject(BUTTON_GetClass(), NULL,
                                      GA_ID, G_STOP,
                                      GA_Text, (ULONG)"[]",
                                      GA_RelVerify, TRUE,
                                      TAG_DONE);
    ff_button = (Object *)NewObject(BUTTON_GetClass(), NULL,
                                    GA_ID, G_FF,
                                    GA_Text, (ULONG)">>",
                                    GA_RelVerify, TRUE,
                                    TAG_DONE);
    iptv_button = (Object *)NewObject(BUTTON_GetClass(), NULL,
                                      GA_ID, G_IPTV,
                                      GA_Text, (ULONG)"IPTV...",
                                      GA_RelVerify, TRUE,
                                      TAG_DONE);
    youtube_button = (Object *)NewObject(BUTTON_GetClass(), NULL,
                                         GA_ID, G_YOUTUBE,
                                         GA_Text, (ULONG)"YouTube...",
                                         GA_RelVerify, TRUE,
                                         TAG_DONE);
    twitch_button = (Object *)NewObject(BUTTON_GetClass(), NULL,
                                        GA_ID, G_TWITCH,
                                        GA_Text, (ULONG)"Twitch...",
                                        GA_RelVerify, TRUE,
                                        TAG_DONE);
    volume_slider = (Object *)NewObject(SLIDER_GetClass(), NULL,
                                         GA_ID, G_VOLUME,
                                         GA_RelVerify, TRUE,
                                         SLIDER_Min, 0,
                                         SLIDER_Max, 64,
                                         SLIDER_Level, 64,
                                         SLIDER_Orientation, SLIDER_HORIZONTAL,
                                         TAG_DONE);
    playlist_button = (Object *)NewObject(BUTTON_GetClass(), NULL,
                                          GA_ID, G_PLAYLIST,
                                          GA_Text, (ULONG)"Playlist",
                                          GA_RelVerify, TRUE, TAG_DONE);
    if (!play_button || !pause_button || !stop_button || !ff_button ||
        !iptv_button || !youtube_button || !twitch_button || !volume_slider ||
        !playlist_button)
        goto cleanup;

    /* VLC-style lower strip: fixed media buttons on the left, a real
     * horizontal volume slider in the middle, and browser/playlist actions
     * grouped tightly on the right. Explicit min/max widths stop ReAction
     * distributing the small buttons across the full window. */
    transport = (Object *)NewObject(LAYOUT_GetClass(), NULL,
                                     LAYOUT_Orientation, LAYOUT_ORIENT_HORIZ,
                                     LAYOUT_SpaceInner, TRUE,
                                     LAYOUT_AddChild, (ULONG)play_button,
                                     CHILD_WeightedWidth, 0,
                                     CHILD_MinWidth, 30, CHILD_MaxWidth, 30,
                                     LAYOUT_AddChild, (ULONG)pause_button,
                                     CHILD_WeightedWidth, 0,
                                     CHILD_MinWidth, 30, CHILD_MaxWidth, 30,
                                     LAYOUT_AddChild, (ULONG)stop_button,
                                     CHILD_WeightedWidth, 0,
                                     CHILD_MinWidth, 30, CHILD_MaxWidth, 30,
                                     LAYOUT_AddChild, (ULONG)ff_button,
                                     CHILD_WeightedWidth, 0,
                                     CHILD_MinWidth, 34, CHILD_MaxWidth, 34,
                                     LAYOUT_AddChild, (ULONG)volume_slider,
                                     CHILD_WeightedWidth, 1,
                                     CHILD_MinWidth, 110,
                                     TAG_DONE);
    if (!transport)
        goto cleanup;

    services = (Object *)NewObject(LAYOUT_GetClass(), NULL,
                                    LAYOUT_Orientation, LAYOUT_ORIENT_HORIZ,
                                    LAYOUT_SpaceInner, TRUE,
                                    LAYOUT_AddChild, (ULONG)iptv_button,
                                    CHILD_WeightedWidth, 0,
                                    CHILD_MinWidth, 72, CHILD_MaxWidth, 72,
                                    LAYOUT_AddChild, (ULONG)youtube_button,
                                    CHILD_WeightedWidth, 0,
                                    CHILD_MinWidth, 82, CHILD_MaxWidth, 82,
                                    LAYOUT_AddChild, (ULONG)twitch_button,
                                    CHILD_WeightedWidth, 0,
                                    CHILD_MinWidth, 76, CHILD_MaxWidth, 76,
                                    LAYOUT_AddChild, (ULONG)playlist_button,
                                    CHILD_WeightedWidth, 0,
                                    CHILD_MinWidth, 76, CHILD_MaxWidth, 76,
                                    TAG_DONE);
    if (!services)
        goto cleanup;

    buttons = (Object *)NewObject(LAYOUT_GetClass(), NULL,
                                   LAYOUT_Orientation, LAYOUT_ORIENT_HORIZ,
                                   LAYOUT_SpaceInner, TRUE,
                                   LAYOUT_AddChild, (ULONG)transport,
                                   CHILD_WeightedWidth, 1,
                                   LAYOUT_AddChild, (ULONG)services,
                                   CHILD_WeightedWidth, 0,
                                   TAG_DONE);
    if (!buttons)
        goto cleanup;

    layout = (Object *)NewObject(LAYOUT_GetClass(), NULL,
                                  LAYOUT_Orientation, LAYOUT_ORIENT_VERT,
                                  LAYOUT_SpaceOuter, TRUE,
                                  LAYOUT_SpaceInner, TRUE,
                                  LAYOUT_AddChild, (ULONG)file,
                                  CHILD_Label, (ULONG)file_label,
                                  LAYOUT_AddChild, (ULONG)controls,
                                  CHILD_WeightedHeight, 0,
                                  LAYOUT_AddChild, (ULONG)buttons,
                                  CHILD_WeightedHeight, 0,
                                  LAYOUT_AddChild, (ULONG)info,
                                  CHILD_WeightedHeight, 0,
                                  TAG_DONE);
    if (!layout)
        goto cleanup;

    window_object = (Object *)NewObject(WINDOW_GetClass(), NULL,
                                         WA_Title,
                                         (ULONG)"MintVID Control",
                                         WA_Activate, TRUE,
                                         WA_DepthGadget, TRUE,
                                         WA_DragBar, TRUE,
                                         WA_CloseGadget, TRUE,
                                         WA_SizeGadget, TRUE,
                                         WA_IDCMP,
                                         IDCMP_GADGETUP |
                                         IDCMP_CLOSEWINDOW |
                                         IDCMP_MENUPICK |
                                         IDCMP_IDCMPUPDATE |
                                         IDCMP_REFRESHWINDOW,
                                         WINDOW_Position, WPOS_CENTERSCREEN,
                                         WINDOW_ParentGroup, (ULONG)layout,
                                         TAG_DONE);
    if (!window_object)
        goto cleanup;

    window = (struct Window *)RA_OpenWindow(window_object);
    if (!window)
        goto cleanup;
    mr_gui_menu_open(&app_menu, window);

    update_mode_controls(mode, c2p, lace, scale, window, TRUE);
    update_skip_after(mode, h264, video_mode, window);
    master_options = mr_master_options_open();
    publish_play_options(master_options, mode, c2p, h264, lace, scale,
                         audio_rate, fast_buffer, no_audio, mono_audio,
                         video_mode);
    GetAttr(WINDOW_SigMask, window_object, &sigmask);
    if (status_timer_open()) {
        timermask = 1UL << status_timer_port->mp_SigBit;
        status_timer_start();
    }

    for (;;) {
        signals = Wait(sigmask | timermask | SIGBREAKF_CTRL_C);
        if (signals & SIGBREAKF_CTRL_C)
            break;
        if (timermask && (signals & timermask)) {
            while (GetMsg(status_timer_port))
                ;
            status_timer_running = 0;
            poll_player_status(info, window);
            poll_iptv_launch(info, window, iptv_button);
            status_timer_start();
        }

        while ((result = RA_HandleInput(window_object, &code)) !=
               WMHI_LASTMSG) {
            switch (result & WMHI_CLASSMASK) {
            case WMHI_CLOSEWINDOW:
                goto done;

            case WMHI_MENUPICK: {
                int action = mr_gui_menu_action(&app_menu, code);
                if (action == MR_GUI_MENU_ABOUT)
                    mr_gui_show_about(window, "ReAction edition");
                else if (action == MR_GUI_MENU_GUIDE)
                    mr_gui_open_guide(&app_menu, window);
                else if (action == MR_GUI_MENU_QUIT)
                    goto done;
                break;
            }

            case WMHI_GADGETUP:
                switch (result & WMHI_GADGETMASK) {
                case G_FILE:
                    if (gfRequestFile(file, window))
                        update_file_info(file, info, window);
                    break;

                case G_MODE:
                    update_mode_controls(mode, c2p, lace, scale, window, TRUE);
                    update_skip_after(mode, h264, video_mode, window);
                    publish_play_options(master_options, mode, c2p, h264,
                                         lace, scale, audio_rate, fast_buffer,
                                         no_audio, mono_audio, video_mode);
                    break;

                case G_C2P:
                    update_mode_controls(mode, c2p, lace, scale, window, FALSE);
                    publish_play_options(master_options, mode, c2p, h264,
                                         lace, scale, audio_rate, fast_buffer,
                                         no_audio, mono_audio, video_mode);
                    break;

                case G_SCALE:
                    /* Re-validate here too (not just on G_MODE/G_C2P): picking
                     * an incompatible c2p/mode first and only then Copper 2x
                     * must snap back just as reliably as the reverse order. */
                    update_mode_controls(mode, c2p, lace, scale, window, FALSE);
                    publish_play_options(master_options, mode, c2p, h264,
                                         lace, scale, audio_rate, fast_buffer,
                                         no_audio, mono_audio, video_mode);
                    break;

                case G_H264:
                case G_VIDEO_MODE:
                    update_skip_after(mode, h264, video_mode, window);
                    publish_play_options(master_options, mode, c2p, h264,
                                         lace, scale, audio_rate, fast_buffer,
                                         no_audio, mono_audio, video_mode);
                    break;

                case G_LACE:
                case G_AUDIO_RATE:
                case G_FAST_BUFFER:
                case G_NO_AUDIO:
                case G_MONO_AUDIO:
                case G_SKIP_AFTER:
                case G_AUDIO_OUT:
                case G_SMOOSH:
                case G_VIDEOCORE:
                    publish_play_options(master_options, mode, c2p, h264,
                                         lace, scale, audio_rate, fast_buffer,
                                         no_audio, mono_audio, video_mode);
                    break;

                case G_PLAY:
                    start_player(file, mode, c2p, h264, lace, scale,
                                 audio_rate, fast_buffer, no_audio, mono_audio,
                                 video_mode, info, window);
                    break;

                case G_PAUSE:
                    if (pistorm_paused && !find_player())
                        start_player(file, mode, c2p, h264, lace, scale,
                                     audio_rate, fast_buffer, no_audio,
                                     mono_audio, video_mode, info, window);
                    else
                        signal_player(SIGBREAKF_CTRL_D);
                    break;

                case G_STOP:
                    stop_player_and_wait();
                    break;

                case G_FF:
                    signal_player(SIGBREAKF_CTRL_E);
                    break;

                case G_VOLUME:
                    apply_gui_volume(volume_slider);
                    break;

                case G_PLAYLIST:
                    if (!playlist_gui.window_object &&
                        mrg_playlist_open(&playlist_gui, &playlist, mode, c2p,
                                          h264, lace, scale, audio_rate,
                                          fast_buffer, no_audio, mono_audio,
                                          video_mode, info, window))
                        sigmask |= playlist_gui.sigmask;
                    break;

                case G_IPTV:
                    publish_play_options(master_options, mode, c2p, h264,
                                         lace, scale, audio_rate, fast_buffer,
                                         no_audio, mono_audio, video_mode);
                    start_iptv_launch(info, window, iptv_button);
                    open_iptv_browser(mode, c2p, h264, lace, scale,
                                      audio_rate, fast_buffer, no_audio,
                                      mono_audio, video_mode, info, window);
                    break;

                case G_TWITCH: {
                    const char *why = NULL;
                    char url[64];
                    if (twitch_dialog(window, url, sizeof(url), &why)) {
                        char line[96];
                        snprintf(line, sizeof(line), "Twitch: %s", url + 22);
                        set_info(info, window, line);
                        start_player_path(url, mode, c2p, h264, lace, scale,
                                          audio_rate, fast_buffer, no_audio,
                                          mono_audio, video_mode, info, window);
                    } else if (why)
                        set_info(info, window, why);
                    break;
                }

                case G_YOUTUBE:
                    publish_play_options(master_options, mode, c2p, h264,
                                         lace, scale, audio_rate, fast_buffer,
                                         no_audio, mono_audio, video_mode);
                    open_youtube_browser(mode, c2p, h264, lace, scale,
                                         audio_rate, fast_buffer, no_audio,
                                         mono_audio, video_mode, info, window);
                    break;

                default:
                    break;
                }
                break;

            default:
                break;
            }
        }
        if (playlist_gui.window_object &&
            (signals & playlist_gui.sigmask))
            mrg_playlist_handle(&playlist_gui);
    }

done:
    mrg_playlist_close(&playlist_gui);
    status = RETURN_OK;
    stop_player_and_wait();

cleanup:
    status_timer_close();
    mr_master_options_close(&master_options);
    mr_gui_menu_close(&app_menu, window);
    if (window_object) {
        if (window)
            RA_CloseWindow(window_object);
        DisposeObject(window_object);
    } else if (layout) {
        DisposeObject(layout);
    } else {
        if (controls) {
            DisposeObject(controls);
        } else {
            if (controls_top) {
                DisposeObject(controls_top);
            } else {
                if (mode) DisposeObject(mode);
                if (c2p) DisposeObject(c2p);
                if (h264) DisposeObject(h264);
                if (lace) DisposeObject(lace);
                if (scale) DisposeObject(scale);
                if (display_label) DisposeObject(display_label);
                if (c2p_label) DisposeObject(c2p_label);
                if (h264_label) DisposeObject(h264_label);
                if (scale_label) DisposeObject(scale_label);
            }
            if (controls_bottom) {
                DisposeObject(controls_bottom);
            } else {
                if (audio_rate) DisposeObject(audio_rate);
                if (fast_buffer) DisposeObject(fast_buffer);
                if (no_audio) DisposeObject(no_audio);
                if (mono_audio) DisposeObject(mono_audio);
                if (video_mode) DisposeObject(video_mode);
                if (audio_rate_label) DisposeObject(audio_rate_label);
                if (fast_buffer_label) DisposeObject(fast_buffer_label);
                if (video_mode_label) DisposeObject(video_mode_label);
                if (g_skip_after) DisposeObject(g_skip_after);
                if (skip_after_label) DisposeObject(skip_after_label);
            }
            if (controls_extra) {
                DisposeObject(controls_extra);
            } else {
                if (g_audio_out) DisposeObject(g_audio_out);
                if (audio_out_label) DisposeObject(audio_out_label);
                if (g_videocore) DisposeObject(g_videocore);
                if (g_smoosh) DisposeObject(g_smoosh);
                if (smoosh_label) DisposeObject(smoosh_label);
            }
        }

        if (buttons) {
            DisposeObject(buttons);
        } else {
            if (transport) {
                DisposeObject(transport);
            } else {
                if (play_button) DisposeObject(play_button);
                if (pause_button) DisposeObject(pause_button);
                if (stop_button) DisposeObject(stop_button);
                if (ff_button) DisposeObject(ff_button);
                if (volume_slider) DisposeObject(volume_slider);
            }
            if (services) {
                DisposeObject(services);
            } else {
                if (iptv_button) DisposeObject(iptv_button);
                if (youtube_button) DisposeObject(youtube_button);
                if (twitch_button) DisposeObject(twitch_button);
                if (playlist_button) DisposeObject(playlist_button);
            }
        }

        if (file)
            DisposeObject(file);
        if (info)
            DisposeObject(info);
        if (file_label)
            DisposeObject(file_label);
    }

    free_chooser_nodes(&modes);
    free_chooser_nodes(&c2p_modes);
    free_chooser_nodes(&h264_modes);
    free_chooser_nodes(&scale_modes);
    free_chooser_nodes(&audio_rate_modes);
    free_chooser_nodes(&fast_buffer_modes);
    free_chooser_nodes(&video_modes);
    free_chooser_nodes(&skip_after_modes);
    free_chooser_nodes(&audio_out_modes);
    free_chooser_nodes(&smoosh_modes);
    g_skip_after = NULL;
    g_audio_out = NULL;
    g_smoosh = NULL;
    g_videocore = NULL;
    close_reaction_classes();
    return status;
}
