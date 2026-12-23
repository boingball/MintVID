/*
 * mr_iptv_playlist.h - the IPTV browsers' "Open URL" for an M3U channel list,
 * from the net or a local file: its channels fill the list in place of the
 * directory's.
 */
#ifndef MR_IPTV_PLAYLIST_H
#define MR_IPTV_PLAYLIST_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../core/mr_alloc.h"
#include "../core/mr_http.h"
#include "../core/mr_source.h"
#include "../iptv/mr_iptv.h"

#define MR_IPTV_PLAYLIST_MAX (8UL * 1024UL * 1024UL)

static char *mr_iptv_read_file(const char *path, size_t *length)
{
    FILE *file = fopen(path, "rb");
    char *text = NULL;
    long size;
    if (!file) {
        mr_source_set_error("cannot open that file");
        return NULL;
    }
    mr_source_set_error("cannot read that file");
    if (!fseek(file, 0, SEEK_END) && (size = ftell(file)) > 0 &&
        (unsigned long)size <= MR_IPTV_PLAYLIST_MAX &&
        !fseek(file, 0, SEEK_SET) &&
        (text = (char *)mr_alloc((size_t)size + 1)) != NULL) {
        text[size] = 0;
        *length = (size_t)size;
        if (fread(text, 1, (size_t)size, file) != (size_t)size) {
            mr_free(text);
            text = NULL;
        }
    }
    fclose(file);
    return text;
}

/* For a name mr_iptv_is_playlist() knows. 1: `out` (initialised, empty) has
 * the channels. 0: failed, see `error`. -1: a stream after all, so play it. */
static int mr_iptv_open_playlist(const char *where, mr_iptv_directory *out,
                                 char *error, size_t error_size)
{
    char *text = NULL;
    size_t length = 0;
    int result = 0;
    int remote = strstr(where, "://") != NULL;
    if (remote ? !mr_http_fetch_text(where, NULL, &text, &length,
                                     MR_IPTV_PLAYLIST_MAX)
               : !(text = mr_iptv_read_file(where, &length)))
        snprintf(error, error_size, "Playlist not loaded: %s",
                 mr_source_last_error());
    else if (remote && mr_iptv_is_hls(text, length))
        result = -1;
    else if (!mr_iptv_parse_m3u(out, text, length))
        snprintf(error, error_size,
                 "Playlist not loaded: not an #EXTM3U list, or too little memory");
    else if (!out->channel_count)
        snprintf(error, error_size, "That playlist has no channels to play");
    else
        result = 1;
    mr_free(text);
    return result;
}

#endif
