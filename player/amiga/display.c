/*
 * MintVID - display front end.
 *
 * Opens the shared library bases, then tries the RTG (cybergraphics) backend
 * and falls back to AGA - so the same mrplay runs on a PiStorm/RTG box and on a
 * plain AGA machine with no RTG. display_set_force_aga() skips the RTG attempt
 * (useful for testing AGA on an RTG machine).
 */
#include "amiga_display.h"
#include "display_backend.h"
#include "chat_window.h"
#include "../core/mr_yuv.h"
#include "../core/mr_types.h"

#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/graphics.h>
#include <intuition/intuition.h>
#include <graphics/text.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Single definitions of the shared library bases (the proto inlines and the
 * backends reference these globals). */
struct IntuitionBase *IntuitionBase = NULL;
struct GfxBase       *GfxBase       = NULL;
struct Library       *CyberGfxBase  = NULL;
struct Library       *P96Base       = NULL;

static int g_force_aga = 0;
static int g_force_p96 = 0;
int g_aga_window = 0;  /* 0 off, 1 Window, 2 Window (Half); shared with
                        * display_aga_window.c */
int g_aga_ham   = 0;   /* shared with the AGA backend */
int g_aga_ham_dither = 0;  /* HAM (Dither): ordered dither on modify writes */
int g_aga_scale = 1;
int g_aga_c2p   = 3;   /* CPU-matched Kalms by default; its runtime checks
                        * fall back safely to WritePixelArray8. --wpa selects
                        * that graphics.library path explicitly. */
int g_aga_lace  = 0;
int g_aga_akiko = 0;
int g_aga_ecs_fast = 0;
int g_aga_ecs32 = 0;
int g_aga_ehb = 0;
int g_aga_copper_vdouble = 0;
int g_display_want_time = 0;  /* enable RTG geometry diagnostics (--time)   */
int g_display_fullscreen = 0;
int g_display_subtitles = 0;
int g_display_chat = 0;
int g_display_truecolour = 0;

void display_set_force_aga(int on) { g_force_aga = on; }
void display_set_force_p96(int on) { g_force_p96 = on; }
void display_set_subtitles(int on) { g_display_subtitles = on != 0; }
void display_set_aga_window(int mode)
{
    g_aga_window = mode == 2 ? 2 : mode ? 1 : 0;
}
void display_set_ham(int bits) { g_aga_ham = bits; if (bits) g_force_aga = 1; }
void display_set_ham_dither(int on) { g_aga_ham_dither = on ? 1 : 0; }
void display_set_scale(int n)  { g_aga_scale = (n == 2) ? 2 : 1; }
void display_set_c2p(int on)   { g_aga_c2p = on ? 1 : 0; }
void display_set_riva_c2p(int on) { g_aga_c2p = on ? 2 : 0; }
void display_set_kalms_c2p(int on) { g_aga_c2p = on ? 3 : 0; }
void display_set_shadow(int on) { g_aga_c2p = on ? 5 : 0; if (on) g_force_aga = 1; }
void display_set_fused32(int on) { g_aga_c2p = on ? 6 : 0; if (on) { g_force_aga = 1; g_aga_window = 0; } }
void display_set_direct_c2p(int on) { g_aga_c2p = on ? 4 : 0; }
void display_set_lace(int on)  { g_aga_lace = on ? 1 : 0; }
void display_set_akiko(int on) { g_aga_akiko = on ? 1 : 0; }
void display_set_ecs_fast(int on) {
    g_aga_ecs_fast = on ? 1 : 0;
    if (on) g_force_aga = 1;
}
void display_set_ecs32(int on) {
    g_aga_ecs32 = on ? 1 : 0;
    if (on) g_force_aga = 1;
}
void display_set_ehb(int on) {
    g_aga_ehb = on ? 1 : 0;
    if (on) g_force_aga = 1;
}
void display_set_copper_vdouble(int on) {
    g_aga_copper_vdouble = on ? 1 : 0;
}
void display_set_timing_mode(int on) { g_display_want_time = on ? 1 : 0; }
void display_set_fullscreen(int on) { g_display_fullscreen = on ? 1 : 0; }
void display_set_truecolour(int on) { g_display_truecolour = on ? 1 : 0; }

struct amiga_display {
    const display_backend *be;
    void                  *h;
    mr_display_service_fn service;
    void                  *service_opaque;
    /* The size/title display_open() was called with, kept so
     * switch_to_cgx_fallback() can reopen a different backend with the
     * same geometry after the original one is closed. */
    int                    open_w, open_h;
    char                   open_title[128];
    /* Scratch RGB24 buffer for the software fallbacks of
     * display_show_yuv422(), display_show_rgb565() and display_show_native()
     * - only allocated the
     * first time the active backend cannot take that format natively (see
     * switch_to_cgx_fallback()); NULL otherwise. */
    unsigned char         *yuv422_fallback_buf;
    size_t                 yuv422_fallback_cap;
    /* Set by switch_to_cgx_fallback() when it moves off backend_p96pip
     * specifically because that backend's own PIP fullscreen path failed
     * (not because P96 was never available at all) - the windowed PIP was
     * proven working right before that failure. display_poll_event()
     * watches for this backend leaving fullscreen again and, if so, retries
     * the PIP windowed rather than staying on CGX for the rest of the
     * session - see maybe_retry_pip_windowed(). */
    int                    pip_fallback_active;
};

static void close_libs(void)
{
    if (P96Base)       { CloseLibrary(P96Base);                         P96Base       = NULL; }
    if (CyberGfxBase)  { CloseLibrary(CyberGfxBase);                    CyberGfxBase  = NULL; }
    if (GfxBase)       { CloseLibrary((struct Library *)GfxBase);       GfxBase       = NULL; }
    if (IntuitionBase) { CloseLibrary((struct Library *)IntuitionBase); IntuitionBase = NULL; }
}

amiga_display *display_open(int w, int h, const char *title)
{
    const display_backend *order[5];
    int n = 0, i;

    IntuitionBase = (struct IntuitionBase *)
                    OpenLibrary((CONST_STRPTR)"intuition.library", 39);
    GfxBase       = (struct GfxBase *)
                    OpenLibrary((CONST_STRPTR)"graphics.library", 39);
    if (!IntuitionBase || !GfxBase) { close_libs(); return NULL; }

    /* RTG is optional; its absence is exactly when we want the AGA fallback. */
    CyberGfxBase = OpenLibrary((CONST_STRPTR)"cybergraphics.library", 40);
    /* Also optional, and only opened at all when P96 mode was explicitly
     * requested - no reason to touch it on a CGX-only or AGA-only box. */
    if (g_force_p96 && !g_force_aga)
        P96Base = OpenLibrary((CONST_STRPTR)"Picasso96API.library", 0);

    /* P96 mode (--p96) tries the PIP overlay backend first - real hardware
     * acceleration where the board/driver supports it - then falls back to
     * the older direct screen-bitmap-lock backend (backend_p96) if the PIP
     * can't open, then CGX, then AGA. This is a plain internal fallback, not
     * a separate user-facing choice: both backends serve the one "P96" mode
     * (display_set_force_p96()), so selecting P96 never loses playback,
     * only the chance at real acceleration, same discipline as the rest of
     * this chain. display_backend_name() still reports which of the two
     * actually opened ("RTG (P96 Overlay)" vs "RTG (P96)"), so a --time log
     * can tell them apart even though the user only ever picks one option.
     * backend_p96pip doesn't need CyberGfxBase at all (see its own file
     * header); backend_p96 does. */
    /* Window mode shares the Workbench screen instead of opening one; if
     * that window can't open, the normal chain below still gets a picture
     * up. */
    if (g_aga_window && !g_display_subtitles)
        order[n++] = &backend_aga_window;
    if (!g_force_aga && g_force_p96 && P96Base && !g_display_subtitles)
        order[n++] = &backend_p96pip;
    if (!g_force_aga && g_force_p96 && CyberGfxBase && P96Base)
        order[n++] = &backend_p96;
    if (!g_force_aga && CyberGfxBase) order[n++] = &backend_cgx;
    order[n++] = &backend_aga;

    for (i = 0; i < n; i++) {
        void *hh = order[i]->open(w, h, title);
        if (hh) {
            amiga_display *d = (amiga_display *)malloc(sizeof *d);
            if (!d) { order[i]->close(hh); close_libs(); return NULL; }
            d->be = order[i];
            d->h  = hh;
            d->service = NULL;
            d->service_opaque = NULL;
            d->open_w = w;
            d->open_h = h;
            snprintf(d->open_title, sizeof d->open_title, "%s",
                     (title && *title) ? title : "MintVID");
            d->yuv422_fallback_buf = NULL;
            d->yuv422_fallback_cap = 0;
            return d;
        }
    }
    close_libs();
    return NULL;
}

/*
 * A backend's toggle_fullscreen()/poll() can report display_backend.h's
 * sentinel return value 2 ("this backend's own fullscreen path failed on
 * real hardware, but it rolled back to a working windowed state") -
 * currently only backend_p96pip, whose file header documents a real
 * Voodoo3/P96 2.1 setup where neither PIP type can be opened fullscreen at
 * all. Rather than leave the caller stuck retrying the same failing PIP
 * fullscreen path forever, close that backend and open backend_cgx
 * (ordinary WritePixelArray, no hardware overlay) at the same size/title,
 * then take *that* fullscreen - CGX has none of the PIP's hardware-overlay
 * ambitions, so its own toggle_fullscreen() has no equivalent failure mode
 * to inherit.
 *
 * d->be/d->h are updated in place, so every other display_* call already
 * routes to the new backend automatically with no further caller-side
 * change - including display_show_yuv422(), whose own software fallback
 * (see below) is what lets an H.264/MPEG-2 session that chose the YUV422
 * queue path at startup keep working through a backend that has no
 * show_yuv422 of its own.
 *
 * Returns 1 if the switch (and its fullscreen toggle) succeeded, 0 if CGX
 * itself could not be opened either - in which case d->be/d->h are left
 * exactly as they were (the old, now-windowed PIP session), since a caller
 * that can't get fullscreen at all is still better off with a working
 * windowed session than none.
 */
static int switch_to_cgx_fallback(amiga_display *d)
{
    void *hh;
    const display_backend *old_be;
    void *old_h;

    if (!d || !CyberGfxBase || d->be == &backend_cgx)
        return 0;

    printf("display: P96 PIP overlay could not open fullscreen on this "
           "hardware; falling back to RTG (CGX) fullscreen\n");
    Flush(Output());

    hh = backend_cgx.open(d->open_w, d->open_h, d->open_title);
    if (!hh) {
        printf("display: CGX fallback open failed; keeping the existing "
               "windowed session\n");
        Flush(Output());
        return 0;
    }

    old_be = d->be;
    old_h = d->h;
    d->be = &backend_cgx;
    d->h = hh;
    old_be->close(old_h);
    /* The windowed PIP this replaces was proven working right up until its
     * own fullscreen attempt failed - remember that so display_poll_event()
     * can retry it once this CGX session goes back to windowed, instead of
     * settling for CGX (no hardware overlay) for the rest of the session.
     * Only meaningful when the backend being replaced was actually the PIP
     * overlay - a caller that opened this way from something else (there is
     * currently no other caller) would have nothing proven-working to
     * retry. */
    d->pip_fallback_active = (old_be == &backend_p96pip);

    if (backend_cgx.toggle_fullscreen)
        backend_cgx.toggle_fullscreen(d->h);
    return 1;
}

/*
 * Companion to switch_to_cgx_fallback(): once that fallback's CGX session
 * goes back to windowed, retry backend_p96pip windowed rather than staying
 * on CGX (with no hardware overlay) for the rest of the session - the PIP
 * was working windowed right before its fullscreen attempt failed, so
 * there is a real, working configuration worth returning to.
 *
 * g_display_fullscreen is p96pip_open()'s own "open fullscreen" switch,
 * driven by the --fullscreen CLI flag at session start - unrelated to the
 * live F-key fullscreen state this function reacts to, but read by
 * p96pip_open() regardless, so it is forced to 0 for the duration of this
 * call (and restored after) to guarantee a windowed reopen regardless of
 * how the session was originally launched.
 *
 * Called at most once per fullscreen-failure episode: d->pip_fallback_
 * active is cleared unconditionally after this runs, whether or not the
 * PIP reopen actually succeeds, so a driver that also fails to reopen PIP
 * windowed a second time is not retried every subsequent poll.
 */
static void maybe_retry_pip_windowed(amiga_display *d)
{
    void *hh;
    int saved_fullscreen;

    d->pip_fallback_active = 0;
    if (!P96Base) return;

    saved_fullscreen = g_display_fullscreen;
    g_display_fullscreen = 0;
    hh = backend_p96pip.open(d->open_w, d->open_h, d->open_title);
    g_display_fullscreen = saved_fullscreen;
    if (!hh) return;

    printf("display: back to windowed - retrying the P96 PIP overlay\n");
    Flush(Output());
    backend_cgx.close(d->h);
    d->be = &backend_p96pip;
    d->h = hh;
}

void display_show_rgb(amiga_display *d, const unsigned char *rgb,
                      int w, int h, int stride, int dy0, int dy1)
{
    if (d) d->be->show(d->h, rgb, w, h, stride, dy0, dy1,
                       d->service, d->service_opaque);
}

int display_supports_bgr24(amiga_display *d)
{
    return d && d->be->show_bgr;
}

void display_show_bgr24(amiga_display *d, const unsigned char *bgr,
                        int w, int h, int stride, int dy0, int dy1)
{
    if (d && d->be->show_bgr)
        d->be->show_bgr(d->h, bgr, w, h, stride, dy0, dy1,
                        d->service, d->service_opaque);
}

int display_supports_rgb565(amiga_display *d)
{
    return d && d->be->show_rgb565 && d->be->supports_rgb565 &&
           d->be->supports_rgb565(d->h);
}

/* The fallbacks' RGB24 scratch frame, w x h; NULL if it cannot grow. */
static unsigned char *fallback_rgb(amiga_display *d, int w, int h)
{
    size_t need = (size_t)w * 3u * (size_t)h;
    unsigned char *p;
    if (d->yuv422_fallback_cap < need) {
        p = (unsigned char *)realloc(d->yuv422_fallback_buf, need);
        if (!p) return NULL;
        d->yuv422_fallback_buf = p;
        d->yuv422_fallback_cap = need;
    }
    return d->yuv422_fallback_buf;
}

/* One RGB565 pixel to RGB24, each field's top bits replicated into its low
 * bits. */
static void unpack_rgb565(unsigned v, unsigned char *o)
{
    unsigned r = (v >> 11) & 31, g = (v >> 5) & 63, b = v & 31;
    o[0] = (unsigned char)((r << 3) | (r >> 2));
    o[1] = (unsigned char)((g << 2) | (g >> 4));
    o[2] = (unsigned char)((b << 3) | (b >> 2));
}

void display_show_rgb565(amiga_display *d, const unsigned char *pix,
                         int w, int h, int stride, int dy0, int dy1)
{
    unsigned char *rgb;
    int x, y;

    if (!d || !pix || w <= 0 || h <= 0) return;

    if (display_supports_rgb565(d)) {
        d->be->show_rgb565(d->h, pix, w, h, stride, dy0, dy1,
                           d->service, d->service_opaque);
        return;
    }

    /* The backend or its screen changed since the queue format was chosen
     * (a fallback to CGX, or a screen that is no longer 16-bit). Unpack the
     * dirty rows to RGB24 and use the ordinary show(). Correctness only, not
     * speed. */
    if (dy0 < 0) dy0 = 0;
    if (dy1 > h) dy1 = h;
    if (dy1 <= dy0) return;
    rgb = fallback_rgb(d, w, h);
    if (!rgb) return;
    for (y = dy0; y < dy1; y++) {
        const UWORD *src = (const UWORD *)(pix + (size_t)y * (size_t)stride);
        unsigned char *o = rgb + (size_t)y * (size_t)w * 3u;
        for (x = 0; x < w; x++, o += 3)
            unpack_rgb565(src[x], o);
    }
    display_show_rgb(d, rgb, w, h, w * 3, dy0, dy1);
}

int display_native_format(amiga_display *d)
{
    if (!d || !d->be->native_format || !d->be->show_native) return -1;
    return d->be->native_format(d->h);
}

void display_show_native(amiga_display *d, int fmt, const unsigned char *pix,
                         int w, int h, int stride, int dy0, int dy1)
{
    unsigned char *rgb;
    int x, y;

    if (!d || !pix || w <= 0 || h <= 0) return;

    if (display_native_format(d) == fmt) {
        d->be->show_native(d->h, fmt, pix, w, h, stride, dy0, dy1,
                           d->service, d->service_opaque);
        return;
    }
    if (fmt == MR_PIX_RGB24) {
        display_show_rgb(d, pix, w, h, stride, dy0, dy1);
        return;
    }
    if (fmt == MR_PIX_BGR24 && display_supports_bgr24(d)) {
        display_show_bgr24(d, pix, w, h, stride, dy0, dy1);
        return;
    }

    /* The backend or its screen changed since the decoder was asked for
     * this layout, as for display_show_rgb565(). */
    if (dy0 < 0) dy0 = 0;
    if (dy1 > h) dy1 = h;
    if (dy1 <= dy0) return;
    rgb = fallback_rgb(d, w, h);
    if (!rgb) return;
    for (y = dy0; y < dy1; y++) {
        const unsigned char *s = pix + (size_t)y * (size_t)stride;
        unsigned char *o = rgb + (size_t)y * (size_t)w * 3u;
        switch (fmt) {
        case MR_PIX_BGR24:
        case MR_PIX_BGRA32: {
            int step = fmt == MR_PIX_BGR24 ? 3 : 4;
            for (x = 0; x < w; x++, s += step, o += 3) {
                o[0] = s[2];
                o[1] = s[1];
                o[2] = s[0];
            }
            break;
        }
        case MR_PIX_RGB565LE:
            for (x = 0; x < w; x++, s += 2, o += 3)
                unpack_rgb565((unsigned)s[0] | ((unsigned)s[1] << 8), o);
            break;
        default:
            return;
        }
    }
    display_show_rgb(d, rgb, w, h, w * 3, dy0, dy1);
}

int display_supports_yuv422(amiga_display *d)
{
    return d && d->be->show_yuv422 && d->be->supports_yuv422 &&
           d->be->supports_yuv422(d->h);
}

void display_show_yuv422(amiga_display *d, const unsigned char *yuv,
                         int w, int h, int stride, int dy0, int dy1)
{
    unsigned char *rgb;

    if (!d || !yuv || w <= 0 || h <= 0) return;

    if (d->be->show_yuv422) {
        d->be->show_yuv422(d->h, yuv, w, h, stride, dy0, dy1,
                           d->service, d->service_opaque);
        return;
    }

    /* switch_to_cgx_fallback() moved the active backend away from the P96
     * PIP overlay mid-session; the new backend (CGX/AGA) has no
     * show_yuv422 of its own, so unpack to RGB24 here and forward to its
     * ordinary show() - see amiga_display.h's own doc on this function and
     * core/mr_yuv.c's mr_y4u2v2_to_rgb24(). The whole frame is converted
     * (not just [dy0,dy1)) for simplicity: this path only exists as a
     * last-resort correctness fallback once real hardware overlay is
     * already unavailable, not a performance-sensitive one. */
    rgb = fallback_rgb(d, w, h);
    if (!rgb || !mr_y4u2v2_to_rgb24(rgb, w * 3, yuv, stride, w, h))
        return;
    display_show_rgb(d, rgb, w, h, w * 3, dy0, dy1);
}

void display_set_service(amiga_display *d, mr_display_service_fn fn,
                         void *opaque)
{
    if (d) { d->service = fn; d->service_opaque = opaque; }
}

int display_supports_indexed(amiga_display *d, int *indexed_depth)
{
    return d && d->be->supports_indexed &&
           d->be->supports_indexed(d->h, indexed_depth);
}

void display_show_indexed(amiga_display *d, const unsigned char *idx,
                          int w, int h, int idx_stride, int dy0, int dy1)
{
    if (d && d->be->show_indexed)
        d->be->show_indexed(d->h, idx, w, h, idx_stride, dy0, dy1,
                            d->service, d->service_opaque);
}

int display_supports_yuv_indexed(amiga_display *d, int src_w, int src_h,
                                 int *dst_w, int *dst_h, int *vscale,
                                 int *indexed_depth, int *ham)
{
    if (ham) *ham = 0;
    return d && d->be->supports_yuv_indexed &&
           d->be->supports_yuv_indexed(d->h, src_w, src_h, dst_w, dst_h,
                                       vscale, indexed_depth, ham);
}

int display_present_size(amiga_display *d, int src_w, int src_h,
                         int *w, int *h)
{
    return d && d->be->present_size &&
           d->be->present_size(d->h, src_w, src_h, w, h);
}

int display_rtg_frame_timing(amiga_display *d, mr_display_timing *timing)
{
    return d && d->be->timing ? d->be->timing(d->h, timing) : 0;
}

int display_toggle_fullscreen(amiga_display *d)
{
    int r;
    if (!d || !d->be->toggle_fullscreen) return 0;
    r = d->be->toggle_fullscreen(d->h);
    if (r == 2)
        return switch_to_cgx_fallback(d);
    return r;
}

int display_poll_event(amiga_display *d)
{
    int ev;
    if (!d) return MR_EV_QUIT;
    ev = d->be->poll(d->h);
    if (ev == MR_EV_RENDERER_SWITCH) {
        /* Whether or not the CGX fallback itself succeeds, the previous
         * backend is left in a known-working (windowed) state by the
         * p96pip_toggle_fullscreen() call that produced this event - so
         * either way there is a working session to keep playing, not a
         * reason to quit. */
        switch_to_cgx_fallback(d);
        return MR_EV_NONE;
    }
    /* Every poll is cheap insurance against staying on CGX (no hardware
     * overlay) longer than necessary: once the fallback CGX session
     * (entered only because PIP fullscreen failed) goes back to windowed -
     * via its own F-key handling inside cgx_poll(), which display.c has no
     * other way to observe - retry the PIP once. See maybe_retry_pip_
     * windowed()'s own comment for why this is safe to attempt repeatedly
     * until the flag clears itself. */
    if (d->pip_fallback_active && d->be == &backend_cgx &&
        backend_cgx.is_fullscreen && !backend_cgx.is_fullscreen(d->h))
        maybe_retry_pip_windowed(d);
    return ev;
}

unsigned long display_wait_mask(amiga_display *d)
{
    return (d && d->be->wait_mask) ? d->be->wait_mask(d->h) : 0;
}

void display_show_subtitle(amiga_display *d, const char *text)
{
    if (d && d->be->subtitle) d->be->subtitle(d->h, text);
}

void display_set_chat(int on) { g_display_chat = on != 0; }

/* A backend that cannot put chat beside its picture (RTG, the AGA window
 * modes) gets a chat window of its own (chat_window.c). */
int display_chat_size(amiga_display *d, int *cols, int *rows)
{
    if (!d || !g_display_chat) return 0;
    if (d->be->chat_size) return d->be->chat_size(d->h, cols, rows);
    return chat_window_size(cols, rows);
}

void display_show_chat(amiga_display *d, const struct mr_chat_row *rows,
                       int count, const struct mr_emotes *emotes)
{
    if (!d || !g_display_chat) return;
    if (d->be->show_chat) d->be->show_chat(d->h, rows, count, emotes);
    else if (!d->be->chat_size) chat_window_show(rows, count, emotes);
}

/* 16 pixels, or 32 where a pixel is half as wide; 0 when emotes cannot be
 * drawn. */
int display_chat_emote_cols(amiga_display *d)
{
    int cols = 0, rows;
    if (d && g_display_chat && !d->be->chat_size)
        return chat_window_emote_cols();
    return display_chat_size(d, &cols, &rows) && cols > 40 ? 4 : 2;
}

int display_video_height(int height)
{
    if (g_display_subtitles && height > MR_SUBTITLE_BAND_HEIGHT)
        return height - MR_SUBTITLE_BAND_HEIGHT;
    return height;
}

void display_draw_subtitle(struct Window *win, int x, int bottom, int width,
                           const char *text, mr_subtitle_band *band)
{
    struct RastPort *rp = win->RPort;
    struct ColorMap *map = win->WScreen->ViewPort.ColorMap;
    int top = bottom - MR_SUBTITLE_BAND_HEIGHT;
    int baseline;
    LONG black, white;
    if (band->valid && text == band->text && x == band->x &&
        top == band->y && width == band->width) return;
    band->text = text;
    band->valid = 1;
    band->x = x; band->y = top; band->width = width;
    if (!rp || !rp->Font || width < 16 || top < win->BorderTop) return;
    black = map ? FindColor(map, 0, 0, 0, -1) : 0;
    white = map ? FindColor(map, ~0UL, ~0UL, ~0UL, -1) : 1;
    SetAPen(rp, black >= 0 ? black : 0);
    SetDrMd(rp, JAM1);
    RectFill(rp, x, top, x + width - 1, bottom - 1);
    SetAPen(rp, white >= 0 ? white : 1);
    baseline = top + 2 + rp->Font->tf_Baseline;
    while (text && *text && baseline < bottom - 1) {
        char line[96];
        struct TextExtent extent;
        unsigned n = 0, fit;
        while (*text && *text != '\n' && n < sizeof line) {
            unsigned c = (unsigned char)*text++;
            if ((c == 0xc2 || c == 0xc3) &&
                ((unsigned char)*text & 0xc0) == 0x80) {
                c = ((c & 3) << 6) | ((unsigned char)*text++ & 0x3f);
            } else if (c >= 0x80) {
                c = '?';
                while (((unsigned char)*text & 0xc0) == 0x80) ++text;
            }
            line[n++] = c >= 32 ? (char)c : ' ';
        }
        fit = n ? TextFit(rp, (CONST_STRPTR)line, n, &extent, NULL, 1,
                          width - 8, rp->Font->tf_YSize) : 0;
        if (fit) {
            Move(rp, x + (width - extent.te_Width) / 2, baseline);
            Text(rp, (CONST_STRPTR)line, fit);
        }
        while (*text && *text != '\n') ++text;
        if (*text) ++text;
        baseline += rp->Font->tf_YSize;
    }
    WaitBlit();
}

void display_set_status(amiga_display *d, const char *text)
{
    if (d && d->be->status) d->be->status(d->h, text);
}

void display_set_clock(amiga_display *d, const char *text)
{
    if (d && d->be->clock) d->be->clock(d->h, text);
}

void display_close(amiga_display *d)
{
    if (!d) return;
    chat_window_close();
    d->be->close(d->h);
    free(d->yuv422_fallback_buf);
    free(d);
    close_libs();
}

const char *display_backend_name(amiga_display *d)
{
    return d ? d->be->name : "none";
}
