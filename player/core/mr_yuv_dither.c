/*
 * MintVID - direct YUV420P -> indexed conversion (see the header for
 * the geometry contract this relies on).
 *
 * This is a straight algebraic fusion of two existing, independently
 * validated pipelines - core/mr_yuv.c's mr_yuv420_to_rgb24() and
 * core/mr_dither.c's mr_dither_rgb8() - with mr_scale_resize_rgb24()'s
 * nearest-neighbour row/column selection folded in as a source-index
 * computation instead of an intermediate buffer pass. Deliberately does NOT
 * reuse those files' own lookup tables (both are file-static/private) -
 * this rebuilds equivalent tables locally from the same published formulas,
 * so tests/mr_yuv_dither_check.c can compare this function's output against
 * the real three-stage composition (mr_yuv420_to_rgb24 + mr_scale_resize_rgb24
 * + mr_dither_rgb8, called directly) as an independent check that neither
 * copy of the formulas drifted from the other.
 */
#include "mr_yuv_dither.h"
#include <string.h>

#if defined(MR_M68K_ASM)
/* core/mr_yuv_dither_m68k.S - hand-written m68k version of
 * mr_yuv420_dither8 below, unrolled by pixel pairs (matching the chroma
 * subsampling) with the per-row Bayer tap table and per-pair red/green/
 * blue_add precomputed exactly as the C does - see that file's header. */
void mr_yuv420_dither8_m68k(const uint8_t *y_plane, int y_stride,
                            const uint8_t *u_plane, int u_stride,
                            const uint8_t *v_plane, int v_stride,
                            int width, int dst_h, int vscale,
                            uint8_t *out, int out_stride, int y_base,
                            const int *luma_x298, const int *e_x409,
                            const int *d_xm100, const int *e_xm208,
                            const int *d_x516, const uint8_t *lut_r,
                            const uint8_t *lut_g, const uint8_t *lut_b)
    __asm__("mr_yuv420_dither8_m68k");
#endif

/* ---- YCbCr -> RGB tables (mirrors core/mr_yuv.c's build_tables()) ---- */
static int g_luma_x298[256];
static int g_e_x409[256];
static int g_d_xm100[256];
static int g_e_xm208[256];
static int g_d_x516[256];
static int g_yuv_tables_ready = 0;

static void build_yuv_tables(void)
{
    int i;
    for (i = 0; i < 256; i++) {
        int d = i - 128, e = i - 128;
        g_luma_x298[i] = 298 * i;
        g_e_x409[i] = 409 * e;
        g_d_xm100[i] = -100 * d;
        g_e_xm208[i] = -208 * e;
        g_d_x516[i] = 516 * d;
    }
    g_yuv_tables_ready = 1;
}

static uint8_t clip8(int value)
{
    if (value < 0) return 0;
    if (value > 255) return 255;
    return (uint8_t)value;
}

/* ---- RGB -> 8-bit dither tables (mirrors core/mr_dither.c's build_lut()) */
static const uint8_t bayer4[4][4] = {
    {  0,  8,  2, 10 },
    { 12,  4, 14,  6 },
    {  3, 11,  1,  9 },
    { 15,  7, 13,  5 }
};
static uint8_t lut_r[16][256], lut_g[16][256], lut_b[16][256];
static int     dither_lut_depth = 0;

static void indexed_shape(int depth, int *rl, int *gl, int *bl)
{
    if (depth == 4) { *rl = 2; *gl = 4; *bl = 2; }
    else if (depth == 5) { *rl = 4; *gl = 4; *bl = 2; }
    else { *rl = 6; *gl = 6; *bl = 6; }
}

static void build_dither_lut(int depth)
{
    int rl, gl, bl, t, v;
    indexed_shape(depth, &rl, &gl, &bl);
    for (t = 0; t < 16; t++)
        for (v = 0; v < 256; v++) {
            int rv = v + (t - 8) * (255 / (rl - 1)) / 16;
            int gv = v + (t - 8) * (255 / (gl - 1)) / 16;
            int bv = v + (t - 8) * (255 / (bl - 1)) / 16;
            int rq, gq, bq;
            if (rv < 0) rv = 0; else if (rv > 255) rv = 255;
            if (gv < 0) gv = 0; else if (gv > 255) gv = 255;
            if (bv < 0) bv = 0; else if (bv > 255) bv = 255;
            rq = (rv * (rl - 1) + 127) / 255;
            gq = (gv * (gl - 1) + 127) / 255;
            bq = (bv * (bl - 1) + 127) / 255;
            lut_r[t][v] = (uint8_t)(rq * gl * bl);
            lut_g[t][v] = (uint8_t)(gq * bl);
            lut_b[t][v] = (uint8_t)bq;
        }
    dither_lut_depth = depth;
}

#if defined(MR_M68K_ASM)
/* Tables for the kernel in mr_yuv_dither_m68k.S (see its comment for the
 * layout), built from the current depth's LUTs. Named with __asm__ so the
 * assembly can reference them without the AmigaOS underscore prefix. */
#define Q6_SUMS 793                     /* channel sums -258..534 */
int32_t mr_yuv_dither_q6_block[0x600] __asm__("mr_yuv_dither_q6_block");
uint8_t mr_yuv_dither_q6_tab[16 * Q6_SUMS * 4]
    __asm__("mr_yuv_dither_q6_tab");
static int g_q6_depth = 0;          /* depth the tables hold, 0 = none */

/* The kernel adds a per-lane offset (<< 8) to the luma term and indexes from
 * a base entry. With per-threshold tables the offset picks the threshold's
 * 793-entry slice of mr_yuv_dither_q6_tab: 50 KB in all, and every four rows
 * touch all 16 slices, twice a 68060's 8 KB data cache.
 *
 * The 6x6x6 palette (depth 8) uses one dither step for all three channels,
 * so the offset can be the step itself and one table of 3.5 KB serves every
 * threshold: clip(clip(s) + d) and clip(s + d) quantise alike for every s,
 * because the step never reaches a quantiser boundary from the clipped ends
 * (checked for every s and threshold). Depths 4 and 5 use different steps per
 * channel and keep the per-threshold tables. */
#define Q6_FLAT_MIN (-300)
#define Q6_FLAT_COUNT 900
uint8_t mr_yuv_dither_q6_flat[Q6_FLAT_COUNT * 4]
    __asm__("mr_yuv_dither_q6_flat");
int32_t mr_yuv_dither_q6_lane[16] __asm__("mr_yuv_dither_q6_lane");
const uint8_t *mr_yuv_dither_q6_base __asm__("mr_yuv_dither_q6_base");

static void build_q6_tables(void)
{
    int i, t, s;
    for (i = 0; i < 256; i++) {
        int luma = i - 16 < 0 ? 0 : i - 16;
        mr_yuv_dither_q6_block[i] = g_luma_x298[luma] + 128;
        mr_yuv_dither_q6_block[0x200 + 2 * i] = g_e_x409[i];
        mr_yuv_dither_q6_block[0x200 + 2 * i + 1] = g_e_xm208[i];
        mr_yuv_dither_q6_block[0x400 + 2 * i] = g_d_x516[i];
        mr_yuv_dither_q6_block[0x400 + 2 * i + 1] = g_d_xm100[i];
    }
    /* Same clip, dither and quantise as the C loop below: each channel's
     * LUT entry for the clipped sum, so one byte lookup per channel. */
    for (t = 0; t < 16; t++)
        for (s = -258; s <= 534; s++) {
            uint8_t *e = &mr_yuv_dither_q6_tab[(t * Q6_SUMS + s + 258) * 4];
            unsigned c = clip8(s);
            e[0] = lut_r[t][c];
            e[1] = lut_g[t][c];
            e[2] = lut_b[t][c];
            e[3] = 0;
        }
    if (dither_lut_depth == 8) {
        /* Threshold 8 has a zero step: its LUT is the plain quantiser. */
        for (s = 0; s < Q6_FLAT_COUNT; s++) {
            uint8_t *e = &mr_yuv_dither_q6_flat[s * 4];
            unsigned c = clip8(s + Q6_FLAT_MIN);
            e[0] = lut_r[8][c];
            e[1] = lut_g[8][c];
            e[2] = lut_b[8][c];
            e[3] = 0;
        }
        for (t = 0; t < 16; t++)
            mr_yuv_dither_q6_lane[t] = (int32_t)
                ((t - 8) * (255 / (6 - 1)) / 16) * 256;
        mr_yuv_dither_q6_base = &mr_yuv_dither_q6_flat[-Q6_FLAT_MIN * 4];
    } else {
        for (t = 0; t < 16; t++)
            mr_yuv_dither_q6_lane[t] = (int32_t)(t * Q6_SUMS) * 256;
        mr_yuv_dither_q6_base = &mr_yuv_dither_q6_tab[258 * 4];
    }
    g_q6_depth = dither_lut_depth;
}
#endif

void mr_yuv420_dither_indexed(const uint8_t *y_plane, int y_stride,
                              const uint8_t *u_plane, int u_stride,
                              const uint8_t *v_plane, int v_stride,
                              int width, int height, int vscale, int depth,
                              uint8_t *out, int out_stride, int y_base)
{
    int dst_h, oy;
    if (!y_plane || !u_plane || !v_plane || !out ||
        width <= 0 || height <= 0 || vscale <= 0)
        return;
    if (depth != 4 && depth != 5) depth = 8;
    if (!g_yuv_tables_ready) build_yuv_tables();
    if (dither_lut_depth != depth) build_dither_lut(depth);

    dst_h = height / vscale;
#if defined(MR_M68K_ASM)
    if (g_q6_depth != depth) build_q6_tables();
    mr_yuv420_dither8_m68k(y_plane, y_stride, u_plane, u_stride, v_plane,
                           v_stride, width, dst_h, vscale, out, out_stride,
                           y_base, g_luma_x298, g_e_x409, g_d_xm100,
                           g_e_xm208, g_d_x516, &lut_r[0][0], &lut_g[0][0],
                           &lut_b[0][0]);
    return;
#endif
    for (oy = 0; oy < dst_h; oy++) {
        int src_row = vscale * oy + vscale / 2;
        int chroma_row = src_row >> 1;
        const uint8_t *src_y = y_plane + (size_t)src_row * y_stride;
        const uint8_t *src_u = u_plane + (size_t)chroma_row * u_stride;
        const uint8_t *src_v = v_plane + (size_t)chroma_row * v_stride;
        uint8_t *dr = out + (size_t)oy * out_stride;
        const uint8_t *threshold = bayer4[(y_base + oy) & 3];
        int x;

        for (x = 0; x + 1 < width; x += 2) {
            unsigned uu = src_u[x >> 1], vv = src_v[x >> 1];
            int red_add = g_e_x409[vv] + 128;
            int green_add = g_d_xm100[uu] + g_e_xm208[vv] + 128;
            int blue_add = g_d_x516[uu] + 128;
            int luma0 = (int)src_y[x] - 16;
            int luma1 = (int)src_y[x + 1] - 16;
            int t0 = threshold[x & 3], t1 = threshold[(x + 1) & 3];
            int scaled_y0, scaled_y1, r, g, b;

            if (luma0 < 0) luma0 = 0;
            scaled_y0 = g_luma_x298[luma0];
            r = clip8((scaled_y0 + red_add) >> 8);
            g = clip8((scaled_y0 + green_add) >> 8);
            b = clip8((scaled_y0 + blue_add) >> 8);
            dr[x] = (uint8_t)(lut_r[t0][r] + lut_g[t0][g] + lut_b[t0][b]);

            if (luma1 < 0) luma1 = 0;
            scaled_y1 = g_luma_x298[luma1];
            r = clip8((scaled_y1 + red_add) >> 8);
            g = clip8((scaled_y1 + green_add) >> 8);
            b = clip8((scaled_y1 + blue_add) >> 8);
            dr[x + 1] = (uint8_t)(lut_r[t1][r] + lut_g[t1][g] + lut_b[t1][b]);
        }
        if (x < width) {
            unsigned uu = src_u[x >> 1], vv = src_v[x >> 1];
            int red_add = g_e_x409[vv] + 128;
            int green_add = g_d_xm100[uu] + g_e_xm208[vv] + 128;
            int blue_add = g_d_x516[uu] + 128;
            int luma0 = (int)src_y[x] - 16;
            int t0 = threshold[x & 3];
            int scaled_y0, r, g, b;

            if (luma0 < 0) luma0 = 0;
            scaled_y0 = g_luma_x298[luma0];
            r = clip8((scaled_y0 + red_add) >> 8);
            g = clip8((scaled_y0 + green_add) >> 8);
            b = clip8((scaled_y0 + blue_add) >> 8);
            dr[x] = (uint8_t)(lut_r[t0][r] + lut_g[t0][g] + lut_b[t0][b]);
        }
    }
}

void mr_yuv420_dither8(const uint8_t *y_plane, int y_stride,
                       const uint8_t *u_plane, int u_stride,
                       const uint8_t *v_plane, int v_stride,
                       int width, int height, int vscale,
                       uint8_t *out, int out_stride, int y_base)
{
    mr_yuv420_dither_indexed(y_plane, y_stride, u_plane, u_stride, v_plane,
                             v_stride, width, height, vscale, 8, out,
                             out_stride, y_base);
}

void mr_yuv420_dither_indexed_resize(const uint8_t *y_plane, int y_stride,
                                     const uint8_t *u_plane, int u_stride,
                                     const uint8_t *v_plane, int v_stride,
                                     int width, int height, int depth,
                                     uint8_t *out, int dst_w, int dst_h,
                                     int out_stride, int y_base)
{
    int xq, xr, sx0, xerr0, yq, yr, sy, yerr, oy;
    if (!y_plane || !u_plane || !v_plane || !out ||
        width <= 0 || height <= 0 || dst_w <= 0 || dst_h <= 0)
        return;
    if (depth != 4 && depth != 5) depth = 8;
    if (!g_yuv_tables_ready) build_yuv_tables();
    if (dither_lut_depth != depth) build_dither_lut(depth);

    xq = width / dst_w; xr = width % dst_w;
    sx0 = (width / 2) / dst_w; xerr0 = (width / 2) % dst_w;
    yq = height / dst_h; yr = height % dst_h;
    sy = (height / 2) / dst_h; yerr = (height / 2) % dst_h;

    for (oy = 0; oy < dst_h; oy++) {
        const uint8_t *src_y = y_plane + (size_t)sy * y_stride;
        const uint8_t *src_u = u_plane + (size_t)(sy >> 1) * u_stride;
        const uint8_t *src_v = v_plane + (size_t)(sy >> 1) * v_stride;
        uint8_t *dr = out + (size_t)oy * out_stride;
        const uint8_t *threshold = bayer4[(y_base + oy) & 3];
        int ox, sx = sx0, xerr = xerr0, cached_sx = -1;
        int r = 0, g = 0, b = 0;

        for (ox = 0; ox < dst_w; ox++) {
            int t = threshold[ox & 3];
            /* Nearest-neighbour upscales repeat each source pixel. Convert a
             * repeated pixel only once, but retain the destination-specific
             * Bayer threshold so output stays bit-exact. The common 256->640
             * AGA fit therefore performs 256 YUV->RGB conversions per row,
             * not 640. Row bases are also hoisted out of the pixel loop. */
            if (sx != cached_sx) {
                unsigned uu = src_u[sx >> 1], vv = src_v[sx >> 1];
                int red_add = g_e_x409[vv] + 128;
                int green_add = g_d_xm100[uu] + g_e_xm208[vv] + 128;
                int blue_add = g_d_x516[uu] + 128;
                int luma = (int)src_y[sx] - 16;
                int scaled_y;
                if (luma < 0) luma = 0;
                scaled_y = g_luma_x298[luma];
                r = clip8((scaled_y + red_add) >> 8);
                g = clip8((scaled_y + green_add) >> 8);
                b = clip8((scaled_y + blue_add) >> 8);
                cached_sx = sx;
            }
            dr[ox] = (uint8_t)(lut_r[t][r] + lut_g[t][g] + lut_b[t][b]);
            sx += xq;
            xerr += xr;
            if (xerr >= dst_w) { xerr -= dst_w; sx++; }
        }

        sy += yq;
        yerr += yr;
        if (yerr >= dst_h) { yerr -= dst_h; sy++; }
    }
}

void mr_yuv420_dither8_resize(const uint8_t *y_plane, int y_stride,
                              const uint8_t *u_plane, int u_stride,
                              const uint8_t *v_plane, int v_stride,
                              int width, int height,
                              uint8_t *out, int dst_w, int dst_h,
                              int out_stride, int y_base)
{
    mr_yuv420_dither_indexed_resize(y_plane, y_stride, u_plane, u_stride,
                                    v_plane, v_stride, width, height, 8, out,
                                    dst_w, dst_h, out_stride, y_base);
}

/* Experimental fused resize/YUV/dither/five-plane output; no chunky frame. */
void mr_yuv420_fused32_c(const uint8_t *y_plane, int y_stride,
                                     const uint8_t *u_plane, int u_stride,
                                     const uint8_t *v_plane, int v_stride,
                                     int width, int height,
                                     uint8_t *out, int dst_w, int dst_h,
                                     int padded_width, int y_base)
{
    int depth = 5;
    size_t plane_size = (size_t)(padded_width / 8) * dst_h;
    int left = (padded_width - dst_w) / 2;
    int xq, xr, sx0, xerr0, yq, yr, sy, yerr, oy;
    if (!y_plane || !u_plane || !v_plane || !out ||
        width <= 0 || height <= 0 || dst_w <= 0 || dst_h <= 0)
        return;
    if (depth != 4 && depth != 5) depth = 8;
    if (!g_yuv_tables_ready) build_yuv_tables();
    if (dither_lut_depth != depth) build_dither_lut(depth);

    if (padded_width < dst_w || (padded_width & 31)) return;
    memset(out, 0, plane_size * 5);
    xq = width / dst_w; xr = width % dst_w;
    sx0 = (width / 2) / dst_w; xerr0 = (width / 2) % dst_w;
    yq = height / dst_h; yr = height % dst_h;
    sy = (height / 2) / dst_h; yerr = (height / 2) % dst_h;

    for (oy = 0; oy < dst_h; oy++) {
        const uint8_t *src_y = y_plane + (size_t)sy * y_stride;
        const uint8_t *src_u = u_plane + (size_t)(sy >> 1) * u_stride;
        const uint8_t *src_v = v_plane + (size_t)(sy >> 1) * v_stride;
        uint8_t *dr = out + (size_t)oy * (padded_width / 8);
        const uint8_t *threshold = bayer4[(y_base + oy) & 3];
        uint32_t bits[5] = {0, 0, 0, 0, 0};
        int ox, sx = sx0, xerr = xerr0, cached_sx = -1;
        int r = 0, g = 0, b = 0;

        for (ox = 0; ox < dst_w; ox++) {
            int t = threshold[ox & 3];
            /* Nearest-neighbour upscales repeat each source pixel. Convert a
             * repeated pixel only once, but retain the destination-specific
             * Bayer threshold so output stays bit-exact. The common 256->640
             * AGA fit therefore performs 256 YUV->RGB conversions per row,
             * not 640. Row bases are also hoisted out of the pixel loop. */
            if (sx != cached_sx) {
                unsigned uu = src_u[sx >> 1], vv = src_v[sx >> 1];
                int red_add = g_e_x409[vv] + 128;
                int green_add = g_d_xm100[uu] + g_e_xm208[vv] + 128;
                int blue_add = g_d_x516[uu] + 128;
                int luma = (int)src_y[sx] - 16;
                int scaled_y;
                if (luma < 0) luma = 0;
                scaled_y = g_luma_x298[luma];
                r = clip8((scaled_y + red_add) >> 8);
                g = clip8((scaled_y + green_add) >> 8);
                b = clip8((scaled_y + blue_add) >> 8);
                cached_sx = sx;
            }
            {
                unsigned index = lut_r[t][r] + lut_g[t][g] + lut_b[t][b];
                int px = ox + left, p;
                for (p = 0; p < 5; p++) bits[p] = (bits[p] << 1) | ((index >> p) & 1);
                if ((px & 31) == 31 || ox == dst_w - 1) {
                    int shift = 31 - (px & 31);
                    for (p = 0; p < 5; p++) {
                        uint32_t word = bits[p] << shift;
                        uint8_t *d = dr + p * plane_size + (px / 32) * 4;
                        d[0] = word >> 24; d[1] = word >> 16;
                        d[2] = word >> 8; d[3] = word;
                        bits[p] = 0;
                    }
                }
            }
            sx += xq;
            xerr += xr;
            if (xerr >= dst_w) { xerr -= dst_w; sx++; }
        }

        sy += yq;
        yerr += yr;
        if (yerr >= dst_h) { yerr -= dst_h; sy++; }
    }
}

int mr_yuv_fused32_asm_eligible(int w, int h, int dw, int dh, int pw)
{
#if defined(MR_M68K_ASM) && !defined(MR_YUV_NO_ASM)
    return w > 0 && h > 0 && dw == w && pw == w &&
           (w & 31) == 0 && dh > 0 && h % dh == 0;
#else
    (void)w; (void)h; (void)dw; (void)dh; (void)pw;
    return 0;
#endif
}
#if defined(MR_M68K_ASM) && !defined(MR_YUV_NO_ASM)
void mr_yuv420_fused32_m68k(const uint8_t *, int, const uint8_t *, int,
    const uint8_t *, int, int, int, int, uint8_t *, int, int,
    const int *, const int *, const int *, const int *, const int *,
    const uint8_t *, const uint8_t *, const uint8_t *)
    __asm__("mr_yuv420_fused32_m68k");
#endif
/* The hand kernel for the one shape it covers (see eligible above).
 * Returns 0, doing nothing, when it does not apply; mr_yuv420_fused32()
 * (mr_fused32.c) then takes another path. */
int mr_yuv420_fused32_asm(const uint8_t *y, int ys, const uint8_t *u, int us,
                          const uint8_t *v, int vs, int w, int h,
                          uint8_t *out, int dw, int dh, int pw, int y_base)
{
#if defined(MR_M68K_ASM) && !defined(MR_YUV_NO_ASM)
    if (y && u && v && out && mr_yuv_fused32_asm_eligible(w, h, dw, dh, pw)) {
        if (!g_yuv_tables_ready) build_yuv_tables();
        if (dither_lut_depth != 5) build_dither_lut(5);
        if (g_q6_depth != 5) build_q6_tables();
        mr_yuv420_fused32_m68k(y, ys, u, us, v, vs, w, dh, h / dh,
            out, pw, y_base, g_luma_x298, g_e_x409, g_d_xm100,
            g_e_xm208, g_d_x516, &lut_r[0][0], &lut_g[0][0], &lut_b[0][0]);
        return 1;
    }
#else
    (void)y; (void)ys; (void)u; (void)us; (void)v; (void)vs; (void)w; (void)h;
    (void)out; (void)dw; (void)dh; (void)pw; (void)y_base;
#endif
    return 0;
}
