/*
 * MintVID - Twitch live channel resolver (experimental). See mr_twitch.h.
 *
 * Twitch's web player asks gql.twitch.tv for a "playback access token" for
 * the channel (with the public web client ID), then fetches the channel's
 * master playlist from usher.ttvnw.net with that token and its signature.
 * The variants are ordinary HLS v3: H.264 + AAC in MPEG-TS, 1080p/720p
 * (source), 480p, 360p and 160p, which MintVID's HLS code plays as it is.
 * The audio-only variant is not asked for: a "lowest bandwidth" choice
 * would otherwise pick a stream with no picture.
 */
#include "mr_twitch.h"

#include "mr_alloc.h"
#include "mr_http.h"
#include "mr_source.h"

#include <stdio.h>
#include <string.h>

#define TWITCH_GQL_URL "https://gql.twitch.tv/gql"
#define TWITCH_USHER_URL "https://usher.ttvnw.net/api/channel/hls/"
/* The public client ID Twitch's own web player sends. */
#define TWITCH_CLIENT_ID "kimne78kx3ncx6brgo4mv6wki5h1ko"
#define TWITCH_BROWSER_UA \
    "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 " \
    "(KHTML, like Gecko) Chrome/120.0 Safari/537.36"
#define TWITCH_REFERER "https://www.twitch.tv/"
#define TWITCH_REPLY_MAX (64UL * 1024)
#define TWITCH_CHANNEL_MAX 26
#define TWITCH_TOKEN_MAX 2048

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

static int host_is(const char *host, size_t len, const char *expected)
{
    return strlen(expected) == len && !ascii_ncasecmp(host, expected, len);
}

static int channel_char(int c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_';
}

/* Path of a twitch.tv URL (after the host), or NULL. */
static const char *twitch_path(const char *url)
{
    const char *host, *end, *colon;
    size_t len;
    if (!url) return NULL;
    if (!ascii_ncasecmp(url, "http://", 7)) host = url + 7;
    else if (!ascii_ncasecmp(url, "https://", 8)) host = url + 8;
    else return NULL;
    end = host + strcspn(host, "/?#");
    colon = (const char *)memchr(host, ':', (size_t)(end - host));
    len = (size_t)((colon ? colon : end) - host);
    if (!host_is(host, len, "twitch.tv") && !host_is(host, len, "www.twitch.tv") &&
        !host_is(host, len, "m.twitch.tv") && !host_is(host, len, "go.twitch.tv"))
        return NULL;
    return end;
}

int mr_twitch_extract_channel(const char *url, char *out, size_t out_size)
{
    const char *p = twitch_path(url);
    size_t n = 0;
    /* pages that are not a channel */
    static const char *const reserved[] = {
        "videos", "directory", "settings", "search", "downloads", "jobs",
        "p", "turbo", "subscriptions", "inventory", "wallet", "friends",
        "messages", "payments", "drops", "store", "prime", NULL
    };
    int i;
    if (!p || *p != '/' || !out || out_size < 2) return 0;
    p++;
    while (channel_char((unsigned char)p[n])) n++;
    if (!n || n >= TWITCH_CHANNEL_MAX || n >= out_size) return 0;
    /* only /<channel> (optionally with a trailing slash, query or fragment) */
    if (p[n] && p[n] != '?' && p[n] != '#' && !(p[n] == '/' && !p[n + 1]))
        return 0;
    for (i = 0; reserved[i]; i++)
        if (strlen(reserved[i]) == n && !ascii_ncasecmp(p, reserved[i], n))
            return 0;
    for (i = 0; (size_t)i < n; i++) out[i] = (char)ascii_tolower((unsigned char)p[i]);
    out[n] = '\0';
    return 1;
}

int mr_twitch_is_url(const char *url)
{
    char channel[TWITCH_CHANNEL_MAX];
    return mr_twitch_extract_channel(url, channel, sizeof channel);
}

/* The JSON string value after "key": at or after from, unescaped into out. */
static int json_string_after(const char *from, const char *key, char *out,
                             size_t out_size)
{
    char pattern[48];
    const char *p;
    size_t n = 0;
    snprintf(pattern, sizeof pattern, "\"%s\"", key);
    p = strstr(from, pattern);
    if (!p) return 0;
    p += strlen(pattern);
    while (*p == ' ' || *p == ':' || *p == '\t') p++;
    if (*p != '"') return 0;
    p++;
    while (*p && *p != '"') {
        char c = *p++;
        if (c == '\\') {
            c = *p++;
            if (!c) return 0;
            if (c == 'n') c = '\n';
            else if (c == 't') c = '\t';
            else if (c == 'u') {
                /* only ASCII escapes are expected in a token */
                unsigned v = 0;
                int k;
                for (k = 0; k < 4; k++) {
                    int h = *p++;
                    v <<= 4;
                    if (h >= '0' && h <= '9') v |= (unsigned)(h - '0');
                    else if (h >= 'a' && h <= 'f') v |= (unsigned)(h - 'a' + 10);
                    else if (h >= 'A' && h <= 'F') v |= (unsigned)(h - 'A' + 10);
                    else return 0;
                }
                if (v > 0x7f) return 0;
                c = (char)v;
            }
        }
        if (n + 1 >= out_size) return 0;
        out[n++] = c;
    }
    if (*p != '"') return 0;
    out[n] = '\0';
    return 1;
}

int mr_twitch_extract_token(const char *json, char *value, size_t value_size,
                            char *sig, size_t sig_size)
{
    const char *t;
    if (!json) {
        mr_source_set_error("Twitch: empty reply");
        return 0;
    }
    t = strstr(json, "\"streamPlaybackAccessToken\"");
    if (!t) {
        mr_source_set_error(strstr(json, "PersistedQueryNotFound")
                            ? "Twitch: token request no longer accepted"
                            : "Twitch: no token in reply");
        return 0;
    }
    t += strlen("\"streamPlaybackAccessToken\"");
    while (*t == ' ' || *t == ':') t++;
    if (!strncmp(t, "null", 4)) {
        mr_source_set_error("Twitch: channel not found");
        return 0;
    }
    if (!json_string_after(t, "value", value, value_size) ||
        !json_string_after(t, "signature", sig, sig_size)) {
        mr_source_set_error("Twitch: malformed token");
        return 0;
    }
    return 1;
}

/* Percent-encode s onto out at *n (RFC 3986 unreserved kept). */
static int url_encode(char *out, size_t out_size, size_t *n, const char *s)
{
    static const char hex[] = "0123456789ABCDEF";
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            if (*n + 1 >= out_size) return 0;
            out[(*n)++] = (char)c;
        } else {
            if (*n + 3 >= out_size) return 0;
            out[(*n)++] = '%';
            out[(*n)++] = hex[c >> 4];
            out[(*n)++] = hex[c & 15];
        }
    }
    out[*n] = '\0';
    return 1;
}

int mr_twitch_playlist_url(const char *channel, const char *value,
                           const char *sig, char *out, size_t out_size)
{
    size_t n;
    int k;
    k = snprintf(out, out_size, "%s%s.m3u8?allow_source=true&allow_audio_only=false"
                 "&fast_bread=true&player=twitchweb&p=%u&sig=",
                 TWITCH_USHER_URL, channel, 100000u + (unsigned)(sig[0] * 3571u + sig[1] * 211u) % 900000u);
    if (k <= 0 || (size_t)k >= out_size) goto too_long;
    n = (size_t)k;
    if (!url_encode(out, out_size, &n, sig)) goto too_long;
    if (n + 7 >= out_size) goto too_long;
    memcpy(out + n, "&token=", 8);
    n += 7;
    if (!url_encode(out, out_size, &n, value)) goto too_long;
    return 1;
too_long:
    mr_source_set_error("Twitch: playlist URL too long");
    return 0;
}

int mr_twitch_http_options_init(struct mr_http_options *out,
                                const struct mr_http_options *base)
{
    mr_http_options keep;
    if (!out) return 0;
    if (base) keep = *base;
    else memset(&keep, 0, sizeof keep);
    if (!mr_http_options_init(out, TWITCH_BROWSER_UA, TWITCH_REFERER)) return 0;
    out->hls_low = keep.hls_low;
    out->hls_live_start_segments = keep.hls_live_start_segments;
    out->hls_buffer_segments = keep.hls_buffer_segments;
    out->hls_max_width = keep.hls_max_width;
    out->hls_max_height = keep.hls_max_height;
    out->hls_max_fps = keep.hls_max_fps;
    out->source_buffer_bytes = keep.source_buffer_bytes;
    out->range_chunk_bytes = keep.range_chunk_bytes;
    /* Some Twitch edge nodes send segments chunked, with no length. */
    out->hls_buffer_segments = 1;
    return 1;
}

int mr_twitch_check_playlist(const char *channel, const char *master,
                             unsigned max_width, unsigned max_height,
                             char *why, size_t why_size)
{
    const char *p = master;
    unsigned best_w = 0, best_h = 0, low_w = 0, low_h = 0;
    int fits = 0, any = 0;
    if (!master || strstr(master, "Can not find channel") ||
        strstr(master, "transcode_does_not_exist")) {
        snprintf(why, why_size, "%s is offline", channel);
        return 0;
    }
    while ((p = strstr(p, "RESOLUTION=")) != NULL) {
        unsigned w = 0, h = 0;
        p += 11;
        if (sscanf(p, "%ux%u", &w, &h) != 2) continue;
        any = 1;
        if (!low_h || h < low_h) { low_w = w; low_h = h; }
        if ((!max_width || w <= max_width) && (!max_height || h <= max_height))
            fits = 1;
        if (h > best_h) { best_w = w; best_h = h; }
    }
    (void)best_w;
    if (!any) {
        snprintf(why, why_size, "%s: no video in the Twitch playlist", channel);
        return 0;
    }
    if (!fits) {
        snprintf(why, why_size,
                 "%s streams only at %ux%u (Twitch offers no lower quality "
                 "for this channel)", channel, low_w, low_h);
        return 0;
    }
    return 1;
}

int mr_twitch_query(const char *json, const struct mr_http_options *options,
                    char **reply, size_t *reply_len, size_t max_size)
{
    mr_http_options gql;
    if (!mr_twitch_http_options_init(&gql, options)) return 0;
    memcpy(gql.client_id, TWITCH_CLIENT_ID, sizeof TWITCH_CLIENT_ID);
    return mr_http_post_json(TWITCH_GQL_URL, &gql, json, reply, reply_len,
                             max_size);
}

int mr_twitch_resolve(const char *url, const struct mr_http_options *options,
                      char *out, size_t out_size)
{
    char channel[TWITCH_CHANNEL_MAX], json[640];
    char *reply = NULL, *value = NULL, *sig = NULL;
    size_t reply_len = 0;
    mr_http_options gql;
    int ok = 0;
    if (!mr_twitch_extract_channel(url, channel, sizeof channel)) {
        mr_source_set_error("Twitch: not a channel URL");
        return 0;
    }
    if (!mr_twitch_http_options_init(&gql, options)) return 0;
    memcpy(gql.client_id, TWITCH_CLIENT_ID, sizeof TWITCH_CLIENT_ID);
    snprintf(json, sizeof json,
             "{\"operationName\":\"PlaybackAccessToken\","
             "\"extensions\":{\"persistedQuery\":{\"version\":1,\"sha256Hash\":"
             "\"0828119ded1c13477966434e15800ff57ddacf13ba1911c129dc2200705b0712\"}},"
             "\"variables\":{\"isLive\":true,\"login\":\"%s\",\"isVod\":false,"
             "\"vodID\":\"\",\"playerType\":\"embed\"}}", channel);
    printf("Twitch: channel %s, asking for a playback token...\n", channel);
    if (!mr_http_post_json(TWITCH_GQL_URL, &gql, json, &reply, &reply_len,
                           TWITCH_REPLY_MAX))
        return 0;
    (void)reply_len;
    value = (char *)mr_alloc(TWITCH_TOKEN_MAX);
    sig = (char *)mr_alloc(128);
    if (!value || !sig) {
        mr_source_set_error("Twitch: out of memory");
        goto done;
    }
    if (!mr_twitch_extract_token(reply, value, TWITCH_TOKEN_MAX, sig, 128))
        goto done;
    /* An offline channel still gets a token; usher then answers 404,
     * which the HLS open reports. Say so plainly first. */
    ok = mr_twitch_playlist_url(channel, value, sig, out, out_size);
    if (ok) {
        /* One look at the master playlist before playback: an offline
         * channel, or one whose only stream is bigger than the limits set
         * (small channels get no transcodes), is named plainly instead of
         * failing later inside the HLS code. */
        char *master = NULL;
        size_t master_len = 0;
        mr_http_options get;
        static char why[160];
        get = gql;
        get.client_id[0] = 0;
        if (!mr_http_fetch_text(out, &get, &master, &master_len, TWITCH_REPLY_MAX)) {
            if (strstr(mr_source_last_error(), "404")) {
                snprintf(why, sizeof why, "%s is offline", channel);
                mr_source_set_error(why);
            }
            ok = 0;
        } else if (!mr_twitch_check_playlist(channel, master,
                                             options ? options->hls_max_width : 0,
                                             options ? options->hls_max_height : 0,
                                             why, sizeof why)) {
            mr_source_set_error(why);
            ok = 0;
        }
        (void)master_len;
        if (master) mr_free(master);
    }
done:
    if (reply) mr_free(reply);
    if (value) mr_free(value);
    if (sig) mr_free(sig);
    return ok;
}
