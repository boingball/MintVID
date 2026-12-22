/* MintVID - separate video and sound streams. See mr_dash.h. */
#include "mr_dash.h"
#include "mr_youtube.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int mr_dash_is_pair(const char *path)
{
    return path && !strncmp(path, MR_YOUTUBE_DASH_PREFIX,
                            sizeof MR_YOUTUBE_DASH_PREFIX - 1);
}

/* A number URL parameter ("clen=", "dur="), as an integer; 0 if none. */
static unsigned long url_number(const char *url, const char *name)
{
    size_t n = strlen(name);
    const char *p = strchr(url, '?');
    while (p) {
        p++;
        if (!strncmp(p, name, n) && p[n] == '=') return strtoul(p + n + 1, NULL, 10);
        p = strchr(p, '&');
    }
    return 0;
}

/* googlevideo refuses (403) a ranged request covering more than about a
 * minute of the stream: 1 MB of 144p video is almost two. So each stream
 * asks for about 40 seconds at a time, from its size and length (clen=,
 * dur=), and never more than the progressive downloads' 1 MB. */
static void dash_range_chunk(mr_http_options *o, const char *url)
{
    unsigned long bytes = url_number(url, "clen"), seconds = url_number(url, "dur");
    size_t chunk = 1024UL * 1024UL;
    if (bytes && seconds) {
        unsigned long per_40s = bytes / seconds * 40UL;
        if (per_40s < chunk) chunk = per_40s < 65536UL ? 65536UL : per_40s;
    } else {
        chunk = 256UL * 1024UL;
    }
    o->range_chunk_bytes = chunk;
}

/* The two streams are opened side by side; each reads forward through its own
 * connection. */
int mr_dash_open(mr_dash *d, const char *path, const mr_http_options *options)
{
    static char video_url[MR_HTTP_URL_MAX], audio_url[MR_HTTP_URL_MAX];
    static mr_http_options vo, ao;
    const char *urls = path + sizeof MR_YOUTUBE_DASH_PREFIX - 1;
    const char *bar = strchr(urls, '|');
    size_t n;
    if (!bar || (n = (size_t)(bar - urls)) >= sizeof video_url ||
        strlen(bar + 1) >= sizeof audio_url) {
        mr_source_set_error("malformed DASH stream pair");
        return 0;
    }
    memcpy(video_url, urls, n);
    video_url[n] = '\0';
    strcpy(audio_url, bar + 1);
    if (options) {
        vo = *options;
        ao = *options;
        dash_range_chunk(&vo, video_url);
        dash_range_chunk(&ao, audio_url);
    }
    d->minute_only = strstr(video_url, "c=IOS") != NULL;
    d->video_source = mr_http_source_open_ex(video_url, options ? &vo : NULL);
    if (!d->video_source) return 0;
    d->audio_source = mr_http_source_open_ex(audio_url, options ? &ao : NULL);
    if (!d->audio_source) {
        mr_source_close(d->video_source);
        d->video_source = NULL;
        return 0;
    }
    if (mr_fmp4_open_source(&d->video, d->video_source,
                            mr_source_length(d->video_source)) != MR_OK) {
        if (!*mr_source_last_error()) mr_source_set_error("unsupported DASH video stream");
        mr_dash_close(d);
        return 0;
    }
    if (mr_fmp4_open_audio_source(&d->audio, d->audio_source,
                                  mr_source_length(d->audio_source)) != MR_OK) {
        /* No usable sound: play the picture on its own. */
        printf("DASH: sound stream unusable (%s); video only\n", mr_source_last_error());
        mr_fmp4_close(&d->audio);
        mr_source_close(d->audio_source);
        d->audio_source = NULL;
        d->audio_done = 1;
        d->audio_status = MR_EAGAIN;
    }
    return 1;
}

void mr_dash_failure(const mr_dash *d, char *out, size_t out_size)
{
    const char *why = mr_source_last_error();
    if (why && strstr(why, "403"))
        snprintf(out, out_size, "%s", d->minute_only
                 ? "YouTube only offered the start of this video (HTTP 403)"
                 : "YouTube cut this video off (HTTP 403). Play it again");
    else
        snprintf(out, out_size, "stream stopped early: %s",
                 why && *why ? why : "read failed");
}

/* The next packet of the two streams in time order. Each stream's packet
 * stays valid until that stream is read again, which only happens after
 * the one handed out has been used. */
mr_status mr_dash_next_packet(mr_dash *d, mr_packet *pkt)
{
    mr_packet *v = &d->next_video, *a = &d->next_audio;
    if (!d->have_video && !d->video_done) {
        memset(v, 0, sizeof *v);
        d->video_status = mr_fmp4_next_packet(&d->video, v);
        if (d->video_status == MR_OK) d->have_video = 1;
        else d->video_done = 1;
        if (d->video_status != MR_OK && d->video_status != MR_EAGAIN) {
            d->audio_done = 1;                   /* refused: stop both     */
            d->have_audio = 0;
            return d->video_status;
        }
    }
    if (!d->have_audio && !d->audio_done) {
        memset(a, 0, sizeof *a);
        d->audio_status = mr_fmp4_next_packet(&d->audio, a);
        if (d->audio_status == MR_OK) d->have_audio = 1;
        else d->audio_done = 1;
        if (d->audio_status != MR_OK && d->audio_status != MR_EAGAIN) {
            d->video_done = 1;                   /* refused: stop both     */
            d->have_video = 0;
            return d->audio_status;
        }
    }
    /* Sound first when it is due no later than the picture. */
    if (d->have_audio &&
        (!d->have_video || a->pts_us <= v->pts_us)) {
        *pkt = *a;
        d->have_audio = 0;
        return MR_OK;
    }
    if (d->have_video) {
        *pkt = *v;
        d->have_video = 0;
        return MR_OK;
    }
    /* Both over: the picture's end decides how it ended. */
    return d->video_status != MR_OK ? d->video_status
                                           : d->audio_status;
}

void mr_dash_rewind(mr_dash *d)
{
    mr_fmp4_rewind(&d->video);
    if (d->audio_source) {
        mr_fmp4_rewind(&d->audio);
        d->audio_done = 0;
    }
    d->video_done = 0;
    d->have_video = d->have_audio = 0;
}

void mr_dash_close(mr_dash *d)
{
    mr_fmp4_close(&d->video);
    if (d->audio_source) {
        mr_fmp4_close(&d->audio);
        mr_source_close(d->audio_source);
    }
    if (d->video_source) mr_source_close(d->video_source);
    memset(d, 0, sizeof *d);
}
