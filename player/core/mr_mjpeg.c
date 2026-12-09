/*
 * MintVID - Motion-JPEG decoder (each frame is a baseline JPEG).
 *
 * Thin adapter over picojpeg (public domain, Rich Geldreich; the copy here came
 * from MintAMP). Assembles one frame's MCU blocks into an RGB24 framebuffer, or
 * writes them straight into YUV420P planes when the player asks for those
 * (mr_decoder_set_output()): the AGA displays then convert once instead of
 * twice. MJPEG is intra-only, so every frame is a full repaint.
 *
 * Second codec behind mr_codec.h - the demux/display/audio layers are unchanged,
 * which is the whole point of the plugin design.
 */
#include "mr_codec.h"
#include "picojpeg.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
    int            w, h;
    uint8_t       *fb;          /* persistent RGB24 output, or NULL         */
    uint8_t       *yuv;         /* persistent YUV420P output, or NULL       */
    int            pw, ph;      /* its Y plane: w x h in whole 16x16 MCUs   */
} mjpeg_ctx;

static mr_status mjpeg_set_output(mr_decoder *dec, mr_pixfmt fmt, int w, int h)
{
    mjpeg_ctx *c = (mjpeg_ctx *)dec->priv;
    size_t y_bytes = (size_t)c->pw * c->ph;
    uint8_t *buf;

    if ((w && w != c->w) || (h && h != c->h)) return MR_EUNSUPPORTED;
    if (fmt == MR_PIX_RGB24) {
        if (c->fb) return MR_OK;
        buf = (uint8_t *)calloc((size_t)c->w * c->h * 3, 1);
        if (!buf) return MR_ENOMEM;
        free(c->yuv);
        c->yuv = NULL;
        c->fb = buf;
        dec->frame.stride = c->w * 3;
        dec->frame.u_data = dec->frame.v_data = NULL;
        dec->frame.u_stride = dec->frame.v_stride = 0;
    } else if (fmt == MR_PIX_YUV420P) {
        if (c->yuv) return MR_OK;
        buf = (uint8_t *)malloc(y_bytes + y_bytes / 2);
        if (!buf) return MR_ENOMEM;
        memset(buf, 16, y_bytes);
        memset(buf + y_bytes, 128, y_bytes / 2);
        free(c->fb);
        c->fb = NULL;
        c->yuv = buf;
        dec->frame.stride = c->pw;
        dec->frame.u_data = buf + y_bytes;
        dec->frame.v_data = buf + y_bytes + y_bytes / 4;
        dec->frame.u_stride = dec->frame.v_stride = c->pw / 2;
    } else
        return MR_EUNSUPPORTED;
    dec->frame.fmt  = fmt;
    dec->frame.data = buf;
    return MR_OK;
}

static mr_status mjpeg_open(mr_decoder *dec)
{
    mjpeg_ctx *c = (mjpeg_ctx *)calloc(1, sizeof *c);
    if (!c) return MR_ENOMEM;
    c->w = dec->width; c->h = dec->height;
    c->pw = (c->w + 15) & ~15;
    c->ph = (c->h + 15) & ~15;
    dec->priv = c;
    if (mjpeg_set_output(dec, MR_PIX_RGB24, 0, 0) != MR_OK) {
        free(c);
        dec->priv = NULL;
        return MR_ENOMEM;
    }
    dec->set_output = mjpeg_set_output;
    dec->frame.width  = c->w;
    dec->frame.height = c->h;
    dec->frame.dirty_y0 = 0;
    dec->frame.dirty_y1 = c->h;
    return MR_OK;
}

/* A CMYK MCU (always 8x8) comes as RGB. */
static void rgb_mcu_to_yuv(const pjpeg_image_info_t *info, uint8_t *y,
                           int y_stride, uint8_t *u, uint8_t *v, int c_stride)
{
    int x, row;
    for (row = 0; row < 8; row++)
        for (x = 0; x < 8; x++) {
            int i = row * 8 + x;
            int r = info->m_pMCUBufR[i], g = info->m_pMCUBufG[i];
            int b = info->m_pMCUBufB[i];
            y[row * y_stride + x] =
                (uint8_t)(16 + ((66 * r + 129 * g + 25 * b + 128) >> 8));
            if ((row | x) & 1) continue;
            u[(row >> 1) * c_stride + (x >> 1)] =
                (uint8_t)((32896 - 38 * r - 74 * g + 112 * b) >> 8);
            v[(row >> 1) * c_stride + (x >> 1)] =
                (uint8_t)((32896 + 112 * r - 94 * g - 18 * b) >> 8);
        }
}

static mr_status decode_yuv(mr_decoder *dec, const pjpeg_image_info_t *info)
{
    mjpeg_ctx *c = (mjpeg_ctx *)dec->priv;
    mr_frame *f = &dec->frame;
    uint8_t spare[256 + 64 + 64];
    int mcu_x = 0, mcu_y = 0;

    for (;;) {
        int px = mcu_x * info->m_MCUWidth, py = mcu_y * info->m_MCUHeight;
        uint8_t *y = spare, *u = spare + 256, *v = spare + 320;
        int ys = 16, cs = 8;
        unsigned char st;
        /* A picture larger than the container says: decode, don't store.
         * The planes hold whole MCUs, so any other MCU fits. */
        if (px < c->pw && py < c->ph) {
            size_t at = (size_t)(py / 2) * f->u_stride + px / 2;
            ys = f->stride;
            cs = f->u_stride;
            y = f->data + (size_t)py * ys + px;
            u = f->u_data + at;
            v = f->v_data + at;
        }
        if (info->m_comps == 4) {
            st = pjpeg_decode_mcu();
            if (!st) rgb_mcu_to_yuv(info, y, ys, u, v, cs);
        } else
            st = pjpeg_decode_mcu_yuv420(y, ys, u, v, cs);
        if (st) {
            pjpeg_decode_free();
            return (st == PJPG_NO_MORE_BLOCKS) ? MR_OK : MR_EFORMAT;
        }
        if (++mcu_x == info->m_MCUSPerRow) { mcu_x = 0; mcu_y++; }
    }
}

static mr_status mjpeg_decode(mr_decoder *dec, const uint8_t *data, uint32_t len)
{
    mjpeg_ctx *c = (mjpeg_ctx *)dec->priv;
    pjpeg_image_info_t info;
    int stride = c->w * 3;
    int mcu_x = 0, mcu_y = 0, gray;

    if (pjpeg_decode_init_mem(&info, data, len) != 0) {
        pjpeg_decode_free();
        return MR_EFORMAT;
    }
    if (c->yuv) return decode_yuv(dec, &info);
    gray = (info.m_comps == 1);

    for (;;) {
        unsigned char st = pjpeg_decode_mcu();
        if (st) {
            pjpeg_decode_free();
            return (st == PJPG_NO_MORE_BLOCKS) ? MR_OK : MR_EFORMAT;
        }
        {
            /* Assemble this MCU: it is stored as consecutive 8x8 blocks in
             * raster (row-of-blocks) order within the R/G/B MCU buffers. */
            int px0 = mcu_x * info.m_MCUWidth;
            int py0 = mcu_y * info.m_MCUHeight;
            const uint8_t *sr = info.m_pMCUBufR;
            const uint8_t *sg = info.m_pMCUBufG;
            const uint8_t *sb = info.m_pMCUBufB;
            int by, bx, yy, xx, copy_w, copy_h;
            for (by = 0; by < info.m_MCUHeight; by += 8) {
                for (bx = 0; bx < info.m_MCUWidth; bx += 8) {
                    const uint8_t *br = sr;
                    const uint8_t *bg = sg;
                    const uint8_t *bb = sb;
                    int block_x = px0 + bx;
                    int block_y = py0 + by;

                    sr += 64;
                    if (!gray) {
                        sg += 64;
                        sb += 64;
                    }

                    copy_w = c->w - block_x;
                    copy_h = c->h - block_y;
                    if (copy_w > 8) copy_w = 8;
                    if (copy_h > 8) copy_h = 8;
                    if (copy_w <= 0 || copy_h <= 0) continue;

                    if (gray) {
                        for (yy = 0; yy < copy_h; yy++) {
                            const uint8_t *r = br + yy * 8;
                            uint8_t *d = c->fb +
                                (size_t)(block_y + yy) * stride + block_x * 3;
                            for (xx = 0; xx < copy_w; xx++) {
                                uint8_t v = *r++;
                                *d++ = v; *d++ = v; *d++ = v;
                            }
                        }
                    } else {
                        for (yy = 0; yy < copy_h; yy++) {
                            const uint8_t *r = br + yy * 8;
                            const uint8_t *g = bg + yy * 8;
                            const uint8_t *b = bb + yy * 8;
                            uint8_t *d = c->fb +
                                (size_t)(block_y + yy) * stride + block_x * 3;
                            for (xx = 0; xx < copy_w; xx++) {
                                *d++ = *r++; *d++ = *g++; *d++ = *b++;
                            }
                        }
                    }
                }
            }
        }
        if (++mcu_x == info.m_MCUSPerRow) { mcu_x = 0; mcu_y++; }
    }
}

static void mjpeg_close(mr_decoder *dec)
{
    mjpeg_ctx *c = (mjpeg_ctx *)dec->priv;
    if (!c) return;
    pjpeg_decode_free();
    free(c->fb);
    free(c->yuv);
    free(c);
    dec->priv = NULL;
}

const mr_codec mr_codec_mjpeg = {
    "mjpeg",
    { MR_FOURCC('M','J','P','G'), MR_FOURCC('m','j','p','g'),
      MR_FOURCC('j','p','e','g'), MR_FOURCC('J','P','E','G') },
    mjpeg_open,
    mjpeg_decode,
    mjpeg_close,
    NULL,                    /* no reordering */
};
