/*
 * Pins Smoosh (mr_h264_set_drop_nonsync(), the "datamosh" VQ mode) on real
 * H.264 streams:
 *
 *  - dropping every droppable access unit leaves exactly the keyframes, and
 *    each is byte-identical to the same picture from a normal decode - so
 *    the classifier never drops a keyframe and never lets a P/B slice
 *    through on either the AVCC (MP4) or the Annex-B (MPEG-TS) input path;
 *  - a partial drop pattern (the shape a late player produces) decodes with
 *    no errors, really drops pictures, and every keyframe after the smeared
 *    stretch is again byte-identical to the normal decode - proving the
 *    damage heals at the next keyframe instead of accumulating.
 *
 * Differential against our own full decode rather than ffmpeg: Smoosh's
 * surviving P pictures are deliberately wrong, and output count differs, so
 * only the keyframes have a meaningful reference.
 */
#include "../core/mr_demux.h"
#include "../core/mr_h264.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_FRAMES 256

typedef struct {
    uint64_t pts;
    uint8_t *data;
    size_t   len;
} frame_copy;

typedef struct {
    frame_copy f[MAX_FRAMES];
    int n;
    int skipped;
    int errors;
} decode_run;

static void keep(decode_run *run, mr_decoder *dec)
{
    const mr_frame *fr = &dec->frame;
    frame_copy *c;
    uint64_t pts = 0;
    int y;
    assert(run->n < MAX_FRAMES);
    assert(mr_h264_output_pts(dec, &pts));
    c = &run->f[run->n++];
    c->pts = pts;
    c->len = (size_t)fr->width * (size_t)fr->height * 3u;
    c->data = (uint8_t *)malloc(c->len);
    assert(c->data);
    for (y = 0; y < fr->height; y++)
        memcpy(c->data + (size_t)y * fr->width * 3u,
               fr->data + (size_t)y * fr->stride, (size_t)fr->width * 3u);
}

/* 0 = full decode, 1 = keyframes, 2 = Smoosh, 3 = disposable B only,
 * n > 3 = Smoosh keeping one picture in n. */
static void decode_from(const char *path, mr_h264_speed_mode speed, int drop_mode,
                        uint64_t seek_us, decode_run *run)
{
    mr_demux *dx = mr_demux_open_file(path);
    const mr_video_info *vi;
    mr_decoder dec;
    mr_packet pkt;
    unsigned long index = 0;
    uint64_t landed = 0;

    memset(run, 0, sizeof *run);
    if (!dx) { fprintf(stderr, "cannot open %s\n", path); exit(1); }
    vi = mr_demux_video(dx);
    assert(vi && vi->valid);
    assert(mr_decoder_open_config(&dec, &mr_codec_h264, vi->width, vi->height,
                                  vi->config, vi->config_len) == MR_OK);
    assert(mr_h264_set_speed_mode(&dec, speed));
    if (seek_us) {
        /* Warm the decoder and abandon its compressed and reordered pictures
         * as a player seek would. Keep the next clip's original timestamps. */
        unsigned n;
        mr_h264_set_drop_disposable(&dec, drop_mode == 3);
        for (n = 0; n < 12 && mr_demux_next_packet(dx, &pkt) == MR_OK;) {
            mr_status st;
            if (!pkt.is_video || !pkt.len) continue;
            mr_h264_set_input_annexb(&dec, pkt.is_annexb);
            st = mr_decoder_decode(&dec, pkt.data, pkt.len);
            assert(st == MR_OK || st == MR_EAGAIN || st == MR_SKIPPED);
            n++;
        }
        assert(n == 12);
        assert(mr_demux_seek(dx, seek_us, &landed) == MR_OK);
        assert(landed > 0 && landed <= seek_us);
        assert(mr_decoder_reset(&dec) == MR_OK);
        assert(mr_h264_set_speed_mode(&dec, speed));
    }
    while (mr_demux_next_packet(dx, &pkt) == MR_OK) {
        mr_status st;
        if (!pkt.is_video || !pkt.len) continue;
        mr_h264_set_input_annexb(&dec, pkt.is_annexb);
        assert(!seek_us || pkt.has_pts);
        mr_h264_set_input_pts(&dec, 1, seek_us ? pkt.pts_us : (uint64_t)index * 1000u);
        mr_h264_set_drop_nonsync(&dec, drop_mode == 1 ||
                                       (drop_mode == 2 && index % 3u != 0) ||
                                       (drop_mode > 3 &&
                                        index % (unsigned)drop_mode != 0));
        mr_h264_set_drop_disposable(&dec, drop_mode == 3);
        index++;
        st = mr_decoder_decode(&dec, pkt.data, pkt.len);
        if (st == MR_SKIPPED) { run->skipped++; continue; }
        if (st == MR_EAGAIN) continue;
        /* Counted so that the checks can say how many: there must be none.
         * libavc used to refuse every picture after the first dropped one on
         * Twitch's streams, which left Smoosh showing only keyframes. */
        if (st == MR_EFORMAT && (drop_mode == 2 || drop_mode > 3)) {
            run->errors++;
            continue;
        }
        if (st != MR_OK) {
            fprintf(stderr, "%s: decode error %d at packet %lu (drop mode %d)\n",
                    path, (int)st, index - 1, drop_mode);
            exit(1);
        }
        do keep(run, &dec); while (mr_decoder_drain(&dec) == MR_OK);
    }
    while (mr_decoder_flush(&dec) == MR_OK) keep(run, &dec);
    mr_decoder_close(&dec);
    mr_demux_close(dx);
}

static void decode(const char *path, mr_h264_speed_mode speed, int drop_mode,
                   decode_run *run)
{
    decode_from(path, speed, drop_mode, 0, run);
}

static const frame_copy *find(const decode_run *run, uint64_t pts)
{
    int i;
    for (i = 0; i < run->n; i++)
        if (run->f[i].pts == pts) return &run->f[i];
    return NULL;
}

static int same(const frame_copy *a, const frame_copy *b)
{
    return a && b && a->len == b->len && !memcmp(a->data, b->data, a->len);
}

static void check_classification(const char *path)
{
    const uint8_t disposable[] = {0, 0, 0, 2, 0x01, 0xa8};
    const uint8_t reference_b[] = {0, 0, 0, 2, 0x41, 0xa8};
    const uint8_t nonreference_p[] = {0, 0, 0, 2, 0x01, 0xe0};
    const uint8_t idr[] = {0, 0, 0, 2, 0x65, 0xb8};
    const uint8_t metadata[] = {0, 0, 0, 2, 0x06, 0x80, 0, 0, 0, 2, 0x01, 0xa8};
    const uint8_t ambiguous[] = {0, 0, 0, 2, 0x01, 0xa8, 0, 0, 0, 2, 0x01, 0xa8};
    const uint8_t invalid_slice[] = {0, 0, 0, 2, 0x01, 0x80};
    const uint8_t trailing_aud[] = {0, 0, 0, 2, 0x01, 0xa8, 0, 0, 0, 2, 0x09, 0xf0};
    mr_demux *dx = mr_demux_open_file(path);
    const mr_video_info *vi;
    mr_decoder dec;
    uint8_t pps[260] = {0};
    unsigned offset, size;
    assert(dx);
    vi = mr_demux_video(dx);
    assert(vi && vi->config_len >= 5 && (vi->config[4] & 3) == 3);
    assert(mr_decoder_open_config(&dec, &mr_codec_h264, vi->width, vi->height,
                                  vi->config, vi->config_len) == MR_OK);
    assert(mr_h264_classify_sample(&dec, disposable, sizeof disposable, 0) ==
           MR_H264_SAMPLE_DISPOSABLE);
    assert(mr_h264_classify_sample(&dec, reference_b, sizeof reference_b, 0) ==
           MR_H264_SAMPLE_KEEP);
    assert(mr_h264_classify_sample(&dec, nonreference_p, sizeof nonreference_p, 0) ==
           MR_H264_SAMPLE_KEEP);
    assert(mr_h264_classify_sample(&dec, idr, sizeof idr, 0) == MR_H264_SAMPLE_IDR);
    assert(mr_h264_classify_sample(&dec, metadata, sizeof metadata, 0) ==
           MR_H264_SAMPLE_KEEP);
    assert(mr_h264_classify_sample(&dec, ambiguous, sizeof ambiguous, 0) ==
           MR_H264_SAMPLE_KEEP);
    assert(mr_h264_classify_sample(&dec, invalid_slice, sizeof invalid_slice, 0) ==
           MR_H264_SAMPLE_KEEP);
    assert(mr_h264_classify_sample(&dec, trailing_aud, sizeof trailing_aud, 0) ==
           MR_H264_SAMPLE_KEEP);
    assert(mr_h264_classify_sample(&dec, disposable, sizeof disposable - 1, 0) ==
           MR_H264_SAMPLE_KEEP);
    assert(mr_h264_classify_sample(&dec, disposable, sizeof disposable, 1) ==
           MR_H264_SAMPLE_KEEP);

    /* The first PPS from the fixture's avcC, repeated in-band. A decoder
     * that accepted a new parameter set must stop assuming the old one. */
    assert((vi->config[5] & 31) == 1);
    offset = 8 + mr_rb16(vi->config + 6);
    assert(offset + 3 < vi->config_len && vi->config[offset++] == 1);
    size = mr_rb16(vi->config + offset);
    assert(size && size <= sizeof pps - 4 && offset + 2 + size <= vi->config_len);
    pps[2] = (uint8_t)(size >> 8);
    pps[3] = (uint8_t)size;
    memcpy(pps + 4, vi->config + offset + 2, size);
    assert((pps[4] & 31) == 8);
    mr_decoder_decode(&dec, pps, size + 4);
    assert(mr_h264_classify_sample(&dec, disposable, sizeof disposable, 0) ==
           MR_H264_SAMPLE_KEEP);
    mr_decoder_close(&dec);
    mr_demux_close(dx);
}

static void release(decode_run *run)
{
    int i;
    for (i = 0; i < run->n; i++) free(run->f[i].data);
}

static void check_disposable(const char *path, int should_skip, uint64_t seek_us)
{
    decode_run full, adaptive;
    int i;
    decode_from(path, MR_H264_SPEED_QUALITY, 0, seek_us, &full);
    decode_from(path, MR_H264_SPEED_QUALITY, 3, seek_us, &adaptive);
    assert((adaptive.skipped > 0) == should_skip);
    assert(adaptive.n + adaptive.skipped == full.n);
    for (i = 0; i < adaptive.n; ++i)
        assert(same(&adaptive.f[i], find(&full, adaptive.f[i].pts)));
    printf("  %s%s: adaptive kept %d exact pictures, skipped %d\n",
           path, seek_us ? " after seek" : "", adaptive.n, adaptive.skipped);
    release(&adaptive);
    release(&full);
}

static void check_file(const char *path, int expect_keys, int baseline)
{
    decode_run full, keys, mosh;
    int i, keys_matched = 0;

    decode(path, MR_H264_SPEED_QUALITY, 0, &full);
    decode(path, MR_H264_SPEED_QUALITY, 1, &keys);
    decode(path, MR_H264_SPEED_QUALITY, 2, &mosh);
    assert(full.skipped == 0);

    /* Drop everything droppable: only keyframes remain, bit-exact. */
    if (keys.n != expect_keys) {
        fprintf(stderr, "%s: %d keyframes survived, expected %d\n",
                path, keys.n, expect_keys);
        exit(1);
    }
    assert(keys.skipped == full.n - expect_keys);
    for (i = 0; i < keys.n; i++) {
        if (!same(&keys.f[i], find(&full, keys.f[i].pts))) {
            fprintf(stderr, "%s: keyframe pts=%lu differs from full decode\n",
                    path, (unsigned long)keys.f[i].pts);
            exit(1);
        }
    }

    /* Partial drops: real drops, keyframes heal exactly. Baseline (every
     * picture a P, the YouTube case) must never be refused at all. */
    assert(mosh.skipped > 0);
    assert(mosh.errors == 0);
    assert(mosh.n + mosh.skipped + mosh.errors == full.n);
    for (i = 0; i < keys.n; i++) {
        const frame_copy *m = find(&mosh, keys.f[i].pts);
        if (!same(m, &keys.f[i])) {
            fprintf(stderr, "%s: keyframe pts=%lu not restored after "
                            "smoosh drops\n",
                    path, (unsigned long)keys.f[i].pts);
            exit(1);
        }
        keys_matched++;
    }
    printf("  %s: full=%d keyframes=%d smoosh kept=%d dropped=%d "
           "refused=%d (keyframes exact: %d)\n", path, full.n, keys.n,
           mosh.n, mosh.skipped, mosh.errors, keys_matched);
    release(&full); release(&keys); release(&mosh);
}

/* Turbo+ decodes keyframes only, so each one must come out of the very
 * decode call that consumed it. In libavc's display-order mode a B-frame
 * stream's reorder delay held every keyframe back until two more had been
 * decoded (or the stream ended): 15 s late on 7.68 s GOPs, which mrplay then
 * dropped as stale, so live BBC IPTV showed one picture and stalled. */
static void check_turbo_plus_low_delay(const char *path, int expect_keys)
{
    mr_demux *dx = mr_demux_open_file(path);
    const mr_video_info *vi;
    mr_decoder dec;
    mr_packet pkt;
    unsigned long index = 0;
    int out = 0;

    if (!dx) { fprintf(stderr, "cannot open %s\n", path); exit(1); }
    vi = mr_demux_video(dx);
    assert(vi && vi->valid);
    assert(mr_decoder_open_config(&dec, &mr_codec_h264, vi->width, vi->height,
                                  vi->config, vi->config_len) == MR_OK);
    assert(mr_h264_set_speed_mode(&dec, MR_H264_SPEED_TURBO_PLUS));
    while (mr_demux_next_packet(dx, &pkt) == MR_OK) {
        mr_status st;
        uint64_t pts = 0;
        if (!pkt.is_video || !pkt.len) continue;
        mr_h264_set_input_annexb(&dec, pkt.is_annexb);
        mr_h264_set_input_pts(&dec, 1, (uint64_t)index * 1000u);
        st = mr_decoder_decode(&dec, pkt.data, pkt.len);
        index++;
        if (st != MR_OK) continue;
        do {
            assert(mr_h264_output_pts(&dec, &pts));
            if (pts != (uint64_t)(index - 1) * 1000u) {
                fprintf(stderr, "%s: Turbo+ picture from packet %lu came out "
                        "at packet %lu\n", path,
                        (unsigned long)(pts / 1000u), index - 1);
                exit(1);
            }
            out++;
        } while (mr_decoder_drain(&dec) == MR_OK);
    }
    if (mr_decoder_flush(&dec) == MR_OK) {
        fprintf(stderr, "%s: Turbo+ still held a picture until the flush\n",
                path);
        exit(1);
    }
    if (out != expect_keys) {
        fprintf(stderr, "%s: Turbo+ output %d pictures, expected %d\n",
                path, out, expect_keys);
        exit(1);
    }
    printf("  %s: Turbo+ output %d keyframes with no delay\n", path, out);
    mr_decoder_close(&dec);
    mr_demux_close(dx);
}

/* Every picture Smoosh keeps must decode, however many were dropped before it:
 * 17 and more wrap the 4-bit frame_num round to a picture still held.
 * Odd, so that the kept ones are not all B pictures, which Smoosh skips. */
static void check_kept_pictures(const char *path)
{
    static const int keep_one_in[] = { 5, 7, 9, 17, 23 };
    decode_run keys, mosh;
    unsigned i;
    decode(path, MR_H264_SPEED_QUALITY, 1, &keys);
    for (i = 0; i < sizeof keep_one_in / sizeof keep_one_in[0]; i++) {
        decode(path, MR_H264_SPEED_SMOOSH, keep_one_in[i], &mosh);
        printf("%s: drop pattern %d: %d shown (%d keyframes), %d dropped, "
               "%d refused\n", path, keep_one_in[i], mosh.n, keys.n,
               mosh.skipped, mosh.errors);
        assert(mosh.errors == 0);
        assert(mosh.n > keys.n);
        release(&mosh);
    }
    release(&keys);
}

int main(int argc, char **argv)
{
    decode_run turbo;
    check_kept_pictures("tests/assets/test_h264_refs_b0.ts");
    check_kept_pictures("tests/assets/test_h264_refs_b3.ts");
    /* Baseline, no B-frames, keyframe every 12 of 36 frames: the YouTube
     * itag 18 shape Smoosh exists for. MP4 = AVCC input, TS = Annex-B. */
    check_file("tests/assets/test_h264_gop.mp4", 3, 1);
    check_file("tests/assets/test_h264_gop.ts", 3, 1);
    /* High profile with B-frames (CABAC, reordering): 2 keyframes. */
    check_file("tests/assets/test_h264_high.mp4", 2, 0);
    check_file("tests/assets/test_h264_aac.ts", 2, 0);
    check_classification("tests/assets/test_h264_high.mp4");
    check_disposable("tests/assets/test_h264_gop.mp4", 0, 0);
    check_disposable("tests/assets/test_h264_high.mp4", 1, 0);
    check_disposable("tests/assets/test_h264_aac.ts", 0, 0);
    if (argc >= 2) {
        check_disposable(argv[1], 1, 0);
        /* The one-file Matroska fixture has real per-packet PTS after a
         * seek. The MP4/TS transport pair uses packet IDs instead. */
        if (argc == 2) check_disposable(argv[1], 1, 3000000);
    }
    if (argc >= 3) check_disposable(argv[2], 0, 0);

    check_turbo_plus_low_delay("tests/assets/test_h264_high.mp4", 2);
    check_turbo_plus_low_delay("tests/assets/test_h264_aac.ts", 2);
    check_turbo_plus_low_delay("tests/assets/test_h264_gop.ts", 3);

    /* The Smoosh speed mode itself is accepted and decodes like Turbo. */
    decode("tests/assets/test_h264_gop.mp4", MR_H264_SPEED_SMOOSH, 2, &turbo);
    assert(turbo.n > 3 && turbo.skipped > 0);
    release(&turbo);
    printf("mr_h264_smoosh_check: OK\n");
    return 0;
}
