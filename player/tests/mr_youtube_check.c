#include "../core/mr_youtube.h"
#include "../core/mr_alloc.h"
#include "../core/mr_http.h"

#include <stdio.h>
#include <string.h>

static int failures;
static int mock_mode, mock_gets, mock_safari, mock_android, mock_ios;
static int mock_vision;

static int fake_youtube(const char *url, const mr_http_options *options,
                        const char *post_json, unsigned char **out,
                        size_t *out_len, size_t max_size)
{
    const char *body = NULL;
    (void)max_size;
    if (!post_json && strstr(url, "youtube.com/watch?")) {
        mock_gets++;
        body = (mock_mode == 3 || mock_mode == 4)
            ? "{\"INNERTUBE_API_KEY\":\"testkey\","
              "\"INNERTUBE_CLIENT_VERSION\":\"2.test\","
              "\"streamingData\":{\"formats\":[{\"itag\":18,"
              "\"mimeType\":\"video/mp4; codecs=\\\"avc1.42001E, "
              "mp4a.40.2\\\"\",\"url\":\"https://r1.googlevideo.com/"
              "watch-mp4\"}]}}"
            : mock_mode >= 10
            ? "{\"INNERTUBE_API_KEY\":\"testkey\","
              "\"INNERTUBE_CLIENT_VERSION\":\"2.test\","
              "\"VISITOR_DATA\":\"CgtWSVNJVE9S%3D%3D\"}"
            : "{\"INNERTUBE_API_KEY\":\"testkey\","
              "\"INNERTUBE_CLIENT_VERSION\":\"2.test\"}";
    } else if (post_json && strstr(post_json, "\"clientName\":\"WEB\"") &&
               !strstr(post_json, "thirdParty") &&
               strstr(post_json, "Safari/605.1.15") &&
               strstr(options->user_agent, "Safari/605.1.15")) {
        mock_safari++;
        if (mock_mode == 2)
            body = "{\"videoDetails\":{\"isLiveContent\":true},"
                   "\"streamingData\":{\"hlsManifestUrl\":\"https://"
                   "manifest.googlevideo.com/vod/index.m3u8\"}}";
        else if (mock_mode == 1 || mock_mode == 4)
            body = "{\"videoDetails\":{\"isLiveContent\":false}}";
        else if (mock_mode == 5)
            body = "{\"playabilityStatus\":{\"status\":\"ERROR\"}}";
        else
            body = "{\"videoDetails\":{\"isLiveContent\":false},"
                   "\"streamingData\":{\"hlsManifestUrl\":\"https://"
                   "manifest.googlevideo.com/vod/index.m3u8\"}}";
    } else if (post_json && strstr(post_json, "\"clientName\":\"ANDROID\"")) {
        mock_android++;
        /* 6: OK without formats once, then complete. 7 and 9: never
         * complete. 8: refused. */
        if (mock_mode == 7 || mock_mode == 9 || mock_mode == 10 || (mock_mode == 6 && mock_android < 2))
            body = "{\"playabilityStatus\":{\"status\":\"OK\"},"
                   "\"streamingData\":{\"expiresInSeconds\":\"21540\"}}";
        else if (mock_mode == 8)
            body = "{\"playabilityStatus\":{\"status\":\"UNPLAYABLE\"}}";
        else body = "{\"streamingData\":{\"formats\":[{\"itag\":18,"
               "\"mimeType\":\"video/mp4; codecs=\\\"avc1.42001E, "
               "mp4a.40.2\\\"\",\"url\":\"https://r1.googlevideo.com/"
               "mp4\"}]}}";
    } else if (post_json && strstr(post_json, "\"clientName\":\"VISIONOS\"")) {
        mock_vision++;
        /* whole videos, for the page's visitor ID only */
        if (strstr(post_json, "\"visitorData\":\"CgtWSVNJVE9S%3D%3D\""))
            body = "{\"playabilityStatus\":{\"status\":\"OK\"},"
                   "\"streamingData\":{\"adaptiveFormats\":["
                   "{\"itag\":136,\"mimeType\":\"video/mp4; codecs=\\\"avc1.4D401F\\\"\","
                   "\"url\":\"https://r4.googlevideo.com/v720\"},"
                   "{\"itag\":134,\"mimeType\":\"video/mp4; codecs=\\\"avc1.4D401E\\\"\","
                   "\"url\":\"https://r4.googlevideo.com/v360\"},"
                   "{\"itag\":160,\"mimeType\":\"video/mp4; codecs=\\\"avc1.4D400C\\\"\","
                   "\"url\":\"https://r4.googlevideo.com/v144\"},"
                   "{\"itag\":140,\"mimeType\":\"audio/mp4; codecs=\\\"mp4a.40.2\\\"\","
                   "\"url\":\"https://r4.googlevideo.com/drc\",\"isDrc\":true},"
                   "{\"itag\":140,\"mimeType\":\"audio/mp4; codecs=\\\"mp4a.40.2\\\"\","
                   "\"url\":\"https://r4.googlevideo.com/dub\","
                   "\"audioTrack\":{\"displayName\":\"French\",\"audioIsDefault\":false}},"
                   "{\"itag\":140,\"mimeType\":\"audio/mp4; codecs=\\\"mp4a.40.2\\\"\","
                   "\"url\":\"https://r4.googlevideo.com/a140\"}]}}";
    } else if (post_json && strstr(post_json, "\"clientName\":\"IOS\"")) {
        mock_ios++;
        /* 9: the separate streams only (as for much music since 12/2026) */
        if (mock_mode == 9)
            body = "{\"playabilityStatus\":{\"status\":\"OK\"},"
                   "\"streamingData\":{\"adaptiveFormats\":["
                   "{\"itag\":134,\"mimeType\":\"video/mp4; codecs=\\\"avc1.4D401E\\\"\","
                   "\"url\":\"https://r3.googlevideo.com/v360\"},"
                   "{\"itag\":140,\"mimeType\":\"audio/mp4; codecs=\\\"mp4a.40.2\\\"\","
                   "\"url\":\"https://r3.googlevideo.com/a140\"}]}}";
    }
    if (!body) return 0;
    *out_len = strlen(body);
    *out = (unsigned char *)mr_alloc(*out_len + 1);
    if (!*out) return 0;
    memcpy(*out, body, *out_len + 1);
    return 1;
}

static void expect(int condition, const char *name)
{
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", name);
        failures++;
    }
}

int main(int argc, char **argv)
{
    char out[1024];
    char video_id[12];
    mr_youtube_media_kind media_kind;
    mr_http_options base_options, youtube_options;
    const char *raw =
        "before \"hlsManifestUrl\":\"https://manifest.googlevideo.com/"
        "api/manifest/hls_variant/file/index.m3u8\" after";
    const char *escaped =
        "{\n \"hlsManifestUrl\" : \"https:\\/\\/manifest.googlevideo.com/"
        "api\\/manifest\\/hls_variant\\/index.m3u8?x=1\\u0026y=2\"}";
    const char *foreign =
        "\"hlsManifestUrl\":\"https://evil.example/live/index.m3u8\"";
    const char *progressive =
        "{\"streamingData\":{\"formats\":["
        "{\"itag\":17,\"mimeType\":\"video/3gpp; codecs=\\\"mp4v.20.3, "
        "mp4a.40.2\\\"\",\"url\":\"https://r1.googlevideo.com/low\"},"
        "{\"itag\":18,\"mimeType\":\"video/mp4; codecs=\\\"avc1.42001E, "
        "mp4a.40.2\\\"\",\"width\":640,\"height\":360,"
        "\"url\":\"https://r2---sn-test.googlevideo.com/videoplayback?"
        "expire=1\\u0026sig=ok\"}]}}";
    const char *progressive_hd =
        "{\"streamingData\":{\"formats\":["
        "{\"itag\":18,\"mimeType\":\"video/mp4; codecs=\\\"avc1.42001E, "
        "mp4a.40.2\\\"\",\"url\":\"https://r1.googlevideo.com/360\"},"
        "{\"itag\":22,\"mimeType\":\"video/mp4; codecs=\\\"avc1.64001F, "
        "mp4a.40.2\\\"\",\"width\":1280,\"height\":720,"
        "\"url\":\"https://r2.googlevideo.com/720\"}]}}";

    if (argc == 2 || (argc == 3 && !strcmp(argv[1], "--post"))) {
        char *html = NULL;
        size_t html_len = 0;
        int fetched = argc == 2
                    ? mr_http_fetch_text(argv[1], NULL, &html, &html_len, 65536)
                    : mr_http_post_json(argv[2], NULL, "{}", &html,
                                        &html_len, 65536);
        if (!fetched ||
            !html_len || !mr_youtube_extract_live_manifest(html, out,
                                                            sizeof out)) {
            fprintf(stderr, "YouTube HTTP fixture failed\n");
            mr_free(html);
            return 1;
        }
        mr_free(html);
        puts("YouTube HTTP fixture passed");
        return 0;
    }

    expect(mr_youtube_is_url("https://www.youtube.com/watch?v=abc"),
           "www.youtube.com accepted");
    expect(mr_youtube_is_url("https://youtu.be/abc"), "youtu.be accepted");
    expect(mr_youtube_is_url("http://m.youtube.com/live/abc"),
           "mobile YouTube accepted");
    expect(!mr_youtube_is_url("https://notyoutube.com/watch?v=abc"),
           "lookalike host rejected");
    expect(!mr_youtube_is_url("https://youtube.com.evil.test/watch?v=abc"),
           "host suffix attack rejected");
    expect(mr_http_options_init(&base_options, NULL, NULL),
           "generic HTTP options initialised");
    base_options.hls_max_width = 640;
    base_options.hls_max_height = 360;
    base_options.source_buffer_bytes = 8u * 1024u * 1024u;
    expect(mr_youtube_http_options_init(&youtube_options, &base_options) &&
           strstr(youtube_options.user_agent, "Mozilla/5.0") &&
           !strcmp(youtube_options.referer, "https://www.youtube.com/") &&
           youtube_options.hls_max_width == 640 &&
           youtube_options.hls_max_height == 360 &&
           youtube_options.source_buffer_bytes == 8u * 1024u * 1024u &&
           youtube_options.hls_live_start_segments == 5 &&
           youtube_options.hls_buffer_segments,
           "YouTube browser defaults, live edge and HLS limits applied");
    expect(mr_http_options_init(&base_options, "Custom Agent",
                                "https://custom.example/") &&
           mr_youtube_http_options_init(&youtube_options, &base_options) &&
           !strcmp(youtube_options.user_agent, "Custom Agent") &&
           !strcmp(youtube_options.referer, "https://custom.example/"),
           "explicit YouTube headers preserved");
    expect(mr_youtube_extract_video_id(
               "https://www.youtube.com/watch?v=EvsLqQS_80E", video_id) &&
           !strcmp(video_id, "EvsLqQS_80E"), "watch video ID extracted");
    expect(mr_youtube_extract_video_id(
               "https://www.youtube.com/live/EvsLqQS_80E?si=test", video_id) &&
           !strcmp(video_id, "EvsLqQS_80E"), "live video ID extracted");
    expect(mr_youtube_extract_video_id(
               "https://youtu.be/EvsLqQS_80E", video_id) &&
           !strcmp(video_id, "EvsLqQS_80E"), "share video ID extracted");

    expect(mr_youtube_extract_live_manifest(raw, out, sizeof out) &&
           !strcmp(out, "https://manifest.googlevideo.com/api/manifest/"
                        "hls_variant/file/index.m3u8"),
           "plain manifest extracted");
    expect(mr_youtube_extract_live_manifest(escaped, out, sizeof out) &&
           !strcmp(out, "https://manifest.googlevideo.com/api/manifest/"
                        "hls_variant/index.m3u8?x=1&y=2"),
           "JSON escapes decoded");
    expect(!mr_youtube_extract_live_manifest(foreign, out, sizeof out),
           "foreign manifest host rejected");
    expect(!mr_youtube_extract_live_manifest(
               "\"hlsManifestUrl\":\"https://manifest.googlevideo.com/"
               "live/index.m3u8\\nInjected: yes\"", out, sizeof out),
           "escaped control character rejected");
    expect(!mr_youtube_extract_live_manifest("<html>ordinary video</html>",
                                             out, sizeof out),
           "non-live page rejected");
    expect(!mr_youtube_extract_live_manifest(raw, out, 24),
           "truncated output rejected");
    expect(mr_youtube_extract_progressive_360p(progressive, out,
                                                sizeof out) &&
           !strcmp(out, "https://r2---sn-test.googlevideo.com/videoplayback?"
                        "expire=1&sig=ok"),
           "muxed progressive 360p MP4 extracted");
    expect(mr_youtube_extract_progressive(progressive_hd, 1, out,
                                           sizeof out, &media_kind) &&
           media_kind == MR_YOUTUBE_MEDIA_PROGRESSIVE_720P &&
           !strcmp(out, "https://r2.googlevideo.com/720"),
           "muxed progressive 720p MP4 preferred");
    expect(mr_youtube_extract_progressive(progressive_hd, 0, out,
                                           sizeof out, &media_kind) &&
           media_kind == MR_YOUTUBE_MEDIA_PROGRESSIVE_360P &&
           !strcmp(out, "https://r1.googlevideo.com/360"),
           "360p retained for lower quality setting");
    expect(mr_youtube_extract_progressive(progressive, 1, out,
                                           sizeof out, &media_kind) &&
           media_kind == MR_YOUTUBE_MEDIA_PROGRESSIVE_360P,
           "missing 720p automatically falls back to 360p");
    expect(!mr_youtube_extract_progressive_360p(
               "{\"formats\":[{\"itag\":18,\"mimeType\":\"video/mp4; "
               "codecs=\\\"avc1.42001E, mp4a.40.2\\\"\","
               "\"url\":\"https://evil.example/videoplayback\"}]}",
               out, sizeof out), "foreign progressive host rejected");
    expect(!mr_youtube_extract_progressive_360p(
               "{\"formats\":[{\"itag\":18,\"mimeType\":\"video/mp4; "
               "codecs=\\\"avc1.42001E, mp4a.40.2\\\"\","
               "\"url\":\"https://r1.googlevideo.com/videoplayback?x=1"
               "\\u0026n=unsolved\"}]}", out, sizeof out),
           "progressive n challenge rejected");
    expect(!mr_youtube_extract_progressive_360p(
               "{\"formats\":[{\"itag\":18,\"mimeType\":\"video/mp4; "
               "codecs=\\\"avc1.42001E, mp4a.40.2\\\"\","
               "\"signatureCipher\":\"url=hidden\"}]}", out, sizeof out),
           "cipher-only progressive format rejected");
    expect(!mr_youtube_extract_progressive_360p(
               "{\"adaptiveFormats\":[{\"itag\":134,"
               "\"mimeType\":\"video/mp4; codecs=\\\"avc1.4d401e\\\"\","
               "\"url\":\"https://r1.googlevideo.com/video-only\"}]}",
               out, sizeof out), "adaptive video-only format rejected");
    expect(!mr_youtube_extract_progressive_360p(progressive, out, 24),
           "truncated progressive output rejected");
    expect(!strcmp(mr_youtube_last_client(), ""),
           "client diagnostic empty before a successful resolution");

    mr_http_set_fetch_override(fake_youtube);
    expect(mr_http_options_init(&base_options, NULL, NULL),
           "resolver mock options initialised");
    base_options.hls_low = 1;
    mock_mode = mock_gets = mock_safari = mock_android = 0;
    expect(mr_youtube_resolve_media(
               "https://www.youtube.com/watch?v=EvsLqQS_80E",
               &base_options, out, sizeof out, &media_kind) &&
           media_kind == MR_YOUTUBE_MEDIA_HLS_VOD &&
           strstr(out, "/vod/index.m3u8") &&
           mock_gets == 1 && mock_safari == 1 && mock_android == 0 &&
           mr_youtube_media_http_options_init(&youtube_options,
                                               &base_options) &&
           strstr(youtube_options.user_agent, "Safari/605.1.15"),
           "Low selects original muxed recorded HLS with Safari headers");
    mock_gets = mock_safari = mock_android = 0;
    expect(mr_youtube_resolve_mp4_fallback(
               "https://www.youtube.com/watch?v=EvsLqQS_80E",
               &base_options, out, sizeof out, &media_kind) &&
           media_kind == MR_YOUTUBE_MEDIA_PROGRESSIVE_360P &&
           mock_gets == 1 && mock_safari == 0 && mock_android == 1,
           "failed HLS retry skips Safari and finds original muxed MP4");
    mock_mode = 1;
    mock_gets = mock_safari = mock_android = 0;
    expect(mr_youtube_resolve_media(
               "https://www.youtube.com/watch?v=EvsLqQS_80E",
               &base_options, out, sizeof out, &media_kind) &&
           media_kind == MR_YOUTUBE_MEDIA_PROGRESSIVE_360P &&
           mock_gets == 1 && mock_safari == 1 && mock_android == 1,
           "missing recorded HLS falls back to Android 360p");
    mock_mode = 2;
    mock_gets = mock_safari = mock_android = 0;
    expect(mr_youtube_resolve_media(
               "https://www.youtube.com/watch?v=EvsLqQS_80E",
               &base_options, out, sizeof out, &media_kind) &&
           media_kind == MR_YOUTUBE_MEDIA_PROGRESSIVE_360P &&
           mock_android == 1,
           "Safari live HLS is not classified as recorded video");
    mock_mode = 5;
    mock_gets = mock_safari = mock_android = 0;
    expect(mr_youtube_resolve_media(
               "https://www.youtube.com/watch?v=EvsLqQS_80E",
               &base_options, out, sizeof out, &media_kind) &&
           media_kind == MR_YOUTUBE_MEDIA_PROGRESSIVE_360P &&
           mock_safari == 1 && mock_android == 1,
           "Safari playability errors fall back to Android 360p");
    mock_mode = 3;
    mock_gets = mock_safari = mock_android = 0;
    expect(mr_youtube_resolve_media(
               "https://www.youtube.com/watch?v=EvsLqQS_80E",
               &base_options, out, sizeof out, &media_kind) &&
           media_kind == MR_YOUTUBE_MEDIA_HLS_VOD &&
           mock_safari == 1 && mock_android == 0,
           "watch-page MP4 does not prevent Low from trying 144p HLS");
    mock_mode = 4;
    mock_gets = mock_safari = mock_android = 0;
    expect(mr_youtube_resolve_media(
               "https://www.youtube.com/watch?v=EvsLqQS_80E",
               &base_options, out, sizeof out, &media_kind) &&
           media_kind == MR_YOUTUBE_MEDIA_PROGRESSIVE_360P &&
           !strcmp(out, "https://r1.googlevideo.com/watch-mp4") &&
           mock_safari == 1 && mock_android == 0,
           "Low reuses the watch-page MP4 when Safari HLS is unavailable");
    base_options.hls_low = 0;
    base_options.hls_max_height = 360;
    mock_mode = mock_gets = mock_safari = mock_android = 0;
    expect(mr_youtube_resolve_media(
               "https://www.youtube.com/watch?v=EvsLqQS_80E",
               &base_options, out, sizeof out, &media_kind) &&
           media_kind == MR_YOUTUBE_MEDIA_PROGRESSIVE_360P &&
           mock_gets == 1 && mock_safari == 0 && mock_android == 1,
           "360p setting retains existing Android request order");
    base_options.hls_low = 0;
    for (mock_mode = 6; mock_mode <= 9; mock_mode++) {
        int ok;
        mock_android = mock_ios = 0;
        ok = mr_youtube_resolve_media(
            "https://www.youtube.com/watch?v=abcdefghijk", &base_options,
            out, sizeof out, &media_kind);
        if (mock_mode == 6)
            expect(ok && mock_android == 2 && mock_ios == 0 &&
                   media_kind == MR_YOUTUBE_MEDIA_PROGRESSIVE_360P,
                   "OK reply without formats is asked again");
        else if (mock_mode == 9)
            expect(ok && mock_android == 2 && mock_ios == 1 &&
                   media_kind == MR_YOUTUBE_MEDIA_DASH &&
                   !strcmp(out, "mrdash:https://r3.googlevideo.com/v360|"
                                "https://r3.googlevideo.com/a140"),
                   "no muxed MP4 anywhere: iOS's separate streams");
        else
            expect(!ok && mock_android == (mock_mode == 7 ? 2 : 1),
                   mock_mode == 7 ? "empty replies stop after two tries"
                                  : "a refused video is not asked again");
    }
    {
        /* 10: no muxed MP4. 11: ANDROID has one. {mode, height, Low} */
        static const struct { int mode, height, low, android; const char *want; int muxed; } q[] = {
            { 10, 360, 0, 2, "mrdash:https://r4.googlevideo.com/v360|https://r4.googlevideo.com/a140", 0 },
            { 11, 360, 0, 1, "https://r1.googlevideo.com/mp4", 0 },
            { 11, 720, 0, 0, "mrdash:https://r4.googlevideo.com/v720|https://r4.googlevideo.com/a140", 0 },
            { 11, 720, 0, 1, "https://r1.googlevideo.com/mp4", 1 },
            { 11, 360, 1, 0, "mrdash:https://r4.googlevideo.com/v144|https://r4.googlevideo.com/a140", 0 },
        };
        unsigned i;
        for (i = 0; i < sizeof q / sizeof q[0]; i++) {
            mock_mode = q[i].mode;
            mock_android = mock_ios = mock_vision = 0;
            base_options.hls_max_height = q[i].height;
            base_options.hls_low = q[i].low;
            base_options.youtube_prefer_muxed = q[i].muxed;
            mr_youtube_http_options_init(&youtube_options, &base_options);
            expect(mr_youtube_resolve_media(
                       "https://www.youtube.com/watch?v=abcdefghijk",
                       &youtube_options, out, sizeof out, &media_kind) &&
                   !strcmp(out, q[i].want) && mock_android == q[i].android &&
                   mock_vision == (strncmp(q[i].want, "mrdash:", 7) == 0) && !mock_ios,
                   q[i].want);
        }
        /* The kept visitor ID goes first; one that is refused gives way to
         * the page's; a damaged one is never sent. */
        base_options.hls_low = 1;
        for (i = 0; i < 3; i++) {
            static const char *const kept[] = {
                "CgtWSVNJVE9S%3D%3D", "Refused%3D", "bad\"id" };
            mock_vision = 0;
            mr_youtube_set_visitor(kept[i]);
            expect(mr_youtube_resolve_media(
                       "https://www.youtube.com/watch?v=abcdefghijk",
                       &base_options, out, sizeof out, &media_kind) &&
                   !strcmp(mr_youtube_last_visitor(), "CgtWSVNJVE9S%3D%3D") &&
                   mock_vision == (i == 1 ? 2 : 1), kept[i]);
        }
        mr_youtube_set_visitor(NULL);
        base_options.hls_low = 0;
        base_options.youtube_prefer_muxed = 0;
        base_options.hls_max_height = 360;
    }
    mr_http_set_fetch_override(NULL);

    {
        /* Picking the DASH pair: the wanted size, the nearest, never a
         * link with an n challenge, and only AAC-LC sound. */
        const char *dash =
            "{\"streamingData\":{\"adaptiveFormats\":["
            "{\"itag\":160,\"mimeType\":\"video/mp4; codecs=\\\"avc1.4D400C\\\"\","
            "\"url\":\"https://r1.googlevideo.com/v144\"},"
            "{\"itag\":134,\"mimeType\":\"video/mp4; codecs=\\\"avc1.4D401E\\\"\","
            "\"url\":\"https://r1.googlevideo.com/v360?n=abc\"},"
            "{\"itag\":133,\"mimeType\":\"video/mp4; codecs=\\\"avc1.4D400D\\\"\","
            "\"url\":\"https://r1.googlevideo.com/v240\"},"
            "{\"itag\":243,\"mimeType\":\"video/webm; codecs=\\\"vp9\\\"\","
            "\"url\":\"https://r1.googlevideo.com/vp9\"},"
            "{\"itag\":139,\"mimeType\":\"audio/mp4; codecs=\\\"mp4a.40.5\\\"\","
            "\"url\":\"https://r1.googlevideo.com/a139\"},"
            "{\"itag\":140,\"mimeType\":\"audio/mp4; codecs=\\\"mp4a.40.2\\\"\","
            "\"url\":\"https://r1.googlevideo.com/a140\"}]}}";
        const char *he_only =
            "{\"streamingData\":{\"adaptiveFormats\":["
            "{\"itag\":160,\"mimeType\":\"video/mp4; codecs=\\\"avc1.4D400C\\\"\","
            "\"url\":\"https://r1.googlevideo.com/v144\"},"
            "{\"itag\":139,\"mimeType\":\"audio/mp4; codecs=\\\"mp4a.40.5\\\"\","
            "\"url\":\"https://r1.googlevideo.com/a139\"}]}}";
        expect(mr_youtube_extract_dash(dash, 1, 0, out, sizeof out) &&
               !strcmp(out, "mrdash:https://r1.googlevideo.com/v144|"
                            "https://r1.googlevideo.com/a140"),
               "DASH Low: 144p video, AAC-LC sound");
        expect(mr_youtube_extract_dash(dash, 0, 0, out, sizeof out) &&
               !strcmp(out, "mrdash:https://r1.googlevideo.com/v240|"
                            "https://r1.googlevideo.com/a140"),
               "DASH 360p with an n challenge: the nearest smaller, 240p");
        expect(!mr_youtube_extract_dash(he_only, 0, 0, out, sizeof out),
               "DASH with only HE-AAC sound is refused");
        expect(!mr_youtube_extract_dash(dash, 0, 0, out, 40),
               "DASH pair too long for the buffer is refused");
    }

    if (failures) return 1;
    puts("YouTube resolver checks passed");
    return 0;
}
