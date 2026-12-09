/*
 * MintVID - the controllers' Twitch button (experimental), shared by the
 * ReAction (mrgui.c) and GadTools (mrgui_gadtools.c) controllers.
 *
 * A small window asks for a channel name and a quality: GadTools here, and
 * a ReAction one in mrgui.c, which defines MR_TWITCH_OWN_DIALOG. The
 * channel becomes https://www.twitch.tv/<channel>, which plays through the
 * normal Play path (mrplay, or mrberry on a PiStorm display), and every
 * Twitch URL a controller plays gets the chosen quality's settings for that
 * session only. The last channel, the quality (with "c" for chat and "e" for emotes) and the
 * favourite channels are kept in ENV(ARC):MintVID-Twitch, one per line.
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
static int mr_twitch_chat;      /* show the chat under the picture */
static int mr_twitch_emotes;    /* with the channel's emotes */

/* Favourite channels, in alphabetical order. */
#define MR_TWITCH_FAV_MAX 32
static char mr_twitch_favs[MR_TWITCH_FAV_MAX][MR_TWITCH_CHANNEL_MAX];
static int mr_twitch_fav_count;
static int mr_twitch_prefs_loaded;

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
    o->twitch_chat = mr_twitch_chat;
    o->twitch_emotes = mr_twitch_emotes;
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

/* Adds a channel in its place and returns where that is, also when it was
 * there already. -1: not a channel, or the list is full. */
static int mr_twitch_fav_add(const char *typed)
{
    char name[MR_TWITCH_CHANNEL_MAX];
    int i, order = 1;
    if (!mr_twitch_clean_channel(typed, name, sizeof(name))) return -1;
    for (i = 0; i < mr_twitch_fav_count; i++) {
        order = strcmp(mr_twitch_favs[i], name);
        if (order >= 0) break;
    }
    if (i < mr_twitch_fav_count && !order) return i;
    if (mr_twitch_fav_count == MR_TWITCH_FAV_MAX) return -1;
    memmove(mr_twitch_favs[i + 1], mr_twitch_favs[i],
            (size_t)(mr_twitch_fav_count - i) * sizeof(mr_twitch_favs[0]));
    strcpy(mr_twitch_favs[i], name);
    mr_twitch_fav_count++;
    return i;
}

static int mr_twitch_fav_remove(int i)
{
    if (i < 0 || i >= mr_twitch_fav_count) return 0;
    mr_twitch_fav_count--;
    memmove(mr_twitch_favs[i], mr_twitch_favs[i + 1],
            (size_t)(mr_twitch_fav_count - i) * sizeof(mr_twitch_favs[0]));
    return 1;
}

/* Every line at its longest, and the quality. */
#define MR_TWITCH_PREFS_MAX ((MR_TWITCH_FAV_MAX + 1) * MR_TWITCH_CHANNEL_MAX + 8)

static void mr_twitch_prefs_parse(char *buf)
{
    char *line = buf;
    int n;
    mr_twitch_fav_count = 0;
    for (n = 0; line; n++) {
        char *next = strchr(line, '\n');
        if (next) *next++ = 0;
        if (n == 0) {
            if (!mr_twitch_clean_channel(line, mr_twitch_channel,
                                         sizeof(mr_twitch_channel)))
                mr_twitch_channel[0] = 0;
        } else if (n == 1) {
            if (line[0] >= '0' && line[0] < '0' + MR_TWITCH_Q_COUNT)
                mr_twitch_quality = line[0] - '0';
            mr_twitch_chat = strchr(line, 'c') != NULL;
            mr_twitch_emotes = strchr(line, 'e') != NULL;
        } else
            mr_twitch_fav_add(line);
        line = next;
    }
}

static void mr_twitch_prefs_load(void)
{
    static const char *const names[] = { "ENV:" MR_TWITCH_PREFS,
                                         "ENVARC:" MR_TWITCH_PREFS };
    char buf[MR_TWITCH_PREFS_MAX + 1];
    int i;
    if (mr_twitch_prefs_loaded) return;
    mr_twitch_prefs_loaded = 1;
    for (i = 0; i < 2; i++) {
        BPTR f = Open((CONST_STRPTR)names[i], MODE_OLDFILE);
        LONG n;
        if (!f) continue;
        n = Read(f, buf, sizeof(buf) - 1);
        Close(f);
        if (n <= 0) continue;
        buf[n] = 0;
        mr_twitch_prefs_parse(buf);
        return;
    }
}

static int mr_twitch_prefs_format(char *buf, size_t size)
{
    int i, n = snprintf(buf, size, "%s\n%d%s%s\n", mr_twitch_channel,
                        mr_twitch_quality, mr_twitch_chat ? "c" : "",
                        mr_twitch_emotes ? "e" : "");
    for (i = 0; i < mr_twitch_fav_count && n > 0 && n < (int)size; i++)
        n += snprintf(buf + n, size - (size_t)n, "%s\n", mr_twitch_favs[i]);
    return n > 0 && n < (int)size ? n : 0;
}

static void mr_twitch_prefs_save(void)
{
    static const char *const names[] = { "ENV:" MR_TWITCH_PREFS,
                                         "ENVARC:" MR_TWITCH_PREFS };
    char buf[MR_TWITCH_PREFS_MAX + 1];
    int i, n = mr_twitch_prefs_format(buf, sizeof(buf));
    struct Process *me = (struct Process *)FindTask(NULL);
    APTR old = me->pr_WindowPtr;
    if (!n) return;
    me->pr_WindowPtr = (APTR)-1;     /* no "insert volume" requesters */
    for (i = 0; i < 2; i++) {
        BPTR f = Open((CONST_STRPTR)names[i], MODE_NEWFILE);
        if (!f) continue;
        Write(f, buf, n);
        Close(f);
    }
    me->pr_WindowPtr = old;
}

enum { MR_TW_STRING = 1, MR_TW_QUALITY, MR_TW_OK, MR_TW_CANCEL, MR_TW_FAVS,
       MR_TW_ADD, MR_TW_REMOVE, MR_TW_CHAT, MR_TW_EMOTES };

/* Watch or Return: take what was typed. 0 if it isn't a channel. */
static int mr_twitch_accept(const char *typed, int quality, int chat,
                            int emotes, char *url, size_t url_size)
{
    char channel[MR_TWITCH_CHANNEL_MAX];
    if (!mr_twitch_clean_channel(typed, channel, sizeof(channel))) return 0;
    snprintf(url, url_size, "https://www.twitch.tv/%s", channel);
    strcpy(mr_twitch_channel, channel);
    if (quality >= 0 && quality < MR_TWITCH_Q_COUNT)
        mr_twitch_quality = quality;
    mr_twitch_chat = chat;
    mr_twitch_emotes = emotes;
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
static void mr_twitch_fav_nodes(struct List *list, struct Node *nodes)
{
    int i;
    list->lh_Head = (struct Node *)&list->lh_Tail;
    list->lh_Tail = NULL;
    list->lh_TailPred = (struct Node *)&list->lh_Head;
    for (i = 0; i < mr_twitch_fav_count; i++) {
        nodes[i].ln_Name = mr_twitch_favs[i];
        AddTail(list, &nodes[i]);
    }
}

/* Ask for a channel and a quality over parent. 1 (and the URL in url) on
 * Watch, Return or a double-clicked favourite; 0 on Cancel, the close gadget
 * or Esc. */
static int mr_twitch_dialog(struct Window *parent, char *url, size_t url_size,
                            const char **why)
{
    static struct TextAttr topaz8 = { (STRPTR)"topaz.font", 8, 0, 0 };
    struct Screen *screen = parent ? parent->WScreen : NULL;
    APTR vi = NULL;
    struct Gadget *glist = NULL, *g, *string_gad, *quality_gad, *fav_gad;
    struct List favs;
    struct Node nodes[MR_TWITCH_FAV_MAX];
    int picked = -1, chat, emotes;
    ULONG picked_s = 0, picked_us = 0;
    struct NewGadget ng;
    struct Window *w = NULL;
    struct Requester block;
    int result = 0, done = 0, blocked = 0, quality;
    UWORD top;

    *why = NULL;
    if (!screen) return 0;
    mr_twitch_prefs_load();
    quality = mr_twitch_quality;
    chat = mr_twitch_chat;
    emotes = mr_twitch_emotes;
    mr_twitch_fav_nodes(&favs, nodes);
    vi = GetVisualInfoA(screen, NULL);
    if (!vi || !(g = CreateContext(&glist))) goto out;
    top = (UWORD)(screen->WBorTop + screen->Font->ta_YSize + 1);
    memset(&ng, 0, sizeof(ng));
    ng.ng_TextAttr = &topaz8;
    ng.ng_VisualInfo = vi;

    ng.ng_LeftEdge = 100; ng.ng_TopEdge = top + 8;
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
    ng.ng_TopEdge += 20; ng.ng_Height = 11;
    ng.ng_GadgetText = (UBYTE *)"Chat";
    ng.ng_GadgetID = MR_TW_CHAT;
    g = CreateGadget(CHECKBOX_KIND, g, &ng, GTCB_Checked, (ULONG)chat,
                     TAG_DONE);
    ng.ng_LeftEdge = 202;
    ng.ng_GadgetText = (UBYTE *)"Emotes";
    ng.ng_GadgetID = MR_TW_EMOTES;
    g = CreateGadget(CHECKBOX_KIND, g, &ng, GTCB_Checked, (ULONG)emotes,
                     TAG_DONE);
    ng.ng_LeftEdge = 100;
    ng.ng_TopEdge += 15; ng.ng_Height = 60;
    ng.ng_GadgetText = (UBYTE *)"Favourites";
    ng.ng_GadgetID = MR_TW_FAVS;
    fav_gad = g = CreateGadget(LISTVIEW_KIND, g, &ng,
                               GTLV_Labels, (ULONG)&favs,
                               GTLV_ShowSelected, (ULONG)NULL, TAG_DONE);
    ng.ng_TopEdge += 64; ng.ng_Width = 98;
    ng.ng_Height = 14; ng.ng_Flags = PLACETEXT_IN;
    ng.ng_GadgetText = (UBYTE *)"Add"; ng.ng_GadgetID = MR_TW_ADD;
    g = CreateGadget(BUTTON_KIND, g, &ng, TAG_DONE);
    ng.ng_LeftEdge = 202;
    ng.ng_GadgetText = (UBYTE *)"Remove"; ng.ng_GadgetID = MR_TW_REMOVE;
    g = CreateGadget(BUTTON_KIND, g, &ng, TAG_DONE);
    ng.ng_TopEdge += 20; ng.ng_LeftEdge = 12; ng.ng_Width = 120;
    ng.ng_Height = 16;
    ng.ng_GadgetText = (UBYTE *)"Watch"; ng.ng_GadgetID = MR_TW_OK;
    g = CreateGadget(BUTTON_KIND, g, &ng, TAG_DONE);
    ng.ng_LeftEdge = 180;
    ng.ng_GadgetText = (UBYTE *)"Cancel"; ng.ng_GadgetID = MR_TW_CANCEL;
    g = CreateGadget(BUTTON_KIND, g, &ng, TAG_DONE);
    if (!g || !string_gad || !quality_gad || !fav_gad) goto out;

    w = OpenWindowTags(NULL,
                       WA_Left, parent->LeftEdge + 24,
                       WA_Top, parent->TopEdge + 24,
                       WA_Width, 312,
                       WA_Height, (ULONG)(ng.ng_TopEdge + ng.ng_Height + 8),
                       WA_Title, (ULONG)"Watch Twitch (experimental)",
                       WA_CustomScreen, (ULONG)screen,
                       WA_Gadgets, (ULONG)glist,
                       WA_IDCMP, IDCMP_GADGETUP | IDCMP_CLOSEWINDOW |
                                 IDCMP_REFRESHWINDOW | IDCMP_VANILLAKEY |
                                 LISTVIEWIDCMP,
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
            ULONG secs = m->Seconds, micros = m->Micros;
            GT_ReplyIMsg(m);
            if (cls == IDCMP_CLOSEWINDOW) done = 1;
            else if (cls == IDCMP_REFRESHWINDOW) {
                GT_BeginRefresh(w);
                GT_EndRefresh(w, TRUE);
            } else if (cls == IDCMP_VANILLAKEY && code == 27) done = 1;
            else if (cls == IDCMP_GADGETUP) {
                const char *typed =
                    (const char *)((struct StringInfo *)
                                   string_gad->SpecialInfo)->Buffer;
                int watch = src->GadgetID == MR_TW_OK ||
                            src->GadgetID == MR_TW_STRING;
                if (src->GadgetID == MR_TW_QUALITY) quality = code;
                else if (src->GadgetID == MR_TW_CHAT)
                    chat = (src->Flags & GFLG_SELECTED) != 0;
                else if (src->GadgetID == MR_TW_EMOTES)
                    emotes = (src->Flags & GFLG_SELECTED) != 0;
                else if (src->GadgetID == MR_TW_CANCEL) done = 1;
                else if (src->GadgetID == MR_TW_FAVS &&
                         code < mr_twitch_fav_count) {
                    watch = picked == code &&
                            DoubleClick(picked_s, picked_us, secs, micros);
                    picked = code;
                    picked_s = secs;
                    picked_us = micros;
                    typed = mr_twitch_favs[code];
                    GT_SetGadgetAttrs(string_gad, w, NULL,
                                      GTST_String, (ULONG)typed, TAG_DONE);
                } else if (src->GadgetID == MR_TW_ADD ||
                           src->GadgetID == MR_TW_REMOVE) {
                    int changed;
                    GT_SetGadgetAttrs(fav_gad, w, NULL,
                                      GTLV_Labels, ~0UL, TAG_DONE);
                    if (src->GadgetID == MR_TW_ADD) {
                        picked = mr_twitch_fav_add(typed);
                        changed = picked >= 0;
                    } else {
                        changed = mr_twitch_fav_remove(picked);
                        picked = -1;
                    }
                    mr_twitch_fav_nodes(&favs, nodes);
                    GT_SetGadgetAttrs(fav_gad, w, NULL,
                                      GTLV_Labels, (ULONG)&favs,
                                      GTLV_Selected, (ULONG)picked,
                                      picked >= 0 ? GTLV_MakeVisible
                                                  : TAG_IGNORE, (ULONG)picked,
                                      TAG_DONE);
                    if (changed) mr_twitch_prefs_save();
                    else DisplayBeep(screen);
                }
                if (watch) {
                    if (!mr_twitch_accept(typed, quality, chat, emotes, url,
                                          url_size)) {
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
