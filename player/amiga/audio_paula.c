/*
 * MintVID - Paula (audio.device) PCM output backend.
 *
 * One allocated left/right Paula pair, signed 8-bit, double-buffered per
 * side. Mono PCM is sent to both speakers; stereo PCM retains its channels.
 * The ring FIFO and master clock count sample frames (left/right pairs).
 *
 * Teardown follows MintAMP's hard-won rule: an in-flight CMD_WRITE must be
 * AbortIO'd and WaitIO'd (reaped) before the chip buffer it points at is freed
 * or the device is closed, so Paula never DMAs freed memory.
 */
#include "audio_backend.h"
#include "mr_audio_rate.h"
#include "../core/mr_muldiv64.h"

#include <exec/types.h>
#include <exec/memory.h>
#include <exec/io.h>
#include <devices/audio.h>
#include <devices/timer.h>
#include <dos/dos.h>
#include <dos/dosextens.h>
#include <dos/dostags.h>
#include <proto/exec.h>
#include <clib/alib_protos.h>   /* BeginIO() prototype (amiga.lib helper) */
#include <proto/timer.h>
#include <proto/dos.h>

#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <limits.h>

#define PAL_CLOCK  3546895UL   /* Paula colour clock (PAL)                  */
#define MIN_PERIOD 124         /* Paula hardware minimum period             */
#define NBUF       2           /* double buffer                            */
#define SIDES      2           /* Paula's left and right outputs          */
#define LEFT       0
#define RIGHT      1
#define PAULA_REQUEST_MS 200    /* was 100 (measured validation value) - a
                                 * WinUAE 854x480 TurboGT run still showed
                                 * hw-starvations (both NBUF chip buffers
                                 * empty at once) climbing continuously, ~1
                                 * every 100-150ms for the whole session even
                                 * after mrplay.c's skip_stale_output fix
                                 * reclaimed CPU for late frames - audible as
                                 * a persistent echo/stutter (Paula briefly
                                 * repeating the outgoing buffer's tail on a
                                 * genuine double-buffer underrun is a known
                                 * hardware behaviour, not a software double-
                                 * feed bug). Doubling the buffer gives twice
                                 * the slack against feed-rate jitter per
                                 * refill, at the cost of ~100ms more audio
                                 * latency and 2x chip RAM for these buffers
                                 * (rate * 0.1s more, e.g. ~2.2 KB at 22050 Hz
                                 * mono 8-bit) - re-tune here if a real Amiga/
                                 * WinUAE pass says otherwise. mrplay.c's
                                 * AUDIO_RESCUE_ENTRY_MS/TARGET_MS/
                                 * ONE_REQUEST_MS are defined in terms of one/
                                 * two of these requests and were doubled to
                                 * match - keep them in step with this. */

typedef struct audio_request_timeline {
    uint64_t sequence;
    unsigned submitted_samples;
    uint64_t scheduled_start_us, scheduled_end_us;
    enum mr_audio_request_state state;
} audio_request_timeline;

extern struct Device *TimerBase;

typedef struct paula_audio {
    mr_audio        base;          /* first: audio.c dispatches through it  */
    struct MsgPort *port;
    struct IOAudio *owner;      /* owns both allocated channels            */
    struct IOAudio *io[NBUF][SIDES];
    signed char    *chip[NBUF][SIDES];
    int             bufsz;         /* samples per chip buffer               */
    int             busy[NBUF];
    int             side_busy[NBUF][SIDES];
    int             nsub[NBUF];    /* samples submitted in that buffer      */
    audio_request_timeline request[NBUF];
    int             opened;        /* audio.device open (owner)             */
    struct Task    *parent_task;
    struct Task    *worker_task;
    BYTE            ready_sig, stopped_sig, wake_sig;
    int             ready_ok;
    volatile int    shutdown;
    unsigned        actual_active;

    unsigned        period;
    unsigned        rate;
    unsigned        output_rate;
    mr_audio_rate_state rate_state;
    int             src_channels;
    int             src_bits;

    signed char    *fifo;          /* interleaved signed 8-bit L/R frames   */
    unsigned        fifo_size;
    unsigned        head, tail, count;
    unsigned long   fifo_dropped_samples;

    uint64_t        completed_samples;
    uint64_t        next_sequence, timeline_end_us, last_reported_clock_us;
    uint64_t        clock_largest_step_us;
    uint64_t        startup_clock_largest_step_us;
    clock_t         last_service;
    clock_t         longest_service_gap;
    unsigned long   hardware_starvations;
    uint64_t        silent_us, longest_silent_us;
    unsigned long   minimum_buffered_ms;
    unsigned long   minimum_active_ms;
    int             had_buffered_audio;
    int             running;
    int             volume;         /* audio.device range 0..64             */
    int             ever_started;
    int             hardware_starved;
    clock_t         no_active_since;
    clock_t         longest_no_active;
} paula_audio;

static const mr_audio_ops paula_ops;
static void paula_close(mr_audio *base);
static unsigned long paula_buffered_ms(mr_audio *base);

static int request_active(paula_audio *a, int i)
{
    return a->busy[i] && a->request[i].state != AUDIO_REQ_COMPLETE;
}

static int active_request_count(paula_audio *a)
{
    int i, n = 0;
    for (i = 0; i < NBUF; i++) if (request_active(a, i)) n++;
    return n;
}

static int oldest_request(paula_audio *a)
{
    int i, oldest = -1;
    for (i = 0; i < NBUF; i++) {
        if (a->request[i].state == AUDIO_REQ_IDLE) continue;
        if (oldest < 0 || a->request[i].sequence < a->request[oldest].sequence)
            oldest = i;
    }
    return oldest;
}

static uint64_t request_duration_us(paula_audio *a, unsigned samples)
{
    /* a->output_rate is a Paula output rate, always well under 65536 (see
     * MIN_PERIOD above) - mr_u64_div_u16 avoids the __muldi3/__divdi3 pair
     * plain `(uint64_t)samples * 1000000ULL / a->output_rate` costs on
     * m68k (see core/mr_muldiv64.h). */
    return mr_u64_div_u16(mr_u64_mul_u32(samples, 1000000u), a->output_rate);
}

static unsigned request_estimated_played(paula_audio *a, int i, uint64_t now)
{
    audio_request_timeline *r = &a->request[i];
    uint64_t elapsed, duration;
    if (r->state == AUDIO_REQ_COMPLETE || now >= r->scheduled_end_us)
        return r->submitted_samples;
    if (now <= r->scheduled_start_us) return 0;
    elapsed = now - r->scheduled_start_us;
    duration = r->scheduled_end_us - r->scheduled_start_us;
    /* elapsed/duration are bounded by one request's span (PAULA_REQUEST_MS,
     * comfortably under mr_u64_div_u24's 2^24us~=16.7s bound) - same
     * libgcc-avoidance as request_duration_us above. */
    return duration ? (unsigned)mr_u64_div_u24(
        mr_u64_mul_u32(elapsed, r->submitted_samples), (uint32_t)duration) : 0;
}

static void audio_worker_entry(void);

/* ---- ring FIFO ---------------------------------------------------------- */

static void fifo_push(paula_audio *a, signed char left, signed char right)
{
    if (a->count >= a->fifo_size) {
        a->fifo_dropped_samples++;             /* explicit bounded overflow */
        return;
    }
    a->fifo[a->head * SIDES + LEFT] = left;
    a->fifo[a->head * SIDES + RIGHT] = right;
    a->head = (a->head + 1) % a->fifo_size;
    a->count++;
}

static int fifo_pop_into(paula_audio *a, signed char *left,
                         signed char *right, int n)
{
    int i = 0;
    while (i < n && a->count) {
        left[i] = a->fifo[a->tail * SIDES + LEFT];
        right[i++] = a->fifo[a->tail * SIDES + RIGHT];
        a->tail = (a->tail + 1) % a->fifo_size;
        a->count--;
    }
    return i;
}

static void paula_flush(mr_audio *base)
{
    paula_audio *a = (paula_audio *)base;
    if (!a) return;
    /* Same Forbid() guard the push/pop paths use, so the worker task cannot be
     * mid-pop when the ring is reset. */
    Forbid();
    a->head = a->tail = 0;
    a->count = 0;
    Permit();
}

/* ---- lifecycle ---------------------------------------------------------- */

mr_audio *paula_audio_open(unsigned rate, int channels, int bits)
{
    paula_audio *a;
    struct Process *worker;
    struct EClockVal eclock_value;
    ULONG eclock_frequency;
    unsigned long paula_clock;

    if (rate == 0 || (bits != 8 && bits != 16) || channels < 1)
        return NULL;

    a = (paula_audio *)calloc(1, sizeof *a);
    if (!a) return NULL;
    a->base.ops = &paula_ops;
    a->ready_sig = a->stopped_sig = a->wake_sig = -1;
    a->rate = rate;
    a->src_channels = channels;
    a->src_bits = bits;
    /* Paula's colour clock is exactly five EClock ticks.  Using ReadEClock
     * also selects the right PAL/NTSC clock instead of silently drifting on
     * NTSC machines; retain the PAL value when timer.device is unavailable. */
    eclock_frequency = TimerBase ? ReadEClock(&eclock_value) : 0;
    paula_clock = eclock_frequency ? (unsigned long)eclock_frequency * 5UL
                                   : PAL_CLOCK;
    a->period = (unsigned)(paula_clock / rate);
    a->minimum_buffered_ms = ULONG_MAX;
    a->minimum_active_ms = ULONG_MAX;
    a->volume = 64;
    if (a->period < MIN_PERIOD) a->period = MIN_PERIOD;
    a->output_rate = (unsigned)(paula_clock / a->period);
    mr_audio_rate_init(&a->rate_state, rate, a->output_rate);

    /* libavc is a synchronous API and has no safe slice-yield hook. Keep two
     * genuinely submitted requests, each long enough to span the observed
     * 40-54 ms core decode calls plus scheduler overhead. */
    a->bufsz = (int)(a->output_rate * PAULA_REQUEST_MS / 1000);
    if (a->bufsz < 256) a->bufsz = 256;
    /* Several seconds of cushion: coarsely-interleaved files deliver audio in
     * multi-second chunks (e.g. CDR-Dinner's ~2.3 s), with video-only runs
     * between them. A one-second FIFO dropped the tail of each burst and then
     * starved during the video run - audible as chunky audio and stuttery
     * pacing. Buffer ~4 s so a burst fits and the video run does not starve.
     * Sync is unaffected: pacing follows samples actually played, not queued. */
    a->fifo_size = a->output_rate * 4;          /* ~4 s cushion              */
    if (a->fifo_size < 8192) a->fifo_size = 8192;
    a->fifo = (signed char *)malloc((size_t)a->fifo_size * SIDES);
    if (!a->fifo) { paula_close(&a->base); return NULL; }

    a->parent_task = FindTask(NULL);
    a->ready_sig = AllocSignal(-1);
    a->stopped_sig = AllocSignal(-1);
    if (a->ready_sig < 0 || a->stopped_sig < 0) { paula_close(&a->base); return NULL; }
    /* Back to 5 (its original value) - reverting a same-priority experiment
     * (0, matching the main task) that was tried as a fix for an MSMPEG4v2/
     * PCM audio-rescue cycling issue on WinUAE. That change was disproven on
     * its own terms first: a --time re-test at priority 0 showed the exact
     * same service-callback/hw-starvation/rescue-death-spiral pattern as
     * priority 5, so the "this worker was pre-empting the main task"
     * hypothesis it was based on was wrong (or at best not the dominant
     * cause) - see the investigation notes in CLAUDE.md/PR history for the
     * full chain of --time traces. Worse, the very next real-hardware test
     * of that priority-0 build - the first test in this whole investigation
     * run *without* --time - locked up the Amiga hard enough to need a
     * reset. No crash log exists for that run (no --time), so causation
     * isn't proven, but a live task-priority change is exactly the kind of
     * edit that can't be validated on this dev host (no AmigaOS toolchain -
     * see CLAUDE.md's "Validate against ffmpeg" section) and a change that
     * (a) demonstrably fixed nothing and (b) immediately preceded a full
     * system lockup is not worth the risk of keeping. Reverted to the
     * original, long-tested value pending a real explanation for the
     * lockup. */
    worker = CreateNewProcTags(NP_Entry, (ULONG)audio_worker_entry,
                               NP_Name, (ULONG)"MintVID Paula output",
                               NP_Priority, 5,
                               NP_StackSize, 16384UL,
                               TAG_END);
    if (!worker) {
        paula_close(&a->base); return NULL;
    }
    /* NP_UserData is not available in the AmigaOS 3.x NDK used by the
     * 68030 build.  Hand the context to the newly-created process through
     * the standard Task user-data field, then release its private bootstrap
     * wait.  Signals remain pending if the child has not reached Wait() yet.
     * Forbid() makes publishing the pointer and wakeup one atomic handoff. */
    Forbid();
    a->worker_task = &worker->pr_Task;
    worker->pr_Task.tc_UserData = a;
    Signal(a->worker_task, SIGBREAKF_CTRL_F);
    Permit();
    Wait(1UL << a->ready_sig);
    if (!a->ready_ok) { paula_close(&a->base); return NULL; }

    return &a->base;
}

static void paula_close(mr_audio *base)
{
    paula_audio *a = (paula_audio *)base;
    if (!a) return;
    if (a->worker_task) {
        Forbid();
        a->shutdown = 1;
        Permit();
        if (a->wake_sig >= 0) Signal(a->worker_task, 1UL << a->wake_sig);
        Wait(1UL << a->stopped_sig);
    }
    if (a->ready_sig >= 0) FreeSignal(a->ready_sig);
    if (a->stopped_sig >= 0) FreeSignal(a->stopped_sig);
    free(a->fifo);
    free(a);
}

/* ---- streaming ---------------------------------------------------------- */

static void fifo_push_resampled(paula_audio *a, signed char left,
                                signed char right)
{
    unsigned outputs = mr_audio_rate_outputs(&a->rate_state);
    while (outputs--) fifo_push(a, left, right);
}

static void paula_write(mr_audio *base, const unsigned char *pcm,
                        unsigned bytes)
{
    paula_audio *a = (paula_audio *)base;
    int bps, ch, framebytes;
    unsigned n, k;

    if (!a || !pcm) return;
    bps = a->src_bits / 8;
    ch  = a->src_channels;
    framebytes = bps * ch;
    if (framebytes <= 0) return;
    n = bytes / (unsigned)framebytes;

    Forbid();
    for (k = 0; k < n; k++) {
        const unsigned char *p = pcm + (size_t)k * framebytes;
        int l, r;
        if (a->src_bits == 16) {
            l = (int)(short)(p[0] | (p[1] << 8));       /* LE, signed */
            r = ch >= 2 ? (int)(short)(p[2] | (p[3] << 8)) : l;
        } else {
            l = (int)audio_pcm_u8_to_s16(p[0]);
            r = ch >= 2 ? (int)audio_pcm_u8_to_s16(p[1]) : l;
        }
        fifo_push_resampled(a, (signed char)(l >> 8),
                            (signed char)(r >> 8));
    }
    Permit();
    if (a->worker_task && a->wake_sig >= 0)
        Signal(a->worker_task, 1UL << a->wake_sig);
}

static void paula_write_s16(mr_audio *base, const short *pcm,
                            unsigned frames, int channels)
{
    paula_audio *a = (paula_audio *)base;
    unsigned k;
    if (!a || !pcm || channels < 1) return;
    Forbid();
    for (k = 0; k < frames; k++) {
        int l = pcm[(size_t)k * channels];
        int r = channels >= 2 ? pcm[(size_t)k * channels + 1] : l;
        fifo_push_resampled(a, (signed char)(l >> 8),
                            (signed char)(r >> 8));
    }
    Permit();
    if (a->worker_task && a->wake_sig >= 0)
        Signal(a->worker_task, 1UL << a->wake_sig);
}

static void audio_pump(paula_audio *a)
{
    int i;
    /* service_now/last_service/no_active_since/longest_service_gap/
     * longest_no_active only ever feed audio_diagnostics(), read solely by
     * mrplay.c's --time "audio diagnostics:"/"audio hardware:" report -
     * skip the clock() call and its bookkeeping on every ordinary wake of
     * this worker task when nobody is watching. hardware_starved/
     * hardware_starvations below are real rescue-logic inputs and stay
     * unconditional. */
    clock_t service_now = 0;
    uint64_t now;
    unsigned long buffered;
    int active_at_entry;
    if (!a) return;
    now = audio_now_us();
    if (audio_want_time) {
        service_now = clock();
        if (a->last_service && service_now - a->last_service > a->longest_service_gap)
            a->longest_service_gap = service_now - a->last_service;
        a->last_service = service_now;
    }
    active_at_entry = active_request_count(a);
    if (audio_want_time) {
        if (a->running && active_at_entry == 0) {
            if (!a->no_active_since) a->no_active_since = service_now;
        } else a->no_active_since = 0;
    }

    /* Each slot is a left/right pair. Keep the pair's buffer and timeline
     * alive until both hardware channels have finished the same frames. */
    for (i = 0; i < NBUF; i++) {
        int side;
        if (!a->busy[i]) continue;
        for (side = 0; side < SIDES; side++) {
            if (a->side_busy[i][side] &&
                CheckIO((struct IORequest *)a->io[i][side])) {
                WaitIO((struct IORequest *)a->io[i][side]);
                a->side_busy[i][side] = 0;
            }
        }
        if (!a->side_busy[i][LEFT] && !a->side_busy[i][RIGHT]) {
            a->busy[i] = 0;
            a->request[i].state = AUDIO_REQ_COMPLETE;
        }
    }
    /* Commit completed requests strictly in submission order. A later array
     * slot completing first must never advance the master clock past an older
     * outstanding request. */
    for (;;) {
        int oldest = oldest_request(a);
        if (oldest < 0 || a->request[oldest].state != AUDIO_REQ_COMPLETE) break;
        a->completed_samples += a->request[oldest].submitted_samples;
        memset(&a->request[oldest], 0, sizeof a->request[oldest]);
    }
    {
        int oldest = oldest_request(a);
        if (oldest >= 0) a->request[oldest].state = AUDIO_REQ_PLAYING;
    }

    /* `running` is the actual Paula gate, not just a diagnostics flag. During
     * startup/rebuffer/pause keep newly decoded PCM in the software FIFO so
     * mrplay can build its requested cushion before audio.device starts
     * consuming it. Already-submitted requests are allowed to finish cleanly;
     * no new CMD_WRITE is issued until playback is resumed. */
    if (a->running) {
        /* Submit idle buffers from the FIFO. */
        for (i = 0; i < NBUF; i++) {
            if (!a->busy[i] && a->request[i].state == AUDIO_REQ_IDLE) {
                int had_outstanding = oldest_request(a) >= 0;
                int n;
                Forbid();
                n = fifo_pop_into(a, a->chip[i][LEFT],
                                  a->chip[i][RIGHT], a->bufsz);
                Permit();
                if (n <= 0) continue;
                /* CMD_WRITE targets one Paula channel. Stop/start the pair
                 * together when playback starts or recovers from starvation,
                 * so the first left/right samples start on the same tick. */
                if (!had_outstanding) {
                    a->owner->ioa_Request.io_Command = CMD_STOP;
                    a->owner->ioa_Request.io_Flags = 0;
                    BeginIO((struct IORequest *)a->owner);
                    WaitIO((struct IORequest *)a->owner);
                }
                {
                    int side;
                    for (side = 0; side < SIDES; side++) {
                        struct IOAudio *io = a->io[i][side];
                        io->ioa_Request.io_Command = CMD_WRITE;
                        io->ioa_Request.io_Flags   = ADIOF_PERVOL;
                        io->ioa_Data   = (UBYTE *)a->chip[i][side];
                        io->ioa_Length = (ULONG)n;
                        io->ioa_Period = a->period;
                        io->ioa_Volume = (UWORD)a->volume;
                        io->ioa_Cycles = 1;
                        BeginIO((struct IORequest *)io);
                        a->side_busy[i][side] = 1;
                    }
                }
                if (!had_outstanding) {
                    a->owner->ioa_Request.io_Command = CMD_START;
                    a->owner->ioa_Request.io_Flags = 0;
                    BeginIO((struct IORequest *)a->owner);
                    WaitIO((struct IORequest *)a->owner);
                    now = audio_now_us();
                }
                a->busy[i] = 1;
                a->nsub[i] = n;
                a->request[i].sequence = a->next_sequence++;
                a->request[i].submitted_samples = (unsigned)n;
                if (a->timeline_end_us && now > a->timeline_end_us) {
                    uint64_t gap = now - a->timeline_end_us;
                    a->silent_us += gap;
                    if (gap > a->longest_silent_us) a->longest_silent_us = gap;
                }
                a->request[i].scheduled_start_us = now > a->timeline_end_us
                                                   ? now : a->timeline_end_us;
                a->request[i].scheduled_end_us =
                    a->request[i].scheduled_start_us +
                    request_duration_us(a, (unsigned)n);
                a->timeline_end_us = a->request[i].scheduled_end_us;
                a->request[i].state = had_outstanding
                                    ? AUDIO_REQ_QUEUED : AUDIO_REQ_PLAYING;
            }
        }
    }
    buffered = paula_buffered_ms(&a->base);
    if ((buffered || a->had_buffered_audio) &&
        buffered < a->minimum_buffered_ms)
        a->minimum_buffered_ms = buffered;
    if (buffered) a->had_buffered_audio = 1;
    else if (a->had_buffered_audio) {
        a->had_buffered_audio = 0;
    }
    {
        int active = active_request_count(a);
        unsigned long active_samples = 0;
        for (i = 0; i < NBUF; i++)
            if (request_active(a, i)) active_samples += (unsigned long)a->nsub[i];
        if (a->running) {
            unsigned long active_ms = active_samples * 1000UL / a->rate;
            if (active_ms < a->minimum_active_ms)
                a->minimum_active_ms = active_ms;
        }
        if (a->running && active == 0 && !a->base.input_finished) {
            if (!a->hardware_starved) {
                a->hardware_starvations++;
                a->hardware_starved = 1;
            }
            if (audio_want_time) {
                clock_t gap;
                if (!a->no_active_since) a->no_active_since = service_now;
                gap = service_now - a->no_active_since;
                if (gap > a->longest_no_active) a->longest_no_active = gap;
            }
        } else {
            a->hardware_starved = 0;
            if (audio_want_time) a->no_active_since = 0;
        }
    }
}

static void paula_set_volume(mr_audio *base, int volume)
{
    paula_audio *a = (paula_audio *)base;
    if (!a) return;
    if (volume < 0) volume = 0;
    if (volume > 64) volume = 64;
    a->volume = volume;
}

static void audio_worker_cleanup(paula_audio *a)
{
    int i, side;
    for (i = 0; i < NBUF; i++) {
        for (side = 0; side < SIDES; side++) {
            if (a->side_busy[i][side] && a->io[i][side]) {
                AbortIO((struct IORequest *)a->io[i][side]);
                WaitIO((struct IORequest *)a->io[i][side]);
                a->side_busy[i][side] = 0;
            }
        }
        a->busy[i] = 0;
    }
    if (a->opened && a->owner) {
        CloseDevice((struct IORequest *)a->owner);
        a->opened = 0;
    }
    for (i = 0; i < NBUF; i++) {
        for (side = 0; side < SIDES; side++) {
            if (a->io[i][side])
                DeleteIORequest((struct IORequest *)a->io[i][side]);
            a->io[i][side] = NULL;
        }
    }
    if (a->owner) DeleteIORequest((struct IORequest *)a->owner);
    a->owner = NULL;
    if (a->port) { DeleteMsgPort(a->port); a->port = NULL; }
    for (i = 0; i < NBUF; i++) {
        for (side = 0; side < SIDES; side++) {
            if (a->chip[i][side]) FreeMem(a->chip[i][side], (ULONG)a->bufsz);
            a->chip[i][side] = NULL;
        }
    }
    if (a->wake_sig >= 0) { FreeSignal(a->wake_sig); a->wake_sig = -1; }
}

static void audio_worker_entry(void)
{
    static UBYTE stereo_pairs[4] = { 3, 5, 10, 12 };
    struct Task *self = FindTask(NULL);
    paula_audio *a;
    int i, side;
    ULONG mask, channel[SIDES];
    /* Parent publishes tc_UserData after CreateNewProcTags() returns. */
    Wait(SIGBREAKF_CTRL_F);
    a = (paula_audio *)self->tc_UserData;
    if (!a) return;
    a->worker_task = self;
    a->wake_sig = AllocSignal(-1);
    a->port = CreateMsgPort();
    if (a->wake_sig < 0 || !a->port) goto failed;
    a->owner = (struct IOAudio *)CreateIORequest(a->port, sizeof(struct IOAudio));
    if (!a->owner) goto failed;
    a->owner->ioa_Request.io_Message.mn_Node.ln_Pri = ADALLOC_MAXPREC;
    a->owner->ioa_Data = stereo_pairs;
    a->owner->ioa_Length = sizeof stereo_pairs;
    if (OpenDevice((CONST_STRPTR)"audio.device", 0,
                   (struct IORequest *)a->owner, 0) != 0) goto failed;
    a->opened = 1;
    /* The Hardware Reference Manual maps channels 0/3 to the left jack and
     * 1/2 to the right jack. The audio.device wiki states the reverse, but
     * a real left/right playback test confirmed the hardware mapping. Keep
     * the shared allocation key and send each CMD_WRITE to one channel. */
    mask = (ULONG)a->owner->ioa_Request.io_Unit & 15u;
    channel[LEFT] = mask & (1u | 8u);
    channel[RIGHT] = mask & (2u | 4u);
    if (!channel[LEFT] || !channel[RIGHT]) goto failed;
    for (i = 0; i < NBUF; i++) {
        for (side = 0; side < SIDES; side++) {
            struct Message keep;
            a->io[i][side] = (struct IOAudio *)CreateIORequest(
                a->port, sizeof(struct IOAudio));
            if (!a->io[i][side]) goto failed;
            keep = a->io[i][side]->ioa_Request.io_Message;
            memcpy(a->io[i][side], a->owner, sizeof(struct IOAudio));
            a->io[i][side]->ioa_Request.io_Message = keep;
            a->io[i][side]->ioa_Request.io_Message.mn_ReplyPort = a->port;
            a->io[i][side]->ioa_Request.io_Unit =
                (struct Unit *)(ULONG)channel[side];
            a->chip[i][side] = (signed char *)AllocMem((ULONG)a->bufsz,
                                                      MEMF_CHIP | MEMF_CLEAR);
            if (!a->chip[i][side]) goto failed;
        }
    }
    a->ready_ok = 1;
    Signal(a->parent_task, 1UL << a->ready_sig);
    for (;;) {
        ULONG signals;
        audio_pump(a);
        if (a->shutdown) break;
        signals = (1UL << a->port->mp_SigBit) | (1UL << a->wake_sig);
        Wait(signals);
    }
    audio_worker_cleanup(a);
    /* The parent may free this context and unload mrplay as soon as it
     * receives stopped_sig. Prevent it from running until this NP_Entry
     * worker has actually returned and DOS removes the task. Match the
     * HLS worker's final Forbid()/ReplyMsg() handshake; no Permit here. */
    Forbid();
    a->worker_task = NULL;
    Signal(a->parent_task, 1UL << a->stopped_sig);
    return;
failed:
    audio_worker_cleanup(a);
    /* A failed startup also wakes a parent that immediately calls
     * audio_close() and frees this context: the same exit race applies. */
    Forbid();
    a->worker_task = NULL;
    a->ready_ok = 0;
    Signal(a->parent_task, 1UL << a->ready_sig);
}

static uint64_t paula_elapsed_us(mr_audio *base)
{
    paula_audio *a = (paula_audio *)base;
    uint64_t samples, clock_us, now, step;
    int oldest, used = 0;
    if (!a || !a->output_rate) return 0;
    Forbid();
    now = audio_now_us();
    samples = a->completed_samples;
    oldest = oldest_request(a);
    while (oldest >= 0 && used++ < NBUF) {
        unsigned played = request_estimated_played(a, oldest, now);
        samples += played;
        if (played < a->request[oldest].submitted_samples) break;
        {
            uint64_t seq = a->request[oldest].sequence;
            int i, next = -1;
            for (i = 0; i < NBUF; i++)
                if (a->request[i].state != AUDIO_REQ_IDLE &&
                    a->request[i].sequence > seq &&
                    (next < 0 || a->request[i].sequence <
                               a->request[next].sequence)) next = i;
            oldest = next;
        }
    }
    /* samples is a's completed_samples running total - grows for the whole
     * playback session, so this is a genuine 64-bit dividend divided by a
     * runtime value (a->output_rate) on every call. audio_elapsed_us() is
     * the audio master clock: mrplay.c calls it at least once per displayed
     * video frame while audio is playing (never at all for video-only
     * playback), making this the hottest of the __muldi3/__divdi3 sites in
     * this file (see core/mr_muldiv64.h and the other call sites above). */
    clock_us = mr_u64_div_u16(mr_u64_mul_u32(samples, 1000000u), a->output_rate);
    if (clock_us < a->last_reported_clock_us)
        clock_us = a->last_reported_clock_us;
    step = clock_us - a->last_reported_clock_us;
    if (step > a->clock_largest_step_us) a->clock_largest_step_us = step;
    a->last_reported_clock_us = clock_us;
    Permit();
    return clock_us;
}

static unsigned long paula_buffered_ms(mr_audio *base)
{
    paula_audio *a = (paula_audio *)base;
    unsigned long samples;
    uint64_t now;
    int i;
    if (!a || !a->output_rate) return 0;
    Forbid();
    now = audio_now_us();
    samples = a->count;
    for (i = 0; i < NBUF; i++) {
        audio_request_timeline *r = &a->request[i];
        if (r->state == AUDIO_REQ_PLAYING || r->state == AUDIO_REQ_QUEUED) {
            unsigned played = request_estimated_played(a, i, now);
            if (played < r->submitted_samples) samples += r->submitted_samples - played;
        }
    }
    samples = samples * 1000UL / a->output_rate;
    Permit();
    return samples;
}

static unsigned long paula_capacity_ms(mr_audio *base)
{
    paula_audio *a = (paula_audio *)base;
    if (!a || !a->output_rate) return 0;
    return (unsigned long)a->fifo_size * 1000UL / a->output_rate;
}

static void paula_diagnostics(mr_audio *base, mr_audio_diagnostics *diag)
{
    paula_audio *a = (paula_audio *)base;
    uint64_t now;
    uint64_t clock_snapshot;
    if (!diag) return;
    memset(diag, 0, sizeof *diag);
    if (!a) return;
    clock_snapshot = paula_elapsed_us(&a->base);
    Forbid();
    now = audio_now_us();
    diag->hardware_starvations = a->hardware_starvations;
    diag->silent_ms = (unsigned long)(a->silent_us / 1000);
    diag->longest_silent_ms = (unsigned long)(a->longest_silent_us / 1000);
    diag->minimum_buffered_ms = a->minimum_buffered_ms == ULONG_MAX
                              ? 0 : a->minimum_buffered_ms;
    diag->minimum_active_ms = a->minimum_active_ms == ULONG_MAX
                            ? 0 : a->minimum_active_ms;
    diag->longest_service_gap_ms =
        (unsigned long)(a->longest_service_gap * 1000 / CLOCKS_PER_SEC);
    diag->longest_no_active_ms =
        (unsigned long)(a->longest_no_active * 1000 / CLOCKS_PER_SEC);
    diag->fifo_samples = a->count;
    diag->fifo_dropped_samples = a->fifo_dropped_samples;
    diag->audio_clock_us = clock_snapshot;
    diag->fifo_buffered_ms = a->count * 1000UL / a->output_rate;
    diag->clock_largest_step_us = a->clock_largest_step_us;
    diag->startup_clock_largest_step_us = a->startup_clock_largest_step_us;
    {
        int i;
        for (i = 0; i < NBUF; i++) {
            audio_request_timeline *r = &a->request[i];
            diag->request_samples[i] = a->busy[i] ? (unsigned long)a->nsub[i] : 0;
            diag->request_state[i] = !a->busy[i] ? 0 :
                (r->state == AUDIO_REQ_COMPLETE ? 2 : 1);
            if (diag->request_state[i] == 1) diag->active_requests++;
            diag->request_timeline_state[i] = (unsigned char)r->state;
            if ((r->state == AUDIO_REQ_PLAYING || r->state == AUDIO_REQ_QUEUED) &&
                now >= r->scheduled_start_us && now < r->scheduled_end_us) {
                diag->request_timeline_state[i] = AUDIO_REQ_PLAYING;
                unsigned played = request_estimated_played(a, i, now);
                unsigned remaining = played < r->submitted_samples
                                   ? r->submitted_samples - played : 0;
                diag->hardware_playing_remaining_ms =
                    remaining * 1000UL / a->output_rate;
                diag->oldest_request_sequence = r->sequence;
            } else if (r->state == AUDIO_REQ_QUEUED) {
                diag->hardware_queued_ms +=
                    r->submitted_samples * 1000UL / a->output_rate;
                if (!diag->oldest_request_sequence ||
                    r->sequence < diag->oldest_request_sequence)
                    diag->oldest_request_sequence = r->sequence;
            }
        }
    }
    diag->total_buffered_ms = diag->fifo_buffered_ms +
        diag->hardware_playing_remaining_ms + diag->hardware_queued_ms;
    diag->timeline_covered = (unsigned char)(oldest_request(a) >= 0);
    Permit();
}

static int paula_active_requests(mr_audio *base)
{
    paula_audio *a = (paula_audio *)base;
    int n;
    if (!a) return 0;
    Forbid(); n = active_request_count(a); Permit();
    return n;
}

static void paula_set_running(mr_audio *base, int running)
{
    paula_audio *a = (paula_audio *)base;
    int wake = 0;
    if (!a) return;
    Forbid();
    running = running != 0;
    if (running && !a->ever_started) {
        a->startup_clock_largest_step_us = a->clock_largest_step_us;
        a->clock_largest_step_us = 0;
        a->ever_started = 1;
    }
    if (running && !a->running) wake = 1;
    a->running = running;
    a->hardware_starved = 0;
    a->no_active_since = 0;
    Permit();
    /* The worker may be asleep with a full startup FIFO and no outstanding
     * audio.device request. Wake it when playback/resume opens the gate. */
    if (wake && a->worker_task && a->wake_sig >= 0)
        Signal(a->worker_task, 1UL << a->wake_sig);
}

static int paula_starved(mr_audio *base)
{
    paula_audio *a = (paula_audio *)base;
    int starved;
    if (!a) return 1;
    Forbid(); starved = oldest_request(a) < 0 && a->count == 0; Permit();
    return starved;
}

static const char *paula_name(mr_audio *base)
{
    (void)base;
    return "Paula stereo pair";
}

static const mr_audio_ops paula_ops = {
    paula_name,
    paula_close,
    paula_write,
    paula_write_s16,
    paula_elapsed_us,
    paula_starved,
    paula_buffered_ms,
    paula_capacity_ms,
    paula_diagnostics,
    paula_active_requests,
    paula_set_running,
    paula_set_volume,
    paula_flush
};
