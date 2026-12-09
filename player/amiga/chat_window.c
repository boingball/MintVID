/*
 * Twitch chat in a window of its own, for displays that cannot put it beside
 * the picture: RTG (CyberGraphX/P96) windows and the AGA window modes. It
 * opens on the default public screen without taking the input focus, so the
 * player keeps its keys. Its close gadget turns chat off for the rest of the
 * video.
 *
 * Emotes are written as RGB with CyberGraphX's WritePixelArray() when the
 * screen is deeper than 8 bits; elsewhere the emote words stay as text.
 */
#include "chat_window.h"

#include "../core/mr_twitch_chat.h"
#include "../core/mr_emotes.h"

#include <exec/types.h>
#include <intuition/intuition.h>
#include <intuition/screens.h>
#include <graphics/gfxbase.h>
#include <graphics/text.h>
#include <cybergraphx/cybergraphics.h>
#include <proto/exec.h>
#include <proto/intuition.h>
#include <proto/graphics.h>
#include <proto/cybergraphics.h>
#include <string.h>

#define CW_COLS      48
#define CW_ROWS      14
#define CW_FONT_W    8
#define CW_FONT_H    8
#define CW_PENS      6

static struct Window *g_win;
static struct TextFont *g_font;
static int g_closed;                  /* the user closed it: stay closed     */
static int g_rgb;                     /* emotes can be written as RGB        */
static LONG g_black = -1, g_white = -1, g_pens[CW_PENS];
static int g_left, g_top;             /* inner origin                        */
static mr_chat_row g_shown[MR_CHAT_ROWS_MAX];
static UBYTE g_top_half[MR_CHAT_ROWS_MAX];

static void release_pens(void)
{
    struct ColorMap *map;
    int i;
    if (!g_win) return;
    map = g_win->WScreen->ViewPort.ColorMap;
    if (g_black >= 0) ReleasePen(map, (ULONG)g_black);
    if (g_white >= 0) ReleasePen(map, (ULONG)g_white);
    for (i = 0; i < CW_PENS; i++)
        if (g_pens[i] >= 0) ReleasePen(map, (ULONG)g_pens[i]);
    g_black = g_white = -1;
    for (i = 0; i < CW_PENS; i++) g_pens[i] = -1;
}

static LONG best_pen(struct ColorMap *map, ULONG r, ULONG g, ULONG b)
{
    return ObtainBestPen(map, r * 0x01010101UL, g * 0x01010101UL,
                         b * 0x01010101UL, OBP_Precision, PRECISION_GUI,
                         TAG_DONE);
}

static int open_window(void)
{
    static const UBYTE names[CW_PENS][3] = {
        { 0x55, 0xff, 0x55 }, { 0x55, 0xff, 0xff }, { 0xff, 0xff, 0x55 },
        { 0xff, 0xaa, 0x55 }, { 0xff, 0x88, 0xff }, { 0x88, 0xaa, 0xff }
    };
    static struct TextAttr topaz8 = { (STRPTR)"topaz.font", CW_FONT_H, 0,
                                      FPF_ROMFONT };
    struct Screen *scr;
    struct ColorMap *map;
    int i, w, h;
    if (g_win) return 1;
    if (g_closed) return 0;
    g_font = OpenFont(&topaz8);
    if (!g_font) return 0;
    scr = LockPubScreen(NULL);
    if (!scr) { CloseFont(g_font); g_font = NULL; return 0; }
    w = CW_COLS * CW_FONT_W + scr->WBorLeft + scr->WBorRight + 4;
    h = CW_ROWS * CW_FONT_H + scr->WBorTop + scr->Font->ta_YSize + 1 +
        scr->WBorBottom + 4;
    g_win = OpenWindowTags(NULL,
        WA_Left, scr->Width > w ? scr->Width - w : 0,
        WA_Top, scr->Height > h ? scr->Height - h : 0,
        WA_Width, w, WA_Height, h,
        WA_Title, (ULONG)"MintVID chat",
        WA_PubScreen, (ULONG)scr,
        WA_DragBar, TRUE, WA_DepthGadget, TRUE, WA_CloseGadget, TRUE,
        WA_Activate, FALSE, WA_SmartRefresh, TRUE, WA_NoCareRefresh, TRUE,
        WA_RMBTrap, TRUE,
        WA_IDCMP, IDCMP_CLOSEWINDOW,
        TAG_DONE);
    g_rgb = CyberGfxBase && GetBitMapAttr(scr->RastPort.BitMap, BMA_DEPTH) > 8;
    UnlockPubScreen(NULL, scr);
    if (!g_win) { CloseFont(g_font); g_font = NULL; return 0; }
    g_left = g_win->BorderLeft + 2;
    g_top = g_win->BorderTop + 2;
    map = g_win->WScreen->ViewPort.ColorMap;
    g_black = best_pen(map, 0, 0, 0);
    g_white = best_pen(map, 0xff, 0xff, 0xff);
    for (i = 0; i < CW_PENS; i++)
        g_pens[i] = best_pen(map, names[i][0], names[i][1], names[i][2]);
    SetAPen(g_win->RPort, (ULONG)(g_black >= 0 ? g_black : 1));
    RectFill(g_win->RPort, g_win->BorderLeft, g_win->BorderTop,
             g_win->Width - g_win->BorderRight - 1,
             g_win->Height - g_win->BorderBottom - 1);
    memset(g_shown, 0, sizeof g_shown);
    memset(g_top_half, 0, sizeof g_top_half);
    return 1;
}

void chat_window_close(void)
{
    if (g_win) {
        struct IntuiMessage *msg;
        release_pens();
        while ((msg = (struct IntuiMessage *)GetMsg(g_win->UserPort)))
            ReplyMsg((struct Message *)msg);
        CloseWindow(g_win);
        g_win = NULL;
    }
    if (g_font) CloseFont(g_font);
    g_font = NULL;
}

void chat_window_reset(void)
{
    chat_window_close();
    g_closed = 0;
}

int chat_window_size(int *cols, int *rows)
{
    if (!open_window()) return 0;
    *cols = CW_COLS;
    *rows = CW_ROWS;
    return 1;
}

int chat_window_emote_cols(void)
{
    return open_window() && g_rgb ? 2 : 0;
}

/* Closes the window when its close gadget was used. */
static void poll_window(void)
{
    struct IntuiMessage *msg;
    int close = 0;
    if (!g_win) return;
    while ((msg = (struct IntuiMessage *)GetMsg(g_win->UserPort))) {
        if (msg->Class == IDCMP_CLOSEWINDOW) close = 1;
        ReplyMsg((struct Message *)msg);
    }
    if (close) {
        chat_window_close();
        g_closed = 1;
    }
}

static void draw_line(int line, const char *text, int name_len)
{
    struct RastPort *rp = g_win->RPort;
    unsigned hash = 0;
    int k;
    for (k = 0; k < name_len; k++) hash = hash * 31u + (UBYTE)text[k];
    Move(rp, g_left, g_top + line * CW_FONT_H + g_font->tf_Baseline);
    SetABPenDrMd(rp, (ULONG)(g_pens[hash % CW_PENS] >= 0
                             ? g_pens[hash % CW_PENS] : 2),
                 (ULONG)(g_black >= 0 ? g_black : 1), JAM2);
    if (name_len) Text(rp, (CONST_STRPTR)text, name_len);
    SetAPen(rp, (ULONG)(g_white >= 0 ? g_white : 2));
    if (CW_COLS > name_len)
        Text(rp, (CONST_STRPTR)text + name_len, CW_COLS - name_len);
}

/* Rows grow upwards from the bottom, as on the AGA screen. A row that has not
 * changed is left alone. */
void chat_window_show(const mr_chat_row *rows, int count,
                      const mr_emotes *emotes)
{
    char blank[CW_COLS];
    struct TextFont *old;
    int line;
    poll_window();
    if (!g_win) return;
    memset(blank, ' ', sizeof blank);
    old = g_win->RPort->Font;
    SetFont(g_win->RPort, g_font);
    for (line = CW_ROWS - 1; count > 0 && line >= 0; line--) {
        const mr_chat_row *row = &rows[--count];
        int tall = row->emotes > 0, k;
        if (tall && !line) break;
        if (g_top_half[line] || (tall && !g_top_half[line - 1]) ||
            memcmp(row, &g_shown[line], sizeof *row)) {
            g_shown[line] = *row;
            g_top_half[line] = 0;
            draw_line(line, row->text, row->name_len);
            if (tall) {
                draw_line(line - 1, blank, 0);
                memset(&g_shown[line - 1], 0, sizeof *row);
                g_top_half[line - 1] = 1;
            }
            for (k = 0; g_rgb && emotes && k < row->emotes; k++) {
                int index = row->emote[k].index;
                if (index < 0 || index >= emotes->count) continue;
                WritePixelArray((APTR)emotes->e[index].rgb, 0, 0,
                                MR_EMOTE_SIZE * 3, g_win->RPort,
                                g_left + row->emote[k].col * CW_FONT_W,
                                g_top + (line - 1) * CW_FONT_H,
                                MR_EMOTE_SIZE, MR_EMOTE_SIZE, RECTFMT_RGB);
            }
        }
        if (tall) line--;
    }
    for (; line >= 0; line--)
        if (g_top_half[line] || g_shown[line].text[0]) {
            draw_line(line, blank, 0);
            memset(&g_shown[line], 0, sizeof g_shown[line]);
            g_top_half[line] = 0;
        }
    if (old) SetFont(g_win->RPort, old);
}
