/* MintVID - Twitch chat lines and their layout; see mr_twitch_chat.h. */
#include "mr_twitch_chat.h"

#include <string.h>

static int name_char(int c)
{
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
}

static size_t put(char *out, size_t size, size_t at, const char *text)
{
    while (*text && at + 1 < size) out[at++] = *text++;
    out[at] = 0;
    return at;
}

int mr_chat_login(const char *channel, unsigned long seed, char *out,
                  size_t size)
{
    char nick[] = "justinfan00000";
    size_t n = 0, at;
    int i;
    while (channel && name_char((unsigned char)channel[n])) n++;
    if (!n || n >= MR_CHAT_NAME_MAX || channel[n] || size < 80) return 0;
    for (i = 13; i > 8; i--, seed /= 10) nick[i] = (char)('0' + seed % 10);
    at = put(out, size, 0, "NICK ");
    at = put(out, size, at, nick);
    at = put(out, size, at, "\r\nJOIN #");
    at = put(out, size, at, channel);
    put(out, size, at, "\r\n");
    return 1;
}

int mr_chat_read_line(mr_chat_reader *r, const char **data, size_t *len)
{
    while (*len) {
        char c = *(*data)++;
        (*len)--;
        if (c == '\n') {
            int whole = !r->overflow && r->len;
            if (whole && r->line[r->len - 1] == '\r') r->len--;
            r->line[r->len] = 0;
            r->len = 0;
            r->overflow = 0;
            if (whole && r->line[0]) return 1;
        } else if (r->len + 1 < sizeof r->line)
            r->line[r->len++] = c;
        else
            r->overflow = 1;
    }
    return 0;
}

/* UTF-8 to printable Latin-1. Anything the Amiga font lacks, such as emoji,
 * is left out together with a doubled space around it. */
static void clean_text(const char *in, char *out, size_t size)
{
    size_t n = 0;
    while (*in && n + 1 < size) {
        unsigned c = (unsigned char)*in++;
        if (c >= 0x80) {
            unsigned lead = c;
            c = 0;
            if ((lead == 0xc2 || lead == 0xc3) &&
                ((unsigned char)*in & 0xc0) == 0x80)
                c = ((lead & 3) << 6) | ((unsigned char)*in & 0x3f);
            else if (lead == 0xe2 && (unsigned char)in[0] == 0x80 && in[1]) {
                unsigned p = (unsigned char)in[1];      /* U+2010 - U+203F */
                if (p >= 0x90 && p <= 0x95) c = '-';
                else if (p == 0x98 || p == 0x99) c = '\'';
                else if (p == 0x9c || p == 0x9d) c = '"';
                else if (p == 0xa6) c = '.';
            }
            while (((unsigned char)*in & 0xc0) == 0x80) in++;
            if (c == 0xa0) c = ' ';
            if (c == 0xad) c = 0;                       /* soft hyphen */
        } else if (c < 32 || c == 127)
            c = ' ';
        if (!c || (c >= 0x80 && c < 0xa0)) continue;
        if (c == ' ' && (!n || out[n - 1] == ' ')) continue;
        out[n++] = (char)c;
    }
    while (n && out[n - 1] == ' ') n--;
    out[n] = 0;
}

int mr_chat_parse(const char *line, mr_chat_message *msg, char *reply,
                  size_t reply_size)
{
    const char *command = line, *text;
    size_t n = 0;

    if (*command == '@') {                              /* tags, unrequested */
        command = strchr(command, ' ');
        if (!command) return MR_CHAT_NOTHING;
        while (*command == ' ') command++;
    }
    line = command;
    if (*line == ':') {
        command = strchr(line, ' ');
        if (!command) return MR_CHAT_NOTHING;
        while (*command == ' ') command++;
    }
    if (!strncmp(command, "PING", 4) && (!command[4] || command[4] == ' ')) {
        size_t at = put(reply, reply_size, 0, "PONG");
        at = put(reply, reply_size, at, command + 4);
        /* Never answer with half a line. */
        if (at + 3 > reply_size) return MR_CHAT_NOTHING;
        put(reply, reply_size, at, "\r\n");
        return MR_CHAT_PING;
    }
    if (!strncmp(command, "RECONNECT", 9)) return MR_CHAT_RECONNECT;
    if (!strncmp(command, "366 ", 4)) return MR_CHAT_JOINED;
    if (strncmp(command, "PRIVMSG ", 8) || *line != ':')
        return MR_CHAT_NOTHING;
    text = strstr(command, " :");
    if (!text) return MR_CHAT_NOTHING;
    text += 2;
    for (line++; name_char((unsigned char)line[n]) &&
                 n + 1 < sizeof msg->name; n++)
        msg->name[n] = line[n];
    msg->name[n] = 0;
    if (!n || (line[n] != '!' && line[n] != ' ')) return MR_CHAT_NOTHING;
    if (!strncmp(text, "\001ACTION ", 8)) text += 8;    /* /me */
    clean_text(text, msg->text, sizeof msg->text);
    return msg->text[0] ? MR_CHAT_MESSAGE : MR_CHAT_NOTHING;
}

void mr_chat_log_add(mr_chat_log *log, const mr_chat_message *msg)
{
    log->m[log->total % MR_CHAT_KEEP] = *msg;
    log->total++;
}

/* Wraps one message at its words; only a word longer than half a row is cut.
 * Writes at most `most` rows to out and returns their number; *height is what
 * they take, a row with emotes counting twice. */
static int wrap(const mr_chat_message *m, int cols, int most,
                const mr_chat_emotes *emotes, mr_chat_row *out, int *height)
{
    const char *p = m->text;
    mr_chat_row *r = NULL;
    int rows = 0, at = 0, first = 1;

    *height = 0;
    while (first || *p) {
        char name[MR_CHAT_NAME_MAX + 1];
        const char *word = p;
        int n = 0, need, index = -1;
        if (first && m->name[0]) {
            n = (int)put(name, sizeof name, 0, m->name);
            n = (int)put(name, sizeof name, (size_t)n, ":");
            word = name;
            need = n;
        } else {
            while (p[n] && p[n] != ' ') n++;
            if (emotes && emotes->find)
                index = emotes->find(emotes->set, p, (size_t)n);
            need = index >= 0 ? emotes->cols : n;
        }
        /* A new row: at the start, when the word does not fit, and after the
         * last emote a row can hold. */
        if (!r || (at + 1 + need > cols && (need <= cols / 2 ||
                                            at + 8 > cols)) ||
            (index >= 0 && r->emotes == MR_CHAT_ROW_EMOTES)) {
            if (rows == most) break;
            r = &out[rows++];
            memset(r, 0, sizeof *r);
            memset(r->text, ' ', (size_t)cols);
            ++*height;
            at = first ? 0 : 1;                         /* indent the rest */
        } else if (at)
            at++;
        if (index >= 0) {
            if (!r->emotes) ++*height;
            r->emote[r->emotes].col = (short)at;
            r->emote[r->emotes++].index = (short)index;
            at += need;
            p += n;
        } else {
            if (n > cols - at) n = cols - at;
            memcpy(r->text + at, word, (size_t)n);
            at += n;
            if (word == name) r->name_len = n;
            else p += n;
        }
        first = 0;
        while (*p == ' ') p++;
    }
    return rows;
}

static int rows_height(const mr_chat_row *r, int n)
{
    int height = 0;
    while (n--) height += r++->emotes ? 2 : 1;
    return height;
}

int mr_chat_layout(const mr_chat_log *log, int cols, int rows,
                   const mr_chat_emotes *emotes, mr_chat_row *out)
{
    unsigned long have = log->total < MR_CHAT_KEEP ? log->total : MR_CHAT_KEEP;
    unsigned long first = log->total;
    int used = 0, n, height;
    if (cols > MR_CHAT_COLS_MAX) cols = MR_CHAT_COLS_MAX;
    if (rows > MR_CHAT_ROWS_MAX) rows = MR_CHAT_ROWS_MAX;
    if (cols < 20 || rows < 1) return 0;
    if (rows < 2) emotes = NULL;
    /* Newest first, as many whole messages as fit; out is only scratch. */
    while (have--) {
        wrap(&log->m[(first - 1) % MR_CHAT_KEEP], cols, MR_CHAT_ROWS_MAX,
             emotes, out, &height);
        if (used && used + height > rows) break;
        used += height;
        first--;
        if (used >= rows) break;
    }
    for (n = 0; first != log->total; first++)
        n += wrap(&log->m[first % MR_CHAT_KEEP], cols, MR_CHAT_ROWS_MAX - n,
                  emotes, out + n, &height);
    /* The newest alone can be too long: cut its end. */
    while (n && rows_height(out, n) > rows) n--;
    return n;
}
