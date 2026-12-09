/* Twitch chat in its own window, for displays without room beside the
 * picture (see chat_window.c). */
#ifndef MR_CHAT_WINDOW_H
#define MR_CHAT_WINDOW_H

struct mr_chat_row;
struct mr_emotes;

/* Opens the window at the first call; 0 when it cannot, or was closed. */
int  chat_window_size(int *cols, int *rows);
/* Columns an emote takes, 0 when emotes cannot be drawn on this screen. */
int  chat_window_emote_cols(void);
void chat_window_show(const struct mr_chat_row *rows, int count,
                      const struct mr_emotes *emotes);
void chat_window_close(void);
/* As chat_window_close(), and lets the next chat_window_size() open it again
 * even after the user closed it. */
void chat_window_reset(void);

#endif
