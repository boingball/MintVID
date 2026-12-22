/* Prints every packet of a media file or "mrdash:" pair, for
 * check_dash_pair.py. Built against MintVID's demuxers and mrberry's. */
#include <stdio.h>
#include "mr_demux.h"
#include "mr_http.h"

int main(int argc, char **argv)
{
    mr_http_options options;
    const mr_video_info *v;
    const mr_audio_info *a;
    mr_packet pkt;
    mr_status st;
    mr_demux *d;
    if (argc != 2 || !mr_http_options_init(&options, NULL, NULL)) return 2;
    d = mr_demux_open_file_ex(argv[1], &options);
    if (!d) { printf("open: %s\n", mr_demux_last_open_error()); return 1; }
    v = mr_demux_video(d);
    a = mr_demux_audio(d);
    printf("video %dx%d valid=%d\n", v->width, v->height, v->valid);
    printf("audio tag=%u rate=%lu ch=%u valid=%d\n", (unsigned)a->format_tag,
           (unsigned long)a->sample_rate, (unsigned)a->channels, a->valid);
    while ((st = mr_demux_next_packet(d, &pkt)) == MR_OK) {
        unsigned long h = 5381;
        uint32_t i;
        for (i = 0; i < pkt.len; i++) h = (h * 33 ^ pkt.data[i]) & 0xffffffffUL;
        printf("%c %llu %lu %d %08lx\n", pkt.is_video ? 'V' : 'A',
               (unsigned long long)pkt.pts_us, (unsigned long)pkt.len,
               pkt.is_annexb, h);
    }
    printf("end %d %s\n", st == MR_EAGAIN,
           mr_demux_failure(d) ? mr_demux_failure(d) : "-");
    mr_demux_close(d);
    return 0;
}
