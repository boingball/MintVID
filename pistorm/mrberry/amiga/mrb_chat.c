/*
 * MintVID: Twitch chat for mrberry's window mode (W=50). The VideoCore
 * picture sits in a Workbench window there, so the chat goes into MintVID's
 * chat window beside it (player/amiga/chat_window.c), read by the same chat
 * task as in mrplay (player/amiga/chat_task.c). Full screen covers the
 * Workbench, so there is no chat there. Emotes are not drawn: their words
 * stay as text.
 */
#include "mrb_chat.h"

#include "chat_task.h"
#include "chat_window.h"
#include "../core/mr_twitch.h"
#include "../core/mr_twitch_chat.h"

#include <exec/types.h>
#include <proto/exec.h>
#include <stdio.h>
#include <stdlib.h>

/* chat_window.c draws emotes with CyberGraphX; mrberry has no display.c to
 * provide the base, so it lives here. Emotes are never passed, so a missing
 * library only matters to chat_window.c's depth check. */
struct Library *CyberGfxBase;

static int g_on;
static int g_cols, g_rows;
static unsigned long g_seen;

static void mrb_chat_end(void)
{
    if (!g_on) return;
    g_on = 0;
    chat_stop();
    chat_window_close();
    if (CyberGfxBase) CloseLibrary(CyberGfxBase);
    CyberGfxBase = NULL;
}

void mrb_chat_start(const char *url)
{
    char channel[MR_CHAT_NAME_MAX];
    if (g_on || !mr_twitch_extract_channel(url, channel, sizeof channel))
        return;
    CyberGfxBase = OpenLibrary((CONST_STRPTR)"cybergraphics.library", 40);
    if (!chat_window_size(&g_cols, &g_rows)) {
        printf("chat: no chat window\n");
        if (CyberGfxBase) CloseLibrary(CyberGfxBase);
        CyberGfxBase = NULL;
        return;
    }
    if (!chat_start(channel)) {
        printf("chat: could not start\n");
        chat_window_close();
        if (CyberGfxBase) CloseLibrary(CyberGfxBase);
        CyberGfxBase = NULL;
        return;
    }
    g_on = 1;
    g_seen = 0;
    atexit(mrb_chat_end);
    printf("chat: #%s, %d rows of %d\n", channel, g_rows, g_cols);
}

/* Called from the playback loops; usually one comparison. */
void mrb_chat_service(void)
{
    static mr_chat_log log;
    static mr_chat_row rows[MR_CHAT_ROWS_MAX];
    if (!g_on || chat_updates == g_seen) return;
    g_seen = chat_updates;
    chat_read(&log);
    chat_window_show(rows, mr_chat_layout(&log, g_cols, g_rows, NULL, rows),
                     NULL);
}
