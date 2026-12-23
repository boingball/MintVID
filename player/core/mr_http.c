/*
 * MintVID - streaming HTTP/HTTPS random-access media source.
 *
 * One response remains open while a demuxer reads sequentially. A seek closes
 * it and starts a Range request at the new byte offset. This keeps TS playback
 * to a handful of connections while still allowing AVI/MOV metadata seeks.
 */
#include "mr_http.h"
#include "mr_alloc.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if (defined(AMIGA_M68K) && !defined(MR_HOST_BUILD)) || \
    defined(__amigaos__) || defined(__AMIGA__)
#define MR_HTTP_AMIGA 1
#include <exec/types.h>
#include <exec/libraries.h>
#include <dos/dos.h>
#include <dos/dostags.h>
#include <proto/exec.h>
#include <proto/bsdsocket.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <netdb.h>
#else
#define MR_HTTP_AMIGA 0
#include <unistd.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/select.h>
#include <netinet/in.h>
#include <netdb.h>
#endif

#if MR_HTTP_AMIGA && defined(HAVE_AMISSL)
#define MR_HTTP_HAVE_TLS 1
#include <proto/amisslmaster.h>
#include <proto/amissl.h>
#include <libraries/amisslmaster.h>
#include <libraries/amissl.h>
#include <amissl/amissl.h>
#elif !MR_HTTP_AMIGA && defined(MR_HTTP_HAVE_OPENSSL)
#define MR_HTTP_HAVE_TLS 1
#include <openssl/ssl.h>
#include <openssl/err.h>
#else
#define MR_HTTP_HAVE_TLS 0
#endif

#define HTTP_URL_MAX       MR_HTTP_URL_MAX
#define HTTP_HOST_MAX       256
#define HTTP_PATH_MAX       MR_HTTP_PATH_MAX
#define HTTP_HEADER_MAX   16384
#define HTTP_REQUEST_MAX  (MR_HTTP_URL_MAX + MR_HTTP_USER_AGENT_MAX + \
                           MR_HTTP_REFERER_MAX + 1536)
#define HTTP_DEFAULT_USER_AGENT "MintVID/0.1 AmigaOS"
#define HTTP_CHUNK_LINE_MAX 128
#define HTTP_PRELOAD_LIMIT (512UL * 1024)
#define HTTP_PRELOAD_RESUMES 32
#define HTTP_BUFFERED_RESUMES 8
#define HTTP_CHUNKED_RESTARTS 2
/* Read-ahead / rewind window. Presentation-order delivery makes streaming
 * alternate reads between a file's video-chunk and audio-chunk regions, and the
 * proactive drain below keeps this window filled forward so playback runs from
 * RAM instead of blocking on the network. This remains the compatibility
 * default; mr_http_options.source_buffer_bytes can request a larger runtime
 * Fast RAM window on a big-memory machine. */
#ifndef HTTP_CACHE_SIZE
#define HTTP_CACHE_SIZE  (4096UL * 1024)
#endif
/* Minimum forward window kept ahead of the caller by a (blocking) read, enough
 * to span the video/audio chunk lag so interleaved reads never reconnect. The
 * large default suits random-access AVI/MOV, whose audio and video chunks sit
 * far apart in the file. A forward-only HLS TS interleaves audio and video PES
 * within milliseconds, so it needs almost no window - and a smaller one keeps
 * each blocking refill short enough for the decoded-frame queue to cover it. */
#ifndef HTTP_MIN_WINDOW
#define HTTP_MIN_WINDOW  (512UL * 1024)
#endif
#ifndef HTTP_STREAM_MIN_WINDOW
#define HTTP_STREAM_MIN_WINDOW (128UL * 1024)
#endif
/* Keep at least this much already-read data behind the newest request so the
 * trailing (video) read still hits the window after the leading (audio) read
 * has advanced; must exceed the chunk lag. */
#ifndef HTTP_BACK_WINDOW
#define HTTP_BACK_WINDOW (512UL * 1024)
#endif
/* Only compact the cache once this much can be dropped, so the memmove that
 * slides the linear buffer runs rarely (a few times a second at most) instead
 * of per packet - important on 68k where memory bandwidth is scarce. */
#ifndef HTTP_TRIM_MIN
#define HTTP_TRIM_MIN    (512UL * 1024)
#endif
#define HTTP_REDIRECT_MAX     5
#define HTTP_IO_RETRIES        2

#if MR_HTTP_AMIGA
struct Library *SocketBase = NULL;
#if defined(HAVE_AMISSL)
struct Library *AmiSSLMasterBase = NULL;
struct Library *AmiSSLBase = NULL;
struct Library *AmiSSLExtBase = NULL;
#endif
#endif

#if MR_HTTP_HAVE_TLS && MR_HTTP_AMIGA
/* OpenAmiSSLTags() below uses AmiSSL_InitAmiSSL=TRUE.  Per AmiSSL's
 * CleanupAmiSSLA contract, CloseAmiSSL() therefore performs the matching
 * cleanup itself; calling CleanupAmiSSL() first would clean the same opener
 * twice.  Keep both normal and failed-initialisation teardown on this one
 * path so that lifecycle rule cannot drift between them again. */
static void http_close_amissl(void)
{
    if (AmiSSLBase) CloseAmiSSL();
    AmiSSLBase = NULL;
    AmiSSLExtBase = NULL;
    if (AmiSSLMasterBase) {
        CloseLibrary(AmiSSLMasterBase);
        AmiSSLMasterBase = NULL;
    }
}
#endif

#if MR_HTTP_HAVE_TLS
/* The TLS library and client context are initialised once and then reused for
 * every connection this process makes. AmiSSL in particular is costly to open,
 * initialise, clean up and close, and doing that per HLS segment was the bulk
 * of the stall at each segment boundary. They are released once by
 * http_platform_shutdown at process exit. */
static SSL_CTX *g_ssl_ctx = NULL;
static int      g_tls_inited = 0;
/* Keep a few origins' sessions: HLS alternates playlist and media hosts.
 * One global last-session slot discarded the media ticket whenever a
 * playlist completed, forcing another costly full handshake on 68k.
 * Entries are MRU first, bounded and owned by this session's network task. */
#define HTTP_TLS_SESSION_SLOTS 4
typedef struct {
    SSL_SESSION *session;
    char host[HTTP_HOST_MAX];
    unsigned short port;
} http_tls_session;
static http_tls_session g_tls_sessions[HTTP_TLS_SESSION_SLOTS];

static void clear_tls_sessions(void)
{
    unsigned i;
    for (i = 0; i < HTTP_TLS_SESSION_SLOTS; i++) {
        if (g_tls_sessions[i].session)
            SSL_SESSION_free(g_tls_sessions[i].session);
    }
    memset(g_tls_sessions, 0, sizeof g_tls_sessions);
}

static SSL_SESSION *find_tls_session(const char *host, unsigned short port)
{
    unsigned i;
    for (i = 0; i < HTTP_TLS_SESSION_SLOTS; i++)
        if (g_tls_sessions[i].session && g_tls_sessions[i].port == port &&
            !strcmp(g_tls_sessions[i].host, host))
            return g_tls_sessions[i].session; /* borrowed; SSL_set_session refs it */
    return NULL;
}

#endif

/* Per-phase fetch timing (see mr_http_timing in the header). */
static mr_http_timing g_http_timing;
/* mr_http_set_tls_max(): MR_HTTP_TLS_AUTO or MR_HTTP_TLS_12. */
static int g_tls_max = MR_HTTP_TLS_AUTO;

static unsigned long http_ms_since(clock_t start)
{
    clock_t now = clock();
    if (start == (clock_t)-1 || now == (clock_t)-1 || now < start) return 0;
    return (unsigned long)((unsigned long)(now - start) * 1000UL /
                           (unsigned long)CLOCKS_PER_SEC);
}

void mr_http_timing_get(mr_http_timing *out)
{
    if (out) *out = g_http_timing;
}

/* mr_http_conn_trace ring: g_conn_trace_seq counts every record ever made,
 * and record n lives at (n - 1) % MR_HTTP_CONN_TRACE_MAX. */
static mr_http_conn_trace g_conn_trace[MR_HTTP_CONN_TRACE_MAX];
static unsigned long g_conn_trace_seq;

static mr_http_conn_trace *conn_trace_slot(unsigned long seq)
{
    if (!seq || g_conn_trace_seq - seq >= MR_HTTP_CONN_TRACE_MAX) return NULL;
    return &g_conn_trace[(seq - 1) % MR_HTTP_CONN_TRACE_MAX];
}

unsigned mr_http_conn_trace_get(mr_http_conn_trace *out, unsigned max)
{
    unsigned long first, seq;
    unsigned n = 0;
    if (!out) return 0;
    first = g_conn_trace_seq > MR_HTTP_CONN_TRACE_MAX
          ? g_conn_trace_seq - MR_HTTP_CONN_TRACE_MAX + 1 : 1;
    if (g_conn_trace_seq - first + 1 > max)
        first = g_conn_trace_seq - max + 1;
    for (seq = first; seq && seq <= g_conn_trace_seq && n < max; seq++)
        out[n++] = *conn_trace_slot(seq);
    return n;
}

const char *mr_http_close_name(int close)
{
    switch (close) {
    case MR_HTTP_CLOSE_STORED: return "stored";
    case MR_HTTP_CLOSE_NOT_RESUMABLE: return "not-resumable";
    case MR_HTTP_CLOSE_NO_SESSION: return "no-session";
    case MR_HTTP_CLOSE_ABORTED: return "aborted";
    case MR_HTTP_CLOSE_FAILED: return "handshake-failed";
    default: return "open";
    }
}

#if MR_HTTP_HAVE_TLS
static void apply_tls_max(SSL_CTX *ctx)
{
#if defined(SSL_CTX_set_max_proto_version) && defined(TLS1_2_VERSION)
    /* 0 means "the highest the library supports". */
    SSL_CTX_set_max_proto_version(ctx, g_tls_max == MR_HTTP_TLS_12
                                       ? TLS1_2_VERSION : 0);
#else
    (void)ctx;
#endif
}
#endif

void mr_http_set_tls_max(int version)
{
    if (version != MR_HTTP_TLS_12) version = MR_HTTP_TLS_AUTO;
    if (version == g_tls_max) return;
    g_tls_max = version;
#if MR_HTTP_HAVE_TLS
    /* A session from the other protocol version cannot be resumed anyway. */
    clear_tls_sessions();
    if (g_ssl_ctx) apply_tls_max(g_ssl_ctx);
#endif
}

int mr_http_tls_max(void)
{
    return g_tls_max;
}

/* The last successful name lookup. Every HLS segment is a new connection to
 * the same CDN host, and a real A1200 log showed each fetch that was not
 * already prefetched taking a steady ~4.9 s, even on an idle machine, which
 * looks like a resolver timeout rather than work. Reusing the answer for a
 * while skips that; a connect failure on a reused address drops it and
 * resolves again, so a CDN that moves the host only costs one retry. */
#define HTTP_DNS_CACHE_SECONDS 300
static char    g_dns_host[HTTP_HOST_MAX];
static unsigned char g_dns_addr[4];
static clock_t g_dns_time;
static int     g_dns_valid;

typedef struct {
    char host[HTTP_HOST_MAX];
    char path[HTTP_PATH_MAX];
    unsigned short port;
    int tls;
} http_url;

typedef struct {
    char url[HTTP_URL_MAX];
    mr_http_options options;
    int sock;
    int socket_ready;
    int using_tls;
    int platform_ready;
    int tls_ready;
#if MR_HTTP_HAVE_TLS
    SSL_CTX *ssl_ctx;
    SSL     *ssl;
    char     tls_host[HTTP_HOST_MAX]; /* host of the live TLS connection      */
    unsigned short tls_port;
    unsigned long trace_seq;    /* this connection's mr_http_conn_trace    */
#endif
    size_t total_len;
    size_t body_pos;
    size_t response_left;
    int response_left_known;
    int streaming;              /* forward-only: no length, no range seeking  */
    int bounded_fetch;          /* caller will buffer through chunked EOF      */
    int chunked;
    size_t chunk_left;
    int chunk_need_crlf;
    int chunk_done;
    unsigned char header[HTTP_HEADER_MAX];
    /* Long signed media URLs need correspondingly large parse/request and
     * redirect buffers. Keep them in this AllocVec-backed context rather than
     * as nested automatic arrays: several 4 KiB locals on the classic Shell
     * stack can corrupt AmiSSL before playback even opens. */
    http_url parsed_url;
    char request[HTTP_REQUEST_MAX];
    char redirect_location[HTTP_URL_MAX];
    char redirect_url[HTTP_URL_MAX];
    size_t prefetch_pos;
    size_t prefetch_len;
    unsigned char *cache;
    size_t cache_cap;
    size_t cache_start;
    size_t cache_len;
    size_t max_read;            /* highest byte the demuxer has asked for      */
    int interrupted;            /* cooperative service hook requested abort    */
    int may_keep;               /* the server leaves this connection open      */
    int reused;                 /* this connection served an earlier fetch     */
    char open_host[HTTP_HOST_MAX];  /* where the open connection leads         */
    unsigned short open_port;
    const char *read_end;       /* why the last read got nothing, or NULL      */
    char read_end_text[40];
} http_source;

/* The connection of the last complete fetch, kept for the next one to the same
 * server. A live stream fetches a segment every two seconds or so, and even a
 * resumed TLS handshake took an emulated 68060 half a second each time.
 *
 * There is only one, and it is closed before any other is opened: two HTTPS
 * connections at once are what the AmiSSL design here rules out. It belongs to
 * the task that opened it, as everything in bsdsocket.library does. */
#define HTTP_KEEP_SECONDS 20
static struct {
    int used, sock, tls;
    char host[HTTP_HOST_MAX];
    unsigned short port;
    clock_t since;
#if MR_HTTP_HAVE_TLS
    SSL *ssl;
#endif
#if MR_HTTP_AMIGA
    struct Task *task;
#endif
} g_kept;

static void close_kept(void);

static int copy_header_value(char *out, size_t cap, const char *value,
                             const char *name)
{
    size_t n;
    char error[96];
    if (!value) value = "";
    {
        const char *end = (const char *)memchr(value, 0, cap);
        if (!end) {
            snprintf(error, sizeof error, "invalid or overlong HTTP %s", name);
            mr_source_set_error(error);
            return 0;
        }
        n = (size_t)(end - value);
    }
    if (memchr(value, '\r', n) || memchr(value, '\n', n)) {
        snprintf(error, sizeof error, "invalid or overlong HTTP %s", name);
        mr_source_set_error(error);
        return 0;
    }
    memcpy(out, value, n + 1);
    return 1;
}

int mr_http_options_init(mr_http_options *options, const char *user_agent,
                         const char *referer)
{
    if (!options) {
        mr_source_set_error("missing HTTP options storage");
        return 0;
    }
    memset(options, 0, sizeof *options);
    return copy_header_value(options->user_agent,
                             sizeof options->user_agent, user_agent,
                             "User-Agent") &&
           copy_header_value(options->referer, sizeof options->referer,
                             referer, "Referer");
}

static int format_option_headers(const http_source *h, char *out, size_t cap)
{
    const char *ua = h->options.user_agent[0]
                   ? h->options.user_agent : HTTP_DEFAULT_USER_AGENT;
    int n;
    if (h->options.referer[0])
        n = snprintf(out, cap, "User-Agent: %s\r\nReferer: %s\r\n",
                     ua, h->options.referer);
    else
        n = snprintf(out, cap, "User-Agent: %s\r\n", ua);
    if (n > 0 && (size_t)n < cap && h->options.client_id[0] &&
        !strpbrk(h->options.client_id, "\r\n")) {
        int m = snprintf(out + n, cap - (size_t)n, "Client-ID: %s\r\n",
                         h->options.client_id);
        if (m <= 0 || (size_t)m >= cap - (size_t)n) return 0;
        n += m;
    }
    return n > 0 && (size_t)n < cap;
}

static int ascii_tolower(int c)
{
    return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c;
}

static int ascii_ncasecmp(const char *a, const char *b, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++) {
        int ca = ascii_tolower((unsigned char)a[i]);
        int cb = ascii_tolower((unsigned char)b[i]);
        if (ca != cb || !ca || !cb) return ca - cb;
    }
    return 0;
}

static int starts_nocase(const char *s, const char *prefix)
{
    return ascii_ncasecmp(s, prefix, strlen(prefix)) == 0;
}

static void source_error_status(const char *prefix, int status)
{
    char text[192];
    snprintf(text, sizeof text, "%s (HTTP status %d)", prefix, status);
    mr_source_set_error(text);
}

static int parse_decimal(const char *p, const char **end, size_t *value)
{
    size_t v = 0;
    int have = 0;
    while (*p >= '0' && *p <= '9') {
        unsigned digit = (unsigned)(*p - '0');
        if (v > (SIZE_MAX - digit) / 10u) return 0;
        v = v * 10u + digit;
        p++;
        have = 1;
    }
    if (!have) return 0;
    if (end) *end = p;
    *value = v;
    return 1;
}

static int parse_port(const char *p, const char *end, unsigned short *port)
{
    unsigned long v = 0;
    if (p == end) return 0;
    while (p < end) {
        if (*p < '0' || *p > '9') return 0;
        v = v * 10u + (unsigned)(*p++ - '0');
        if (v > 65535u) return 0;
    }
    if (!v) return 0;
    *port = (unsigned short)v;
    return 1;
}

static int parse_url(const char *url, http_url *out)
{
    const char *authority, *slash, *host_end, *colon = NULL, *p;
    size_t n;
    memset(out, 0, sizeof *out);
    if (starts_nocase(url, "http://")) {
        out->tls = 0;
        out->port = 80;
        authority = url + 7;
    } else if (starts_nocase(url, "https://")) {
        out->tls = 1;
        out->port = 443;
        authority = url + 8;
    } else {
        return 0;
    }
    slash = strchr(authority, '/');
    host_end = slash ? slash : authority + strlen(authority);
    if (authority == host_end || memchr(authority, '@',
                                         (size_t)(host_end - authority)))
        return 0;
    /* IPv6 literals are deliberately deferred; Amiga TCP/IP stacks in the
     * target range are predominantly IPv4 and gethostbyname-based. */
    if (*authority == '[') return 0;
    for (p = authority; p < host_end; p++)
        if (*p == ':') colon = p;
    if (colon) {
        if (!parse_port(colon + 1, host_end, &out->port)) return 0;
        host_end = colon;
    }
    n = (size_t)(host_end - authority);
    if (!n || n >= sizeof out->host) return 0;
    memcpy(out->host, authority, n);
    out->host[n] = '\0';
    if (slash) {
        n = strlen(slash);
        if (n >= sizeof out->path) return 0;
        memcpy(out->path, slash, n + 1);
    } else {
        strcpy(out->path, "/");
    }
    return 1;
}

static int resolve_redirect(const char *base_url, const char *location,
                            char *out, size_t out_size)
{
    http_url base;
    const char *scheme;
    int n;
    if (starts_nocase(location, "http://") ||
        starts_nocase(location, "https://")) {
        if (strlen(location) >= out_size) return 0;
        strcpy(out, location);
        return 1;
    }
    if (!parse_url(base_url, &base)) return 0;
    scheme = base.tls ? "https" : "http";
    if (location[0] == '/' && location[1] == '/') {
        n = snprintf(out, out_size, "%s:%s", scheme, location);
    } else if (location[0] == '/') {
        int default_port = (!base.tls && base.port == 80) ||
                           (base.tls && base.port == 443);
        n = default_port
          ? snprintf(out, out_size, "%s://%s%s",
                     scheme, base.host, location)
          : snprintf(out, out_size, "%s://%s:%u%s",
                     scheme, base.host, (unsigned)base.port, location);
    } else {
        char directory[HTTP_PATH_MAX];
        char *last;
        int default_port;
        size_t path_len = strlen(base.path);
        if (path_len >= sizeof directory) return 0;
        memcpy(directory, base.path, path_len + 1);
        last = strrchr(directory, '/');
        if (!last) strcpy(directory, "/");
        else last[1] = '\0';
        default_port = (!base.tls && base.port == 80) ||
                       (base.tls && base.port == 443);
        n = default_port
          ? snprintf(out, out_size, "%s://%s%s%s",
                     scheme, base.host, directory, location)
          : snprintf(out, out_size, "%s://%s:%u%s%s",
                     scheme, base.host, (unsigned)base.port,
                     directory, location);
    }
    return n > 0 && (size_t)n < out_size;
}

int mr_http_resolve_url(const char *base_url, const char *rel,
                        char *out, size_t out_size)
{
    return resolve_redirect(base_url, rel, out, out_size);
}

/* Release the process-wide platform/TLS state. Registered with atexit on the
 * first platform_open so the persistent library handles are closed exactly once
 * on a normal exit. */
static void http_platform_shutdown(void)
{
    close_kept();
#if MR_HTTP_HAVE_TLS
    clear_tls_sessions();
    if (g_tls_inited) {
        if (g_ssl_ctx) { SSL_CTX_free(g_ssl_ctx); g_ssl_ctx = NULL; }
#if MR_HTTP_AMIGA
        http_close_amissl();
#endif
        g_tls_inited = 0;
    }
#endif
#if MR_HTTP_AMIGA
    if (SocketBase) { CloseLibrary(SocketBase); SocketBase = NULL; }
#endif
}

static void http_register_shutdown(void)
{
    static int registered = 0;
    if (!registered) { registered = 1; atexit(http_platform_shutdown); }
}

/* Release the socket/TLS state from the calling task. The shutdown is
 * idempotent and fully guarded, so explicit early-exit cleanup and the atexit
 * copy can safely meet without releasing the libraries twice. */
void mr_http_net_shutdown(void)
{
    http_platform_shutdown();
}

int mr_http_tls_disabled(void)
{
    return 0;
}

/* Cooperative service hook (see mr_http.h). Called between socket reads during a
 * body fetch so a single-threaded caller keeps presenting/servicing. */
#define HTTP_PROGRESS_MAX 96
static volatile int           g_progress_on;
static volatile unsigned long g_progress_seq;
static char g_progress_text[2][HTTP_PROGRESS_MAX];

void mr_http_progress_enable(int on)
{
    g_progress_on = on != 0;
}

void mr_http_progress(const char *fmt, ...)
{
    va_list ap;
    unsigned long next;
    if (!g_progress_on || !fmt) return;
    /* write the slot the reader is not looking at, then publish it */
    next = g_progress_seq + 1;
    va_start(ap, fmt);
    vsnprintf(g_progress_text[next & 1], HTTP_PROGRESS_MAX, fmt, ap);
    va_end(ap);
    g_progress_seq = next;
}

unsigned long mr_http_progress_read(char *out, size_t cap)
{
    unsigned long seq = g_progress_seq;
    if (out && cap) {
        size_t n = 0;
        if (seq) {
            const char *src = g_progress_text[seq & 1];
            while (n + 1 < cap && n < HTTP_PROGRESS_MAX && src[n]) {
                out[n] = src[n];
                n++;
            }
        }
        out[n] = 0;
    }
    return seq;
}

static mr_http_service_fn g_http_service;
static void              *g_http_service_opaque;
static mr_http_service_fn g_http_cancel_probe;

void mr_http_set_service(mr_http_service_fn fn, void *opaque)
{
    g_http_service = fn;
    g_http_service_opaque = opaque;
}

void mr_http_set_cancel_probe(mr_http_service_fn fn)
{
    g_http_cancel_probe = fn;
}

static int http_service_cancelled(void)
{
    return (g_http_cancel_probe && g_http_cancel_probe(NULL)) ||
           (g_http_service && g_http_service(g_http_service_opaque));
}

/* Fetch override + prefetch hint (see mr_http.h). Lets a platform route every
 * complete-body fetch (mr_http_fetch_text()/mr_http_fetch_buffer()/
 * mr_http_post_json()) through a single task instead of whichever caller
 * happens to run first - see the design note above connect_socket() for why
 * that matters on Amiga (this file's socket/TLS state is process-wide, not
 * per-task). */
static mr_http_fetch_override_fn g_fetch_override;
static mr_http_prefetch_hint_fn  g_prefetch_hint;
static mr_http_prefetch_ready_fn g_prefetch_ready;

void mr_http_set_fetch_override(mr_http_fetch_override_fn fn)
{
    g_fetch_override = fn;
    if (!fn) g_prefetch_ready = NULL;
}

int mr_http_fetch_override_active(void)
{
    return g_fetch_override != NULL;
}

void mr_http_set_prefetch_hint(mr_http_prefetch_hint_fn fn)
{
    g_prefetch_hint = fn;
}

void mr_http_prefetch_hint(const char *url, const mr_http_options *options)
{
    if (g_prefetch_hint) g_prefetch_hint(url, options);
}

void mr_http_set_prefetch_ready(mr_http_prefetch_ready_fn fn)
{
    g_prefetch_ready = fn;
}

int mr_http_prefetch_ready(const char *url)
{
    return g_prefetch_ready ? g_prefetch_ready(url) : 1;
}


static int platform_open(http_source *h)
{
    http_register_shutdown();
#if MR_HTTP_AMIGA
    if (!SocketBase)
        SocketBase = OpenLibrary("bsdsocket.library", 4);
    if (!SocketBase) {
        mr_source_set_error("bsdsocket.library v4 is required for HTTP");
        return 0;
    }
#else
    (void)h;
#endif
    h->platform_ready = 1;
    return 1;
}

#if MR_HTTP_HAVE_TLS
static int tls_open(http_source *h)
{
    const SSL_METHOD *method;
    if (h->tls_ready) return 1;
    /* After the first HTTPS connection the library and context are already up:
     * adopt them and skip the whole AmiSSL open/init and context creation, which
     * is what removes the per-segment stall. */
    if (g_tls_inited && g_ssl_ctx) {
        h->ssl_ctx = g_ssl_ctx;
        h->tls_ready = 1;
        return 1;
    }
#if MR_HTTP_AMIGA
    AmiSSLMasterBase =
        OpenLibrary("amisslmaster.library", AMISSLMASTER_MIN_VERSION);
    if (!AmiSSLMasterBase) {
        mr_source_set_error("AmiSSL v5 is required for HTTPS");
        return 0;
    }
    /* The oldest version that will do, not AMISSL_CURRENT_VERSION: that is the
     * SDK's own release, and refused everyone who had not installed the very
     * latest AmiSSL. Any OpenSSL 3 one has all that is used here, and
     * amisslmaster still opens the newest installed. */
    if (OpenAmiSSLTags(AMISSL_V3xx,
                       AmiSSL_InitAmiSSL, TRUE,
                       AmiSSL_UsesOpenSSLStructs, TRUE,
                       AmiSSL_GetAmiSSLBase, (ULONG)&AmiSSLBase,
                       AmiSSL_GetAmiSSLExtBase, (ULONG)&AmiSSLExtBase,
                       AmiSSL_SocketBase, (ULONG)SocketBase,
                       AmiSSL_ErrNoPtr, (ULONG)&errno,
                       TAG_DONE) != 0) {
        mr_source_set_error("cannot initialise AmiSSL: version 5.1 or newer "
                            "is needed");
        CloseLibrary(AmiSSLMasterBase);
        AmiSSLMasterBase = NULL;
        return 0;
    }
#else
    SSL_library_init();
    SSL_load_error_strings();
#endif
    method = SSLv23_client_method();
    if (!method || !(g_ssl_ctx = SSL_CTX_new(method))) {
        mr_source_set_error("cannot create TLS context");
        goto fail;
    }
#ifdef MR_HTTP_SSL_VERIFY_PEER
    SSL_CTX_set_verify(g_ssl_ctx, SSL_VERIFY_PEER, NULL);
    if (SSL_CTX_set_default_verify_paths(g_ssl_ctx) != 1) {
        mr_source_set_error("cannot load TLS root certificates");
        goto fail;
    }
#else
    SSL_CTX_set_verify(g_ssl_ctx, SSL_VERIFY_NONE, NULL);
#endif
#ifdef SSL_OP_IGNORE_UNEXPECTED_EOF
    SSL_CTX_set_options(g_ssl_ctx, SSL_OP_IGNORE_UNEXPECTED_EOF);
#endif
    SSL_CTX_set_session_cache_mode(g_ssl_ctx, SSL_SESS_CACHE_CLIENT);
#ifdef SSL_OP_ALLOW_NO_DHE_KEX
    /* A TLS 1.3 resumption normally still runs a fresh (EC)DHE key exchange,
     * which on a 68060 is a large part of the ~4.5 s a full handshake costs.
     * Also offering PSK-only resumption lets a server that accepts it skip
     * that. The price is forward secrecy for resumed connections only, which
     * is acceptable for fetching public media segments; a server that
     * declines simply resumes with the key exchange as before. */
    SSL_CTX_set_options(g_ssl_ctx, SSL_OP_ALLOW_NO_DHE_KEX);
#endif
    apply_tls_max(g_ssl_ctx);
    g_tls_inited = 1;
    h->ssl_ctx = g_ssl_ctx;
    h->tls_ready = 1;
    return 1;

fail:
    /* One-time init failed after (some of) the library came up: unwind so a
     * later attempt starts clean rather than reusing a half-built context. */
    if (g_ssl_ctx) { SSL_CTX_free(g_ssl_ctx); g_ssl_ctx = NULL; }
#if MR_HTTP_AMIGA
    http_close_amissl();
#endif
    return 0;
}
#endif

static void close_socket_only(http_source *h)
{
    if (!h->socket_ready) return;
#if MR_HTTP_AMIGA
    CloseSocket(h->sock);
#else
    close(h->sock);
#endif
    h->sock = -1;
    h->socket_ready = 0;
}

#if MR_HTTP_HAVE_TLS
/* Keep this connection's session so the next connection to the same host
 * can resume it with an abbreviated handshake. It has to be taken at close,
 * not straight after SSL_connect(): a TLS 1.3 server sends its resumption
 * ticket after the handshake, and OpenSSL only picks it up while reading the
 * response. The session SSL_connect() leaves behind has no ticket, so it can
 * never be resumed. That is what an A1200 log showed: every HLS segment paid
 * a full ~4.5 s handshake ("tls=45346 ms over 10 (resumed 0)"). A session
 * that is still not resumable (the server sent no ticket) does not replace
 * an older one that is. */
static int remember_tls_session(http_source *h)
{
    SSL_SESSION *sess;
    unsigned slot;
    if (!h->ssl || !h->using_tls || !h->tls_host[0])
        return MR_HTTP_CLOSE_NO_SESSION;
    sess = SSL_get1_session(h->ssl);
    if (!sess) return MR_HTTP_CLOSE_NO_SESSION;
#if OPENSSL_VERSION_NUMBER >= 0x10101000L
    if (!SSL_SESSION_is_resumable(sess)) {
        SSL_SESSION_free(sess);
        return MR_HTTP_CLOSE_NOT_RESUMABLE;
    }
#endif
    for (slot = 0; slot < HTTP_TLS_SESSION_SLOTS; slot++) {
        if (!g_tls_sessions[slot].session ||
            (g_tls_sessions[slot].port == h->tls_port &&
             !strcmp(g_tls_sessions[slot].host, h->tls_host))) break;
    }
    if (slot == HTTP_TLS_SESSION_SLOTS) slot--;
    if (g_tls_sessions[slot].session)
        SSL_SESSION_free(g_tls_sessions[slot].session);
    memmove(g_tls_sessions + 1, g_tls_sessions, slot * sizeof *g_tls_sessions);
    g_tls_sessions[0].session = sess;
    strcpy(g_tls_sessions[0].host, h->tls_host);
    g_tls_sessions[0].port = h->tls_port;
    return MR_HTTP_CLOSE_STORED;
}

static unsigned char cached_tls_sessions(void)
{
    unsigned i, n = 0;
    for (i = 0; i < HTTP_TLS_SESSION_SLOTS; i++)
        if (g_tls_sessions[i].session) n++;
    return (unsigned char)n;
}
#endif

#if MR_HTTP_HAVE_TLS
static void free_ssl(SSL *ssl)
{
    BIO *rbio, *wbio;
    SSL_set_shutdown(ssl, SSL_SENT_SHUTDOWN);
    rbio = SSL_get_rbio(ssl);
    wbio = SSL_get_wbio(ssl);
    if (rbio) BIO_set_close(rbio, BIO_NOCLOSE);
    if (wbio && wbio != rbio) BIO_set_close(wbio, BIO_NOCLOSE);
    SSL_free(ssl);
}
#endif

static int kept_is_ours(void)
{
#if MR_HTTP_AMIGA
    return g_kept.used && g_kept.task == FindTask(NULL);
#else
    return g_kept.used;
#endif
}

static void close_kept(void)
{
    if (!kept_is_ours()) return;
#if MR_HTTP_HAVE_TLS
    if (g_kept.ssl) free_ssl(g_kept.ssl);
    g_kept.ssl = NULL;
#endif
#if MR_HTTP_AMIGA
    CloseSocket(g_kept.sock);
#else
    close(g_kept.sock);
#endif
    g_kept.used = 0;
}

/* After a complete response: leave the connection for the next fetch. Its TLS
 * session is remembered now, so that closing it later needs nothing more. */
static void keep_connection(http_source *h)
{
    const char *host = h->parsed_url.host;
    if (g_kept.used || !h->bounded_fetch || !h->may_keep ||
        !h->socket_ready || h->interrupted ||
        h->prefetch_pos != h->prefetch_len ||
        (h->chunked ? !h->chunk_done
                    : !h->response_left_known || h->response_left))
        return;
#if MR_HTTP_HAVE_TLS
    if (h->using_tls) {
        mr_http_conn_trace *t = conn_trace_slot(h->trace_seq);
        int stored;
        if (SSL_pending(h->ssl) > 0) return;
        stored = remember_tls_session(h);
        if (t && t->close == MR_HTTP_CLOSE_OPEN) {
            t->close = (unsigned char)stored;
            t->cached = cached_tls_sessions();
        }
    }
    g_kept.ssl = h->ssl;
    h->ssl = NULL;
    h->trace_seq = 0;
#endif
#if MR_HTTP_AMIGA
    g_kept.task = FindTask(NULL);
#endif
    g_kept.sock = h->sock;
    g_kept.tls = h->using_tls;
    g_kept.port = h->parsed_url.port;
    strcpy(g_kept.host, host);
    g_kept.since = clock();
    g_kept.used = 1;
    h->sock = -1;
    h->socket_ready = 0;
    h->using_tls = 0;
}

/* Gives h the kept connection if it leads to url and still looks open, and
 * closes it otherwise. Anything to read on an idle connection can only be its
 * end. One the server closes just now fails at the first read instead, and
 * begin_response() then connects afresh. */
static int take_kept(http_source *h, const http_url *url)
{
    fd_set rf;
    struct timeval tv;
    int ready;
    h->reused = 0;
    if (!kept_is_ours()) return 0;
    if (!h->bounded_fetch || url->port != g_kept.port ||
        url->tls != g_kept.tls || strcmp(url->host, g_kept.host) ||
        http_ms_since(g_kept.since) > HTTP_KEEP_SECONDS * 1000UL) {
        close_kept();
        return 0;
    }
    FD_ZERO(&rf);
    FD_SET(g_kept.sock, &rf);
    tv.tv_sec = 0;
    tv.tv_usec = 0;
#if MR_HTTP_AMIGA
    ready = WaitSelect(g_kept.sock + 1, &rf, NULL, NULL, &tv, NULL);
#else
    ready = select(g_kept.sock + 1, &rf, NULL, NULL, &tv);
#endif
    if (ready) {
        close_kept();
        return 0;
    }
    h->sock = g_kept.sock;
    h->socket_ready = 1;
    h->using_tls = g_kept.tls;
#if MR_HTTP_HAVE_TLS
    h->ssl = g_kept.ssl;
    g_kept.ssl = NULL;
    strcpy(h->tls_host, g_kept.host);
    h->tls_port = g_kept.port;
#endif
    g_kept.used = 0;
    h->reused = 1;
    g_http_timing.kept++;
    return 1;
}

static void close_connection(http_source *h, int healthy)
{
#if MR_HTTP_HAVE_TLS
    if (h->ssl) {
        int close = healthy ? remember_tls_session(h) : MR_HTTP_CLOSE_ABORTED;
        mr_http_conn_trace *t = conn_trace_slot(h->trace_seq);
        if (t && t->close == MR_HTTP_CLOSE_OPEN) {
            t->close = (unsigned char)close;
            t->cached = cached_tls_sessions();
        }
        h->trace_seq = 0;
    }
    if (h->ssl) {
#if MR_HTTP_AMIGA
        if (!healthy) {
            /* MintAMP's real-hardware soak tests found SSL_free unsafe after
             * some peer-drop/SYSCALL paths. Quarantine that one object and
             * let process exit reclaim it instead of risking a hard lock. */
            h->ssl = NULL;
        } else
#endif
        {
            free_ssl(h->ssl);
            h->ssl = NULL;
        }
    }
#else
    (void)healthy;
#endif
    close_socket_only(h);
    h->using_tls = 0;
    h->response_left_known = 0;
    h->chunked = 0;
    h->chunk_left = 0;
    h->chunk_need_crlf = 0;
    h->chunk_done = 0;
    h->prefetch_pos = h->prefetch_len = 0;
}

/* connect() blocks until the underlying stack's own TCP timeout - which can
 * run far longer than the 20s SO_RCVTIMEO/SO_SNDTIMEO below cover, since
 * those only bound recv()/send() once a connection exists, not the connect
 * itself. Make the socket non-blocking and re-issue connect() on a short
 * poll rather than block on it once: this mirrors
 * vendor/MintAMP/radio_stream.c's radio_wait_connected(), which documents
 * that a single connect()+select()-for-writability is not reliably
 * portable across every AmigaOS TCP stack (AmiTCP/Miami/Roadshow), and that
 * success shows up as either connect()==0 immediately or errno==EISCONN on
 * a later retry. FIONBIO's value is hard-coded rather than pulled from
 * <sys/ioctl.h>, whose presence varies across the m68k netinclude - same
 * reasoning as that file's own local fallback. */
#if MR_HTTP_AMIGA
#ifndef FIONBIO
#define FIONBIO 0x8004667EUL
#endif
#ifndef EISCONN
#define EISCONN 56
#endif
#endif
#define HTTP_CONNECT_TIMEOUT_MS 20000  /* matches SO_RCVTIMEO/SO_SNDTIMEO   */
#define HTTP_CONNECT_POLL_MS    40
/* A lost SYN costs a BSD-derived stack (AmiTCP, Roadshow) its whole initial
 * retransmit timer, about 6 s, before it tries again: an A1200 log of YouTube
 * live showed three connects of 5.95-6.3 s in a minute, against ~70 ms
 * normally. Give up on an attempt well before that and send a fresh SYN from
 * a new socket instead. The limits grow, so a genuinely slow path still gets
 * the full HTTP_CONNECT_TIMEOUT_MS in all. */
static const unsigned short g_connect_attempt_ms[] = { 2000, 3000, 5000 };

static void connect_poll_sleep(void)
{
    struct timeval tv;
    tv.tv_sec = 0;
    tv.tv_usec = HTTP_CONNECT_POLL_MS * 1000;
#if MR_HTTP_AMIGA
    WaitSelect(0, NULL, NULL, NULL, &tv, NULL);
#else
    select(0, NULL, NULL, NULL, &tv);
#endif
}

/* bsdsocket.library reports the last socket-call error through Errno(), not
 * through libc's plain errno - this codebase never wires SocketBaseTagList's
 * SBTC_ERRNOPTR to redirect it, so plain errno after a raw socket call is
 * unreliable on real Amiga stacks (AmiTCP/Miami/Roadshow) even though it
 * happens to work on the host. Matches
 * vendor/MintAMP/radio_stream.c's radio_sock_errno(). */
static long connect_last_errno(void)
{
#if MR_HTTP_AMIGA
    return Errno();
#else
    return errno;
#endif
}

/* Returns 1 once connected, 0 when attempt_ms passed without a connection,
 * -1 when the service hook asked to abort. */
static int connect_with_timeout(int sock, const struct sockaddr *addr,
                                socklen_t addrlen, unsigned attempt_ms)
{
    int tries, budget = (int)(attempt_ms / HTTP_CONNECT_POLL_MS);
    int ok = 0;
#if MR_HTTP_AMIGA
    ULONG nb = 1, blk = 0;
    IoctlSocket(sock, FIONBIO, (char *)&nb);
#else
    int flags = fcntl(sock, F_GETFL, 0);
    fcntl(sock, F_SETFL, flags | O_NONBLOCK);
#endif
    if (budget < 1) budget = 1;
    for (tries = 0; tries < budget; tries++) {
        int cr = connect(sock, addr, addrlen);
        if (cr == 0 || connect_last_errno() == EISCONN) { ok = 1; break; }
        if (http_service_cancelled()) {
            ok = -1;                            /* caller asked to abort        */
            break;
        }
        connect_poll_sleep();
    }
    /* net_read_some()/net_write_all() assume a blocking socket governed by
     * SO_RCVTIMEO/SO_SNDTIMEO - restore that before returning, success or
     * not, so a non-blocking EWOULDBLOCK from this phase can never leak into
     * the rest of this file's send()/recv() calls. */
#if MR_HTTP_AMIGA
    IoctlSocket(sock, FIONBIO, (char *)&blk);
#else
    fcntl(sock, F_SETFL, flags);
#endif
    return ok;
}

static int open_tcp_socket(http_source *h)
{
    struct timeval timeout;
    h->sock = (int)socket(AF_INET, SOCK_STREAM, 0);
    if (h->sock < 0) {
        mr_source_set_error("cannot create HTTP socket");
        return 0;
    }
    h->socket_ready = 1;
    timeout.tv_sec = 20;
    timeout.tv_usec = 0;
    setsockopt(h->sock, SOL_SOCKET, SO_RCVTIMEO,
               (const char *)&timeout, sizeof timeout);
    setsockopt(h->sock, SOL_SOCKET, SO_SNDTIMEO,
               (const char *)&timeout, sizeof timeout);
    /* Ask the stack to buffer a big chunk of stream while the player is off
     * decoding/pacing, so the proactive drain has plenty to pull in without
     * blocking. Best-effort: the stack may clamp it. */
    { int rcv = 1 << 20;
      setsockopt(h->sock, SOL_SOCKET, SO_RCVBUF,
                 (const char *)&rcv, sizeof rcv); }
    return 1;
}

/* Connect, retrying from a fresh socket when an attempt stalls (see
 * g_connect_attempt_ms). Leaves the socket open only on success. */
static int connect_tcp(http_source *h, const struct sockaddr_in *sa)
{
    unsigned spent = 0, attempt = 0;
    while (spent < HTTP_CONNECT_TIMEOUT_MS) {
        unsigned limit = HTTP_CONNECT_TIMEOUT_MS - spent;
        int r;
        if (attempt < sizeof g_connect_attempt_ms / sizeof g_connect_attempt_ms[0] &&
            g_connect_attempt_ms[attempt] < limit)
            limit = g_connect_attempt_ms[attempt];
        if (!open_tcp_socket(h)) return 0;
        r = connect_with_timeout(h->sock, (const struct sockaddr *)sa,
                                 sizeof *sa, limit);
        if (r > 0) {
            if (attempt) g_http_timing.tcp_retries += attempt;
            return 1;
        }
        close_socket_only(h);
        if (r < 0) return 0;
        spent += limit;
        attempt++;
        mr_http_progress("No answer yet, trying again (%u)...", attempt);
    }
    g_http_timing.tcp_retries += attempt ? attempt - 1 : 0;
    return 0;
}

static int connect_socket(http_source *h, const http_url *url)
{
    struct hostent *he;
    struct sockaddr_in sa;
    /* gethostbyname() is a genuinely blocking bsdsocket.library call with no
     * non-blocking mode of its own, unlike connect() above - a stuck/slow
     * resolver can leave the calling task sitting inside it far longer than
     * this file's other timeouts, with no way for another task to unstick
     * it. SBTC_BREAKMASK tells bsdsocket.library which signals should abort
     * a blocking call early for the calling task; hls_fetch.c's
     * hls_fetch_cancel()/hls_fetch_kick() send SIGBREAKF_CTRL_C to unstick
     * exactly this call when a fetch is cancelled or the worker needs to
     * stop. Mirrors vendor/MintAMP/radio_stream.c's proven pattern there
     * (same comment, same reasoning) exactly:
     *
     * Scoped tightly to just this one call, cleared again immediately below
     * win or lose - leaving it set would also apply to every later blocking
     * bsdsocket call this task makes, including whatever AmiSSL does
     * internally inside SSL_connect()/SSL_read(), which MintAMP found
     * sensitive to exactly this kind of external signal interference (an
     * unexpected abort deep inside a library that never expected one is a
     * plausible way to corrupt its state rather than cleanly cancel it).
     *
     * The mask alone only says which signal would abort this call - nothing
     * sends SIGBREAKF_CTRL_C otherwise, so this is inert unless a caller
     * explicitly kicks it. Clear any stale pending CTRL_C first: a signal
     * left over from an earlier, unrelated cancel would otherwise sit
     * pending and immediately abort *this* call the moment the mask goes
     * live. */
    unsigned char addr[4];
    int from_cache = 0;
    clock_t phase = clock();
    if (take_kept(h, url)) return 1;
    g_http_timing.connects++;
    if (g_dns_valid && !strcmp(g_dns_host, url->host) &&
        http_ms_since(g_dns_time) < HTTP_DNS_CACHE_SECONDS * 1000UL) {
        memcpy(addr, g_dns_addr, sizeof addr);
        from_cache = 1;
        g_http_timing.dns_cached++;
    } else {
        mr_http_progress("Looking up %s...", url->host);
#if MR_HTTP_AMIGA
        SetSignal(0, SIGBREAKF_CTRL_C);
        SocketBaseTags(SBTM_SETVAL(SBTC_BREAKMASK), (ULONG)SIGBREAKF_CTRL_C,
                       TAG_DONE);
        he = gethostbyname(url->host);
        SocketBaseTags(SBTM_SETVAL(SBTC_BREAKMASK), 0UL, TAG_DONE);
#else
        he = gethostbyname(url->host);
#endif
        g_http_timing.dns_ms += http_ms_since(phase);
        if (!he || !he->h_addr_list || !he->h_addr_list[0] ||
            he->h_length != (int)sizeof addr) {
            mr_source_set_error("HTTP DNS lookup failed");
            return 0;
        }
        memcpy(addr, he->h_addr_list[0], sizeof addr);
        if (strlen(url->host) < sizeof g_dns_host) {
            strcpy(g_dns_host, url->host);
            memcpy(g_dns_addr, addr, sizeof addr);
            g_dns_time = clock();
            g_dns_valid = 1;
        }
    }
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons(url->port);
    memcpy(&sa.sin_addr, addr, sizeof addr);
    phase = clock();
    mr_http_progress("Connecting to %s...", url->host);
    if (!connect_tcp(h, &sa)) {
        g_http_timing.tcp_ms += http_ms_since(phase);
        if (from_cache) {
            /* The cached address may be stale: forget it and resolve once. */
            g_dns_valid = 0;
            return connect_socket(h, url);
        }
        mr_source_set_error("HTTP connection failed");
        return 0;
    }
    g_http_timing.tcp_ms += http_ms_since(phase);
    if (url->tls) {
#if MR_HTTP_HAVE_TLS
        if (!tls_open(h)) {
            close_socket_only(h);
            return 0;
        }
        h->ssl = SSL_new(h->ssl_ctx);
        if (!h->ssl) {
            mr_source_set_error("cannot create TLS session");
            close_socket_only(h);
            return 0;
        }
#ifdef SSL_CTRL_SET_TLSEXT_HOSTNAME
        SSL_set_tlsext_host_name(h->ssl, url->host);
#endif
#ifdef MR_HTTP_SSL_VERIFY_PEER
        {
            X509_VERIFY_PARAM *param = SSL_get0_param(h->ssl);
            if (param) X509_VERIFY_PARAM_set1_host(param, url->host, 0);
        }
#endif
        /* Offer the previous session for this host so the server can resume it
         * with an abbreviated handshake. */
        {
            SSL_SESSION *session = find_tls_session(url->host, url->port);
            mr_http_conn_trace *t;
            if (session) SSL_set_session(h->ssl, session);
            h->trace_seq = ++g_conn_trace_seq;
            t = conn_trace_slot(h->trace_seq);
            memset(t, 0, sizeof *t);
            t->seq = h->trace_seq;
            {
                size_t n = strlen(url->host);
                if (n > sizeof t->host - 1) n = sizeof t->host - 1;
                memcpy(t->host, url->host, n); /* zeroed above */
            }
            t->port = url->port;
            t->offered = session != NULL;
        }
        /* SSL_connect() has no cancellation hook of its own, unlike
         * gethostbyname() above - deliberately: MintAMP's own hard-won
         * finding (see the comment above connect_socket()'s gethostbyname()
         * call) is that signal-interrupting AmiSSL's internal blocking
         * calls risks corrupting its state rather than cleanly cancelling
         * it, since AmiSSL was never written to expect an external abort
         * mid-call. It is still bounded, just less precisely: h->sock
         * already has SO_RCVTIMEO/SO_SNDTIMEO (20s) set above, and
         * SSL_connect()'s own internal reads/writes go through that same
         * fd, so a full stuck handshake costs at most a handful of 20s
         * increments, not an unbounded wait. */
        phase = clock();
        g_http_timing.tls_handshakes++;
        mr_http_progress("Secure connection to %s...", url->host);
        if (SSL_set_fd(h->ssl, h->sock) != 1 ||
            SSL_connect(h->ssl) != 1) {
            unsigned long ms = http_ms_since(phase);
            mr_http_conn_trace *t = conn_trace_slot(h->trace_seq);
            g_http_timing.tls_ms += ms;
            if (t) {
                t->handshake_ms = ms;
                t->close = MR_HTTP_CLOSE_FAILED;
            }
            mr_source_set_error("HTTPS TLS handshake failed");
            close_connection(h, 0);
            return 0;
        }
        {
            unsigned long ms = http_ms_since(phase);
            mr_http_conn_trace *t = conn_trace_slot(h->trace_seq);
            g_http_timing.tls_ms += ms;
            if (SSL_session_reused(h->ssl)) g_http_timing.tls_resumed++;
#ifdef TLS1_3_VERSION
            if (SSL_version(h->ssl) == TLS1_3_VERSION) g_http_timing.tls13++;
#endif
            if (t) {
                t->handshake_ms = ms;
                t->resumed = SSL_session_reused(h->ssl) != 0;
#ifdef TLS1_3_VERSION
                t->tls13 = SSL_version(h->ssl) == TLS1_3_VERSION;
#endif
            }
        }
        h->using_tls = 1;
        /* The session is saved for the next connection when this one closes
         * (remember_tls_session()), not here: see the note there. */
        strncpy(h->tls_host, url->host, sizeof h->tls_host - 1);
        h->tls_host[sizeof h->tls_host - 1] = 0;
        h->tls_port = url->port;
#else
        mr_source_set_error(
            "HTTPS support was not compiled in; rebuild with SSL=1");
        close_socket_only(h);
        return 0;
#endif
    }
    return 1;
}

static int net_write_all(http_source *h, const void *buf, size_t len)
{
    const unsigned char *p = (const unsigned char *)buf;
    while (len) {
        int n;
#if MR_HTTP_HAVE_TLS
        if (h->using_tls)
            n = SSL_write(h->ssl, p, len > 0x7fffffffUL
                                      ? 0x7fffffff : (int)len);
        else
#endif
            n = (int)send(h->sock, (const char *)p,
                          len > 0x7fffffffUL ? 0x7fffffff : (int)len, 0);
        if (n <= 0) return 0;
        p += n;
        len -= (size_t)n;
    }
    return 1;
}

/* Why a read got nothing: a lost download is otherwise impossible to tell
 * apart from a report ("ended before completion") alone. */
static void note_read_end(http_source *h, int n)
{
    long err = 0;
#if MR_HTTP_HAVE_TLS
    if (h->using_tls) {
        int kind = SSL_get_error(h->ssl, n);
        if (kind == SSL_ERROR_ZERO_RETURN) n = 0;
        else if (kind == SSL_ERROR_WANT_READ) {
            h->read_end = "no data for 20 seconds";
            return;
        } else if (kind != SSL_ERROR_SYSCALL) {
            snprintf(h->read_end_text, sizeof h->read_end_text,
                     "TLS error %d", kind);
            h->read_end = h->read_end_text;
            return;
        }
    }
#endif
    if (n < 0) err = connect_last_errno();
    if (!err) h->read_end = "the connection was closed";
    else if (err == EWOULDBLOCK || err == EAGAIN)
        h->read_end = "no data for 20 seconds";
    else {
        snprintf(h->read_end_text, sizeof h->read_end_text,
                 "network error %ld", err);
        h->read_end = h->read_end_text;
    }
}

/* "HTTP download stopped after 312 of 980 KB: no data for 20 seconds" */
static void set_short_body_error(const http_source *h, const char *what,
                                 size_t got)
{
    char text[192], size[64];
    if (h->interrupted) {
        mr_source_set_error("HTTP read interrupted");
        return;
    }
    if (h->response_left_known)
        snprintf(size, sizeof size, "%lu of %lu KB",
                 (unsigned long)(got / 1024u),
                 (unsigned long)(h->total_len / 1024u));
    else
        snprintf(size, sizeof size, "%lu KB", (unsigned long)(got / 1024u));
    snprintf(text, sizeof text, "%s stopped after %s: %s", what, size,
             h->read_end ? h->read_end : "the reply was cut short");
    mr_source_set_error(text);
}

static int net_read_some(http_source *h, void *buf, size_t len)
{
    int n;
    int amount = len > 0x7fffffffUL ? 0x7fffffff : (int)len;
    /* SO_RCVTIMEO alone leaves the foreground task inside recv()/SSL_read()
     * for as long as twenty seconds.  Slice that idle wait when a player
     * service hook is installed: Intuition messages, Paula and queued video
     * then keep moving even when the CDN temporarily sends no bytes. */
    if (g_http_service || g_http_cancel_probe) {
        int slices;
        for (slices = 0; slices < 200; slices++) {
            fd_set rf;
            struct timeval tv;
            int ready;
#if MR_HTTP_HAVE_TLS
            if (h->using_tls && h->ssl && SSL_pending(h->ssl) > 0) break;
#endif
            if (http_service_cancelled()) {
                h->interrupted = 1;
                mr_source_set_error("HTTP read interrupted");
                return 0;
            }
            FD_ZERO(&rf);
            FD_SET(h->sock, &rf);
            tv.tv_sec = 0;
            tv.tv_usec = 100000;
#if MR_HTTP_AMIGA
            ready = WaitSelect(h->sock + 1, &rf, NULL, NULL, &tv, NULL);
#else
            ready = select(h->sock + 1, &rf, NULL, NULL, &tv);
#endif
            if (ready > 0) break;
            if (ready < 0) return 0;
        }
        if (slices == 200) {
            h->read_end = "no data for 20 seconds";
            mr_source_set_error("HTTP read timed out");
            return 0;
        }
    }
#if MR_HTTP_HAVE_TLS
    if (h->using_tls)
        n = SSL_read(h->ssl, buf, amount);
    else
#endif
        n = (int)recv(h->sock, (char *)buf, amount, 0);
    if (n <= 0) note_read_end(h, n);
    return n;
}

static int raw_read_some(http_source *h, void *buf, size_t len)
{
    if (h->prefetch_pos < h->prefetch_len) {
        size_t n = h->prefetch_len - h->prefetch_pos;
        if (n > len) n = len;
        memcpy(buf, h->header + h->prefetch_pos, n);
        h->prefetch_pos += n;
        return (int)n;
    }
    return net_read_some(h, buf, len);
}

static int raw_read_exact(http_source *h, void *buf, size_t len)
{
    unsigned char *out = (unsigned char *)buf;
    size_t done = 0;
    while (done < len) {
        int n = raw_read_some(h, out + done, len - done);
        if (n <= 0) return 0;
        done += (size_t)n;
    }
    return 1;
}

static int raw_read_line(http_source *h, char *line, size_t line_size)
{
    size_t used = 0;
    if (!line_size) return 0;
    while (used + 1 < line_size) {
        unsigned char c;
        if (!raw_read_exact(h, &c, 1)) return 0;
        if (c == '\n') {
            if (used && line[used - 1] == '\r') used--;
            line[used] = '\0';
            return 1;
        }
        line[used++] = (char)c;
    }
    line[0] = '\0';
    mr_source_set_error("HTTP chunk header is too large");
    return 0;
}

static int hex_value(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int parse_chunk_size(const char *line, size_t *size)
{
    size_t value = 0;
    int have = 0;
    while (*line == ' ' || *line == '\t') line++;
    while (*line) {
        int digit = hex_value((unsigned char)*line);
        if (digit < 0) break;
        if (value > (SIZE_MAX - (unsigned)digit) / 16u) return 0;
        value = value * 16u + (unsigned)digit;
        line++;
        have = 1;
    }
    if (!have) return 0;
    while (*line == ' ' || *line == '\t') line++;
    if (*line && *line != ';') return 0;
    *size = value;
    return 1;
}

static int begin_chunk(http_source *h)
{
    char line[HTTP_CHUNK_LINE_MAX];
    if (h->chunk_done) return 0;
    if (h->chunk_need_crlf) {
        unsigned char crlf[2];
        if (!raw_read_exact(h, crlf, sizeof crlf) ||
            crlf[0] != '\r' || crlf[1] != '\n') {
            mr_source_set_error("invalid HTTP chunk delimiter");
            return 0;
        }
        h->chunk_need_crlf = 0;
    }
    if (!raw_read_line(h, line, sizeof line) ||
        !parse_chunk_size(line, &h->chunk_left)) {
        mr_source_set_error("invalid HTTP chunk size");
        return 0;
    }
    if (!h->chunk_left) {
        size_t trailer_bytes = 0;
        do {
            if (!raw_read_line(h, line, sizeof line)) return 0;
            trailer_bytes += strlen(line) + 2;
            if (trailer_bytes > HTTP_HEADER_MAX) {
                mr_source_set_error("HTTP chunk trailers are too large");
                return 0;
            }
        } while (line[0]);
        h->chunk_done = 1;
        return 0;
    }
    if (h->response_left_known && h->chunk_left > h->response_left) {
        mr_source_set_error("HTTP chunk exceeds response length");
        return 0;
    }
    return 1;
}

static int find_header_end(const unsigned char *buf, size_t len)
{
    size_t i;
    for (i = 0; i + 3 < len; i++)
        if (buf[i] == '\r' && buf[i + 1] == '\n' &&
            buf[i + 2] == '\r' && buf[i + 3] == '\n')
            return (int)(i + 4);
    return -1;
}

static int header_value(const unsigned char *headers, size_t header_len,
                        const char *name, char *out, size_t out_size)
{
    size_t name_len = strlen(name);
    size_t pos = 0;
    while (pos < header_len) {
        size_t start = pos, end;
        while (pos < header_len && headers[pos] != '\n') pos++;
        end = pos;
        if (end > start && headers[end - 1] == '\r') end--;
        if (end - start > name_len &&
            ascii_ncasecmp((const char *)headers + start, name, name_len) == 0 &&
            headers[start + name_len] == ':') {
            size_t value = start + name_len + 1;
            size_t n;
            while (value < end &&
                   (headers[value] == ' ' || headers[value] == '\t'))
                value++;
            n = end - value;
            if (n >= out_size) n = out_size - 1;
            memcpy(out, headers + value, n);
            out[n] = '\0';
            return 1;
        }
        if (pos < header_len) pos++;
    }
    if (out_size) out[0] = '\0';
    return 0;
}

static int contains_nocase(const char *text, const char *needle)
{
    size_t n = strlen(needle);
    while (*text) {
        if (ascii_ncasecmp(text, needle, n) == 0) return 1;
        text++;
    }
    return 0;
}

static int response_status(const unsigned char *headers, size_t len)
{
    const char *p = (const char *)headers;
    const char *end = p + len;
    if (len < 12 || ascii_ncasecmp(p, "HTTP/", 5) != 0) return 0;
    while (p < end && *p != ' ') p++;
    while (p < end && *p == ' ') p++;
    if (p + 3 > end || p[0] < '0' || p[0] > '9' ||
        p[1] < '0' || p[1] > '9' || p[2] < '0' || p[2] > '9')
        return 0;
    return (p[0] - '0') * 100 + (p[1] - '0') * 10 + (p[2] - '0');
}

static int parse_content_range(const char *value, size_t *start,
                               size_t *last, size_t *total)
{
    const char *p = value, *end;
    while (*p == ' ' || *p == '\t') p++;
    if (ascii_ncasecmp(p, "bytes", 5) != 0) return 0;
    p += 5;
    while (*p == ' ' || *p == '\t') p++;
    if (!parse_decimal(p, &end, start) || *end != '-') return 0;
    p = end + 1;
    if (!parse_decimal(p, &end, last) || *end != '/') return 0;
    p = end + 1;
    if (*p == '*' || !parse_decimal(p, &end, total)) return 0;
    while (*end == ' ' || *end == '\t') end++;
    return !*end && *last >= *start && *last < *total;
}

static int read_headers(http_source *h, size_t *header_len)
{
    size_t used = 0;
    int end = -1;
    mr_http_progress("Waiting for %s...", h->parsed_url.host);
    while (used < sizeof h->header) {
        int n = net_read_some(h, h->header + used, sizeof h->header - used);
        if (n <= 0) {
            const char *reason = mr_source_last_error();
            if (n < 0 || !reason ||
                (strcmp(reason, "HTTP read timed out") &&
                 strcmp(reason, "HTTP read interrupted")))
                mr_source_set_error(n < 0 ? "HTTP response header read failed" :
                                    "HTTP server closed before response headers");
            mr_http_progress("Header read failed for %s", h->parsed_url.host);
            return 0;
        }
        used += (size_t)n;
        end = find_header_end(h->header, used);
        if (end >= 0) break;
    }
    if (end < 0) {
        mr_source_set_error("HTTP response headers are too large");
        return 0;
    }
    *header_len = (size_t)end;
    h->prefetch_pos = (size_t)end;
    h->prefetch_len = used;
    mr_http_progress("Reading response from %s...", h->parsed_url.host);
    return 1;
}

static int probe_request_length(http_source *h, const char *method,
                                int one_byte_range, size_t *total_out)
{
    int redirects;
    for (redirects = 0; redirects <= HTTP_REDIRECT_MAX; redirects++) {
        http_url *url = &h->parsed_url;
        char option_headers[MR_HTTP_USER_AGENT_MAX + MR_HTTP_REFERER_MAX + 120];
        char host_header[HTTP_HOST_MAX + 16];
        char content_length[64], content_range[128];
        size_t header_len, length = 0;
        size_t range_start = 0, range_last = 0, total = 0;
        int status, n, default_port;

        if (!parse_url(h->url, url)) return 0;
        close_connection(h, 1);
        if (!connect_socket(h, url)) return 0;
        default_port = (!url->tls && url->port == 80) ||
                       (url->tls && url->port == 443);
        if (default_port)
            snprintf(host_header, sizeof host_header, "%s", url->host);
        else
            snprintf(host_header, sizeof host_header, "%s:%u",
                     url->host, (unsigned)url->port);
        if (!format_option_headers(h, option_headers, sizeof option_headers)) {
            mr_source_set_error("HTTP option headers are too large");
            close_connection(h, 1);
            return 0;
        }
        n = snprintf(h->request, sizeof h->request,
                     "%s %s HTTP/1.1\r\n"
                     "Host: %s\r\n"
                     "%s"
                     "Accept: */*\r\n"
                     "Accept-Encoding: identity\r\n"
                     "%s"
                     "Connection: close\r\n"
                     "\r\n",
                     method, url->path, host_header, option_headers,
                     one_byte_range ? "Range: bytes=0-0\r\n" : "");
        if (n <= 0 || (size_t)n >= sizeof h->request ||
            !net_write_all(h, h->request, (size_t)n) ||
            !read_headers(h, &header_len)) {
            close_connection(h, 0);
            return 0;
        }
        status = response_status(h->header, header_len);
        if (status == 301 || status == 302 || status == 303 ||
            status == 307 || status == 308) {
            if (redirects == HTTP_REDIRECT_MAX ||
                !header_value(h->header, header_len, "Location",
                              h->redirect_location,
                              sizeof h->redirect_location) ||
                !resolve_redirect(h->url, h->redirect_location,
                                  h->redirect_url,
                                  sizeof h->redirect_url)) {
                close_connection(h, 1);
                return 0;
            }
            strcpy(h->url, h->redirect_url);
            close_connection(h, 1);
            continue;
        }
        if (status == 206 &&
            header_value(h->header, header_len, "Content-Range",
                         content_range, sizeof content_range) &&
            parse_content_range(content_range, &range_start,
                                &range_last, &total) &&
            range_start == 0 && total) {
            close_connection(h, 1);
            *total_out = total;
            return 1;
        }
        if (status == 200 &&
            header_value(h->header, header_len, "Content-Length",
                         content_length, sizeof content_length)) {
            const char *end;
            if (parse_decimal(content_length, &end, &length)) {
                while (*end == ' ' || *end == '\t') end++;
                if (!*end && length) {
                    close_connection(h, 1);
                    *total_out = length;
                    return 1;
                }
            }
        }
        close_connection(h, 1);
        return 0;
    }
    return 0;
}

static int probe_total_length(http_source *h)
{
    size_t total = 0;
    if (probe_request_length(h, "HEAD", 0, &total) ||
        probe_request_length(h, "GET", 1, &total)) {
        h->total_len = total;
        return 1;
    }
    mr_source_set_error("chunked HTTP media omitted a seekable file length");
    return 0;
}

/* Playback in ranges (range_chunk_bytes) asks the same server for piece after
 * piece. Once a piece has been read to its end, the next request can go down
 * the same connection: a new one costs a TCP and a TLS handshake each time,
 * which an emulated 68060 took most of a second over. */
static int range_connection_open(const http_source *h, const http_url *url)
{
    return h->options.range_chunk_bytes && !h->bounded_fetch &&
           h->may_keep && h->socket_ready && !h->interrupted &&
           !h->streaming && !h->chunked && h->response_left_known &&
           !h->response_left && h->prefetch_pos == h->prefetch_len &&
           h->open_port == url->port && h->using_tls == url->tls &&
           !strcmp(h->open_host, url->host);
}

static int begin_response(http_source *h, size_t offset)
{
    int redirects;
    for (redirects = 0; redirects <= HTTP_REDIRECT_MAX; redirects++) {
        http_url *url = &h->parsed_url;
        char option_headers[MR_HTTP_USER_AGENT_MAX + MR_HTTP_REFERER_MAX + 120];
        char host_header[HTTP_HOST_MAX + 16];
        char range_header[64];
        char content_length[64], content_range[128], transfer[64];
        char connection[64];
        size_t header_len, response_len = 0, content_length_value = 0;
        size_t range_start = 0, range_last = 0, total = 0;
        int status, n, default_port, have_content_length, chunked;
        int bounded_unknown = 0;

        if (!parse_url(h->url, url)) {
            mr_source_set_error("invalid HTTP/HTTPS URL");
            return 0;
        }
        if (range_connection_open(h, url)) {
            h->reused = 1;
            g_http_timing.kept++;
        } else {
            close_connection(h, 1);
            if (!connect_socket(h, url)) return 0;
            strcpy(h->open_host, url->host);
            h->open_port = url->port;
        }
        h->may_keep = 0;                    /* until this reply allows it */

        default_port = (!url->tls && url->port == 80) ||
                       (url->tls && url->port == 443);
        if (default_port)
            snprintf(host_header, sizeof host_header, "%s", url->host);
        else
            snprintf(host_header, sizeof host_header, "%s:%u",
                     url->host, (unsigned)url->port);
        if (!format_option_headers(h, option_headers, sizeof option_headers)) {
            mr_source_set_error("HTTP option headers are too large");
            close_connection(h, 1);
            return 0;
        }
        range_header[0] = '\0';
        if (h->options.range_chunk_bytes && !h->streaming &&
            !h->bounded_fetch) {
            size_t last = offset + h->options.range_chunk_bytes - 1;
            if (h->total_len && last >= h->total_len) last = h->total_len - 1;
            snprintf(range_header, sizeof range_header,
                     "Range: bytes=%lu-%lu\r\n", (unsigned long)offset,
                     (unsigned long)last);
        } else if (offset)
            snprintf(range_header, sizeof range_header,
                     "Range: bytes=%lu-\r\n", (unsigned long)offset);
        n = snprintf(h->request, sizeof h->request,
                     "GET %s HTTP/1.1\r\n"
                     "Host: %s\r\n"
                     "%s"
                     "Accept: */*\r\n"
                     "Accept-Encoding: identity\r\n"
                     "%s"
                     "Connection: %s\r\n"
                     "\r\n",
                     url->path, host_header, option_headers, range_header,
                     h->bounded_fetch || h->options.range_chunk_bytes
                         ? "keep-alive" : "close");
        if (n <= 0 || (size_t)n >= sizeof h->request) {
            mr_source_set_error("HTTP request is too large");
            close_connection(h, 1);
            return 0;
        }
        if (!net_write_all(h, h->request, (size_t)n) ||
            !read_headers(h, &header_len)) {
            int again = h->reused && !h->interrupted;
            close_connection(h, 0);
            if (!again) return 0;
            /* The server had ended the kept connection. Nothing is kept now,
             * so this pass opens a new one. */
            redirects--;
            continue;
        }
        h->may_keep = (h->bounded_fetch || h->options.range_chunk_bytes) &&
            !ascii_ncasecmp((const char *)h->header, "HTTP/1.1", 8) &&
            !(header_value(h->header, header_len, "Connection", connection,
                           sizeof connection) &&
              contains_nocase(connection, "close"));
        status = response_status(h->header, header_len);
        if (status == 301 || status == 302 || status == 303 ||
            status == 307 || status == 308) {
            if (redirects == HTTP_REDIRECT_MAX) {
                mr_source_set_error("too many HTTP redirects");
                close_connection(h, 1);
                return 0;
            }
            if (!header_value(h->header, header_len, "Location",
                              h->redirect_location,
                              sizeof h->redirect_location) ||
                !resolve_redirect(h->url, h->redirect_location,
                                  h->redirect_url,
                                  sizeof h->redirect_url)) {
                mr_source_set_error("invalid HTTP redirect");
                close_connection(h, 1);
                return 0;
            }
            strcpy(h->url, h->redirect_url);
            close_connection(h, 1);
            continue;
        }
        if (status != 200 && status != 206) {
            source_error_status("HTTP media request failed", status);
            close_connection(h, 1);
            return 0;
        }
        if (offset && status != 206) {
            mr_source_set_error(
                "HTTP server does not support byte-range seeking");
            close_connection(h, 1);
            return 0;
        }

        chunked = header_value(h->header, header_len, "Transfer-Encoding",
                               transfer, sizeof transfer) &&
                  contains_nocase(transfer, "chunked");
        have_content_length = header_value(h->header, header_len,
                                           "Content-Length",
                                           content_length,
                                           sizeof content_length);
        if (have_content_length) {
            const char *end;
            if (!parse_decimal(content_length, &end, &response_len)) {
                mr_source_set_error("invalid HTTP Content-Length");
                close_connection(h, 1);
                return 0;
            }
            while (*end == ' ' || *end == '\t') end++;
            if (*end) {
                mr_source_set_error("invalid HTTP Content-Length");
                close_connection(h, 1);
                return 0;
            }
            content_length_value = response_len;
        }

        if (status == 206) {
            if (!header_value(h->header, header_len, "Content-Range",
                              content_range, sizeof content_range) ||
                !parse_content_range(content_range, &range_start,
                                     &range_last, &total) ||
                range_start != offset || !total) {
                mr_source_set_error("invalid HTTP Content-Range");
                close_connection(h, 1);
                return 0;
            }
            response_len = range_last - range_start + 1;
            if (!chunked && have_content_length &&
                response_len != content_length_value) {
                mr_source_set_error("HTTP range length mismatch");
                close_connection(h, 1);
                return 0;
            }
        } else {
            if (!have_content_length) {
                if (chunked && h->total_len) {
                    total = h->total_len;
                    response_len = total;
                } else if (chunked && h->bounded_fetch) {
                    /* A complete-response caller can read through the final
                     * zero chunk and learn the length itself; avoid extra HEAD
                     * and Range probes which this CDN may not support. */
                    bounded_unknown = 1;
                } else if (chunked && !h->streaming) {
                    /* No length in the response. Try to discover one (HEAD or a
                     * range probe) so the media stays seekable; if the server
                     * offers neither, fall back to forward-only streaming. */
                    close_connection(h, 1);
                    if (!probe_total_length(h))
                        h->streaming = 1;
                    return begin_response(h, offset);
                } else if (chunked) {
                    /* Streaming re-entry: length stays unknown and EOF is
                     * signalled by the terminating zero-size chunk. */
                    total = 0;
                    response_len = 0;
                } else {
                    mr_source_set_error(
                        "HTTP media requires Content-Length or Content-Range");
                    close_connection(h, 1);
                    return 0;
                }
            } else {
                total = response_len;
            }
        }
        if (h->streaming || bounded_unknown) {
            /* A length-less stream can only be read from the start; a nonzero
             * offset would mean a seek the server cannot honour. */
            if (offset != 0) {
                mr_source_set_error("cannot seek a length-less HTTP stream");
                close_connection(h, 1);
                return 0;
            }
            h->total_len = 0;
            h->body_pos = 0;
            h->response_left_known = 0;
            h->response_left = 0;
            h->chunked = 1;
            h->chunk_left = 0;
            h->chunk_need_crlf = 0;
            h->chunk_done = 0;
            return 1;
        }
        if (!total || !response_len) {
            mr_source_set_error(
                "HTTP media requires Content-Length or Content-Range");
            close_connection(h, 1);
            return 0;
        }
        if (h->total_len && h->total_len != total) {
            mr_source_set_error("HTTP media length changed during playback");
            close_connection(h, 1);
            return 0;
        }
        h->total_len = total;
        h->body_pos = offset;
        h->response_left_known = 1;
        h->response_left = response_len;
        h->chunked = chunked;
        h->chunk_left = 0;
        h->chunk_need_crlf = 0;
        h->chunk_done = 0;
        return 1;
    }
    return 0;
}

static int begin_json_post_response(http_source *h, const char *json)
{
    int redirects;
    size_t json_len = strlen(json);
    if (json_len > 1024) {
        mr_source_set_error("HTTP JSON request body is too large");
        return 0;
    }
    for (redirects = 0; redirects <= HTTP_REDIRECT_MAX; redirects++) {
        http_url *url = &h->parsed_url;
        char option_headers[MR_HTTP_USER_AGENT_MAX + MR_HTTP_REFERER_MAX + 120];
        char host_header[HTTP_HOST_MAX + 16];
        char content_length[64], transfer[64];
        size_t header_len, response_len = 0;
        int status, n, default_port, chunked, have_content_length;

        if (!parse_url(h->url, url)) {
            mr_source_set_error("invalid HTTP/HTTPS URL");
            return 0;
        }
        close_connection(h, 1);
        if (!connect_socket(h, url)) return 0;
        default_port = (!url->tls && url->port == 80) ||
                       (url->tls && url->port == 443);
        if (default_port)
            snprintf(host_header, sizeof host_header, "%s", url->host);
        else
            snprintf(host_header, sizeof host_header, "%s:%u",
                     url->host, (unsigned)url->port);
        if (!format_option_headers(h, option_headers, sizeof option_headers)) {
            mr_source_set_error("HTTP option headers are too large");
            close_connection(h, 1);
            return 0;
        }
        n = snprintf(h->request, sizeof h->request,
                     "POST %s HTTP/1.1\r\n"
                     "Host: %s\r\n"
                     "%s"
                     "Content-Type: application/json\r\n"
                     "Accept: application/json\r\n"
                     "Accept-Encoding: identity\r\n"
                     "Content-Length: %lu\r\n"
                     "Connection: close\r\n"
                     "\r\n%s",
                     url->path, host_header, option_headers,
                     (unsigned long)json_len, json);
        if (n <= 0 || (size_t)n >= sizeof h->request) {
            mr_source_set_error("HTTP JSON request is too large");
            close_connection(h, 1);
            return 0;
        }
        if (!net_write_all(h, h->request, (size_t)n) ||
            !read_headers(h, &header_len)) {
            close_connection(h, 0);
            return 0;
        }
        status = response_status(h->header, header_len);
        if (status == 301 || status == 302 || status == 303 ||
            status == 307 || status == 308) {
            if (redirects == HTTP_REDIRECT_MAX ||
                !header_value(h->header, header_len, "Location",
                              h->redirect_location,
                              sizeof h->redirect_location) ||
                !resolve_redirect(h->url, h->redirect_location,
                                  h->redirect_url,
                                  sizeof h->redirect_url)) {
                mr_source_set_error("invalid HTTP redirect");
                close_connection(h, 1);
                return 0;
            }
            strcpy(h->url, h->redirect_url);
            close_connection(h, 1);
            continue;
        }
        if (status != 200) {
            source_error_status("HTTP JSON request failed", status);
            close_connection(h, 1);
            return 0;
        }
        chunked = header_value(h->header, header_len, "Transfer-Encoding",
                               transfer, sizeof transfer) &&
                  contains_nocase(transfer, "chunked");
        have_content_length = header_value(h->header, header_len,
                                           "Content-Length",
                                           content_length,
                                           sizeof content_length);
        if (have_content_length) {
            const char *end;
            if (!parse_decimal(content_length, &end, &response_len)) {
                mr_source_set_error("invalid HTTP Content-Length");
                close_connection(h, 1);
                return 0;
            }
            while (*end == ' ' || *end == '\t') end++;
            if (*end) {
                mr_source_set_error("invalid HTTP Content-Length");
                close_connection(h, 1);
                return 0;
            }
        }
        h->body_pos = 0;
        h->response_left_known = have_content_length;
        h->response_left = have_content_length ? response_len : 0;
        h->streaming = !have_content_length;
        h->chunked = chunked;
        h->chunk_left = 0;
        h->chunk_need_crlf = 0;
        h->chunk_done = 0;
        return 1;
    }
    return 0;
}

static int copy_response_bytes(http_source *h, unsigned char *dst, size_t len)
{
    size_t done = 0;
    if (h->interrupted) return 0;
    while (done < len) {
        size_t want = len - done;
        int n;
        if (h->response_left_known) {
            if (!h->response_left) break;
            if (want > h->response_left) want = h->response_left;
        }
        if (h->chunked) {
            if (!h->chunk_left && !begin_chunk(h)) break;
            if (want > h->chunk_left) want = h->chunk_left;
        }
        n = raw_read_some(h, dst + done, want);
        if (n <= 0) break;
        done += (size_t)n;
        h->body_pos += (size_t)n;
        if (h->response_left_known) h->response_left -= (size_t)n;
        if (h->chunked) {
            h->chunk_left -= (size_t)n;
            if (!h->chunk_left) h->chunk_need_crlf = 1;
        }
        /* Between socket reads, let the caller present queued video / feed audio.
         * This is what stops a blocking segment fetch from freezing playback for
         * its whole duration: the single task services here instead of only
         * after the read returns (when the backlog is already late). Cheap when
         * nothing is due; NULL (host builds) skips it entirely. */
        if (http_service_cancelled()) {
            h->interrupted = 1;
            mr_source_set_error("HTTP read interrupted");
            break;
        }
    }
    return (int)done;
}

static int cache_copy(const http_source *h, size_t off,
                      unsigned char *dst, size_t len)
{
    if (!h->cache || off < h->cache_start ||
        off - h->cache_start > h->cache_len ||
        len > h->cache_len - (off - h->cache_start))
        return 0;
    memcpy(dst, h->cache + (off - h->cache_start), len);
    return 1;
}

static void cache_store(http_source *h, size_t off,
                        const unsigned char *data, size_t len)
{
    size_t end, cache_end, overlap, keep;
    if (!h->cache || !len) return;
    if (len >= h->cache_cap) {
        memcpy(h->cache, data + len - h->cache_cap, h->cache_cap);
        h->cache_start = off + len - h->cache_cap;
        h->cache_len = h->cache_cap;
        return;
    }
    end = off + len;
    cache_end = h->cache_start + h->cache_len;
    if (h->cache_len && off <= cache_end && end >= h->cache_start) {
        if (off < h->cache_start) {
            /* This uncommon backwards extension is simpler and bounded when
             * rebuilt as a fresh range. Sequential playback takes the append
             * branch below. */
            memcpy(h->cache, data, len);
            h->cache_start = off;
            h->cache_len = len;
            return;
        }
        overlap = cache_end > off ? cache_end - off : 0;
        if (overlap > len) overlap = len;
        if (len > overlap) {
            size_t add = len - overlap;
            if (h->cache_len + add > h->cache_cap) {
                size_t drop = h->cache_len + add - h->cache_cap;
                memmove(h->cache, h->cache + drop, h->cache_len - drop);
                h->cache_start += drop;
                h->cache_len -= drop;
            }
            memcpy(h->cache + h->cache_len, data + overlap, add);
            h->cache_len += add;
        }
        return;
    }
    keep = len;
    memcpy(h->cache, data, keep);
    h->cache_start = off;
    h->cache_len = keep;
}

/* Is there data to read without blocking? SSL may hold already-decrypted bytes
 * that select() cannot see, so check that first. */
static int http_readable(http_source *h)
{
    fd_set rf;
    struct timeval tv;
    if (!h->socket_ready || h->sock < 0) return 0;
#if MR_HTTP_HAVE_TLS
    if (h->using_tls && h->ssl && SSL_pending(h->ssl) > 0) return 1;
#endif
    FD_ZERO(&rf);
    FD_SET(h->sock, &rf);
    tv.tv_sec = 0;
    tv.tv_usec = 0;
#if MR_HTTP_AMIGA
    return WaitSelect(h->sock + 1, &rf, NULL, NULL, &tv, NULL) > 0;
#else
    return select(h->sock + 1, &rf, NULL, NULL, &tv) > 0;
#endif
}

/* Drop already-consumed bytes off the front of the linear cache, keeping
 * HTTP_BACK_WINDOW behind the newest request so a trailing (video) read still
 * hits after the leading (audio) read has moved on. This frees room for the
 * drain to keep filling forward. */
static void http_cache_trim(http_source *h)
{
    size_t keep_from, drop;
    if (!h->cache || h->max_read <= HTTP_BACK_WINDOW) return;
    keep_from = h->max_read - HTTP_BACK_WINDOW;
    if (keep_from <= h->cache_start) return;
    drop = keep_from - h->cache_start;
    if (drop < HTTP_TRIM_MIN) return;              /* batch: rare memmove       */
    if (drop >= h->cache_len) return;              /* never drop live data     */
    memmove(h->cache, h->cache + drop, h->cache_len - drop);
    h->cache_start += drop;
    h->cache_len   -= drop;
}

/* Pull the open response forward into the cache. `min_only` fills just up to
 * HTTP_MIN_WINDOW with blocking reads (so presentation-order reads never fall
 * outside the window and reconnect); otherwise it also drains whatever the
 * socket already has - data the OS received while the player was decoding or
 * pacing - up to the full buffer, without blocking. Reads only forward and
 * stays contiguous with body_pos. */
/* With range_chunk_bytes, a response ends at its range: start the next one
 * where it stopped, so the read-ahead keeps going. */
static int http_next_range(http_source *h)
{
    if (!h->options.range_chunk_bytes || h->streaming || h->interrupted ||
        h->chunked || !h->response_left_known || h->response_left ||
        !h->total_len || h->body_pos >= h->total_len)
        return 0;
    return begin_response(h, h->body_pos);
}

static void http_readahead(http_source *h, int min_only)
{
    size_t cache_end, forward;
    /* Forward-only streams need only a tiny window (see HTTP_STREAM_MIN_WINDOW);
     * keeping it small also keeps each blocking refill short. */
    size_t min_window = h->streaming ? HTTP_STREAM_MIN_WINDOW : HTTP_MIN_WINDOW;

    if (!h->socket_ready || !h->cache) return;
    if (h->cache_start + h->cache_len != h->body_pos) return; /* not contiguous */
    http_cache_trim(h);

    /*
     * Measure the bytes retained ahead of the furthest demuxer request.
     * cache_len includes the rewind window behind playback, so using it here
     * caused blocking read-ahead to stop once the total cache exceeded
     * HTTP_MIN_WINDOW even when almost no unread data remained ahead.
     */
    cache_end = h->cache_start + h->cache_len;
    forward = cache_end > h->max_read ? cache_end - h->max_read : 0;

    /* Bootstrap: guarantee a minimum forward window with blocking reads. */
    while (forward < min_window && h->cache_len < h->cache_cap) {
        size_t room = h->cache_cap - h->cache_len;
        size_t want = min_window - forward;
        int n;

        if (want > room) want = room;
        if (want > 65536) want = 65536;

        n = copy_response_bytes(h, h->cache + h->cache_len, want);
        if (n <= 0) {
            if (http_next_range(h)) continue;
            return;
        }
        h->cache_len += (size_t)n;
        forward += (size_t)n;
    }
    if (min_only) return;
    /* Proactive: absorb whatever is already waiting on the socket, no block. */
    for (;;) {
        size_t room;
        int n;
        if (h->cache_len >= h->cache_cap) break;
        if (h->options.range_chunk_bytes && h->response_left_known &&
            !h->response_left) {
            if (!http_next_range(h)) break;
        }
        if (!http_readable(h)) break;
        room = h->cache_cap - h->cache_len;
        n = copy_response_bytes(h, h->cache + h->cache_len,
                                room < 65536 ? room : 65536);
        if (n <= 0) break;
        h->cache_len += (size_t)n;
    }
}

static int http_read_at(void *opaque, size_t off, void *dst, size_t len)
{
    http_source *h = (http_source *)opaque;
    unsigned char *out = (unsigned char *)dst;
    size_t done = 0;
    int retries = 0;
    if (!len) return 1;
    if (off + len > h->max_read) h->max_read = off + len;
    if (cache_copy(h, off, out, len)) {
        /* Served from RAM: still top up from any socket data that arrived while
         * the player was busy, so the window stays ahead of playback. */
        http_readahead(h, 0);
        return 1;
    }

    /* A demuxer may reread a header that overlaps the current network
     * position (TS's 512-byte sniff versus 188-byte packets). Reuse the cached
     * prefix and continue from the already-open response without reconnecting. */
    if (h->socket_ready && off < h->body_pos && off >= h->cache_start &&
        h->body_pos - off < len &&
        cache_copy(h, off, out, h->body_pos - off)) {
        done = h->body_pos - off;
    }
    if (!h->socket_ready || h->body_pos != off + done) {
        done = 0;
        if (!begin_response(h, off)) return 0;
        /* A reconnect means we seeked to a new region - re-anchor the read-ahead
         * here. Without this, a one-time metadata read (a moov stored at the end
         * of the file) leaves max_read at EOF, so the back-window trim evicts the
         * front-of-file mdat the playback then reads, reconnecting every packet. */
        h->max_read = off + len;
    }
    while (done < len) {
        int n = copy_response_bytes(h, out + done, len - done);
        if (n > 0) {
            done += (size_t)n;
            continue;
        }
        if (h->interrupted) return 0;
        /* A ranged response that simply ended is not an error. */
        if (http_next_range(h)) continue;
        close_connection(h, 0);
        if (done == len) break;
        if (retries++ >= HTTP_IO_RETRIES ||
            !begin_response(h, off + done))
            return 0;
    }
    cache_store(h, off, out, len);
    http_readahead(h, 0);
    return 1;
}

static void platform_close(http_source *h)
{
    /* Tear down only this connection's socket and SSL object. The bsdsocket and
     * AmiSSL libraries and the SSL_CTX deliberately persist for the life of the
     * process (released once by http_platform_shutdown); this is what lets each
     * subsequent HLS segment reconnect without re-initialising AmiSSL and
     * rebuilding the TLS context, the dominant cost at every segment boundary. */
    close_connection(h, 1);
#if MR_HTTP_HAVE_TLS
    h->ssl_ctx = NULL;          /* borrowed pointer to g_ssl_ctx; never freed here */
#endif
    h->platform_ready = 0;
}

static void http_close(void *opaque)
{
    http_source *h = (http_source *)opaque;
    if (!h) return;
    platform_close(h);
    mr_free(h->cache);
    mr_free(h);
}

/* The existing cache can hold the whole small object. Use the ordinary
 * Range setup and retry only if the previous response made progress. If
 * preloading runs out of retries, playback can still use the cached prefix. */
static int http_preload_small(http_source *h)
{
    size_t total = h->total_len, response_start = 0;
    unsigned resumes = 0;
    if (!total || total > HTTP_PRELOAD_LIMIT || total > h->cache_cap ||
        h->streaming || !h->response_left_known) return 0;

    while (h->cache_len < total) {
        int n = copy_response_bytes(h, h->cache + h->cache_len,
                                    total - h->cache_len);
        if (h->interrupted) return -1;
        if (n > 0) {
            h->cache_len += (size_t)n;
            continue;
        }
        if (h->cache_len == response_start || resumes == HTTP_PRELOAD_RESUMES)
            return 0;
        response_start = h->cache_len;
        ++resumes;
        if (!begin_response(h, response_start)) return h->interrupted ? -1 : 0;
        if (h->total_len != total) {
            mr_source_set_error("HTTP source changed length during preload");
            return -1;
        }
    }
    close_connection(h, 1);
    return 1;
}

mr_source *mr_http_source_open_ex(const char *url,
                                  const mr_http_options *options)
{
    http_source *h;
    mr_source *source;
    size_t n, actual_cache;
    int preloaded = 0;
    if (!url || !*url || strlen(url) >= HTTP_URL_MAX) {
        mr_source_set_error("HTTP URL is empty or too long");
        return NULL;
    }
    h = (http_source *)mr_allocz(sizeof *h);
    if (!h) {
        mr_source_set_error("not enough memory for HTTP source");
        return NULL;
    }
    h->sock = -1;
    if (options && !mr_http_options_init(&h->options,
                                         options->user_agent,
                                         options->referer)) {
        mr_free(h);
        return NULL;
    }
    if (options) {
        memcpy(h->options.client_id, options->client_id,
               sizeof h->options.client_id);
        h->options.hls_low = options->hls_low;
        h->options.hls_live_start_segments =
            options->hls_live_start_segments;
        h->options.hls_buffer_segments = options->hls_buffer_segments;
        h->options.hls_max_width = options->hls_max_width;
        h->options.hls_max_height = options->hls_max_height;
        h->options.hls_max_fps = options->hls_max_fps;
        h->options.source_buffer_bytes = options->source_buffer_bytes;
        h->options.range_chunk_bytes = options->range_chunk_bytes;
    }
    if (h->options.source_buffer_bytes) {
        size_t attempt = h->options.source_buffer_bytes;
        while (attempt >= HTTP_CACHE_SIZE) {
            h->cache = (unsigned char *)mr_alloc_fast(attempt);
            if (h->cache) {
                h->cache_cap = attempt;
                break;
            }
            attempt /= 2;
        }
    }
    if (!h->cache) {
        h->cache = (unsigned char *)mr_alloc(HTTP_CACHE_SIZE);
        h->cache_cap = HTTP_CACHE_SIZE;
    }
    if (!h->cache) {
        mr_source_set_error("not enough memory for HTTP rewind cache");
        mr_free(h);
        return NULL;
    }
    n = strlen(url);
    memcpy(h->url, url, n + 1);
    if (!platform_open(h) || !begin_response(h, 0)) {
        http_close(h);
        return NULL;
    }
    if (options && options->preload_small) {
        preloaded = http_preload_small(h);
        if (preloaded < 0) { http_close(h); return NULL; }
    }
    actual_cache = h->cache_cap;
    source = mr_source_create(h,
                              h->streaming ? MR_SOURCE_LEN_UNKNOWN : h->total_len,
                              http_read_at, http_close, h->url);
    mr_source_set_buffer_capacity(source, actual_cache);
    if (preloaded) mr_source_set_memory_cached(source, 1);
    mr_source_mark_network(source);
    return source;
}

mr_source *mr_http_source_open(const char *url)
{
    return mr_http_source_open_ex(url, NULL);
}

int mr_http_fetch_text(const char *url, const mr_http_options *options,
                       char **out, size_t *out_len, size_t max_size)
{
    if (g_fetch_override)
        return g_fetch_override(url, options, NULL,
                                (unsigned char **)out, out_len, max_size);
    return mr_http_fetch_text_direct(url, options, out, out_len, max_size);
}

int mr_http_fetch_text_direct(const char *url, const mr_http_options *options,
                              char **out, size_t *out_len, size_t max_size)
{
    http_source *h;
    unsigned char *buf = NULL;
    size_t total = 0, cap = 0, resume_offset = 0;
    unsigned resumes = 0, restarts = 0;
    int ok = 0;
    clock_t fetch_start = 0, body_start = 0;
    if (out) *out = NULL;
    if (out_len) *out_len = 0;
    if (!url || !*url || strlen(url) >= HTTP_URL_MAX || !out || !out_len ||
        !max_size || max_size == (size_t)-1) {
        mr_source_set_error("invalid HTTP text fetch arguments");
        return 0;
    }
    h = (http_source *)mr_allocz(sizeof *h);
    if (!h) {
        mr_source_set_error("not enough memory for HTTP text fetch");
        return 0;
    }
    h->sock = -1;
    h->bounded_fetch = 1;
    memcpy(h->url, url, strlen(url) + 1);
    if (options) {
        if (!mr_http_options_init(&h->options, options->user_agent,
                                  options->referer)) goto done;
        memcpy(h->options.client_id, options->client_id,
               sizeof h->options.client_id);
    }
    fetch_start = clock();
    if (!platform_open(h)) goto done;
    {
        mr_http_timing before = g_http_timing;
        clock_t head_start = clock();
        if (!begin_response(h, 0)) goto done;
        /* Request + wait for headers: everything begin_response() spent
         * outside the DNS/TCP/TLS phases connect_socket() already counted. */
        {
            unsigned long all = http_ms_since(head_start);
            unsigned long conn = (g_http_timing.dns_ms - before.dns_ms) +
                                 (g_http_timing.tcp_ms - before.tcp_ms) +
                                 (g_http_timing.tls_ms - before.tls_ms);
            g_http_timing.header_ms += all > conn ? all - conn : 0;
        }
    }
    body_start = clock();
    if (h->response_left_known && h->response_left > max_size) {
        mr_source_set_error("HTTP text response exceeds size limit");
        goto done;
    }
    cap = h->response_left_known ? h->response_left : 32768;
    if (!cap) cap = 1;
    if (cap > max_size) cap = max_size;
    buf = (unsigned char *)mr_alloc(cap + 1);
    if (!buf) {
        mr_source_set_error("not enough memory for HTTP text response");
        goto done;
    }
    for (;;) {
        int n;
        size_t want;
        if (h->response_left_known && !h->response_left) break;
        if (total == cap) {
            unsigned char *grown;
            size_t next;
            if (cap == max_size) {
                /* Read one byte to distinguish exactly-at-limit from overflow. */
                unsigned char extra;
                n = copy_response_bytes(h, &extra, 1);
                if (n > 0) {
                    mr_source_set_error("HTTP text response exceeds size limit");
                    goto done;
                }
                break;
            }
            next = cap > max_size / 2 ? max_size : cap * 2;
            grown = (unsigned char *)mr_alloc(next + 1);
            if (!grown) {
                mr_source_set_error("not enough memory for HTTP text response");
                goto done;
            }
            memcpy(grown, buf, total);
            mr_free(buf);
            buf = grown;
            cap = next;
        }
        want = cap - total;
        if (want > 16384) want = 16384;
        n = copy_response_bytes(h, buf + total, want);
        if (n <= 0) {
            /* The HLS worker buffers an entire response. A finite body can
             * resume within the same allocation, provided every preceding
             * response transferred some data and Stop has not cancelled it. */
            if (!h->interrupted && h->response_left_known && h->response_left &&
                total > resume_offset && resumes < HTTP_BUFFERED_RESUMES &&
                begin_response(h, total)) {
                resume_offset = total;
                ++resumes;
                continue;
            }
            /* A chunked reply (YouTube's pages) has no length to resume in:
             * ask for all of it again. */
            if (!h->interrupted && !h->response_left_known && h->chunked &&
                !h->chunk_done && restarts < HTTP_CHUNKED_RESTARTS) {
                ++restarts;
                mr_http_progress("Connection to %s lost, trying again...",
                                 h->parsed_url.host);
                if (begin_response(h, 0)) {
                    total = resume_offset = 0;
                    continue;
                }
                goto done;
            }
            break;
        }
        /* one line per 32 KB is plenty for a status bar */
        if ((total + (size_t)n) / 32768u != total / 32768u)
            mr_http_progress("Downloading from %s: %lu KB",
                             h->parsed_url.host,
                             (unsigned long)((total + (size_t)n) / 1024u));
        total += (size_t)n;
    }
    if (h->interrupted || !total ||
        (h->response_left_known && (h->response_left || total != h->total_len)) ||
        (!h->response_left_known && h->chunked && !h->chunk_done)) {
        set_short_body_error(h, "HTTP text response", total);
        goto done;
    }
    buf[total] = '\0';
    *out = (char *)buf;
    *out_len = total;
    buf = NULL;
    ok = 1;
    {
        unsigned long all = http_ms_since(fetch_start);
        g_http_timing.body_ms += http_ms_since(body_start);
        g_http_timing.fetches++;
        g_http_timing.fetch_ms += all;
        if (all > g_http_timing.max_fetch_ms) g_http_timing.max_fetch_ms = all;
    }
done:
    if (ok) keep_connection(h);
    platform_close(h);
    mr_free(h);
    mr_free(buf);
    return ok;
}

int mr_http_fetch_buffer(const char *url, const mr_http_options *options,
                         unsigned char **out, size_t *out_len,
                         size_t max_size)
{
    char *buf = NULL;
    if (out) *out = NULL;
    if (!out || !mr_http_fetch_text(url, options, &buf, out_len, max_size))
        return 0;
    *out = (unsigned char *)buf;
    return 1;
}

int mr_http_post_json(const char *url, const mr_http_options *options,
                      const char *json, char **out, size_t *out_len,
                      size_t max_size)
{
    if (g_fetch_override)
        return g_fetch_override(url, options, json,
                                (unsigned char **)out, out_len, max_size);
    return mr_http_post_json_direct(url, options, json, out, out_len,
                                    max_size);
}

int mr_http_post_json_direct(const char *url, const mr_http_options *options,
                             const char *json, char **out, size_t *out_len,
                             size_t max_size)
{
    http_source *h;
    unsigned char *buf = NULL;
    size_t total = 0, cap = 0;
    int ok = 0;
    if (out) *out = NULL;
    if (out_len) *out_len = 0;
    if (!url || !*url || strlen(url) >= HTTP_URL_MAX || !json || !out ||
        !out_len || !max_size || max_size == (size_t)-1) {
        mr_source_set_error("invalid HTTP JSON POST arguments");
        return 0;
    }
    h = (http_source *)mr_allocz(sizeof *h);
    if (!h) {
        mr_source_set_error("not enough memory for HTTP JSON POST");
        return 0;
    }
    h->sock = -1;
    memcpy(h->url, url, strlen(url) + 1);
    if (options && !mr_http_options_init(&h->options, options->user_agent,
                                         options->referer)) goto done;
    if (options)
        memcpy(h->options.client_id, options->client_id,
               sizeof h->options.client_id);
    if (!platform_open(h) || !begin_json_post_response(h, json)) goto done;
    if (h->response_left_known && h->response_left > max_size) {
        mr_source_set_error("HTTP JSON response exceeds size limit");
        goto done;
    }
    cap = h->response_left_known ? h->response_left : 32768;
    if (!cap) cap = 1;
    if (cap > max_size) cap = max_size;
    buf = (unsigned char *)mr_alloc(cap + 1);
    if (!buf) {
        mr_source_set_error("not enough memory for HTTP JSON response");
        goto done;
    }
    for (;;) {
        int n;
        size_t want;
        if (total == cap) {
            unsigned char *grown;
            size_t next;
            if (cap == max_size) {
                unsigned char extra;
                n = copy_response_bytes(h, &extra, 1);
                if (n > 0) {
                    mr_source_set_error("HTTP JSON response exceeds size limit");
                    goto done;
                }
                break;
            }
            next = cap > max_size / 2 ? max_size : cap * 2;
            grown = (unsigned char *)mr_alloc(next + 1);
            if (!grown) {
                mr_source_set_error("not enough memory for HTTP JSON response");
                goto done;
            }
            memcpy(grown, buf, total);
            mr_free(buf);
            buf = grown;
            cap = next;
        }
        want = cap - total;
        if (want > 16384) want = 16384;
        n = copy_response_bytes(h, buf + total, want);
        if (n <= 0) break;
        /* one line per 32 KB is plenty for a status bar */
        if ((total + (size_t)n) / 32768u != total / 32768u)
            mr_http_progress("Downloading from %s: %lu KB",
                             h->parsed_url.host,
                             (unsigned long)((total + (size_t)n) / 1024u));
        total += (size_t)n;
    }
    if (!total || (h->response_left_known && h->response_left) ||
        (!h->response_left_known && h->chunked && !h->chunk_done)) {
        set_short_body_error(h, "HTTP JSON response", total);
        goto done;
    }
    buf[total] = '\0';
    *out = (char *)buf;
    *out_len = total;
    buf = NULL;
    ok = 1;
done:
    platform_close(h);
    mr_free(h);
    mr_free(buf);
    return ok;
}

int mr_http_download_file(const char *url, const char *path, size_t max_size)
{
    http_source *h;
    FILE *file = NULL;
    unsigned char buffer[16384];
    size_t total = 0, resume_offset = 0;
    unsigned resumes = 0;
    int ok = 0;
    if (!url || !*url || strlen(url) >= HTTP_URL_MAX || !path || !*path ||
        !max_size) {
        mr_source_set_error("invalid HTTP download arguments");
        return 0;
    }
    h = (http_source *)mr_allocz(sizeof *h);
    if (!h) {
        mr_source_set_error("not enough memory for HTTP download");
        return 0;
    }
    h->sock = -1;
    memcpy(h->url, url, strlen(url) + 1);
    if (!platform_open(h) || !begin_response(h, 0)) goto done;
    file = fopen(path, "wb");
    if (!file) {
        mr_source_set_error("cannot create HTTP download file");
        goto done;
    }
    for (;;) {
        size_t want = sizeof buffer;
        int n;
        if (total >= max_size) want = 1;
        else if (want > max_size - total) want = max_size - total;
        n = copy_response_bytes(h, buffer, want);
        if (n <= 0) {
            /* 8 MB over a poor WiFi link: go on from here, as long as every
             * connection brings something. */
            if (!h->interrupted && h->response_left_known && h->response_left &&
                total > resume_offset && resumes < HTTP_BUFFERED_RESUMES) {
                resume_offset = total;
                ++resumes;
                mr_http_progress("Connection to %s lost, resuming at %lu KB",
                                 h->parsed_url.host,
                                 (unsigned long)(total / 1024u));
                if (begin_response(h, total)) continue;
                goto done;
            }
            break;
        }
        if (total >= max_size || (size_t)n > max_size - total) {
            mr_source_set_error("HTTP download exceeds size limit");
            goto done;
        }
        if (fwrite(buffer, 1, (size_t)n, file) != (size_t)n) {
            mr_source_set_error("cannot write HTTP download file");
            goto done;
        }
        total += (size_t)n;
    }
    if (!total || (h->response_left_known && h->response_left) ||
        (!h->response_left_known && h->chunked && !h->chunk_done)) {
        set_short_body_error(h, "HTTP download", total);
        goto done;
    }
    if (fclose(file) != 0) {
        file = NULL;
        mr_source_set_error("cannot finish HTTP download file");
        goto done;
    }
    file = NULL;
    ok = 1;
done:
    if (file) fclose(file);
    platform_close(h);
    mr_free(h);
    if (!ok) remove(path);
    return ok;
}
