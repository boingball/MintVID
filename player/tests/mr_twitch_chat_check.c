/* Host checks for Twitch chat (core/mr_twitch_chat.c): the login, lines split
 * anywhere, message text, replies to PING, and the wrapped rows. */
#include "../core/mr_twitch_chat.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;

static void expect(int ok, const char *what)
{
    if (!ok) {
        printf("FAIL: %s\n", what);
        failures++;
    }
}

static int parse(const char *line, mr_chat_message *m, char *reply)
{
    memset(m, 0, sizeof *m);
    reply[0] = 0;
    return mr_chat_parse(line, m, reply, 64);
}

#define FROM(who) ":" who "!" who "@" who ".tmi.twitch.tv PRIVMSG #chan :"

static void check_parse(void)
{
    mr_chat_message m;
    char reply[64], out[128];

    expect(mr_chat_login("kim_justice", 4711, out, sizeof out) &&
           !strcmp(out, "NICK justinfan04711\r\nJOIN #kim_justice\r\n"),
           "login lines");
    expect(!mr_chat_login("", 1, out, sizeof out) &&
           !mr_chat_login("a b", 1, out, sizeof out) &&
           !mr_chat_login("x\r\nQUIT", 1, out, sizeof out),
           "only a channel name is sent");

    expect(parse(FROM("bob_1") "hello: there", &m, reply) == MR_CHAT_MESSAGE &&
           !strcmp(m.name, "bob_1") && !strcmp(m.text, "hello: there"),
           "message");
    expect(parse("@badges=;color=#FF0000 " FROM("bob") "hi", &m, reply) ==
               MR_CHAT_MESSAGE && !strcmp(m.name, "bob"), "message with tags");
    expect(parse(FROM("bob") "\001ACTION waves\001", &m, reply) ==
               MR_CHAT_MESSAGE && !strcmp(m.text, "waves"), "/me");
    expect(parse(FROM("bob") "caf\xc3\xa9 \xc2\xa3" "5 it\xe2\x80\x99s", &m,
                 reply) == MR_CHAT_MESSAGE &&
           !strcmp(m.text, "caf\xe9 \xa3" "5 it's"), "Latin-1 text");
    expect(parse(FROM("bob") "a \xf0\x9f\x98\x82 b\x1b[31m", &m, reply) ==
               MR_CHAT_MESSAGE && !strcmp(m.text, "a b [31m"),
           "emoji and control characters go");
    expect(parse(FROM("bob") "\xf0\x9f\x98\x82", &m, reply) ==
               MR_CHAT_NOTHING, "nothing but emoji");
    expect(parse(FROM("bob") "cut \xf0\x9f", &m, reply) == MR_CHAT_MESSAGE &&
           !strcmp(m.text, "cut"), "UTF-8 cut short");

    expect(parse("PING :tmi.twitch.tv", &m, reply) == MR_CHAT_PING &&
           !strcmp(reply, "PONG :tmi.twitch.tv\r\n"), "PING");
    expect(parse("PING :0123456789012345678901234567890123456789"
                 "0123456789012345678901234567890123456789", &m, reply) ==
               MR_CHAT_NOTHING, "PING too long to answer");
    expect(parse(":justinfan1.tmi.twitch.tv 366 justinfan1 #chan :End", &m,
                 reply) == MR_CHAT_JOINED, "joined");
    expect(parse(":tmi.twitch.tv RECONNECT", &m, reply) == MR_CHAT_RECONNECT,
           "server asks for a reconnect");
    expect(parse(":tmi.twitch.tv 001 justinfan1 :Welcome, GLHF!", &m, reply) ==
               MR_CHAT_NOTHING && parse(":", &m, reply) == MR_CHAT_NOTHING &&
           parse("@", &m, reply) == MR_CHAT_NOTHING &&
           parse("PRIVMSG #chan :no sender", &m, reply) == MR_CHAT_NOTHING,
           "everything else is ignored");
}

static void check_reader(void)
{
    static const char stream[] = "one\r\ntwo\n\r\nthree\r\n";
    size_t split;
    mr_chat_reader r;
    for (split = 1; split < sizeof stream - 1; split++) {
        char got[64] = "";
        size_t at = 0;
        memset(&r, 0, sizeof r);
        while (at < sizeof stream - 1) {
            const char *p = stream + at;
            size_t n = sizeof stream - 1 - at;
            if (n > split) n = split;
            at += n;
            while (mr_chat_read_line(&r, &p, &n)) {
                strcat(got, r.line);
                strcat(got, "|");
            }
        }
        expect(!strcmp(got, "one|two|three|"), "lines from split reads");
    }
    {
        char *big = (char *)malloc(5010);
        const char *p = big;
        size_t n = 5005;
        memset(big, 'x', 5000);
        memcpy(big + 5000, "\nok\r\n", 5);
        memset(&r, 0, sizeof r);
        expect(mr_chat_read_line(&r, &p, &n) && !strcmp(r.line, "ok"),
               "a line too long is dropped, the next is read");
        free(big);
    }
}

static void add(mr_chat_log *log, const char *name, const char *text)
{
    mr_chat_message m;
    memset(&m, 0, sizeof m);
    strcpy(m.name, name);
    strcpy(m.text, text);
    mr_chat_log_add(log, &m);
}

/* Kappa and x are the emotes here. */
static int find(const void *set, const char *word, size_t n)
{
    (void)set;
    return n == 5 && !memcmp(word, "Kappa", 5) ? 7 :
           n == 1 && word[0] == 'x' ? 3 : -1;
}

static void check_emotes(void)
{
    static mr_chat_log log;
    static const mr_chat_emotes emotes = { find, NULL, 2 };
    mr_chat_row rows[MR_CHAT_ROWS_MAX];
    int n;
    add(&log, "ann", "well Kappa done Kappas");
    n = mr_chat_layout(&log, 40, 5, &emotes, rows);
    expect(n == 1 && rows[0].emotes == 1 && rows[0].emote[0].index == 7 &&
           rows[0].emote[0].col == 10 &&
           !strncmp(rows[0].text, "ann: well    done Kappas ", 25),
           "a gap for the emote, whole words only");
    add(&log, "bob", "plain");
    n = mr_chat_layout(&log, 40, 3, &emotes, rows);
    expect(n == 2 && rows[0].emotes && !rows[1].emotes, "two and one high");
    n = mr_chat_layout(&log, 40, 2, &emotes, rows);
    expect(n == 1 && !strncmp(rows[0].text, "bob: plain", 10),
           "a tall row does not fit in one");
    add(&log, "cat", "x x x x x x x x x x x x x x x x x x x x x x x x x");
    n = mr_chat_layout(&log, 80, 9, &emotes, rows);
    expect(n >= 3 && rows[n - 1].emotes == 1 &&
           rows[n - 2].emotes == MR_CHAT_ROW_EMOTES &&
           rows[n - 3].emotes == MR_CHAT_ROW_EMOTES, "as many as a row holds");
}

static void check_layout(void)
{
    static mr_chat_log log;
    mr_chat_row rows[MR_CHAT_ROWS_MAX];
    char text[MR_CHAT_TEXT_MAX];
    int n, i, cols, count, high;
    mr_chat_emotes emotes = { find, NULL, 2 };

    expect(mr_chat_layout(&log, 40, 5, NULL, rows) == 0, "empty log");
    add(&log, "ann", "short");
    add(&log, "bob", "a message that is longer than one row of forty");
    n = mr_chat_layout(&log, 40, 5, NULL, rows);
    expect(n == 3 && !strncmp(rows[0].text, "ann: short ", 11) &&
           rows[0].name_len == 4 && strlen(rows[0].text) == 40, "first row");
    expect(!strncmp(rows[1].text, "bob: a message that is longer than one ",
                    39) &&
           !strncmp(rows[2].text, " row of forty ", 14) &&
           rows[2].name_len == 0, "wrapped at a word, then indented");
    n = mr_chat_layout(&log, 40, 2, NULL, rows);
    expect(n == 2 && !strncmp(rows[0].text, "bob: ", 5), "newest messages win");
    n = mr_chat_layout(&log, 40, 1, NULL, rows);
    expect(n == 1 && !strncmp(rows[0].text, "bob: ", 5), "too long is cut");

    /* Any shape stays inside its rows. */
    srand(1);
    for (i = 0; i < 20000; i++) {
        int k, len = 1 + rand() % (MR_CHAT_TEXT_MAX - 1);
        for (k = 0; k < len; k++) text[k] = rand() % 9 ? 'x' : ' ';
        text[0] = 'x';
        text[len] = 0;
        add(&log, i % 7 ? "abcdefghijklmnopqrstuvwxy" : "", text);
        cols = 20 + rand() % 61;
        count = 1 + rand() % MR_CHAT_ROWS_MAX;
        emotes.cols = 2 + 2 * (i & 1);
        n = mr_chat_layout(&log, cols, count, i % 3 ? &emotes : NULL, rows);
        for (k = 0, high = 0; k < n; k++) {
            int e;
            high += rows[k].emotes ? 2 : 1;
            for (e = 0; e < rows[k].emotes; e++)
                if (rows[k].emote[e].col + emotes.cols > cols) {
                    expect(0, "emote outside the row");
                    return;
                }
            if ((int)strlen(rows[k].text) != cols ||
                rows[k].name_len > cols) { expect(0, "row width"); return; }
        }
        if ((n < 1 && count > 1) || high > count) {
            expect(0, "height");
            return;
        }
    }
}

/* With "-": chat lines from stdin, printed as they would be shown. */
int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "-")) {
        static mr_chat_log log;
        static mr_chat_reader r;
        mr_chat_row rows[MR_CHAT_ROWS_MAX];
        char buf[256], reply[128];
        size_t n;
        int i, used;
        while ((n = fread(buf, 1, sizeof buf, stdin)) > 0) {
            const char *p = buf;
            mr_chat_message m;
            while (mr_chat_read_line(&r, &p, &n))
                if (mr_chat_parse(r.line, &m, reply, sizeof reply) ==
                    MR_CHAT_MESSAGE)
                    mr_chat_log_add(&log, &m);
        }
        used = mr_chat_layout(&log, 40, 11, NULL, rows);
        for (i = 0; i < used; i++) printf("|%s|\n", rows[i].text);
        return 0;
    }
    check_parse();
    check_reader();
    check_layout();
    check_emotes();
    if (!failures) printf("Twitch chat checks passed\n");
    return failures != 0;
}
