/*
 * MintVID - AGA (planar) display backend.
 *
 * Opens a custom screen and blits each frame through a portable pixel encoder
 * (16/32/256-colour dither / HAM8 / HAM6) plus a chunky->planar step. The default
 * CPU-matched Kalms conversion is the default. --wpa selects WritePixelArray8,
 * --c2p selects the portable mr_c2p8, and --riva-c2p selects an opt-in
 * 32-pixel, direct-to-plane variant for hardware measurement. Kalms includes
 * fused 2x2 output and a 040/060 HAM6 path where the geometry permits it; an
 * incompatible bitmap or geometry falls back safely to WritePixelArray8.
 * --direct-c2p (mr_c2p_mode MR_C2P_DIRECT, g_aga_c2p == 4, 040/060 only)
 * removes the chunky/C2P split entirely for the common plain 1:1 8-plane
 * AGA case: one hand-written kernel dithers straight to the final
 * plane-major image, 32 pixels at a time - see
 * core/mr_yuv_dither_planar_direct_m68k.S and aga_supports_yuv_indexed()'s
 * own direct-planar branch. Falls back to WritePixelArray8 like an
 * incompatible Kalms request whenever the geometry doesn't qualify.
 *
 * --copper-vdouble (display_set_copper_vdouble(), g_aga_copper_vdouble) is a
 * different kind of opt-in: for the scale==2 (--2x) case it skips vertically
 * duplicating every encoded row in software and lets a copper list, built
 * once when the screen opens, repeat each already-doubled-width row a
 * second time on the real raster by rewinding BPLxPT back to the previous
 * row's address for every other displayed scanline (Agnus auto-increments
 * BPLxPT by one row after every displayed line regardless of copper
 * activity, so overriding only the "repeat" line is enough - see
 * build_copper_vdouble()'s own comment for the full derivation). This halves
 * the rows aga_show() has to dither/encode and C2P for scale==2, at the
 * cost of depending on exact raster timing this dev host has no way to
 * check: there is no AmigaOS toolchain here at all (unlike every other
 * Amiga-only file in this tree, this one can't even be syntax-checked, let
 * alone cross-built for qemu), so build_copper_vdouble() and its call sites
 * in aga_blit()/aga_show() started out unverified below the level of "reads
 * as correct C to a human". It only ever activates for a plain c2p/riva-c2p/
 * Akiko geometry (kalms_kind == KALMS_NONE, checked in aga_open()): Kalms'
 * hand-tuned kernels compute their own row addressing from the bitmap's
 * real BytesPerRow and have no way to take an arbitrary output stride, and
 * WritePixelArray8's rectangle-of-Y-coordinates API has no stride concept
 * at all to double, so both are excluded rather than force-fit.
 *
 * CONFIRMED WORKING on real AGA hardware (--c2p/"Portable", --2x,
 * copper_vdouble active): the picture is correct for the whole duration of
 * playback - the WAIT/MOVE mechanism itself, the TopEdge raster anchor, and
 * the doubled-stride plumbing through aga_blit()/aga_show() are all
 * validated by that run - and the player now exits cleanly afterwards too.
 * Getting there took two attempts at the shutdown half specifically:
 *
 *   - First attempt: aga_close() used to call FreeVPortCopLists()+
 *     RethinkDisplay() on the screen while it was still fully open and
 *     active, before the normal WaitBlit/CloseWindow/CloseScreen sequence -
 *     suspected as the cause of a Guru 81000005 (CPU Zero Divide) on exit,
 *     so removed outright rather than reordered. Did not fix it - the same
 *     crash recurred on a retest, meaning CloseScreen() itself was choking
 *     on a screen whose ViewPort.UCopIns still pointed at the custom list,
 *     not (only) the explicit call this removed.
 *   - Second attempt (current code, confirmed fixed): an explicit five-step
 *     lifecycle in aga_close() - stop blits and close the window first;
 *     detach the custom list by clearing ViewPort.UCopIns directly;
 *     rebuild/restore the display with RethinkDisplay() while the window is
 *     already gone and the ViewPort is back to plain, *before*
 *     CloseScreen() ever runs; only then close the screen; and only then
 *     free the three manually AllocMem()'d blocks (s->ucop/ucop_cl/ucop_ci)
 *     exactly once, since nothing else frees them now that
 *     FreeVPortCopLists() is never called at all. See aga_close()'s own
 *     comment for the full reasoning - a real-hardware retest confirmed no
 *     crash on exit.
 *
 * Not yet exercised on real hardware: ECS/OCS (only AGA has been tested),
 * --riva-c2p or --cd32 as the qualifying c2p backend (only --c2p/"Portable"
 * has), and interaction with --lace (excluded from eligibility entirely, so
 * untested by construction rather than merely unconfirmed).
 *
 * EXPERIMENTAL: HAM6/HAM8 copper-assisted vertical doubling. The same
 * mechanism was extended to HAM6 and HAM8 (aga_open()'s copper_vdouble
 * eligibility test below no longer excludes s->ham outright - it now only
 * requires HAM8 to have real AGA, same as HAM8 itself already requires
 * earlier in aga_open()). This is a genuine change of what gets displayed
 * twice, not just a relaxed condition, so it earned its own correctness
 * argument rather than inheriting the indexed case's by assumption:
 *
 *   - build_copper_vdouble() itself needed no change at all. It only ever
 *     repeats bitplane *addresses* for `depth` planes/row - it has no idea
 *     whether those bitplanes hold palette indices or HAM control/data
 *     bytes, so the exact same WAIT/rewind-BPLxPT list that is already
 *     confirmed correct for indexed output works unmodified for HAM8's 8
 *     planes or HAM6's 6.
 *   - The real question is whether repeating a HAM row's *encoded bytes*
 *     unchanged on the next physical scanline reproduces the identical
 *     decoded pixels there - i.e. whether HAM's hold-and-modify state is
 *     genuinely independent from one raster line to the next. It is:
 *     core/mr_ham.c's encoder and decoder both reset held R/G/B to (0,0,0)
 *     at the start of every row ("held colour (line start = 0)"), matching
 *     real AGA hardware's own per-scanline HAM reset - this project's
 *     existing ffmpeg-validated HAM dither already depends on that being
 *     true, it is not a new assumption introduced here. Given that, decoding
 *     a row is a pure function of that row's own bytes with no carry-in from
 *     the row above, so displaying the same bytes on a second scanline must
 *     decode to the same pixels there too.
 *   - Horizontal doubling (mr_scale2x_u8_horiz() under copper_vdouble,
 *     mr_scale2x_u8() otherwise - both already generic over indexed vs. HAM
 *     bytes, unchanged by this extension) duplicates each encoded HAM byte
 *     immediately after itself. This is also provably safe: HAM's control
 *     codes are 00 (select a fresh base colour - fully determined by the
 *     byte alone, independent of any prior state) or a modify code that
 *     holds two channels and sets the third to an *absolute* data value
 *     (never a delta). Applying either kind of code a second time, with the
 *     state it just produced as input, reproduces the exact same output: a
 *     select code re-selects the same colour; a modify code re-sets the same
 *     channel to the same absolute value while the other two channels stay
 *     held at what the first application already set them to. So the pair
 *     (original byte, duplicate byte) always decodes to (colour X, colour X)
 *     - which is exactly what horizontal 2x is supposed to produce.
 *
 * Both arguments are pure state-machine reasoning about mr_ham.c's own
 * documented semantics, not something this dev host can execute against
 * real Denise hardware - HAM8 in particular changes register-level colour
 * generation, not just which bytes end up in which planes, so treat this as
 * unverified below the level of "the state machine says this must be
 * correct" until a real A1200 run confirms it, exactly like the indexed case
 * before its own hardware pass. Kalms is still excluded for HAM the same way
 * it always was (kalms_kind == KALMS_NONE is still required): HAM6/HAM8
 * Kalms kernels compute their own row addressing from the bitmap's real
 * BytesPerRow with no arbitrary output stride to double, the same reason
 * Kalms is excluded for indexed output.
 */
#include "amiga_display.h"
#include "display_backend.h"
#include "mr_akiko.h"
#include "../core/mr_dither.h"
#include "../core/mr_twitch_chat.h"
#include "../core/mr_emotes.h"
#include "../core/mr_ham.h"
#include "../core/mr_scale.h"
#include "../core/mr_c2p.h"
#include "../core/mr_yuv_planar_queue.h"
#include "../core/mr_yuv_dither.h"
#ifdef MR_KALMS_040
#include "../vendor/kalms-c2p/normal/c2p1x1_8_c5_040.h"
#include "../vendor/kalms-c2p/bitmap/c2p1x1_8_c5_bm_040.h"
#include "../vendor/kalms-c2p/bitmap/c2p1x1_6_c5_bm_040.h"
#else
#include "../vendor/kalms-c2p/normal/c2p1x1_8_c5_030.h"
#endif
#include "../vendor/kalms-c2p/bitmap/c2p2x2_8_c5_bm.h"

#include <exec/types.h>
#include <exec/memory.h>
#include <intuition/intuition.h>
#include <intuition/screens.h>
#include <graphics/gfx.h>
#include <graphics/gfxbase.h>
#include <graphics/rastport.h>
#include <graphics/view.h>
#include <graphics/copper.h>
#include <graphics/displayinfo.h>
#include <hardware/custom.h>

#include <proto/exec.h>
#include <proto/intuition.h>
#include <proto/graphics.h>

#include <stddef.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#define ESC_RAWKEY 0x45

enum {
    KALMS_NONE = 0,
    KALMS_1X1_8,
    KALMS_1X1_8_BM,
    KALMS_2X2_8,
    KALMS_1X1_6
};

/* Encode vs blit time, for mrplay --time. */
static clock_t s_enc = 0, s_blit = 0, s_frame_enc = 0, s_frame_blit = 0;
static int s_kalms_active = 0;
void display_aga_timing(unsigned long *enc_ms, unsigned long *blit_ms)
{
    if (enc_ms)  *enc_ms  = (unsigned long)(s_enc  * 1000 / CLOCKS_PER_SEC);
    if (blit_ms) *blit_ms = (unsigned long)(s_blit * 1000 / CLOCKS_PER_SEC);
}
void display_aga_frame_timing(unsigned long *enc_ms, unsigned long *blit_ms)
{
    if (enc_ms)  *enc_ms  = (unsigned long)(s_frame_enc  * 1000 / CLOCKS_PER_SEC);
    if (blit_ms) *blit_ms = (unsigned long)(s_frame_blit * 1000 / CLOCKS_PER_SEC);
}

/* Effective (post-negotiation) mode of the currently-open AGA screen, for
 * mrplay --time's "AGA path:" diagnostic. Deliberately captures what
 * aga_open() actually settled on (e.g. HAM8 downgraded to HAM6 on non-AGA
 * chipset, ECS/OCS forcing depth 5, a requested resolution that did or did
 * not need a resize) rather than the raw --ham/--2x/--c2p command-line
 * request, since aga_supports_indexed()/aga_supports_yuv_indexed() gate on
 * exactly these effective fields and a mismatch between what was asked for
 * and what was granted is the whole point of the diagnostic. */
static int s_diag_depth = -1, s_diag_ham = 0, s_diag_ehb = 0, s_diag_scale = 1, s_diag_resize = 0;
static const char *s_diag_c2p = "standard";
static const char *s_diag_chipset = "OCS";
/* Whether --copper-vdouble is not just requested but actually engaged for
 * the currently open screen (s->copper_vdouble, captured at aga_open() time)
 * - see the "requested but doesn't qualify" printf in aga_open() for the
 * runtime message this mirrors. Combined with s_diag_ham above, this is what
 * lets mrplay --time's "AGA path:" line answer "was HAM copper doubling
 * really active" rather than merely "was it asked for". */
static int s_diag_copper = 0;
void display_aga_describe(int *depth, int *ham, int *scale, int *resize,
                          const char **c2p, const char **chipset,
                          int *copper, int *ehb)
{
    if (depth)   *depth   = s_diag_depth;
    if (ham)     *ham     = s_diag_ham;
    if (scale)   *scale   = s_diag_scale;
    if (resize)  *resize  = s_diag_resize;
    if (c2p)     *c2p     = s_diag_c2p;
    if (chipset) *chipset = s_diag_chipset;
    if (copper)  *copper  = s_diag_copper;
    if (ehb)     *ehb     = s_diag_ehb;
}

int display_aga_kalms_timing(unsigned long *conversion_ms)
{
    if (conversion_ms)
        *conversion_ms = (unsigned long)(s_blit * 1000 / CLOCKS_PER_SEC);
    return s_kalms_active;
}

/* Chat rows under the picture, in topaz 8 */
#define CHAT_GAP         4
#define CHAT_FONT_WIDTH  8
#define CHAT_FONT_HEIGHT 8
#define CHAT_ROWS_MIN    4
#define CHAT_PENS        6

typedef struct {
    struct Screen  *scr;
    struct Window  *win;
    mr_subtitle_band subtitle;
    struct TextFont *chat_font;     /* NULL: no room for chat, or not asked  */
    int             chat_y, chat_cols, chat_rows;
    LONG            chat_black, chat_white, chat_pens[CHAT_PENS];
    /* What each 8-pixel line shows: a row, or the top of the tall row whose
     * text is on the next line. */
    mr_chat_row     chat_shown[MR_CHAT_ROWS_MAX];
    UBYTE           chat_top[MR_CHAT_ROWS_MAX];
    UBYTE          *emote_pens;     /* 16 rows of 16 or 32 for each emote    */
    UBYTE          *emote_ready;
    int             emote_count;
    struct BitMap  *emote_bm;       /* scratch line for WritePixelArray8()   */
    struct RastPort temprp;      /* only used on the WritePixelArray8 path  */
    struct BitMap  *tempbm;
    unsigned char  *enc;         /* 1x encode buffer (scale==2 only)        */
    unsigned char  *enc_alloc;   /* allocation base for aligned enc         */
    unsigned char  *chunky;      /* pw*dh pixels to blit                     */
    unsigned char  *chunky_alloc;/* allocation base for aligned chunky      */
    unsigned char  *scaled;      /* resized RGB (resize only)                */
    int             w, h;
    int             dw, dh;      /* displayed size                          */
    int             pw;          /* chunky row stride (>= dw)               */
    int             depth;
    int             x0, y0, x0byte;
    int             ham, ehb, scale, resize, use_c2p, use_riva_c2p, use_akiko;
    int             ham_dither;     /* HAM (Dither), captured at open    */
    int             kalms_kind;
    long            kalms_plane_spacing;
    int             kalms_src_width; /* aligned C2P input width             */
    int             kalms_pad_left;  /* black source pixels before picture  */
    int             kalms_x0;        /* destination x of padded rectangle   */
    int             copper_vdouble;  /* see the file header comment          */
    struct UCopList *ucop;           /* NULL unless copper_vdouble is active */
    struct CopList  *ucop_cl;        /* AllocMem'd alongside ucop - same      */
    struct CopIns   *ucop_ci;        /* lifetime, freed together, once, in    */
    int              ucop_ninst;     /* aga_close()/aga_open()'s fail: path.  */
    uint8_t *fast_planes, *plane_shadow;
    ULONG fast_bytes;
    int shadow_valid;
    int             quit;
} aga_state;

/* Lay a source rectangle out inside the alignment padding required by a
 * bitmap Kalms kernel without moving the visible picture. The left padding
 * is increased only when right-only padding would run beyond the screen.
 * left_align is 8 source pixels for 1x1 and 4 for 2x2, keeping the resulting
 * destination x on the kernels' required eight-pixel boundary. */
static int kalms_padded_layout(int screen_w, int visible_x, int source_w,
                               int scale, int width_align, int left_align,
                               int *padded_w, int *pad_left, int *kernel_x)
{
    int pw, left = 0, overflow;
    if (screen_w <= 0 || visible_x < 0 || source_w <= 0 || scale <= 0)
        return 0;
    pw = (source_w + width_align - 1) & ~(width_align - 1);
    overflow = visible_x + pw * scale - screen_w;
    if (overflow > 0) {
        left = (overflow + scale - 1) / scale;
        left = (left + left_align - 1) & ~(left_align - 1);
    }
    if (left > pw - source_w || left * scale > visible_x)
        return 0;
    *padded_w = pw;
    *pad_left = left;
    *kernel_x = visible_x - left * scale;
    return ((*kernel_x & 7) == 0 && *kernel_x + pw * scale <= screen_w);
}

static int aga_chunky_visible_offset(const aga_state *s)
{
    if (s->kalms_kind == KALMS_1X1_8) return s->x0;
    if (s->kalms_kind == KALMS_1X1_8_BM) return s->kalms_pad_left;
    return 0;
}

/* Kalms recommends a 16-byte chunky-buffer alignment on the 040/060 and
 * bitmap kernels. Keep the original allocation pointer so ordinary free()
 * remains valid on every supported Amiga C library. */
static unsigned char *alloc_aligned16(size_t bytes, unsigned char **allocation)
{
    unsigned char *raw = (unsigned char *)calloc(bytes + 15, 1);
    if (!raw) { *allocation = NULL; return NULL; }
    *allocation = raw;
    return (unsigned char *)(((ULONG)(raw + 15)) & ~15UL);
}

/*
 * CD32 Akiko hardware chunky->planar. The Akiko chip exposes a C2P port at
 * 0xB80038: feed 8 chunky longwords (32 pixels), then read back 8 planar
 * longwords (one 32-bit slice per bitplane), and store each into its plane.
 * This offloads the transpose from the 020, which is the win on a stock CD32.
 *
 * pw must be a multiple of 32 and x0byte a multiple of 4 (aga_open enforces
 * both when Akiko is active), so every plane store lands longword-aligned.
 *
 * NOTE: the plane/bit ordering of the Akiko handshake here is reconstructed
 * from documentation - it needs verifying on real CD32 hardware and may need
 * the read order (or a bit reversal) tweaked if the picture comes out garbled.
 */
#define AKIKO_C2P_REG 0xB80038
static void akiko_c2p(const uint8_t *chunky, int pw, int h, int chunky_stride,
                      int nplanes, uint8_t *const planes[], int bpr,
                      int x0byte, int y0)
{
    volatile ULONG *ak = (volatile ULONG *)AKIKO_C2P_REG;
    int nbatch = pw >> 5;                          /* 32 pixels per batch     */
    int y;
    for (y = 0; y < h; y++) {
        const ULONG *src = (const ULONG *)(chunky + (size_t)y * chunky_stride);
        int dstrow = (y0 + y) * bpr + x0byte;
        int b;
        for (b = 0; b < nbatch; b++) {
            ULONG planeword[8];
            int i, p;
            for (i = 0; i < 8; i++) *ak = *src++;        /* feed 32 chunky px */
            for (i = 0; i < 8; i++) planeword[i] = *ak;  /* 8 planar slices   */
            for (p = 0; p < nplanes; p++)
                *(ULONG *)(planes[p] + dstrow + b * 4) = planeword[p];
        }
    }
}

static int chipset_has_aga(void)
{
    return GfxBase && (GfxBase->ChipRevBits0 & GFXF_AA_LISA) != 0;
}

/* ECS Denise (GFXF_HR_DENISE) vs plain OCS Denise. Every mode-selection and
 * encoding rule above keys off chipset_has_aga() alone - OCS and ECS take
 * the same 5-plane-cube/HAM6/LORES-only-above-4-planes path deliberately,
 * since ECS's real additions over OCS (Super-Hi-Res, BPLCON3 border blank,
 * genlock audio) are none of them used here - so this is purely a name for
 * --time output and bug reports, not a second code path. */
static int chipset_has_ecs_denise(void)
{
    return GfxBase && (GfxBase->ChipRevBits0 & GFXF_HR_DENISE) != 0;
}

/*
 * Build and attach the one-time copper list behind --copper-vdouble. Called
 * once from aga_open(), after the real screen bitmap exists, for exactly
 * the geometry the file header comment restricts this to (scale==2, no HAM,
 * no lace, kalms_kind == KALMS_NONE - see build_copper_vdouble()'s only
 * caller). The bitplane addresses this list pokes never move for the life
 * of the screen, so - unlike the frame content itself - the list needs
 * building only once, not once per frame.
 *
 * The mechanism: with no copper intervention at all, Agnus's bitplane
 * fetch pointer auto-increments by exactly one row (BytesPerRow, since this
 * backend's planes are plain non-interleaved allocations with modulo 0)
 * after every *displayed* scanline, independent of copper - it is the
 * pointer's own hardware behaviour, not something a copper list drives.
 * aga_show()'s scale==2 path (in its copper_vdouble branch) writes real
 * pixel data into only the *even* physical rows of the screen bitmap
 * (source row i at bitmap row y0 + i*2) and leaves the odd rows between
 * them untouched. Left alone, Agnus would still auto-increment through
 * those odd rows and display whatever stale/black bytes happen to be
 * there. This copper list corrects exactly that: at the start of each odd
 * physical row (y0 + i*2 + 1), it rewinds BPLxPT back to the address of
 * the even row just displayed (y0 + i*2), so Agnus re-fetches and repeats
 * that row's real data instead. After finishing that repeat row, Agnus's
 * own auto-increment adds one row to the *rewound* address, landing
 * exactly on the next even row (y0 + (i+1)*2) with no further help needed
 * - which is why only the odd rows need an instruction at all; a WAIT-plus-
 * MOVE on every single row would also work but would be double the copper
 * instructions for no benefit.
 *
 * Absolute raster line numbers are needed for the WAIT, not bitmap-relative
 * ones: Screen->TopEdge is documented as this screen's vertical position
 * within the total raster/View coordinate space, so TopEdge + y0 + i*2 + 1
 * is used as that anchor. This is the one piece of this function genuinely
 * unverifiable from here - see the file header comment.
 *
 * There is no CINIT/CWAIT/CMOVE/CEND macro sugar in this NDK's
 * <graphics/copper.h> (those turned out to be a Commodore RKM *example*
 * convention this project wrongly assumed shipped as real macros - CI
 * caught it as "implicit declaration of function"). The header only
 * provides the raw struct CopIns/CopList/UCopList primitives, which this
 * function now populates directly: one struct CopIns per WAIT or MOVE,
 * built into a caller-allocated array, wrapped in one CopList/UCopList
 * pair and attached via UCopIns - the same primitives those macros would
 * have expanded to. MrgCop() itself is graphics.library-level (it takes a
 * whole struct View*, merging every screen's ViewPort at once) and is not
 * called directly here - MakeScreen()+RethinkDisplay() below are the
 * Intuition-level pair documented for exactly this "I changed a screen's
 * ViewPort" case, and call MrgCop() internally on this app's behalf. An
 * earlier version of this function passed &s->scr->ViewPort to MrgCop()
 * directly, which is a struct ViewPort*, not the struct View* MrgCop()
 * actually takes - GCC caught it as an incompatible-pointer-type warning,
 * not an error, so it slipped through the compile-only verification the
 * previous two commits relied on.
 *
 * A MOVE's DESTADDR is the target register's *offset*
 * from the custom chip base (0xDFF000), not its address, which conveniently
 * means this needs no `extern struct Custom custom;` instance at all - only
 * struct Custom's layout, to compute each bplpt[p] word's offset via
 * offsetof(). PTH is written before PTL in program order below, since
 * Agnus only latches the new 32-bit bitplane pointer into its fetch
 * counter on the PTL write.
 */
static int build_copper_vdouble(aga_state *s, int h, int depth)
{
    struct BitMap *bm;
    struct UCopList *ucl;
    struct CopList *cl;
    struct CopIns *ci;
    long bpr;
    WORD bplpt0_off;
    int i, p, ninst, n;

    if (!s || !s->scr || h <= 0 || depth <= 0 || depth > 8) return 0;
    bm = s->scr->RastPort.BitMap;
    if (!bm) return 0;
    for (p = 0; p < depth; p++)
        if (!bm->Planes[p]) return 0;
    bpr = bm->BytesPerRow;
    /* bplpt[0] only, so this is a compile-time-constant member designator -
     * no reliance on any compiler's variable-index offsetof() extension.
     * Plane p's PTH is this plus p*sizeof(APTR); PTL is two bytes further. */
    bplpt0_off = (WORD)offsetof(struct Custom, bplpt[0]);

    /* One WAIT + two MOVE (PTH, PTL) per plane, per source row. */
    ninst = h * (1 + depth * 2);
    ucl = (struct UCopList *)AllocMem(sizeof(struct UCopList),
                                      MEMF_PUBLIC | MEMF_CLEAR);
    if (!ucl) return 0;
    cl = (struct CopList *)AllocMem(sizeof(struct CopList),
                                    MEMF_PUBLIC | MEMF_CLEAR);
    if (!cl) { FreeMem(ucl, sizeof(*ucl)); return 0; }
    ci = (struct CopIns *)AllocMem((size_t)ninst * sizeof(struct CopIns),
                                   MEMF_PUBLIC | MEMF_CLEAR);
    if (!ci) {
        FreeMem(cl, sizeof(*cl));
        FreeMem(ucl, sizeof(*ucl));
        return 0;
    }
    cl->CopIns = ci;
    cl->MaxCount = (WORD)ninst;

    n = 0;
    for (i = 0; i < h; i++) {
        long rowoff = (long)(s->y0 + i * 2) * bpr + s->x0byte;
        WORD wline  = (WORD)(s->scr->TopEdge + s->y0 + i * 2 + 1);

        ci[n].OpCode   = COPPER_WAIT;
        ci[n].VWAITPOS = wline;
        ci[n].HWAITPOS = 0;
        n++;
        for (p = 0; p < depth; p++) {
            ULONG addr = (ULONG)bm->Planes[p] + rowoff;
            WORD  pth  = (WORD)(bplpt0_off + p * (int)sizeof(APTR));

            ci[n].OpCode   = COPPER_MOVE;
            ci[n].DESTADDR = pth;
            ci[n].DESTDATA = (UWORD)(addr >> 16);
            n++;
            ci[n].OpCode   = COPPER_MOVE;
            ci[n].DESTADDR = (WORD)(pth + 2);
            ci[n].DESTDATA = (UWORD)(addr & 0xFFFFUL);
            n++;
        }
    }

    ucl->FirstCopList = cl;
    ucl->CopList      = cl;

    s->scr->ViewPort.UCopIns = ucl;
    MakeScreen(s->scr);
    RethinkDisplay();
    s->ucop = ucl;
    s->ucop_cl = cl;
    s->ucop_ci = ci;
    s->ucop_ninst = ninst;
    return 1;
}

static void load_palette(struct Screen *scr, int ham, int ehb, int depth)
{
    ULONG tab[1 + 256 * 3 + 1];
    int   n, i;
    uint8_t pal[256 * 3];
    if (ham) { n = (ham >= 8) ? 64 : 16; mr_ham_palette(pal, ham); }
    else if (ehb) { n = 32; mr_dither_palette_ehb(pal); }
    else {
        n = depth == 4 ? 16 : depth == 5 ? 32 : 256;
        mr_dither_palette_indexed(pal, depth);
    }
    tab[0] = ((ULONG)n << 16) | 0;
    for (i = 0; i < n; i++) {
        ULONG r = pal[i*3+0], g = pal[i*3+1], b = pal[i*3+2];
        tab[1 + i*3 + 0] = (r << 24) | (r << 16) | (r << 8) | r;
        tab[1 + i*3 + 1] = (g << 24) | (g << 16) | (g << 8) | g;
        tab[1 + i*3 + 2] = (b << 24) | (b << 16) | (b << 8) | b;
    }
    tab[1 + n*3] = 0;
    LoadRGB32(&scr->ViewPort, tab);
}

static void *aga_open(int w, int h, const char *title)
{
    aga_state *s;
    int   scale = (g_aga_scale == 2) ? 2 : 1;
    int   ham   = g_aga_ham;
    /* EHB wants the same 6-plane depth as HAM6 for an unrelated reason (64
     * apparent colours vs. hold-and-modify); HAM takes priority if somehow
     * both are requested, since --ham is the more deliberate, less-common
     * choice - ehb is simply forced off rather than erroring. */
    int   ehb   = g_aga_ehb && ham == 0;
    int   akiko = g_aga_akiko && mr_akiko_available();
    int   riva_c2p_mode = (g_aga_c2p == 2) && !akiko;
    int   kalms_c2p_mode = (g_aga_c2p == 3) && !akiko;
    int   c2p   = (g_aga_c2p == 1 || g_aga_c2p == 5 || g_aga_c2p == 6) && !akiko;
    int   dw, dh, depth;
    int   sw, sh, physical_w, physical_h, hires, lace, resize;
    ULONG modeid;

    s_enc = s_blit = s_frame_enc = s_frame_blit = 0;
    s_kalms_active = 0;

    if (g_aga_akiko && !akiko)
        printf("planar: Akiko not detected; using CPU C2P\n");

    /* HAM8 and eight indexed planes need AGA. HAM6 is the original Amiga HAM
     * mode and works on OCS/ECS too. Ordinary OCS/ECS output uses a genuine
     * five-plane/32-colour encoder instead of trying to open an impossible
     * eight-plane screen and silently losing the upper index bits. */
    if (ham == 8 && !chipset_has_aga()) {
        printf("planar: HAM8 requires AGA; using HAM6\n");
        ham = 6;
    }
    if (g_aga_c2p == 5 || g_aga_c2p == 6) { akiko = 0; c2p = 1; }
    if (g_aga_c2p == 6) { ham = ehb = 0; scale = 1; }
    depth = g_aga_c2p == 6 ? 5 : ham == 6 ? 6 :
            ehb ? 6 :
            g_aga_ecs_fast ? 4 :
            g_aga_ecs32 ? 5 :
            (chipset_has_aga() ? 8 : 5);

    /*
     * AGA raster pixels are not square: HIRES doubles horizontal resolution
     * and interlace doubles vertical resolution without changing the physical
     * display size.  Fit in a 320x256 "physical pixel" canvas first, then
     * multiply the corresponding raster axis.  Thus 854x480 becomes 640x180
     * in non-laced HIRES, or 640x360 with --lace, instead of the squeezed
     * 427x240 image produced by treating HIRES pixels as square.
     */
    hires = w * scale > 320;
    /* ECS/OCS Denise+Agnus cannot fetch more than 4 bitplanes' worth of data
     * per scanline at HIRES pixel rates - a genuine display DMA bandwidth
     * limit, not something AGA needed since it redesigned the fetch path.
     * This backend's non-AGA paths normally use depth 5 (the 4x4x2 cube, the
     * ECS/OCS 32-colour cube) or depth 6 (HAM6), both invalid HIRES bitplane
     * counts on real ECS/OCS hardware - OpenScreenTags simply fails for that
     * combination. Confirmed on real ECS hardware: a live stream narrow
     * enough to stay LORES opened fine; two wider ones that crossed the 320
     * threshold into HIRES both failed to open a display at all. Keep ECS/
     * OCS in LORES (the picture is downscaled a bit more instead of not
     * appearing) unless depth is already within the real 4-plane HIRES
     * limit - --ecs-fast's 4-plane encoder qualifies on any chipset. */
    if (!chipset_has_aga() && depth > 4) hires = 0;
    lace = g_aga_lace && h * scale > 256;
    physical_w = w * scale;
    physical_h = h * scale;
    mr_scale_fit_rect(physical_w, physical_h, 320, display_video_height(256),
                      &physical_w, &physical_h);
    dw = physical_w * (hires ? 2 : 1);
    dh = physical_h * (lace ? 2 : 1);

    /* Preserve the cheap encoded-chunky 2x path when the geometry is exactly
     * 2x.  All aspect compensation goes through the general RGB resizer. */
    if (dw == w * 2 && dh == h * 2) {
        scale = 2;
        resize = 0;
    } else {
        scale = 1;
        resize = (dw != w || dh != h);
    }

    sw = hires ? 640 : 320;
    sh = lace ? ((dh + (g_display_subtitles ? MR_SUBTITLE_BAND_HEIGHT : 0) + 15) & ~15) : 256;
    if (sh < 256) sh = 256;
    modeid = hires ? HIRES_KEY : LORES_KEY;
    if (lace) modeid |= LACE;
    if (ham) modeid |= HAM;
    if (ehb) modeid |= EXTRA_HALFBRITE;
    (void)title;

    s = (aga_state *)calloc(1, sizeof *s);
    if (!s) return NULL;
    s->w = w; s->h = h; s->dw = dw; s->dh = dh;
    s->ham = ham; s->ehb = ehb; s->scale = scale; s->resize = resize;
    s->ham_dither = ham ? g_aga_ham_dither : 0;
    s->depth = depth; s->use_c2p = c2p; s->use_riva_c2p = riva_c2p_mode;
    s->use_akiko = akiko;
    s->kalms_kind = KALMS_NONE;

    if (kalms_c2p_mode && depth == 8 && scale == 2 && !resize)
        s->kalms_kind = KALMS_2X2_8;
#ifdef MR_KALMS_040
    else if (kalms_c2p_mode && depth == 8 &&
             ((dw + 31) & ~31) <= sw - 64)
        /* The normal kernel is fastest at screen width, but has no source
         * modulo or destination x. For a substantially narrower picture the
         * bitmap kernel wins by not transposing the black side borders. */
        s->kalms_kind = KALMS_1X1_8_BM;
#endif
    else if (kalms_c2p_mode && depth == 8)
        s->kalms_kind = KALMS_1X1_8;
#ifdef MR_KALMS_040
    else if (kalms_c2p_mode && depth == 6)
        /* The 6-plane Kalms bitmap kernel transposes bits, so its input is
         * equally valid for HAM6 control bytes and EHB palette indices. */
        s->kalms_kind = KALMS_1X1_6;
#endif
    /* Akiko converts 32 pixels per batch, so it needs a 32-pixel-aligned x and
     * a 32-multiple row stride; the built-in C2P only needs 8-pixel alignment.
     * graphics.library WritePixelArray8 requires each source row rounded up to
     * 16 pixels even though xstop names the unpadded visible width.  Packing an
     * odd width tightly makes every following row start early (854 / 2 = 427
     * exposed this as five-pixel diagonal wraps). */
    if (s->kalms_kind == KALMS_1X1_8)
                   { s->pw = sw; s->x0 = ((sw - dw) / 2) & ~31; }
    else if (s->kalms_kind == KALMS_1X1_8_BM)
                   { s->x0 = ((sw - dw) / 2) & ~7;
                     if (!kalms_padded_layout(sw, s->x0, dw, 1, 32, 8,
                                              &s->pw, &s->kalms_pad_left,
                                              &s->kalms_x0))
                         s->kalms_kind = KALMS_NONE; }
    else if (s->kalms_kind == KALMS_1X1_6)
                   { s->pw = (dw + 31) & ~31; s->x0 = ((sw - dw) / 2) & ~31; }
    else if (s->kalms_kind == KALMS_2X2_8)
                   { s->x0 = ((sw - dw) / 2) & ~7;
                     if (!kalms_padded_layout(sw, s->x0, w, 2, 16, 4,
                                              &s->kalms_src_width,
                                              &s->kalms_pad_left,
                                              &s->kalms_x0))
                         s->kalms_kind = KALMS_NONE;
                     s->pw = dw; }
    else if (akiko || riva_c2p_mode)
                   { s->pw = (dw + 31) & ~31; s->x0 = ((sw - dw) / 2) & ~31; }
    else if (c2p) {
        int align = g_aga_c2p >= 5 ? 32 : 8;
        s->pw = (dw + align - 1) & ~(align - 1);
        s->x0 = ((sw - s->pw) / 2) & ~7;
    }
    else           { s->pw = (dw + 15) & ~15; s->x0 = (sw - dw) / 2;         }
    if (kalms_c2p_mode && s->kalms_kind == KALMS_NONE) {
        /* A requested Kalms layout can still fail on an unusual screen
         * geometry. Restore the ordinary WPA layout before allocating. */
        s->pw = (dw + 15) & ~15;
        s->x0 = (sw - dw) / 2;
    }
    if (s->x0 < 0) s->x0 = 0;
    if (s->kalms_kind == KALMS_1X1_8_BM)
        s->kalms_src_width = s->pw;
    s->y0 = (display_video_height(sh) - dh) / 2;
    if (g_display_chat && !g_display_subtitles &&
        sh - dh >= CHAT_GAP + CHAT_ROWS_MIN * CHAT_FONT_HEIGHT) {
        s->y0 = 0;
        s->chat_y = dh + CHAT_GAP;
        s->chat_cols = sw / CHAT_FONT_WIDTH;
        s->chat_rows = (sh - s->chat_y) / CHAT_FONT_HEIGHT;
        if (s->chat_rows > MR_CHAT_ROWS_MAX) s->chat_rows = MR_CHAT_ROWS_MAX;
    }
    s->x0byte = s->x0 >> 3;

    s->scr = OpenScreenTags(NULL,
        SA_Width, (ULONG)sw, SA_Height, (ULONG)sh, SA_Depth, (ULONG)depth,
        SA_DisplayID, modeid, SA_Type, CUSTOMSCREEN,
        SA_Quiet, TRUE, SA_ShowTitle, FALSE, TAG_END);
    if (!s->scr) { free(s); return NULL; }
    load_palette(s->scr, ham, ehb, depth);

    s->win = OpenWindowTags(NULL,
        WA_CustomScreen, (ULONG)s->scr,
        WA_Left, 0, WA_Top, 0, WA_Width, (ULONG)sw, WA_Height, (ULONG)sh,
        WA_Flags, WFLG_BORDERLESS | WFLG_BACKDROP | WFLG_ACTIVATE |
                  WFLG_RMBTRAP | WFLG_NOCAREREFRESH,
        WA_IDCMP, IDCMP_RAWKEY, TAG_END);
    if (!s->win) { CloseScreen(s->scr); free(s); return NULL; }

    if (s->kalms_kind != KALMS_NONE) {
        struct BitMap *bm = s->scr->RastPort.BitMap;
        long spacing = 0;
        int p, planes = s->kalms_kind == KALMS_1X1_6 ? 6 : 8;
        int compatible = bm && bm->Depth >= planes &&
                         s->x0 + s->dw <= bm->BytesPerRow * 8;
        for (p = 0; compatible && p < planes; p++)
            compatible = bm->Planes[p] != NULL;

        if (compatible && s->kalms_kind == KALMS_1X1_8) {
            compatible = bm->BytesPerRow == s->pw / 8;
            if (compatible) {
                spacing = (long)((ULONG)bm->Planes[1] - (ULONG)bm->Planes[0]);
                compatible = spacing > 0;
#ifndef MR_KALMS_040
                /* The 030 kernel patches a 16-bit plane displacement. */
                compatible = compatible && spacing <= 16384;
#endif
            }
            for (p = 1; compatible && p < 8; p++)
                compatible = (UBYTE *)bm->Planes[p] ==
                             (UBYTE *)bm->Planes[0] + (size_t)p * spacing;
        }
        if (compatible && s->kalms_kind == KALMS_1X1_6)
            compatible = (s->pw & 31) == 0 && (s->x0 & 7) == 0;
        if (compatible && s->kalms_kind == KALMS_1X1_8_BM)
            compatible = (s->pw & 31) == 0 && (s->kalms_x0 & 7) == 0 &&
                         s->kalms_x0 + s->pw <= bm->BytesPerRow * 8;
        if (compatible && s->kalms_kind == KALMS_2X2_8)
            compatible = (s->kalms_src_width & 15) == 0 &&
                         (s->kalms_x0 & 7) == 0 &&
                         s->kalms_x0 + s->kalms_src_width * 2 <=
                         bm->BytesPerRow * 8;

        if (compatible) {
            s->kalms_plane_spacing = spacing;
            /* Set the 1x1 plane displacement once. The cheap non-SMC init is
             * repeated for each dirty row range immediately before conversion. */
            if (s->kalms_kind == KALMS_1X1_8) {
#ifdef MR_KALMS_040
                c2p1x1_8_c5_040_init(s->pw, s->dh, s->y0, spacing);
#else
            c2p1x1_8_c5_030_smcinit(s->pw, s->dh, s->y0, spacing);
#endif
            }
            s_kalms_active = 1;
        } else {
            s->kalms_kind = KALMS_NONE;
            /* An incompatible planar allocation must never reach Kalms: use
             * the established graphics.library path instead. WPA derives its
             * source-row modulo from the visible width, so restore the normal
             * WPA padding rather than retaining Kalms' screen-wide stride.
             * Keeping the latter made HAM6 (which necessarily has only six
             * planes) read each following chunky row from the wrong offset. */
            s->pw = (dw + 15) & ~15;
            s->x0 = (sw - dw) / 2;
            if (s->x0 < 0) s->x0 = 0;
            s->x0byte = s->x0 >> 3;
        }
    }

    /* --copper-vdouble: see the file header comment and
     * build_copper_vdouble()'s own comment for the mechanism and its
     * verification status. Restricted to plain c2p/riva-c2p/Akiko geometry
     * (kalms_kind resolved to KALMS_NONE above - either never requested, or
     * downgraded by the compatibility check just above - *and* one of c2p/
     * riva_c2p_mode/akiko explicitly selected, since otherwise KALMS_NONE
     * just means "fell through to WritePixelArray8", whose Y-coordinate
     * rectangle API has no destination stride to double), fixed (non-resize)
     * geometry - guaranteed by scale == 2 itself, see the dw/dh computation
     * above, checked again here for documentation - and no interlace
     * (CWAIT's vertical position compares against a field-relative line
     * count once interlaced, which this does not attempt to account for).
     *
     * HAM6/HAM8 (EXPERIMENTAL - see the file header comment's own section
     * for the correctness argument): s->ham == 8 must additionally have real
     * AGA. In practice that is already guaranteed by this point - HAM8
     * without chipset_has_aga() was downgraded to HAM6 earlier in this
     * function - but the check is repeated explicitly here rather than
     * relied upon implicitly, since it is this line, not the earlier
     * downgrade, that is the actual copper-eligibility contract.
     *
     * EHB needs no clause here at all - it already passes through the plain
     * `!s->ham` branch, since s->ehb is tracked as its own field rather than
     * overloading s->ham. Unlike HAM, this needs no correctness argument
     * about row-independence: an EHB byte is a flat palette index (plus one
     * hardware-derived half-brite bit) with no hold-and-modify state at all,
     * so it's exactly the same "a byte fully determines its own pixel" case
     * indexed output already was before the HAM extension existed. */
    s->copper_vdouble = g_aga_copper_vdouble && !g_display_subtitles &&
                        !s->chat_rows && g_aga_c2p < 5 &&
                        scale == 2 && !resize &&
                        !lace && s->kalms_kind == KALMS_NONE &&
                        (c2p || riva_c2p_mode || akiko) &&
                        (!s->ham || s->ham == 6 ||
                         (s->ham == 8 && chipset_has_aga())) &&
                        build_copper_vdouble(s, h, depth);
    if (g_aga_copper_vdouble) {
        if (s->copper_vdouble && s->ham)
            printf("planar: copper-assisted vertical doubling active on "
                   "HAM%d (EXPERIMENTAL - not yet confirmed on real AGA "
                   "hardware; see display_aga.c)\n", s->ham);
        else if (s->copper_vdouble)
            printf("planar: copper-assisted vertical doubling active "
                   "(confirmed on real AGA hardware with --c2p; "
                   "--riva-c2p/--cd32 and ECS/OCS not yet exercised - "
                   "see display_aga.c)\n");
        else
            printf("planar: --copper-vdouble requested but this geometry "
                   "doesn't qualify (needs --2x, no lace, an explicit "
                   "--c2p/--riva-c2p/--cd32, and HAM8 needs real AGA); "
                   "using normal 2x\n");
    }

    /* padded + cleared so C2P's pad columns are black */
    if (s->kalms_kind != KALMS_2X2_8) {
        s->chunky = alloc_aligned16((size_t)s->pw * dh, &s->chunky_alloc);
        if (!s->chunky) goto fail;
    }
    if (scale == 2) {
        size_t enc_stride = s->kalms_kind == KALMS_2X2_8
                          ? (size_t)s->kalms_src_width : (size_t)w;
        s->enc = alloc_aligned16(enc_stride * h, &s->enc_alloc);
        if (!s->enc) goto fail;
    }
    if (resize) {
        s->scaled = (unsigned char *)malloc((size_t)dw * dh * 3);
        if (!s->scaled) goto fail;
    }
    if (!c2p && !riva_c2p_mode && s->kalms_kind == KALMS_NONE && !akiko) {
        /* WPA path, including any unsupported/incompatible Kalms request. */
        s->tempbm = AllocBitMap((ULONG)s->pw, 1, (ULONG)depth, 0,
                                s->scr->RastPort.BitMap);
        if (!s->tempbm) goto fail;
        InitRastPort(&s->temprp);
        s->temprp.BitMap = s->tempbm;
    }
    if (g_aga_c2p == 5 || g_aga_c2p == 6) {
        s->fast_bytes = (ULONG)(s->pw / 8) * s->dh * s->depth;
        s->fast_planes = AllocMem(s->fast_bytes, MEMF_FAST | MEMF_CLEAR);
        if (!s->fast_planes) goto fail;
        if (g_aga_c2p == 5) {
            s->plane_shadow = AllocMem(s->fast_bytes, MEMF_FAST | MEMF_CLEAR);
            if (!s->plane_shadow) goto fail;
        }
        printf("planar: %s experimental, %d planes, Fast RAM %lu bytes\n",
               g_aga_c2p == 5 ? "Shadow" : "Fused32", s->depth,
               (unsigned long)s->fast_bytes * (g_aga_c2p == 5 ? 2 : 1));
    }
    s_diag_depth = s->depth; s_diag_ham = s->ham; s_diag_ehb = s->ehb;
    s_diag_scale = s->scale;
    s_diag_resize = s->resize; s_diag_copper = s->copper_vdouble;
    s_diag_chipset = chipset_has_aga() ? "AGA" :
                     chipset_has_ecs_denise() ? "ECS" : "OCS";
    s_diag_c2p = s->kalms_kind == KALMS_2X2_8 ?
                    (s->kalms_src_width == s->w ? "kalms-2x2" :
                                                  "kalms-2x2-padded") :
                s->kalms_kind == KALMS_1X1_8_BM ? "kalms-bitmap-040" :
                s->kalms_kind == KALMS_1X1_6 ?
                    (s->ehb ? "kalms-ehb" : "kalms-ham6") :
                s->kalms_kind == KALMS_1X1_8 ?
#ifdef MR_KALMS_040
                                               "kalms-040" :
#else
                                               "kalms-030" :
#endif
                s->use_akiko      ? "akiko" :
                s->use_riva_c2p   ? "riva"  :
                g_aga_c2p == 5    ? "shadow" :
                g_aga_c2p == 6    ? "fused32" :
                s->use_c2p        ? "c2p"   : "wpa";
    return s;

fail:
    s_kalms_active = 0;
    /* Same five-step lifecycle as aga_close() (see its comment for why):
     * close the window first, detach+rebuild before CloseScreen(), then
     * free the manually AllocMem()'d copper structures exactly once. */
    CloseWindow(s->win);
    if (s->ucop) {
        s->scr->ViewPort.UCopIns = NULL;
        RethinkDisplay();
    }
    CloseScreen(s->scr);
    if (s->ucop_ci) FreeMem(s->ucop_ci,
                            (size_t)s->ucop_ninst * sizeof(struct CopIns));
    if (s->ucop_cl) FreeMem(s->ucop_cl, sizeof(struct CopList));
    if (s->ucop) FreeMem(s->ucop, sizeof(struct UCopList));
    if (s->plane_shadow) FreeMem(s->plane_shadow, s->fast_bytes);
    if (s->fast_planes) FreeMem(s->fast_planes, s->fast_bytes);
    if (s->enc_alloc) free(s->enc_alloc);
    if (s->scaled) free(s->scaled);
    if (s->chunky_alloc) free(s->chunky_alloc);
    if (s->tempbm) FreeBitMap(s->tempbm);
    free(s);
    return NULL;
}

/*
 * Chunky-to-planar + blit. src[ddy0..ddy0+ddh) must hold this frame's
 * dithered/HAM-encoded pixels at src_stride bytes/row (Kalms ignores src -
 * see below). Two callers: aga_show() passes s->chunky/s->pw after encoding
 * into it itself; aga_show_indexed() passes either s->chunky/s->pw (after
 * copying in already-dithered rows) or, for the common aligned case, the
 * caller's own already-dithered buffer directly - see that function.
 */
/* One screen bitmap is retained for this backend's lifetime. The shadow
 * therefore describes that bitmap only, and starts invalid on every open. */
static void aga_present_fast(aga_state *s, const uint8_t *planes, int first, int rows)
{
    struct BitMap *bm = s->scr->RastPort.BitMap;
    int p, y, bpr = s->pw / 8;
    size_t plane_size = (size_t)bpr * s->dh;
    int xbyte = g_aga_c2p == 6 ? (((bm->BytesPerRow * 8 - s->pw) / 2) & ~7) / 8 : s->x0byte;
    if (s->plane_shadow && !s->shadow_valid) { first = 0; rows = s->dh; }
    for (p = 0; p < s->depth; p++) for (y = first; y < first + rows; y++) {
        size_t off = p * plane_size + (size_t)y * bpr;
        uint8_t *dst = (uint8_t *)bm->Planes[p] + (size_t)(s->y0 + y) * bm->BytesPerRow + xbyte;
        if (s->plane_shadow)
            mr_planar_shadow_copy(planes + off, dst, s->plane_shadow + off, bpr, s->shadow_valid);
        else memcpy(dst, planes + off, bpr);
    }
    s->shadow_valid = 1;
}

static void aga_blit(aga_state *s, const uint8_t *src, int src_stride,
                     int ddy0, int ddh)
{
    int pw = s->pw, dw = s->dw;
    clock_t a = 0;
    if (g_aga_c2p == 5 && s->fast_planes) {
        uint8_t *planes[8];
        int p;
        if (g_display_want_time) a = clock();
        for (p = 0; p < s->depth; p++)
            planes[p] = s->fast_planes + (size_t)p * (pw / 8) * s->dh;
        mr_c2p8_riva32(src + (size_t)ddy0 * src_stride, pw, ddh, src_stride,
                s->depth, planes, pw / 8, 0, ddy0);
        if (g_display_want_time) { clock_t elapsed = clock() - a; s_frame_enc += elapsed; s_enc += elapsed; a = clock(); }
        aga_present_fast(s, s->fast_planes, ddy0, ddh);
        if (g_display_want_time) { s_frame_blit = clock() - a; s_blit += s_frame_blit; }
        return;
    }
    if (g_display_want_time) a = clock();
    {
    /* ddy0 always indexes physical screen rows 1:1 (even when
     * copper_vdouble is active - the chunky buffer still has one pw-sized
     * slot per physical row, just with the odd ones left unwritten), so
     * this offset always uses the plain, undoubled src_stride. */
    const uint8_t *crow = src + (size_t)ddy0 * src_stride;
    /* copper_vdouble writes real data into only every other physical row -
     * see the file header comment and build_copper_vdouble(). stride_in
     * makes the kernels below step over the untouched in-between row when
     * reading chunky source data, and bpr does the same for the screen
     * bitmap they write - the copper list fills the skipped destination
     * row in on the real raster, and no kernel itself changes. Never true
     * alongside Kalms/WPA (aga_open()'s eligibility check excludes both),
     * so their own pw/BytesPerRow uses below are deliberately left alone. */
    int stride_in = s->copper_vdouble ? src_stride * 2 : src_stride;
    int real_bpr = s->scr->RastPort.BitMap->BytesPerRow;
    int bpr = s->copper_vdouble ? real_bpr * 2 : real_bpr;
    /* The three kernels below compute their destination address as
     * (y0_param + iteration) * bpr_param + x0byte_param. With bpr_param
     * doubled to skip the copper-filled row, passing the real starting row
     * (s->y0 + ddy0) as y0_param would need dividing that by two to land
     * back on the right byte address - exact only when it happens to be
     * even, which s->y0's own vertical-centering offset has no reason to
     * be. Folding the real starting row's byte offset into x0byte instead
     * and leaving y0_param at 0 sidesteps that parity requirement
     * entirely - see the file header comment. */
    int y0p     = s->copper_vdouble ? 0 : s->y0 + ddy0;
    int x0bytep = s->copper_vdouble ? s->x0byte + (s->y0 + ddy0) * real_bpr
                                    : s->x0byte;
    if (s->use_akiko) {
        struct BitMap *bm = s->scr->RastPort.BitMap;
        akiko_c2p(crow, pw, ddh, stride_in, s->depth,
                  (uint8_t *const *)bm->Planes, bpr,
                  x0bytep, y0p);
    } else if (s->kalms_kind == KALMS_1X1_8) {
        struct BitMap *bm = s->scr->RastPort.BitMap;
        /* Both normal kernels consume a tightly packed rectangle. Since the
         * Kalms 1x1 layout uses a screen-width chunky stride, a dirty row band
         * is itself tightly packed and can be converted without untouched rows. */
#ifdef MR_KALMS_040
        c2p1x1_8_c5_040_init(pw, ddh, s->y0 + ddy0,
                             s->kalms_plane_spacing);
        c2p1x1_8_c5_040((void *)crow, bm->Planes[0]);
#else
        c2p1x1_8_c5_030_init(pw, ddh, s->y0 + ddy0);
        c2p1x1_8_c5_030((void *)crow, bm->Planes[0]);
#endif
#ifdef MR_KALMS_040
    } else if (s->kalms_kind == KALMS_1X1_8_BM) {
        struct BitMap *bm = s->scr->RastPort.BitMap;
        c2p1x1_8_c5_bm_040(pw, ddh, s->kalms_x0, s->y0 + ddy0,
                           (void *)crow, bm);
#endif
#ifdef MR_KALMS_040
    } else if (s->kalms_kind == KALMS_1X1_6) {
        struct BitMap *bm = s->scr->RastPort.BitMap;
        c2p1x1_6_c5_bm_040(pw, ddh, s->x0, s->y0 + ddy0,
                           (void *)crow, bm);
#endif
    } else if (s->use_riva_c2p) {
        struct BitMap *bm = s->scr->RastPort.BitMap;
        mr_c2p8_riva32(crow, pw, ddh, stride_in, s->depth,
                       (uint8_t *const *)bm->Planes, bpr,
                       x0bytep, y0p);
    } else if (s->use_c2p) {
        struct BitMap *bm = s->scr->RastPort.BitMap;
        mr_c2p8(crow, pw, ddh, stride_in, s->depth,
                (uint8_t *const *)bm->Planes, bpr,
                x0bytep, y0p);
    } else {
        WritePixelArray8(&s->scr->RastPort,
                         (UWORD)s->x0, (UWORD)(s->y0 + ddy0),
                         (UWORD)(s->x0 + dw - 1), (UWORD)(s->y0 + ddy0 + ddh - 1),
                         (UBYTE *)crow, &s->temprp);
    }
    }
    /* Kalms is timed and accumulated by the same counters as every other AGA
     * blit backend. Keep diagnostics out of this frame-rendering hot path. */
    if (g_display_want_time) { s_frame_blit = clock() - a; s_blit += s_frame_blit; }
}

/* Fused encoded-pixel 2x2 enlargement + C2P. The source contains only the
 * dirty rows, so the output offset advances by twice the source row number. */
static void aga_blit_kalms2x2(aga_state *s, const uint8_t *src,
                              int src_rows, int src_y)
{
    clock_t a = 0;
    struct BitMap *bm = s->scr->RastPort.BitMap;
    if (g_display_want_time) a = clock();
    c2p2x2_8_c5_bm(s->kalms_src_width, src_rows, s->kalms_x0,
                    s->y0 + src_y * 2,
                    (void *)src, bm);
    if (g_display_want_time) {
        s_frame_blit = clock() - a;
        s_blit += s_frame_blit;
    }
}

static void aga_show(void *handle, const unsigned char *rgb, int w, int h,
                     int stride, int dy0, int dy1,
                     mr_display_service_fn service, void *service_opaque)
{
    aga_state *s = (aga_state *)handle;
    int pw = s->pw, dw = s->dw, sc = s->scale;
    int ddy0, ddh;
    if (!s || !s->scr) return;
    s_frame_enc = s_frame_blit = 0;
    if (g_aga_c2p == 6 && s->fast_planes) {
        clock_t a = g_display_want_time ? clock() : 0;
        mr_rgb_fused32(rgb, w, h, stride, s->fast_planes, s->dw, s->dh, s->pw);
        if (g_display_want_time) { s_frame_enc = clock() - a; s_enc += s_frame_enc; a = clock(); }
        aga_present_fast(s, s->fast_planes, 0, s->dh);
        if (g_display_want_time) { s_frame_blit = clock() - a; s_blit += s_frame_blit; }
        return;
    }

    /* clock() around encode/blit only ever feeds display_aga_timing()/
     * display_aga_frame_timing(), read solely by mrplay.c's --time report -
     * see display_cgx.c/display_p96.c, which already gate their own timing
     * on g_display_want_time. Skip both clock() calls on a normal run so
     * every frame's encode+blit is not paying for two clock() reads nobody
     * asked for. */
    { clock_t a = 0;
    if (g_display_want_time) a = clock();
    if (s->resize) {
        /* Resize the whole frame, then encode it. Dirty rows do not map
         * cleanly through arbitrary scaling, and the fitted image is small. */
        mr_scale_resize_rgb24(rgb, w, h, stride, s->scaled,
                              dw, s->dh, dw * 3);
        uint8_t *encoded = s->chunky + aga_chunky_visible_offset(s);
        if (s->ham) mr_ham_encode_ex(s->scaled, dw, s->dh, dw * 3, encoded,
                                     pw, s->ham, 0, s->ham_dither);
        else if (s->ehb) mr_dither_rgb_ehb(s->scaled, dw, s->dh, dw * 3,
                                          encoded, pw, 0);
        else mr_dither_rgb_indexed(s->scaled, dw, s->dh, dw * 3,
                                   encoded, pw, 0, s->depth);
        ddy0 = 0; ddh = s->dh;
    } else {
        /* Encode only the changed source rows [dy0,dy1); the screen keeps the
         * rest. (HAM rows are independent; dither is told its y_base.) */
        const uint8_t *src;
        int rows;
        if (dy0 < 0) dy0 = 0;
        if (dy1 > h)  dy1 = h;
        if (dy1 <= dy0) {
            if (g_display_want_time) { s_frame_enc = clock() - a; s_enc += s_frame_enc; }
            return;
        }
        src = rgb + (size_t)dy0 * stride;
        rows = dy1 - dy0;
        if (sc == 2) {
            int enc_stride = s->kalms_kind == KALMS_2X2_8
                           ? s->kalms_src_width : w;
            uint8_t *enc_dst = s->enc +
                               (s->kalms_kind == KALMS_2X2_8
                                ? s->kalms_pad_left : 0);
            if (s->ham) mr_ham_encode_ex(src, w, rows, stride, enc_dst,
                                         enc_stride, s->ham, dy0,
                                         s->ham_dither);
            else if (s->ehb) mr_dither_rgb_ehb(src, w, rows, stride, enc_dst,
                                               enc_stride, dy0);
            else mr_dither_rgb_indexed(src, w, rows, stride, enc_dst,
                                       enc_stride,
                                       dy0, s->depth);
            if (s->kalms_kind != KALMS_2X2_8) {
                uint8_t *dst2x = s->chunky + (size_t)(dy0*2) * pw +
                                (s->kalms_kind == KALMS_1X1_8 ? s->x0 : 0);
                if (s->copper_vdouble)
                    /* Widen only - the copper list repeats each written row
                     * on the real raster, so the chunky buffer only ever
                     * holds the *even* physical rows; leave pw*2 gaps for
                     * the untouched odd rows in between (aga_blit() reads
                     * this same stride back below). */
                    mr_scale2x_u8_horiz(s->enc, w, rows, w, dst2x, pw * 2);
                else
                    mr_scale2x_u8(s->enc, w, rows, w, dst2x, pw);
            }
            ddy0 = dy0 * 2;
            ddh = s->copper_vdouble ? rows : rows * 2;
        } else {
            uint8_t *dst = s->chunky + (size_t)dy0 * pw +
                            aga_chunky_visible_offset(s);
            if (s->ham) mr_ham_encode_ex(src, w, rows, stride, dst, pw,
                                         s->ham, dy0, s->ham_dither);
            else if (s->ehb) mr_dither_rgb_ehb(src, w, rows, stride, dst, pw, dy0);
            else mr_dither_rgb_indexed(src, w, rows, stride, dst, pw,
                                       dy0, s->depth);
            ddy0 = dy0; ddh = rows;
        }
    }
    if (g_display_want_time) { s_frame_enc = clock() - a; s_enc += s_frame_enc; } }

    if (s->kalms_kind == KALMS_2X2_8)
        aga_blit_kalms2x2(s, s->enc, ddh / 2, ddy0 / 2);
    else
        aga_blit(s, s->chunky, pw, ddy0, ddh);
}

/*
 * Non-zero for a plain 4-, 5- or 8-plane indexed configuration: no HAM, no
 * pixel doubling, no resize. That is exactly when aga_show() would otherwise
 * call mr_dither_rgb_indexed() itself with a 1:1 row mapping - here
 * the caller (mrplay.c's decode-ahead queue) has already done that dither
 * once, earlier, into the queue slot, and hands us the indexed rows directly
 * instead of paying for a second dither pass over the same pixels.
 */
static int aga_supports_indexed(void *handle, int *indexed_depth)
{
    aga_state *s = (aga_state *)handle;
    if (g_aga_c2p == 6) return 0; /* RGB codecs use the fused RGB path. */
    if (!s || s->ham || s->scale != 1 || s->resize ||
        (s->depth != 4 && s->depth != 5 && s->depth != 8)) return 0;
    if (indexed_depth) *indexed_depth = s->depth;
    return 1;
}

/*
 * Non-zero whenever this AGA geometry can go straight from H.264's decoded
 * YUV420P planes to chunky pixels instead of the ordinary
 * mr_yuv420_to_rgb24() -> mr_scale_resize_rgb24() -> encode pipeline.
 *
 * Two encodings qualify, reported through *ham:
 *
 *   - *ham == 0: any plain 4-, 5- or 8-plane indexed configuration, via
 *     core/mr_yuv_dither.h's ordered dither;
 *   - *ham == 6 or 8: a HAM6/HAM8 screen, via core/mr_yuv_ham.h, and only
 *     for the exact vertical-downscale shape. Hold-and-modify resets at every
 *     row start, so it fuses with YUV->RGB just as the dither does, and the
 *     resulting HAM pixel bytes are one chunky byte per pixel that reach the
 *     screen through the same aga_show_indexed() copy, C2P and blit as
 *     palette indices. The restriction to one shape is a measured one, not a
 *     structural limit: the three-stage path aga_show() uses converts YUV to
 *     RGB in hand-written assembly, and only where the fused encoder converts
 *     *fewer samples* - the surviving rows of a vertical downscale - does it
 *     beat that reliably. See core/mr_yuv_ham.h.
 *
 * Pixel doubling is not offered for HAM (see the s->scale test below): the
 * scale==2 shapes go through aga_show()'s own encode-then-mr_scale2x_u8()
 * ordering, and the Kalms 2x2 kernel enlarges while converting, neither of
 * which this has any way to reproduce for HAM control bytes.
 *
 * Three geometry shapes exist (HAM takes only the second):
 *
 *   - identity, no resize at all (s->dw==src_w, s->dh==src_h) - reported as
 *     vscale == 1 (mr_yuv420_dither_indexed() accepts it as a valid no-op,
 *     already covered by tests/mr_yuv_dither_check.c and its m68k asm).
 *     Skipping straight from decode to indexed is strictly cheaper than
 *     decoding to RGB24 first and dithering that (aga_supports_indexed()'s
 *     queue_copy_indexed() path) even when nothing needs to shrink or grow,
 *     so a caller should prefer this over aga_supports_indexed() whenever
 *     both apply - the two are no longer mutually exclusive at 1:1, unlike
 *     the two resize shapes below (which do require s->resize, hence still
 *     exclude aga_supports_indexed()'s !resize);
 *   - the exact *vertical-only* integer downscale (width unchanged, height
 *     an exact multiple of s->dh) that aga_open()'s resize computation
 *     produces for typical HIRES non-laced playback (e.g. a 640x360 source
 *     fits 640x180) - reported as vscale >= 2, for the LUT-generic
 *     hand-tuned m68k asm fast path;
 *   - every other resize shape (any horizontal change, any non-integer
 *     ratio, upscale as well as downscale - e.g. the BBC HLS mobile
 *     variant's 192x108 fitted up to a 320x180 AGA screen) - reported as
 *     vscale == 0, for mr_yuv420_dither_indexed_resize()'s general 2D
 *     nearest-neighbour path (portable C only, no asm yet).
 */
static int aga_supports_yuv_indexed(void *handle, int src_w, int src_h,
                                    int *dst_w, int *dst_h, int *vscale,
                                    int *indexed_depth, int *ham)
{
    aga_state *s = (aga_state *)handle;
    if (!s) return 0;
    if (!s->ham && s->depth != 4 && s->depth != 5 && s->depth != 8) return 0;
    if (src_w <= 0 || src_h <= 0) return 0;

    /* Direct-planar C2P (mr_c2p_mode MR_C2P_DIRECT, g_aga_c2p == 4): dither
     * straight to the final eight-plane image, one 32-pixel block at a
     * time - no chunky intermediate, no separate C2P pass. See
     * core/mr_yuv_dither_planar_direct_m68k.S for the kernel and
     * tests/mr_yuv_planar_queue_check.c / check_m68060_asm.sh for its
     * bit-exactness and 68060-instruction-safety proof. Reset any stale
     * state from a previous geometry before deciding whether this one
     * qualifies - only the plain 1:1, non-HAM, non-resized, depth-8 AGA
     * case does, the same shape Kalms' own 1x1 path targets. Restricted to
     * MR_KALMS_040 builds (040/060) like the rest of this file's
     * CPU-tier-specific tuning - unlike Kalms' own kernels this one measures
     * bit-identical on a -m68030 cross-build too (qemu), but that is not the
     * same as real 68030 silicon confirming it, so this keeps the same
     * conservative tier restriction the experiment shipped with. Akiko
     * hardware C2P takes priority if somehow also requested - the two are
     * alternative "who does the C2P" answers and mutually exclusive by
     * construction elsewhere, but this checks explicitly rather than
     * assuming the caller never combines them (the original experimental
     * version did not check this). */
    mr_yuv_planar_queue_disable();
    if (g_aga_c2p == 6 && s->fast_planes && s->depth == 5 &&
        mr_yuv_planar_queue_configure32(s->dw, s->dh, s->pw)) {
        *dst_w = s->pw; *dst_h = s->dh; *vscale = 0;
        if (indexed_depth) *indexed_depth = 5;
        if (ham) *ham = 0;
        s_diag_c2p = mr_yuv_fused32_asm_eligible(src_w, src_h, s->dw, s->dh, s->pw)
                   ? "fused32-asm" : "fused32-fallback";
        return 1;
    }
#if defined(MR_KALMS_040)
    if (g_aga_c2p == 4 && !s->use_akiko && s->scr && !s->ham &&
        s->depth == 8 && s->scale == 1 && !s->resize &&
        src_w == s->w && src_h == s->h && src_w > 0 && src_w <= 640) {
        int pw = (src_w + 31) & ~31;
        struct BitMap *bm = s->scr->RastPort.BitMap;
        int compatible = bm && bm->Depth >= 8 && pw <= bm->BytesPerRow * 8;
        int p;
        for (p = 0; compatible && p < 8; p++)
            compatible = bm->Planes[p] != NULL;

        if (compatible && mr_yuv_planar_queue_configure(src_w, src_h, pw)) {
            if (dst_w) *dst_w = pw;
            if (dst_h) *dst_h = src_h;
            if (vscale) *vscale = 1;
            if (indexed_depth) *indexed_depth = 8;
            if (ham) *ham = 0;
            s_diag_c2p = "direct";
            s_kalms_active = 0;
            return 1;
        }
    }
#endif

    if (indexed_depth) *indexed_depth = s->depth;
    if (ham) *ham = s->ham;
    /* Kalms' fused 2x2 converter consumes the source-sized indexed image and
     * performs the enlargement while producing the bitplanes. Let H.264 use
     * the existing direct YUV420P -> indexed path here too: this removes the
     * RGB24 queue/intermediate and the later RGB -> indexed pass, in addition
     * to the scale pass that the Kalms kernel already removed. HAM never
     * selects this kernel (it needs depth 8 and scale 2, and the HAM shapes
     * below require scale 1). */
    if (!s->ham && s->kalms_kind == KALMS_2X2_8 &&
        src_w == s->w && src_h == s->h) {
        *dst_w = src_w; *dst_h = src_h; *vscale = 1;
        return 1;
    }
    if (s->scale != 1) return 0;
    if (!s->resize) {
        if (s->ham) return 0;
        *dst_w = s->w; *dst_h = s->h; *vscale = 1;
        return 1;
    }
    if (s->dw <= 0 || s->dh <= 0) return 0;
    *dst_w = s->dw; *dst_h = s->dh;
    if (s->dw == src_w && s->dh > 0 && src_h % s->dh == 0) {
        int vs = src_h / s->dh;
        if (vs > 1) { *vscale = vs; return 1; }
    }
    if (s->ham) return 0;
    *vscale = 0;
    return 1;
}

static void aga_show_indexed(void *handle, const unsigned char *idx, int w,
                             int h, int idx_stride, int dy0, int dy1,
                             mr_display_service_fn service, void *service_opaque)
{
    aga_state *s = (aga_state *)handle;
    int pw, ddy0, ddh, y;
    (void)service; (void)service_opaque;
    if (!s || !s->scr) return;

    /* Direct-planar C2P: aga_supports_yuv_indexed() only leaves the queue
     * active when it accepted this geometry, so idx is already the final
     * eight-plane image, plane-major - plane p starts at p*(pw/8)*h.
     * Presentation is then just eight narrow sequential Fast->Chip row
     * copies, no chunky conversion at all. The encoder centred the visible
     * image inside the 32-pixel C2P padding, so centre that padded
     * rectangle on the physical screen as a unit, matching how every other
     * C2P path here centres s->dw within the physical screen width. */
    if (mr_yuv_planar_queue_is_active()) {
        struct BitMap *bm;
        int qpw = mr_yuv_planar_queue_padded_width();
        int qph = mr_yuv_planar_queue_height();
        int src_bpr, screen_bpr, screen_w, x0, x0byte;
        size_t plane_size;
        int p, planes = mr_yuv_planar_queue_depth();
        clock_t a = 0;

        if (w != qpw || h != qph || idx_stride != qpw || qpw <= 0 ||
            (qpw & 31) != 0) {
            printf("planar-direct: invalid queued planar frame geometry\n");
            return;
        }
        bm = s->scr->RastPort.BitMap;
        if (!bm || bm->Depth < planes) {
            printf("planar-direct: AGA bitmap no longer has eight planes\n");
            return;
        }
        for (p = 0; p < planes; p++) {
            if (!bm->Planes[p]) {
                printf("planar-direct: AGA plane %d disappeared\n", p);
                return;
            }
        }
        if (dy0 < 0) dy0 = 0;
        if (dy1 > h) dy1 = h;
        if (dy1 <= dy0) return;

        src_bpr = qpw >> 3;
        screen_bpr = bm->BytesPerRow;
        screen_w = screen_bpr << 3;
        x0 = (screen_w - qpw) >> 1;
        x0 &= ~7;
        if (x0 < 0 || x0 + qpw > screen_w) {
            printf("planar-direct: padded row does not fit AGA bitmap\n");
            return;
        }
        x0byte = x0 >> 3;
        plane_size = (size_t)src_bpr * (size_t)h;

        s_frame_enc = 0;
        s_frame_blit = 0;
        if (g_display_want_time) a = clock();
        for (p = 0; p < planes; p++) {
            const uint8_t *sp = idx + (size_t)p * plane_size +
                                (size_t)dy0 * src_bpr;
            uint8_t *dp = (uint8_t *)bm->Planes[p] +
                          (size_t)(s->y0 + dy0) * screen_bpr + x0byte;
            for (y = dy0; y < dy1; y++) {
                memcpy(dp, sp, (size_t)src_bpr);
                sp += src_bpr;
                dp += screen_bpr;
            }
        }
        if (g_display_want_time) {
            s_frame_blit = clock() - a;
            s_blit += s_frame_blit;
        }
        return;
    }

    pw = s->pw;
    if (dy0 < 0) dy0 = 0;
    if (dy1 > h)  dy1 = h;
    if (dy1 <= dy0) return;
    ddy0 = dy0; ddh = dy1 - dy0;

    /* The fused converter wants the undoubled indexed source. Unlike the 1x1
     * paths there is deliberately no screen-sized chunky buffer to copy into. */
    if (s->kalms_kind == KALMS_2X2_8) {
        const uint8_t *src = idx + (size_t)dy0 * idx_stride;
        int row;
        if (w != s->w || h != s->h || idx_stride != w) return;
        if (s->kalms_src_width != w || s->kalms_pad_left != 0) {
            for (row = 0; row < ddh; row++) {
                memcpy(s->enc + (size_t)row * s->kalms_src_width +
                           s->kalms_pad_left,
                       src + (size_t)row * idx_stride, (size_t)w);
            }
            src = s->enc;
        }
        s_frame_enc = 0;
        aga_blit_kalms2x2(s, src, ddh, ddy0);
        return;
    }

    /* For the common aligned case (idx already laid out at exactly pw
     * bytes/row - true whenever dw needs no C2P/WPA padding, e.g. the
     * ordinary 640-wide HIRES geometry) every blit backend can consume the
     * queue buffer directly, skipping this frame's copy into s->chunky
     * entirely. The Kalms 1x1 routine can now consume the same direct dirty
     * row band because its per-call init is updated to that band. A padded or
     * off-pw-stride geometry (idx_stride != pw) keeps the copy - the
     * pad columns beyond the visible width must read as s->chunky's cleared
     * black, not whatever the queue buffer happens to hold past its own
     * (narrower) row. */
    if (idx_stride == pw) {
        s_frame_enc = 0;
        aga_blit(s, idx, idx_stride, ddy0, ddh);
        return;
    }

    { clock_t a = 0;
    if (g_display_want_time) a = clock();
    /* Already-dithered rows: a plain per-row copy into the padded chunky
     * layout, no LUT arithmetic - mr_dither_rgb_indexed() already ran once, in
     * queue_copy_indexed(), when this frame was queued. */
    for (y = dy0; y < dy1; y++) {
        const uint8_t *sr = idx + (size_t)y * idx_stride;
        uint8_t *dr = s->chunky + (size_t)y * pw +
                      aga_chunky_visible_offset(s);
        memcpy(dr, sr, (size_t)w);
    }
    if (g_display_want_time) { s_frame_enc = clock() - a; s_enc += s_frame_enc; } }

    aga_blit(s, s->chunky, pw, ddy0, ddh);
}

static int aga_poll(void *handle)
{
    aga_state *s = (aga_state *)handle;
    struct IntuiMessage *msg;
    int ev = MR_EV_NONE;
    if (!s || !s->win) return MR_EV_QUIT;
    while ((msg = (struct IntuiMessage *)GetMsg(s->win->UserPort))) {
        ULONG cls = msg->Class; UWORD code = msg->Code;
        ReplyMsg((struct Message *)msg);
        if (cls == IDCMP_RAWKEY && !(code & 0x80)) {       /* key down only  */
            switch (code) {
            case 0x45: s->quit = 1; break;             /* ESC              */
            case 0x40: ev = MR_EV_PAUSE; break;        /* space            */
            case 0x1A: ev = MR_EV_CHAPTER_BACK; break;
            case 0x1B: ev = MR_EV_CHAPTER_FWD; break;
            case 0x4E: ev = MR_EV_SEEK_FWD; break;     /* cursor right     */
            case 0x4F: ev = MR_EV_SEEK_BACK; break;    /* cursor left      */
            case 0x4C: ev = MR_EV_VOLUME_UP; break;    /* cursor up        */
            case 0x4D: ev = MR_EV_VOLUME_DOWN; break;  /* cursor down      */
            }
        }
    }
    return s->quit ? MR_EV_QUIT : ev;
}

static void aga_subtitle(void *handle, const char *text)
{
    aga_state *s = handle;
    display_draw_subtitle(s->win, 0, s->win->Height, s->win->Width,
                          text, &s->subtitle);
}

/* Opens the font and picks the pens at the first use, once the screen has its
 * palette. Pens below 64 set a colour outright in HAM too, which is all that
 * FindColor() looks through there. */
static int aga_chat_size(void *handle, int *cols, int *rows)
{
    static const ULONG names[CHAT_PENS][3] = {
        { 0x55, 0xff, 0x55 }, { 0x55, 0xff, 0xff }, { 0xff, 0xff, 0x55 },
        { 0xff, 0xaa, 0x55 }, { 0xff, 0x88, 0xff }, { 0x88, 0xaa, 0xff }
    };
    static struct TextAttr topaz8 = { (STRPTR)"topaz.font", CHAT_FONT_HEIGHT,
                                      0, FPF_ROMFONT };
    aga_state *s = handle;
    if (!s->chat_rows) return 0;
    if (!s->chat_font) {
        struct ColorMap *map = s->scr->ViewPort.ColorMap;
        LONG last = s->ham >= 8 ? 63 : s->ham ? 15 : -1;
        int i;
        s->chat_font = OpenFont(&topaz8);
        if (!s->chat_font) return 0;
        s->chat_black = FindColor(map, 0, 0, 0, last);
        s->chat_white = FindColor(map, ~0UL, ~0UL, ~0UL, last);
        for (i = 0; i < CHAT_PENS; i++)
            s->chat_pens[i] = FindColor(map, names[i][0] * 0x01010101UL,
                                        names[i][1] * 0x01010101UL,
                                        names[i][2] * 0x01010101UL, last);
    }
    *cols = s->chat_cols;
    *rows = s->chat_rows;
    return 1;
}

static void free_emotes(aga_state *s)
{
    if (s->emote_bm) FreeBitMap(s->emote_bm);
    free(s->emote_pens);
    free(s->emote_ready);
    s->emote_bm = NULL;
    s->emote_pens = s->emote_ready = NULL;
    s->emote_count = 0;
}

/* The screen's bytes for an emote, worked out when it is first used. HAM can
 * start from black: a space or the border is always left of an emote. */
static const UBYTE *emote_pixels(aga_state *s, const mr_emotes *set, int index,
                                 int width)
{
    UBYTE *pens;
    if (set->count != s->emote_count) {
        free_emotes(s);
        s->emote_pens = malloc((size_t)set->count * width * MR_EMOTE_SIZE);
        s->emote_ready = calloc((size_t)set->count, 1);
        s->emote_bm = AllocBitMap((ULONG)width, 1, (ULONG)s->depth, 0, NULL);
        s->emote_count = set->count;
    }
    if (!s->emote_pens || !s->emote_ready || !s->emote_bm) return NULL;
    pens = s->emote_pens + (size_t)index * width * MR_EMOTE_SIZE;
    if (!s->emote_ready[index]) {
        const mr_emote *e = &set->e[index];
        UBYTE rgb[MR_EMOTE_SIZE * 2 * 3];
        int x, y, step = width / MR_EMOTE_SIZE;
        for (y = 0; y < MR_EMOTE_SIZE; y++, pens += width) {
            for (x = 0; x < width; x++)
                memcpy(rgb + x * 3,
                       e->rgb + (y * MR_EMOTE_SIZE + x / step) * 3, 3);
            if (s->ham)
                mr_ham_encode(rgb, width, 1, width * 3, pens, width, s->ham);
            else if (s->ehb)
                mr_dither_rgb_ehb(rgb, width, 1, width * 3, pens, width, y);
            else
                mr_dither_rgb_indexed(rgb, width, 1, width * 3, pens, width,
                                      y, s->depth);
        }
        pens -= width * MR_EMOTE_SIZE;
        s->emote_ready[index] = 1;
    }
    return pens;
}

static void draw_chat_line(aga_state *s, int line, const char *text, int cols,
                           int name_len)
{
    struct RastPort *rp = s->win->RPort;
    unsigned hash = 0;
    int k;
    for (k = 0; k < name_len; k++) hash = hash * 31u + (UBYTE)text[k];
    Move(rp, 0, s->chat_y + line * CHAT_FONT_HEIGHT +
                s->chat_font->tf_Baseline);
    SetABPenDrMd(rp, s->chat_pens[hash % CHAT_PENS], s->chat_black, JAM2);
    if (name_len) Text(rp, (CONST_STRPTR)text, name_len);
    SetAPen(rp, s->chat_white);
    if (cols > name_len)
        Text(rp, (CONST_STRPTR)text + name_len, cols - name_len);
}

/* Rows grow upwards from the bottom. One that has not changed is left alone. */
static void aga_show_chat(void *handle, const mr_chat_row *rows, int count,
                          const mr_emotes *emotes)
{
    aga_state *s = handle;
    struct RastPort *rp = s->win->RPort, temp;
    struct TextFont *old = rp->Font;
    char blank[MR_CHAT_COLS_MAX];
    int line, cols, all;
    if (!aga_chat_size(s, &cols, &all)) return;
    memset(blank, ' ', sizeof blank);
    SetFont(rp, s->chat_font);
    for (line = all - 1; count > 0 && line >= 0; line--) {
        const mr_chat_row *row = &rows[--count];
        int tall = row->emotes > 0, k;
        int width = cols > 40 ? MR_EMOTE_SIZE * 2 : MR_EMOTE_SIZE;
        if (tall && !line) break;
        if (s->chat_top[line] || (tall && !s->chat_top[line - 1]) ||
            memcmp(row, &s->chat_shown[line], sizeof *row)) {
            s->chat_shown[line] = *row;
            s->chat_top[line] = 0;
            draw_chat_line(s, line, row->text, cols, row->name_len);
            if (tall) {
                draw_chat_line(s, line - 1, blank, cols, 0);
                memset(&s->chat_shown[line - 1], 0, sizeof *row);
                s->chat_top[line - 1] = 1;
            }
            for (k = 0; emotes && k < row->emotes; k++) {
                const UBYTE *pens = row->emote[k].index < emotes->count
                    ? emote_pixels(s, emotes, row->emote[k].index, width)
                    : NULL;
                int x = row->emote[k].col * CHAT_FONT_WIDTH;
                int y = s->chat_y + (line - 1) * CHAT_FONT_HEIGHT;
                if (!pens) continue;
                InitRastPort(&temp);
                temp.BitMap = s->emote_bm;
                WritePixelArray8(rp, x, y, x + width - 1,
                                 y + MR_EMOTE_SIZE - 1, (UBYTE *)pens, &temp);
            }
        }
        if (tall) line--;
    }
    /* Tall rows can leave fewer lines in use than before. */
    for (; line >= 0; line--)
        if (s->chat_top[line] || s->chat_shown[line].text[0]) {
            draw_chat_line(s, line, blank, cols, 0);
            memset(&s->chat_shown[line], 0, sizeof s->chat_shown[line]);
            s->chat_top[line] = 0;
        }
    if (old) SetFont(rp, old);
    WaitBlit();
}

static void aga_close(void *handle)
{
    aga_state *s = (aga_state *)handle;
    struct IntuiMessage *msg;
    int attempt;

    if (!s) return;

    mr_yuv_planar_queue_disable();
    if (s->chat_font) CloseFont(s->chat_font);
    free_emotes(s);

    /* A real-hardware run hit a Guru 81000005 (CPU Zero Divide) here, on
     * exit, specifically with copper_vdouble active - i.e. exactly the
     * scenario this dev host cannot exercise (see the file header comment).
     * The picture itself was correct throughout playback; only closing
     * crashed. Two things were wrong, not one:
     *
     *   - The first fix (calling neither FreeVPortCopLists() nor
     *     RethinkDisplay() at all, trusting CloseScreen() to tear down the
     *     ViewPort's UCopIns on its own) did not stop the crash. CloseScreen()
     *     itself was choking on a screen whose ViewPort.UCopIns still pointed
     *     at our custom list.
     *   - The real fix is an explicit five-step lifecycle: (1) stop blits and
     *     close the window first, (2) detach the custom list by clearing
     *     ViewPort.UCopIns directly (not via FreeVPortCopLists(), which also
     *     frees - detaching and freeing are kept as two separate, ordered
     *     steps here), (3) rebuild/restore the display with RethinkDisplay()
     *     while the ViewPort is back to a plain, custom-copper-free state
     *     and the window is already gone, *before* CloseScreen() ever runs,
     *     (4) only then close the screen, and (5) free the three manually
     *     AllocMem()'d blocks (ucop_ci, ucop_cl, ucop) ourselves, exactly
     *     once, now that nothing else (no FreeVPortCopLists() call ever
     *     happens) will free them. This still is not confirmed on hardware -
     *     the previous fix looked just as reasonable and wasn't enough. */

    /* Step 1: stop blits and close the window. Custom planar screens are
     * shared Intuition/graphics objects - on real hardware CloseWindow()
     * returning does not guarantee that the last IDCMP message or blit/
     * screen reference has disappeared on the same instruction, so make
     * shutdown deliberately conservative. */
    if (s->win) {
        ModifyIDCMP(s->win, 0);
        if (s->win->UserPort) {
            while ((msg = (struct IntuiMessage *)GetMsg(s->win->UserPort)))
                ReplyMsg((struct Message *)msg);
        }
    }

    WaitBlit();

    if (s->win) {
        CloseWindow(s->win);
        s->win = NULL;
        /* Give Intuition two frames to retire window/layer references. */
        WaitTOF();
        WaitTOF();
    }

    /* Steps 2-3: detach the custom copper list and rebuild/restore the
     * display - with the window already gone and blits already stopped -
     * before CloseScreen() ever touches this screen. */
    if (s->ucop && s->scr) {
        s->scr->ViewPort.UCopIns = NULL;
        RethinkDisplay();
    }

    /* Step 4: close the screen. */
    if (s->scr) {
        for (attempt = 0; attempt < 50; attempt++) {
            if (CloseScreen(s->scr)) {
                s->scr = NULL;
                break;
            }
            WaitTOF();
        }
        if (s->scr) {
            ScreenToBack(s->scr);
            printf("planar: WARNING custom screen still busy after "
                   "50 VBlanks (shutdown)\n");
        } else if (attempt > 0) {
            printf("planar: custom screen closed after %d VBlank(s) "
                   "(shutdown)\n", attempt);
        }
    }

    /* Step 5: free the manually allocated Copper structures exactly once -
     * only now that the screen referencing them is gone (or, in the "still
     * busy" case above, has at least been detached and unmerged from the
     * system display in steps 2-3). */
    if (s->ucop_ci) {
        FreeMem(s->ucop_ci, (size_t)s->ucop_ninst * sizeof(struct CopIns));
        s->ucop_ci = NULL;
    }
    if (s->ucop_cl) {
        FreeMem(s->ucop_cl, sizeof(struct CopList));
        s->ucop_cl = NULL;
    }
    if (s->ucop) {
        FreeMem(s->ucop, sizeof(struct UCopList));
        s->ucop = NULL;
    }

    /* Keep all frame/blit storage alive until graphics has quiesced above. */
    if (s->plane_shadow) FreeMem(s->plane_shadow, s->fast_bytes);
    if (s->fast_planes) FreeMem(s->fast_planes, s->fast_bytes);
    if (s->enc_alloc) free(s->enc_alloc);
    if (s->scaled) free(s->scaled);
    if (s->chunky_alloc) free(s->chunky_alloc);
    if (s->tempbm) FreeBitMap(s->tempbm);
    s_kalms_active = 0;
    free(s);
}

static ULONG aga_wait_mask(void *handle)
{
    aga_state *s = (aga_state *)handle;
    if (!s || !s->win || !s->win->UserPort) return 0;
    return 1UL << s->win->UserPort->mp_SigBit;
}

const display_backend backend_aga = {
    .name = "AGA",
    .open = aga_open,
    .show = aga_show,
    .subtitle = aga_subtitle,
    .chat_size = aga_chat_size,
    .show_chat = aga_show_chat,
    .poll = aga_poll,
    .close = aga_close,
    .wait_mask = aga_wait_mask,
    .supports_indexed = aga_supports_indexed,
    .show_indexed = aga_show_indexed,
    .supports_yuv_indexed = aga_supports_yuv_indexed
    /* timing/status/toggle_fullscreen left NULL - AGA has none of these. */
};
