/*
 * MintVID - reads a Twitch channel's public chat, for display only.
 *
 * Twitch serves chat as IRC, and lets anyone read it under a "justinfan"
 * nickname without an account. This file is the text side: what to send, what
 * a received line means, and how the last messages fill a few rows. No
 * sockets and no Amiga calls, so tests/mr_twitch_chat_check.c runs on the
 * host. amiga/chat_task.c owns the connection.
 */
#ifndef MR_TWITCH_CHAT_H
#define MR_TWITCH_CHAT_H

#include <stddef.h>

#define MR_CHAT_HOST "irc.chat.twitch.tv"
#define MR_CHAT_PORT 6667

#define MR_CHAT_NAME_MAX 26             /* Twitch names have up to 25        */
#define MR_CHAT_TEXT_MAX 160            /* longer messages are cut           */
#define MR_CHAT_KEEP     16             /* messages kept for redrawing       */
#define MR_CHAT_COLS_MAX 80
#define MR_CHAT_ROWS_MAX 24
#define MR_CHAT_ROW_EMOTES 12

typedef struct {
    char name[MR_CHAT_NAME_MAX];
    char text[MR_CHAT_TEXT_MAX];        /* printable Latin-1                 */
} mr_chat_message;

typedef struct {
    mr_chat_message m[MR_CHAT_KEEP];
    unsigned long   total;              /* ever added; m[total % KEEP] next  */
} mr_chat_log;

typedef struct mr_chat_row {
    char text[MR_CHAT_COLS_MAX + 1];    /* padded with spaces to the width   */
    int  name_len;                      /* leading characters of the name    */
    int  emotes;                        /* with any, the row is two high     */
    struct { short col, index; } emote[MR_CHAT_ROW_EMOTES];
} mr_chat_row;

/* The emote for a word of n characters, or -1 (mr_emotes_find()). */
typedef struct {
    int (*find)(const void *set, const char *word, size_t n);
    const void *set;
    int cols;                           /* how many columns one takes        */
} mr_chat_emotes;

/* Collects received bytes into lines. A line too long for it is dropped. */
typedef struct {
    char   line[1024];
    size_t len;
    int    overflow;
} mr_chat_reader;

enum { MR_CHAT_NOTHING, MR_CHAT_MESSAGE, MR_CHAT_PING, MR_CHAT_JOINED,
       MR_CHAT_RECONNECT };

/* The login and join lines for a channel. 0 if it is not a channel name. */
int mr_chat_login(const char *channel, unsigned long seed, char *out,
                  size_t size);

/* Takes bytes from *data (*len of them) up to the end of a line. 1 when
 * r->line holds a complete line; call again for the rest. */
int mr_chat_read_line(mr_chat_reader *r, const char **data, size_t *len);

/* What a line is. MR_CHAT_MESSAGE fills msg; MR_CHAT_PING fills reply, which
 * has to be sent back. */
int mr_chat_parse(const char *line, mr_chat_message *msg, char *reply,
                  size_t reply_size);

void mr_chat_log_add(mr_chat_log *log, const mr_chat_message *msg);

/* Wraps the newest messages into rows of cols characters, newest last, that
 * together are at most `rows` high, and returns how many there are. Words that
 * emotes knows leave a gap for the picture. emotes may be NULL. */
int mr_chat_layout(const mr_chat_log *log, int cols, int rows,
                   const mr_chat_emotes *emotes, mr_chat_row *out);

#endif /* MR_TWITCH_CHAT_H */
