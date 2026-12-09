/*
 * MintVID - Twitch chat connection (see core/mr_twitch_chat.h for the text).
 *
 * A task of its own, so that a slow name server or chat server never holds up
 * sound or pictures. A bsdsocket.library base belongs to the task that opened
 * it, so this one has its own base under its own name, next to the one
 * core/mr_http.c's tasks use. It allocates nothing and prints nothing: the C
 * library belongs to the main task.
 *
 * Plain IRC on port 6667. The text is public, nothing secret is sent, and TLS
 * would cost a 68060 more than everything else here together.
 */
#include "chat_task.h"

#include <exec/types.h>
#include <exec/libraries.h>
#include <exec/ports.h>
#include <dos/dos.h>
#include <dos/dostags.h>
#include <proto/exec.h>
#include <proto/dos.h>
#define SocketBase g_chat_socket_base
#include <proto/bsdsocket.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <netdb.h>

#include <string.h>

#define CHAT_STACK       16384UL
#define CHAT_SILENCE_S   400     /* Twitch sends a PING about every 300 s    */
#define CHAT_RETRY_MIN_S 5
#define CHAT_RETRY_MAX_S 60
#define CHAT_BATCH_TICKS 50      /* let a busy channel's messages gather    */

struct Library *g_chat_socket_base;
volatile unsigned long chat_updates;

static struct MsgPort *g_done_port;
static struct Message  g_done_msg;
static struct Process *g_chat_proc;
static volatile int    g_chat_quit;
static char            g_login[96];
static mr_chat_log     g_log;            /* both tasks, under Forbid()       */

static void note(const char *text)
{
    mr_chat_message m;
    m.name[0] = 0;
    strncpy(m.text, text, sizeof m.text - 1);
    m.text[sizeof m.text - 1] = 0;
    Forbid();
    mr_chat_log_add(&g_log, &m);
    Permit();
    chat_updates++;
}

static int send_all(int sock, const char *text)
{
    long left = (long)strlen(text);
    while (left > 0 && !g_chat_quit) {
        long n = send(sock, (char *)text, left, 0);
        if (n <= 0) return 0;
        text += n;
        left -= n;
    }
    return left == 0;
}

/* Ctrl-C, which chat_stop() sends, is bsdsocket.library's default break
 * signal: it ends a blocking gethostbyname(), connect(), send() or recv(). */
static int open_chat(void)
{
    struct sockaddr_in sa;
    struct hostent *he = gethostbyname((char *)MR_CHAT_HOST);
    int sock;
    if (g_chat_quit || !he || !he->h_addr_list || !he->h_addr_list[0])
        return -1;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons(MR_CHAT_PORT);
    memcpy(&sa.sin_addr, he->h_addr_list[0], sizeof sa.sin_addr);
    sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0) return -1;
    if (connect(sock, (struct sockaddr *)&sa, sizeof sa) < 0 ||
        !send_all(sock, g_login)) {
        CloseSocket(sock);
        return -1;
    }
    return sock;
}

/* Reads until the connection ends. 1 if the channel was joined. */
static int read_chat(int sock, mr_chat_reader *reader, int announced)
{
    char buf[2048], reply[256];
    int joined = 0, silence = 0;
    memset(reader, 0, sizeof *reader);
    while (!g_chat_quit && silence < CHAT_SILENCE_S) {
        struct timeval tv;
        fd_set rf;
        ULONG signals = SIGBREAKF_CTRL_C;
        const char *p = buf;
        unsigned long before = g_log.total;
        size_t left;
        long n;
        FD_ZERO(&rf);
        FD_SET(sock, &rf);
        tv.tv_sec = 5;
        tv.tv_usec = 0;
        n = WaitSelect(sock + 1, &rf, NULL, NULL, &tv, &signals);
        if (g_chat_quit || n < 0) break;
        if (n == 0) { silence += 5; continue; }
        silence = 0;
        n = recv(sock, buf, sizeof buf, 0);
        if (n <= 0) break;
        left = (size_t)n;
        while (mr_chat_read_line(reader, &p, &left)) {
            mr_chat_message m;
            switch (mr_chat_parse(reader->line, &m, reply, sizeof reply)) {
            case MR_CHAT_MESSAGE:
                Forbid();
                mr_chat_log_add(&g_log, &m);
                Permit();
                break;
            case MR_CHAT_PING:
                if (!send_all(sock, reply)) return joined;
                break;
            case MR_CHAT_JOINED:
                if (!joined && !announced) note("Chat connected.");
                joined = 1;
                break;
            case MR_CHAT_RECONNECT:
                return joined;
            }
        }
        if (g_log.total != before) chat_updates++;
        /* One wake-up, and one redraw, for many messages. */
        if (joined && !g_chat_quit) Delay(CHAT_BATCH_TICKS);
    }
    return joined;
}

static void chat_task(void)
{
    static mr_chat_reader reader;
    int wait_s = CHAT_RETRY_MIN_S, announced = 0, complained = 0;

    SocketBase = OpenLibrary((CONST_STRPTR)"bsdsocket.library", 4);
    while (SocketBase && !g_chat_quit) {
        int i, sock = open_chat(), joined = 0;
        if (sock >= 0) {
            joined = read_chat(sock, &reader, announced);
            CloseSocket(sock);
        }
        if (g_chat_quit) break;
        if (joined) {
            announced = 1;
            wait_s = CHAT_RETRY_MIN_S;
        } else if (!complained && !announced) {
            note("Chat is not answering; trying again.");
            complained = 1;
        }
        for (i = 0; i < wait_s * 5 && !g_chat_quit; i++) Delay(10);
        if (wait_s < CHAT_RETRY_MAX_S) wait_s *= 2;
    }
    if (SocketBase) {
        CloseLibrary(SocketBase);
        SocketBase = NULL;
    }
    /* Forbid() lasts until this task is gone, so the main task cannot unload
     * the program under it. */
    Forbid();
    PutMsg(g_done_port, &g_done_msg);
}

int chat_start(const char *channel)
{
    struct DateStamp now;
    if (g_chat_proc) return 1;
    DateStamp(&now);
    if (!mr_chat_login(channel, (unsigned long)(now.ds_Minute * 3000 +
                                                now.ds_Tick),
                       g_login, sizeof g_login))
        return 0;
    g_done_port = CreateMsgPort();
    if (!g_done_port) return 0;
    memset(&g_log, 0, sizeof g_log);
    g_done_msg.mn_Node.ln_Type = NT_MESSAGE;
    g_done_msg.mn_ReplyPort = NULL;
    g_done_msg.mn_Length = sizeof g_done_msg;
    g_chat_quit = 0;
    g_chat_proc = CreateNewProcTags(NP_Entry, (ULONG)chat_task,
                                    NP_Name, (ULONG)"MintVID chat",
                                    NP_StackSize, CHAT_STACK,
                                    NP_Priority, 0, TAG_END);
    if (!g_chat_proc) {
        DeleteMsgPort(g_done_port);
        g_done_port = NULL;
        return 0;
    }
    return 1;
}

void chat_read(mr_chat_log *log)
{
    Forbid();
    *log = g_log;
    Permit();
}

void chat_stop(void)
{
    struct Message *done;
    if (!g_chat_proc) return;
    g_chat_quit = 1;
    /* The signal only ends a call that is already waiting, so repeat it. The
     * task still exists while its message has not arrived. */
    for (;;) {
        Forbid();
        done = GetMsg(g_done_port);
        if (!done) Signal((struct Task *)g_chat_proc, SIGBREAKF_CTRL_C);
        Permit();
        if (done) break;
        Delay(5);
    }
    DeleteMsgPort(g_done_port);
    g_done_port = NULL;
    g_chat_proc = NULL;
}
