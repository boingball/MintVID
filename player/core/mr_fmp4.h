/*
 * MintVID - fragmented MP4 (CMAF) demuxer, as HLS streams use it.
 *
 * A moov with empty sample tables is followed by moof/mdat pairs. The input is
 * read forward, so it also works on a live stream of unknown length. A new
 * moov may follow at any time: Twitch sends one when an ad starts or ends.
 *
 * Packets come out the way mr_ts.c delivers them, H.264 as Annex-B with the
 * parameter sets in front of each keyframe and AAC with ADTS headers. Both
 * describe themselves, so the decoders follow a new moov by the same route as
 * a change within a transport stream.
 */
#ifndef MR_FMP4_H
#define MR_FMP4_H

#include "mr_demux.h"
#include "mr_mov.h"
#include "mr_source.h"

typedef struct {
    size_t   off;
    uint32_t size;
    uint64_t pts_us;
    uint64_t dts_us;
    int      key;
} mr_fmp4_sample;

typedef struct {
    uint32_t id;                  /* track_ID, 0 = no such track            */
    uint32_t timescale;
    uint32_t default_duration, default_size, default_flags;   /* trex       */
    uint64_t next_dts;            /* for a fragment without a tfdt          */
    uint64_t first_dts;           /* of the current fragment                */
    mr_fmp4_sample *samples;      /* of the current fragment                */
    uint32_t count, cap, cursor;
} mr_fmp4_track;

typedef struct {
    mr_source    *source;         /* borrowed                               */
    size_t        len;            /* MR_SOURCE_LEN_UNKNOWN when streaming   */
    size_t        cursor;         /* next top-level box                     */
    mr_mov        header;         /* the first moov: what the player opened */
    mr_fmp4_track video_track, audio_track;
    uint8_t      *parameter_sets; /* current SPS/PPS as Annex-B             */
    uint32_t      parameter_sets_len;
    int           nal_length_size;
    uint8_t       adts[7];        /* header template for the current AAC    */
    uint8_t      *packet, *scratch;
    size_t        packet_cap, scratch_cap;
    mr_video_info video;
    mr_audio_info audio;
    int           audio_only;     /* a stream of AAC alone (YouTube's DASH) */
    int           read_failed;    /* stopped by a failed read, not its end  */
} mr_fmp4;

mr_status mr_fmp4_open_source(mr_fmp4 *f, mr_source *source, size_t len);
/* The same for a stream with an AAC track and no video: YouTube serves its
 * DASH sound on its own, beside a video-only stream (see mr_demux.c). */
mr_status mr_fmp4_open_audio_source(mr_fmp4 *f, mr_source *source, size_t len);
mr_status mr_fmp4_next_packet(mr_fmp4 *f, mr_packet *pkt);
void      mr_fmp4_rewind(mr_fmp4 *f);
void      mr_fmp4_close(mr_fmp4 *f);

#endif /* MR_FMP4_H */
