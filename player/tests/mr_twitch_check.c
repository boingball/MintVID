/* Host checks for the experimental Twitch resolver (core/mr_twitch.c):
 * channel URLs, token parsing, the playlist URL, and a whole resolve
 * against a mocked token reply through the fetch override. */
#include "../core/mr_twitch.h"
#include "../core/mr_alloc.h"
#include "../core/mr_http.h"
#include "../core/mr_source.h"
#include "../core/mr_hls.h"

#include <stdio.h>
#include <string.h>

static int failures;
static int mock_mode, mock_posts, mock_had_client_id, mock_master, mock_gets,
           mock_get_client_id;

static const char *master_small =
    "#EXTM3U\n#EXT-X-STREAM-INF:BANDWIDTH=2457499,RESOLUTION=1280x720,"
    "CODECS=\"avc1.4D401F,mp4a.40.2\"\nhttps://v.example/720.m3u8\n"
    "#EXT-X-STREAM-INF:BANDWIDTH=230000,RESOLUTION=284x160,"
    "CODECS=\"avc1.4D401F,mp4a.40.2\"\nhttps://v.example/160.m3u8\n";
static const char *master_source_only =
    "#EXTM3U\n#EXT-X-STREAM-INF:BANDWIDTH=6008494,RESOLUTION=1920x1080,"
    "CODECS=\"avc1.64002A,mp4a.40.2\"\nhttps://v.example/src.m3u8\n";

static void expect(int ok, const char *what)
{
    if (!ok) {
        printf("FAIL: %s\n", what);
        failures++;
    }
}

/* A token value is itself JSON, so a reply carries it escaped. */
static const char *reply_live =
    "{\"data\":{\"streamPlaybackAccessToken\":{\"value\":"
    "\"{\\\"channel\\\":\\\"amigabill\\\",\\\"expires\\\":1796589194,"
    "\\\"role\\\":\\\"\\\"}\",\"signature\":\"0123abcd\","
    "\"__typename\":\"PlaybackAccessToken\"}},\"extensions\":{}}";

static int fake_twitch(const char *url, const mr_http_options *options,
                       const char *post_json, unsigned char **out,
                       size_t *out_len, size_t max_size)
{
    const char *body;
    (void)max_size;
    if (!post_json && strstr(url, "https://usher.ttvnw.net/api/channel/hls/")) {
        mock_gets++;
        mock_get_client_id = options->client_id[0] != 0;
        if (mock_master == 2) {
            mr_source_set_error("HTTP status 404");
            return 0;
        }
        body = mock_master == 1 ? master_source_only : master_small;
        *out_len = strlen(body);
        *out = (unsigned char *)mr_alloc(*out_len + 1);
        if (!*out) return 0;
        memcpy(*out, body, *out_len + 1);
        return 1;
    }
    if (!post_json || strcmp(url, "https://gql.twitch.tv/gql")) return 0;
    mock_posts++;
    mock_had_client_id = !strcmp(options->client_id, "kimne78kx3ncx6brgo4mv6wki5h1ko");
    if (!strstr(post_json, "\"login\":\"amigabill\"")) return 0;
    body = mock_mode == 1 ? "{\"data\":{\"streamPlaybackAccessToken\":null}}"
         : mock_mode == 2 ? "{\"errors\":[{\"message\":\"PersistedQueryNotFound\"}]}"
         : reply_live;
    *out_len = strlen(body);
    *out = (unsigned char *)mr_alloc(*out_len + 1);
    if (!*out) return 0;
    memcpy(*out, body, *out_len + 1);
    return 1;
}

int main(void)
{
    char channel[32], value[256], sig[64], url[MR_HTTP_URL_MAX];
    mr_http_options base, opts;

    expect(mr_twitch_is_url("https://www.twitch.tv/AmigaBill"), "channel URL");
    expect(mr_twitch_is_url("http://twitch.tv/amigabill/"), "trailing slash");
    expect(mr_twitch_is_url("https://m.twitch.tv/amigabill?sr=a"), "mobile host, query");
    expect(!mr_twitch_is_url("https://www.twitch.tv/videos/12345"), "VOD page refused");
    expect(!mr_twitch_is_url("https://www.twitch.tv/amigabill/clip/x"), "clip refused");
    expect(!mr_twitch_is_url("https://www.twitch.tv/directory"), "directory refused");
    expect(!mr_twitch_is_url("https://twitch.tv.evil.test/amigabill"), "lookalike host");
    expect(!mr_twitch_is_url("https://www.youtube.com/amigabill"), "other site");
    expect(!mr_twitch_is_url("twitch.tv/amigabill"), "scheme needed");
    expect(mr_twitch_extract_channel("https://www.twitch.tv/AmigaBill", channel,
                                     sizeof channel) &&
           !strcmp(channel, "amigabill"), "channel lower-cased");

    expect(mr_twitch_extract_token(reply_live, value, sizeof value, sig, sizeof sig) &&
           !strcmp(value, "{\"channel\":\"amigabill\",\"expires\":1796589194,\"role\":\"\"}") &&
           !strcmp(sig, "0123abcd"), "token unescaped");
    expect(!mr_twitch_extract_token("{\"data\":{\"streamPlaybackAccessToken\":null}}",
                                    value, sizeof value, sig, sizeof sig) &&
           strstr(mr_source_last_error(), "not found"), "no token reported");

    expect(mr_twitch_playlist_url("amigabill", "{\"a\":1}", "ab", url, sizeof url) &&
           !strncmp(url, "https://usher.ttvnw.net/api/channel/hls/amigabill.m3u8?", 55) &&
           strstr(url, "allow_audio_only=false") &&
           strstr(url, "&sig=ab&token=%7B%22a%22%3A1%7D") &&
           mr_source_is_hls(url), "playlist URL encoded, HLS");

    mr_http_options_init(&base, "Custom/1.0", NULL);
    base.hls_max_width = 640;
    base.hls_max_height = 360;
    expect(mr_twitch_http_options_init(&opts, &base) && opts.hls_max_width == 640 &&
           opts.hls_max_height == 360 && !opts.client_id[0] && opts.hls_buffer_segments &&
           strstr(opts.user_agent, "Mozilla"), "browser identity, quality kept, no client ID");

    {
        char why[160];
        expect(mr_twitch_check_playlist("x", master_small, 320, 180, why, sizeof why),
               "160p fits a 320x180 limit");
        expect(!mr_twitch_check_playlist("x", master_source_only, 320, 180, why, sizeof why) &&
               strstr(why, "only at 1920x1080"), "source-only channel named");
        expect(mr_twitch_check_playlist("x", master_source_only, 0, 0, why, sizeof why),
               "no limit: source plays");
        expect(!mr_twitch_check_playlist("x", "[{\"error\":\"Can not find channel\"}]",
                                         0, 0, why, sizeof why) &&
               strstr(why, "offline"), "offline body named");
    }
    mr_http_set_fetch_override(fake_twitch);
    mock_mode = 0;
    mock_master = 0;
    expect(mr_twitch_resolve("https://www.twitch.tv/AmigaBill", &opts, url, sizeof url) &&
           mock_posts == 1 && mock_had_client_id &&
           strstr(url, "/hls/amigabill.m3u8?") && strstr(url, "&sig=0123abcd&token=%7B"),
           "resolve: token request with client ID, playlist URL");
    expect(mock_gets == 1 && !mock_get_client_id && opts.hls_buffer_segments,
           "resolve: master checked without client ID; segments buffered");
    mock_master = 1;
    expect(!mr_twitch_resolve("https://www.twitch.tv/amigabill", &opts, url, sizeof url) &&
           strstr(mr_source_last_error(), "streams only at 1920x1080"),
           "resolve: source-only channel refused at 160p");
    mock_master = 2;
    expect(!mr_twitch_resolve("https://www.twitch.tv/amigabill", &opts, url, sizeof url) &&
           strstr(mr_source_last_error(), "amigabill is offline"),
           "resolve: offline channel named");
    mock_master = 0;
    mock_mode = 1;
    expect(!mr_twitch_resolve("https://www.twitch.tv/amigabill", &opts, url, sizeof url),
           "resolve: missing channel fails");
    mock_mode = 2;
    expect(!mr_twitch_resolve("https://www.twitch.tv/amigabill", &opts, url, sizeof url) &&
           strstr(mr_source_last_error(), "no longer accepted"),
           "resolve: stale request reported");
    mr_http_set_fetch_override(NULL);

    if (failures) return 1;
    printf("mr_twitch_check: channel URLs, token parsing, playlist URL and mocked resolve passed\n");
    return 0;
}
