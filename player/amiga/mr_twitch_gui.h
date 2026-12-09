/*
 * MintVID - the controllers' Twitch button (experimental), shared by the
 * ReAction (mrgui.c) and GadTools (mrgui_gadtools.c) controllers.
 *
 * A small window asks for a channel name and a quality: GadTools here, and
 * a ReAction one in mrgui.c, which defines MR_TWITCH_OWN_DIALOG. The
 * channel becomes https://www.twitch.tv/<channel>, which plays through the
 * normal Play path (mrplay, or mrberry on a PiStorm display), and every
 * Twitch URL a controller plays gets the chosen quality's settings for that
 * session only. The last channel and quality are kept in ENV(ARC):.
 */
#ifndef MR_TWITCH_GUI_H
#define MR_TWITCH_GUI_H

#include <exec/types.h>
#include <intuition/intuition.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/intuition.h>
#include <string.h>
#include <stdio.h>

#ifndef MR_TWITCH_OWN_DIALOG
#include <libraries/gadtools.h>
#include <proto/gadtools.h>
#endif

#include "../core/mr_play_options.h"

#define MR_TWITCH_CHANNEL_MAX 26
#define MR_TWITCH_PREFS "MintVID-Twitch"

enum {
    MR_TWITCH_Q_FAST = 0,   /* 160p, mono, low rate, Smoosh unless VQ is
                             * Adaptive or Turbo+, AGA full screen */
    MR_TWITCH_Q_360P,
    MR_TWITCH_Q_BEST,       /* up to 720p (a PiStorm's VideoCore)           */
    MR_TWITCH_Q_COUNT
};

static STRPTR mr_twitch_quality_labels[] = {
    (STRPTR)"060 fast (160p)", (STRPTR)"360p", (STRPTR)"Best (to 720p)", NULL
};

/* The channel last chosen and its quality, for this run and the next. */
static char mr_twitch_channel[MR_TWITCH_CHANNEL_MAX];
static int mr_twitch_quality = MR_TWITCH_Q_FAST;

static int mr_twitch_name_char(int c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_';
}

/* "proton_fig", "@proton_fig", "twitch.tv/proton_fig" or a whole URL ->
 * the lower-case channel name. 0 if it isn't one. */
static int mr_twitch_clean_channel(const char *in, char *out, size_t size)
{
    const char *p = in, *t;
    size_t n = 0;
    if (!in || size < 2) return 0;
    while (*p == ' ') p++;
    t = strstr(p, "twitch.tv/");
    if (t) p = t + 10;
    if (*p == '@') p++;
    while (mr_twitch_name_char((unsigned char)p[n])) n++;
    if (!n || n >= MR_TWITCH_CHANNEL_MAX || n >= size) return 0;
    {
        const char *rest = p + n;
        while (*rest == ' ' || *rest == '/') rest++;
        if (*rest && *rest != '?' && *rest != '#') return 0;
    }
    {
        size_t i;
        for (i = 0; i < n; i++)
            out[i] = (char)(p[i] >= 'A' && p[i] <= 'Z' ? p[i] + 32 : p[i]);
    }
    out[n] = 0;
    return 1;
}

static int mr_twitch_gui_is_url(const char *path)
{
    return path && (!strncmp(path, "https://www.twitch.tv/", 22) ||
                    !strncmp(path, "https://twitch.tv/", 18) ||
                    !strncmp(path, "http://www.twitch.tv/", 21) ||
                    !strncmp(path, "http://twitch.tv/", 17));
}

/* This session's settings for a Twitch stream at the chosen quality. A
 * PiStorm display keeps its own decoding and only gets the size limit. */
static void mr_twitch_apply(mr_play_options *o, int quality)
{
    int pistorm = mr_display_uses_external_player(o->display);
    o->live_resync = 1;
    if (quality == MR_TWITCH_Q_FAST) {
        o->hls_max_width = 320;
        o->hls_max_height = 180;
        if (!pistorm) {
            /* what played Twitch on a real A1200/060 (owner, 2026-12-07) */
            o->mono_audio = 1;
            o->audio_rate = MR_AUDIO_RATE_LOW;
            /* Adaptive and Turbo+ also shed enough work for a 50 MHz 68060,
             * so they stand. Anything above them cannot keep up here. */
            if (o->h264_performance != MR_H264_PERF_ADAPTIVE &&
                o->h264_performance != MR_H264_PERF_TURBO_PLUS)
                o->h264_performance = MR_H264_PERF_SMOOSH;
            if (o->display == MR_DISPLAY_AGA_WINDOW ||
                o->display == MR_DISPLAY_AGA_WINDOW_HALF)
                o->display = MR_DISPLAY_AGA;
        }
    } else if (quality == MR_TWITCH_Q_360P) {
        o->hls_max_width = 640;
        o->hls_max_height = 360;
    } else {
        o->hls_max_width = 1280;
        o->hls_max_height = 720;
    }
}

static void mr_twitch_prefs_load(void)
{
    static const char *const names[] = { "ENV:" MR_TWITCH_PREFS,
                                         "ENVARC:" MR_TWITCH_PREFS };
    char buf[64];
    int i;
    for (i = 0; i < 2; i++) {
        BPTR f = Open((CONST_STRPTR)names[i], MODE_OLDFILE);
        LONG n;
        char *nl;
        if (!f) continue;
        n = Read(f, buf, sizeof(buf) - 1);
        Close(f);
        if (n <= 0) continue;
        buf[n] = 0;
        nl = strchr(buf, '\n');
        if (nl) {
            *nl = 0;
            if (nl[1] >= '0' && nl[1] < '0' + MR_TWITCH_Q_COUNT)
                mr_twitch_quality = nl[1] - '0';
        }
        if (!mr_twitch_clean_channel(buf, mr_twitch_channel,
                                     sizeof(mr_twitch_channel)))
            mr_twitch_channel[0] = 0;
        return;
    }
}

static void mr_twitch_prefs_save(void)
{
    static const char *const names[] = { "ENV:" MR_TWITCH_PREFS,
                                         "ENVARC:" MR_TWITCH_PREFS };
    char buf[64];
    int i, n = snprintf(buf, sizeof(buf), "%s\n%d\n", mr_twitch_channel,
                        mr_twitch_quality);
    struct Process *me = (struct Process *)FindTask(NULL);
    APTR old = me->pr_WindowPtr;
    if (n <= 0 || n >= (int)sizeof(buf)) return;
    me->pr_WindowPtr = (APTR)-1;     /* no "insert volume" requesters */
    for (i = 0; i < 2; i++) {
        BPTR f = Open((CONST_STRPTR)names[i], MODE_NEWFILE);
        if (!f) continue;
        Write(f, buf, n);
        Close(f);
    }
    me->pr_WindowPtr = old;
}

enum { MR_TW_STRING = 1, MR_TW_QUALITY, MR_TW_OK, MR_TW_CANCEL };

/* Watch or Return: take what was typed. 0 if it isn't a channel. */
static int mr_twitch_accept(const char *typed, int quality, char *url,
                            size_t url_size)
{
    char channel[MR_TWITCH_CHANNEL_MAX];
    if (!mr_twitch_clean_channel(typed, channel, sizeof(channel))) return 0;
    snprintf(url, url_size, "https://www.twitch.tv/%s", channel);
    strcpy(mr_twitch_channel, channel);
    if (quality >= 0 && quality < MR_TWITCH_Q_COUNT)
        mr_twitch_quality = quality;
    mr_twitch_prefs_save();
    return 1;
}

/* An empty requester keeps the controller's window from taking clicks while
 * the Twitch window is open; they were queued and acted on afterwards. End it
 * with EndRequest() if this returns 1. */
static int mr_twitch_block_parent(struct Window *parent,
                                  struct Requester *block)
{
    InitRequester(block);
    return Request(block, parent) != 0;
}

#ifndef MR_TWITCH_OWN_DIALOG
/* Ask for a channel and a quality over parent. 1 (and the URL in url) on
 * Watch or Return; 0 on Cancel, the close gadget or Esc. */
static int mr_twitch_dialog(struct Window *parent, char *url, size_t url_size,
                            const char **why)
{
    static struct TextAttr topaz8 = { (STRPTR)"topaz.font", 8, 0, 0 };
    struct Screen *screen = parent ? parent->WScreen : NULL;
    APTR vi = NULL;
    struct Gadget *glist = NULL, *g, *string_gad, *quality_gad;
    struct NewGadget ng;
    struct Window *w = NULL;
    struct Requester block;
    int result = 0, done = 0, blocked = 0, quality;
    UWORD top;

    *why = NULL;
    if (!screen) return 0;
    if (!mr_twitch_channel[0]) mr_twitch_prefs_load();
    quality = mr_twitch_quality;
    vi = GetVisualInfoA(screen, NULL);
    if (!vi || !(g = CreateContext(&glist))) goto out;
    top = (UWORD)(screen->WBorTop + screen->Font->ta_YSize + 1);
    memset(&ng, 0, sizeof(ng));
    ng.ng_TextAttr = &topaz8;
    ng.ng_VisualInfo = vi;

    ng.ng_LeftEdge = 88; ng.ng_TopEdge = top + 8;
    ng.ng_Width = 200; ng.ng_Height = 14;
    ng.ng_GadgetText = (UBYTE *)"Channel";
    ng.ng_GadgetID = MR_TW_STRING; ng.ng_Flags = PLACETEXT_LEFT;
    string_gad = g = CreateGadget(STRING_KIND, g, &ng,
                                  GTST_String, (ULONG)mr_twitch_channel,
                                  GTST_MaxChars, 40, TAG_DONE);
    ng.ng_TopEdge += 20; ng.ng_Height = 14;
    ng.ng_GadgetText = (UBYTE *)"Quality";
    ng.ng_GadgetID = MR_TW_QUALITY;
    quality_gad = g = CreateGadget(CYCLE_KIND, g, &ng,
                                   GTCY_Labels, (ULONG)mr_twitch_quality_labels,
                                   GTCY_Active, (ULONG)quality, TAG_DONE);
    ng.ng_TopEdge += 24; ng.ng_LeftEdge = 12; ng.ng_Width = 120;
    ng.ng_Height = 16; ng.ng_Flags = PLACETEXT_IN;
    ng.ng_GadgetText = (UBYTE *)"Watch"; ng.ng_GadgetID = MR_TW_OK;
    g = CreateGadget(BUTTON_KIND, g, &ng, TAG_DONE);
    ng.ng_LeftEdge = 168;
    ng.ng_GadgetText = (UBYTE *)"Cancel"; ng.ng_GadgetID = MR_TW_CANCEL;
    g = CreateGadget(BUTTON_KIND, g, &ng, TAG_DONE);
    if (!g || !string_gad || !quality_gad) goto out;

    w = OpenWindowTags(NULL,
                       WA_Left, parent->LeftEdge + 24,
                       WA_Top, parent->TopEdge + 24,
                       WA_Width, 300,
                       WA_Height, (ULONG)(ng.ng_TopEdge + ng.ng_Height + 8),
                       WA_Title, (ULONG)"Watch Twitch (experimental)",
                       WA_CustomScreen, (ULONG)screen,
                       WA_Gadgets, (ULONG)glist,
                       WA_IDCMP, IDCMP_GADGETUP | IDCMP_CLOSEWINDOW |
                                 IDCMP_REFRESHWINDOW | IDCMP_VANILLAKEY,
                       WA_DragBar, TRUE, WA_DepthGadget, TRUE,
                       WA_CloseGadget, TRUE, WA_Activate, TRUE,
                       WA_RMBTrap, TRUE, TAG_DONE);
    if (!w) goto out;
    blocked = mr_twitch_block_parent(parent, &block);
    GT_RefreshWindow(w, NULL);
    ActivateGadget(string_gad, w, NULL);

    while (!done) {
        struct IntuiMessage *m;
        WaitPort(w->UserPort);
        while (!done && (m = GT_GetIMsg(w->UserPort))) {
            ULONG cls = m->Class;
            UWORD code = m->Code;
            struct Gadget *src = (struct Gadget *)m->IAddress;
            GT_ReplyIMsg(m);
            if (cls == IDCMP_CLOSEWINDOW) done = 1;
            else if (cls == IDCMP_REFRESHWINDOW) {
                GT_BeginRefresh(w);
                GT_EndRefresh(w, TRUE);
            } else if (cls == IDCMP_VANILLAKEY && code == 27) done = 1;
            else if (cls == IDCMP_GADGETUP) {
                if (src->GadgetID == MR_TW_QUALITY) quality = code;
                else if (src->GadgetID == MR_TW_CANCEL) done = 1;
                else if (src->GadgetID == MR_TW_OK ||
                         src->GadgetID == MR_TW_STRING) {
                    const char *typed =
                        (const char *)((struct StringInfo *)
                                       string_gad->SpecialInfo)->Buffer;
                    if (!mr_twitch_accept(typed, quality, url, url_size)) {
                        DisplayBeep(screen);
                        ActivateGadget(string_gad, w, NULL);
                        continue;
                    }
                    result = 1;
                    done = 1;
                }
            }
        }
    }
out:
    if (blocked) EndRequest(&block, parent);
    if (w) CloseWindow(w);
    if (glist) FreeGadgets(glist);
    if (vi) FreeVisualInfo(vi);
    if (!result && !done) *why = "Could not open the Twitch window.";
    return result;
}
#endif /* !MR_TWITCH_OWN_DIALOG */

#endif /* MR_TWITCH_GUI_H */
