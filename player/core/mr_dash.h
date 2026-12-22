/*
 * MintVID - two fragmented MP4 streams over HTTP, one of video and one of
 * sound, played as one: YouTube's DASH formats ("mrdash:VIDEO|AUDIO", see
 * mr_youtube.h). Used by core/mr_demux.c and by mrberry's own demuxer.
 */
#ifndef MR_DASH_H
#define MR_DASH_H

#include "mr_demux.h"
#include "mr_fmp4.h"
#include "mr_http.h"
#include "mr_source.h"

typedef struct {
    mr_fmp4    video, audio;
    mr_source *video_source, *audio_source;   /* no audio_source: silent    */
    mr_packet  next_video, next_audio;        /* the next of each, read     */
    int        have_video, have_audio;        /* ahead to pick the first    */
    int        video_done, audio_done;
    mr_status  video_status, audio_status;
    int        minute_only;                   /* links of the IOS client    */
} mr_dash;

/* True for a "mrdash:" pair. */
int  mr_dash_is_pair(const char *path);
/* Zero *d first. On failure nothing stays open and mr_source_last_error()
 * says why. */
int  mr_dash_open(mr_dash *d, const char *path, const mr_http_options *options);
/* Packets of both in time order; MR_EAGAIN at the end, as in mr_demux.h. */
mr_status mr_dash_next_packet(mr_dash *d, mr_packet *pkt);
/* What to tell the user when mr_dash_next_packet() stopped with an error. */
void mr_dash_failure(const mr_dash *d, char *out, size_t out_size);
void mr_dash_rewind(mr_dash *d);
void mr_dash_close(mr_dash *d);

#endif /* MR_DASH_H */
