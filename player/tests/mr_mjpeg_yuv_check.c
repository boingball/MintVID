/*
 * Motion JPEG's two outputs of the same pictures must agree: the YUV420P
 * planes the AGA displays take (mr_decoder_set_output()) against the RGB24
 * ones. JPEG is full range and the planes are limited range, so the RGB24
 * picture is converted with the BT.601 equations and only rounding may
 * differ. Swapped chroma, a wrong range or a wrong stride is far outside.
 */
#include "../core/mr_codec.h"
#include "../core/mr_demux.h"

#include <stdio.h>
#include <stdlib.h>

static double mean(long sum, long n) { return n ? (double)sum / n : 0.0; }

int main(int argc, char **argv)
{
    const char *path = argc > 1 ? argv[1] : "tests/assets/test_mjpeg.avi";
    mr_demux *dx = mr_demux_open_file(path);
    const mr_video_info *vi = dx ? mr_demux_video(dx) : NULL;
    mr_decoder rgb, yuv;
    mr_packet pkt;
    long luma = 0, chroma = 0, n_luma = 0, n_chroma = 0;
    int pictures = 0;

    if (!vi || !vi->valid ||
        mr_decoder_open(&rgb, &mr_codec_mjpeg, vi->width, vi->height) != MR_OK ||
        mr_decoder_open(&yuv, &mr_codec_mjpeg, vi->width, vi->height) != MR_OK ||
        mr_decoder_set_output(&yuv, MR_PIX_YUV420P, 0, 0) != MR_OK ||
        mr_decoder_set_output(&yuv, MR_PIX_BGR24, 0, 0) == MR_OK) {
        fprintf(stderr, "%s: cannot set up\n", path);
        return 1;
    }
    while (mr_demux_next_packet(dx, &pkt) == MR_OK) {
        const mr_frame *a = &rgb.frame, *b = &yuv.frame;
        int x, y;
        if (!pkt.is_video || !pkt.len) continue;
        /* A seek must keep the output format. */
        if (pictures == 3 && mr_decoder_reset(&yuv) != MR_OK) return 1;
        if (mr_decoder_decode(&rgb, pkt.data, pkt.len) != MR_OK ||
            mr_decoder_decode(&yuv, pkt.data, pkt.len) != MR_OK ||
            b->fmt != MR_PIX_YUV420P) {
            fprintf(stderr, "%s: picture %d failed\n", path, pictures);
            return 1;
        }
        pictures++;
        for (y = 0; y + 1 < a->height; y += 2)
            for (x = 0; x + 1 < a->width; x += 2) {
                double r = 0, g = 0, bl = 0;
                int i;
                for (i = 0; i < 4; i++) {
                    int px = x + (i & 1), py = y + (i >> 1);
                    const uint8_t *p = a->data + py * a->stride + px * 3;
                    double want = 16.5 + (65.481 * p[0] + 128.553 * p[1] +
                                          24.966 * p[2]) / 255.0;
                    luma += abs((int)want - b->data[py * b->stride + px]);
                    n_luma++;
                    r += p[0]; g += p[1]; bl += p[2];
                }
                r /= 4; g /= 4; bl /= 4;
                chroma += abs((int)(128.5 + (-37.797 * r - 74.203 * g +
                                             112.0 * bl) / 255.0) -
                              b->u_data[y / 2 * b->u_stride + x / 2]);
                chroma += abs((int)(128.5 + (112.0 * r - 93.786 * g -
                                             18.214 * bl) / 255.0) -
                              b->v_data[y / 2 * b->v_stride + x / 2]);
                n_chroma += 2;
            }
    }
    printf("mjpeg YUV420P: %d pictures, mean difference luma %.3f chroma %.3f\n",
           pictures, mean(luma, n_luma), mean(chroma, n_chroma));
    mr_decoder_close(&rgb);
    mr_decoder_close(&yuv);
    mr_demux_close(dx);
    /* Saturated colours clip in RGB24 but not in the planes. */
    return !(pictures > 3 && mean(luma, n_luma) < 2.0 &&
             mean(chroma, n_chroma) < 3.0);
}
