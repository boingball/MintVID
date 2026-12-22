/* MintVID - fragmented MP4 demuxer. See mr_fmp4.h. */
#include "mr_fmp4.h"
#include "mr_avc.h"
#include "mr_muldiv64.h"

#include <stdlib.h>
#include <string.h>

#define BOX(a,b,c,d) (((uint32_t)(a)<<24)|((uint32_t)(b)<<16)|((uint32_t)(c)<<8)|(uint32_t)(d))
#define FMP4_HEADER_MAX (1024u * 1024u)     /* one moov or moof            */
#define FMP4_SAMPLE_MAX (8u * 1024u * 1024u)
#define FMP4_SAMPLES_MAX 65536u             /* per track and fragment      */
/* Like the other demuxers, the end of the input is MR_EAGAIN. */
#define FMP4_END MR_EAGAIN
/* A read that failed inside a stream of known length is not its end: the
 * server refused or the connection broke (YouTube answers 403 when it stops
 * serving a stream). Say so (MR_ERR) instead of ending quietly. A live
 * stream of unknown length still ends at its first failed read. */
#define READ_FAILED(f, off) \
    ((f)->len != MR_SOURCE_LEN_UNKNOWN && (size_t)(off) < (f)->len ? \
     ((f)->read_failed = 1, MR_ERR) : FMP4_END)
#define SAMPLE_IS_NON_SYNC 0x00010000u

static uint64_t rb64(const uint8_t *p)
{
    return (uint64_t)mr_rb32(p) << 32 | mr_rb32(p + 4);
}

static int reserve(uint8_t **buf, size_t *cap, size_t need)
{
    uint8_t *grown;
    if (need <= *cap) return 1;
    grown = (uint8_t *)realloc(*buf, need + need / 4);
    if (!grown) return 0;
    *buf = grown;
    *cap = need + need / 4;
    return 1;
}

/* The next box of any type in [*p, end). Returns its payload and moves *p
 * past it, or NULL at the end or at a malformed box. */
static const uint8_t *next_box(const uint8_t **p, const uint8_t *end,
                               uint32_t *type, uint32_t *size)
{
    const uint8_t *at = *p;
    uint32_t n;
    if (end - at < 8) return NULL;
    n = mr_rb32(at);
    if (n < 8 || n > (size_t)(end - at)) return NULL;
    *type = mr_rb32(at + 4);
    *size = n - 8;
    *p = at + n;
    return at + 8;
}

static const uint8_t *find_box(const uint8_t *p, uint32_t len, uint32_t want,
                               uint32_t *size)
{
    const uint8_t *end = p + len, *body;
    uint32_t type;
    while ((body = next_box(&p, end, &type, size)) != NULL)
        if (type == want) return body;
    return NULL;
}

static uint64_t to_us(uint64_t t, uint32_t timescale)
{
    if (!timescale) return 0;
    if (timescale == 1000000u) return t;
    if (timescale < (1u << 24))
        return mr_u64_div_u24(mr_u64_mul_u32(t, 1000000u), timescale);
    return t / timescale * 1000000u + t % timescale * 1000000u / timescale;
}

static void read_track_ids(mr_fmp4 *f, const uint8_t *moov, uint32_t len)
{
    const uint8_t *p = moov, *end = moov + len, *trak;
    uint32_t type, size;
    f->video_track.id = f->audio_track.id = 0;
    while ((trak = next_box(&p, end, &type, &size)) != NULL) {
        const uint8_t *tkhd, *mdia, *mdhd, *hdlr;
        uint32_t tkhd_len, mdia_len, mdhd_len, hdlr_len;
        mr_fmp4_track *t;
        if (type != BOX('t','r','a','k')) continue;
        tkhd = find_box(trak, size, BOX('t','k','h','d'), &tkhd_len);
        mdia = find_box(trak, size, BOX('m','d','i','a'), &mdia_len);
        if (!tkhd || !mdia) continue;
        mdhd = find_box(mdia, mdia_len, BOX('m','d','h','d'), &mdhd_len);
        hdlr = find_box(mdia, mdia_len, BOX('h','d','l','r'), &hdlr_len);
        if (!mdhd || !hdlr || hdlr_len < 12) continue;
        t = mr_rb32(hdlr + 8) == BOX('v','i','d','e') ? &f->video_track :
            mr_rb32(hdlr + 8) == BOX('s','o','u','n') ? &f->audio_track : NULL;
        if (!t || t->id) continue;             /* like mr_mov.c: first wins */
        if (tkhd_len < (tkhd[0] == 1 ? 24u : 16u) ||
            mdhd_len < (mdhd[0] == 1 ? 24u : 16u)) continue;
        t->id = mr_rb32(tkhd + (tkhd[0] == 1 ? 20 : 12));
        t->timescale = mr_rb32(mdhd + (mdhd[0] == 1 ? 20 : 12));
        t->default_duration = t->default_size = t->default_flags = 0;
    }
}

static void read_defaults(mr_fmp4 *f, const uint8_t *moov, uint32_t len)
{
    uint32_t mvex_len, type, size;
    const uint8_t *p = find_box(moov, len, BOX('m','v','e','x'), &mvex_len);
    const uint8_t *end, *trex;
    if (!p) return;
    end = p + mvex_len;
    while ((trex = next_box(&p, end, &type, &size)) != NULL) {
        mr_fmp4_track *t;
        uint32_t id;
        if (type != BOX('t','r','e','x') || size < 24) continue;
        id = mr_rb32(trex + 4);
        t = id && id == f->video_track.id ? &f->video_track :
            id && id == f->audio_track.id ? &f->audio_track : NULL;
        if (!t) continue;
        t->default_duration = mr_rb32(trex + 12);
        t->default_size = mr_rb32(trex + 16);
        t->default_flags = mr_rb32(trex + 20);
    }
}

/* ADTS header for raw AAC access units, from the AudioSpecificConfig. */
static int make_adts(mr_fmp4 *f, const mr_audio_info *a)
{
    unsigned object, rate, channels;
    if (a->config_len < 2) return 0;
    object = a->config[0] >> 3;
    rate = (a->config[0] & 7u) << 1 | a->config[1] >> 7;
    channels = a->config[1] >> 3 & 15u;
    if (object == 5 || object == 29) object = 2;     /* HE-AAC over an LC core */
    if (object < 1 || object > 4 || rate > 12 || !channels || channels > 7)
        return 0;
    f->adts[0] = 0xff;
    f->adts[1] = 0xf1;
    f->adts[2] = (uint8_t)((object - 1) << 6 | rate << 2 | channels >> 2);
    f->adts[3] = (uint8_t)((channels & 3) << 6);
    f->adts[4] = 0;
    f->adts[5] = 0x1f;
    f->adts[6] = 0xfc;
    return 1;
}

/* An audio-only stream's moov: just the AAC track. */
static mr_status read_audio_moov(mr_fmp4 *f, uint8_t *moov, uint32_t len)
{
    mr_mov parsed;
    int first = !f->audio.valid;
    (void)mr_mov_open_header(&parsed, moov, len);   /* (no video: "EFORMAT") */
    if (!parsed.audio.valid || parsed.audio.format_tag != MR_AUDIO_FORMAT_AAC ||
        !make_adts(f, &parsed.audio)) {
        if (first) mr_source_set_error("only AAC sound is supported in DASH audio");
        mr_mov_close(&parsed);
        return MR_EUNSUPPORTED;
    }
    read_track_ids(f, moov, len);
    read_defaults(f, moov, len);
    f->video_track.id = 0;
    if (first) {
        f->header = parsed;
        f->audio = parsed.audio;
        f->audio.config_len = 0;                     /* packets carry ADTS  */
    } else {
        mr_mov_close(&parsed);
    }
    return f->audio_track.id ? MR_OK : MR_EFORMAT;
}

/* Take up a moov. The first also defines what the player sees; its header
 * stays allocated because the decoder borrows its configuration. */
static mr_status read_moov(mr_fmp4 *f, uint8_t *moov, uint32_t len)
{
    mr_mov parsed;
    mr_status st = mr_mov_open_header(&parsed, moov, len);
    uint32_t need = 0;
    int nal_length_size = 0, first = !f->video.valid;
    uint8_t *sets;
    if (st != MR_OK) { mr_mov_close(&parsed); return st; }
    if (parsed.video.fourcc != MR_FOURCC('a','v','c','1') ||
        !parsed.video.config) {
        if (first)
            mr_source_set_error("only H.264 video is supported in fragmented MP4");
        mr_mov_close(&parsed);
        return MR_EUNSUPPORTED;
    }
    mr_avcc_config_to_annexb(parsed.video.config, parsed.video.config_len,
                             NULL, 0, &need, &nal_length_size);
    sets = need ? (uint8_t *)malloc(need) : NULL;
    if (!sets ||
        mr_avcc_config_to_annexb(parsed.video.config, parsed.video.config_len,
                                 sets, need, &need, &nal_length_size) != MR_OK) {
        /* Keep the previous settings. */
        free(sets);
        mr_mov_close(&parsed);
        return MR_EFORMAT;
    }
    free(f->parameter_sets);
    f->parameter_sets = sets;
    f->parameter_sets_len = need;
    f->nal_length_size = nal_length_size;
    read_track_ids(f, moov, len);
    read_defaults(f, moov, len);
    if (!parsed.audio.valid || parsed.audio.format_tag != MR_AUDIO_FORMAT_AAC ||
        !make_adts(f, &parsed.audio))
        f->audio_track.id = 0;
    if (first) {
        f->header = parsed;
        f->video = parsed.video;
        f->video.rate = f->video_track.timescale;
        f->video.scale = f->video_track.default_duration;
        if (!f->video.scale) f->video.scale = f->video.rate / 30;
        if (!f->video.rate || !f->video.scale) {
            f->video.rate = 30;
            f->video.scale = 1;
        }
        if (f->audio_track.id) {
            f->audio = parsed.audio;
            f->audio.config_len = 0;                 /* packets carry ADTS  */
        }
    } else {
        mr_mov_close(&parsed);
    }
    return f->video_track.id ? MR_OK : MR_EFORMAT;
}

static mr_status add_sample(mr_fmp4_track *t, size_t off, uint32_t size,
                            uint64_t dts, int32_t offset, int key)
{
    mr_fmp4_sample *s;
    if (t->count == t->cap) {
        uint32_t cap = t->cap ? t->cap * 2 : 64;
        if (cap > FMP4_SAMPLES_MAX) return MR_EFORMAT;
        s = (mr_fmp4_sample *)realloc(t->samples, cap * sizeof *s);
        if (!s) return MR_ENOMEM;
        t->samples = s;
        t->cap = cap;
    }
    s = &t->samples[t->count++];
    s->off = off;
    s->size = size;
    s->key = key;
    s->dts_us = to_us(dts, t->timescale);
    s->pts_us = to_us(offset < 0 && dts < (uint64_t)-(int64_t)offset
                          ? 0 : dts + (uint64_t)(int64_t)offset, t->timescale);
    return MR_OK;
}

static mr_status read_trun(mr_fmp4_track *t, const uint8_t *p, uint32_t len,
                           size_t base, size_t *data, uint32_t duration,
                           uint32_t size, uint32_t flags)
{
    uint32_t have, n, i, first_flags = 0, entry = 0;
    const uint8_t *end = p + len;
    if (len < 8) return MR_EFORMAT;
    have = mr_rb32(p) & 0xffffffu;
    n = mr_rb32(p + 4);
    p += 8;
    if ((have & 1u) && end - p >= 4) {
        *data = base + (size_t)(int32_t)mr_rb32(p);
        p += 4;
    }
    if (have & 4u) {
        if (end - p < 4) return MR_EFORMAT;
        first_flags = mr_rb32(p);
        p += 4;
    }
    for (i = 0x100u; i <= 0x800u; i <<= 1) if (have & i) entry += 4;
    if (n > FMP4_SAMPLES_MAX || (uint64_t)n * entry > (uint64_t)(end - p))
        return MR_EFORMAT;
    for (i = 0; i < n; i++) {
        uint32_t d = duration, s = size, fl = flags;
        int32_t offset = 0;
        mr_status st;
        if (have & 0x100u) { d = mr_rb32(p); p += 4; }
        if (have & 0x200u) { s = mr_rb32(p); p += 4; }
        if (have & 0x400u) { fl = mr_rb32(p); p += 4; }
        else if (!i && (have & 4u)) fl = first_flags;
        if (have & 0x800u) { offset = (int32_t)mr_rb32(p); p += 4; }
        if (s > FMP4_SAMPLE_MAX) return MR_EFORMAT;
        if (!t->count) t->first_dts = t->next_dts;
        st = add_sample(t, *data, s, t->next_dts, offset,
                        !(fl & SAMPLE_IS_NON_SYNC));
        if (st != MR_OK) return st;
        *data += s;
        t->next_dts += d;
    }
    return MR_OK;
}

static mr_status read_moof(mr_fmp4 *f, const uint8_t *moof, uint32_t len,
                           size_t start)
{
    const uint8_t *p = moof, *end = moof + len, *traf;
    uint32_t type, size;
    size_t data = start;
    while ((traf = next_box(&p, end, &type, &size)) != NULL) {
        const uint8_t *q = traf, *qend = traf + size, *box;
        uint32_t n, have, id, duration, sample_size, flags;
        mr_fmp4_track *t;
        size_t base = start;
        if (type != BOX('t','r','a','f')) continue;
        box = find_box(traf, size, BOX('t','f','h','d'), &n);
        if (!box || n < 8) return MR_EFORMAT;
        have = mr_rb32(box) & 0xffffffu;
        id = mr_rb32(box + 4);
        t = id && id == f->video_track.id ? &f->video_track :
            id && id == f->audio_track.id ? &f->audio_track : NULL;
        if (!t) continue;
        duration = t->default_duration;
        sample_size = t->default_size;
        flags = t->default_flags;
        {
            const uint8_t *b = box + 8, *bend = box + n;
            uint32_t need = (have & 1u ? 8 : 0) + (have & 2u ? 4 : 0) +
                            (have & 8u ? 4 : 0) + (have & 16u ? 4 : 0) +
                            (have & 32u ? 4 : 0);
            if ((uint32_t)(bend - b) < need) return MR_EFORMAT;
            if (have & 1u) {
                /* An absolute position only means something in a plain file. */
                if (f->len != MR_SOURCE_LEN_UNKNOWN) base = (size_t)rb64(b);
                b += 8;
            }
            if (have & 2u) b += 4;
            if (have & 8u) { duration = mr_rb32(b); b += 4; }
            if (have & 16u) { sample_size = mr_rb32(b); b += 4; }
            if (have & 32u) flags = mr_rb32(b);
        }
        box = find_box(traf, size, BOX('t','f','d','t'), &n);
        if (box && n >= (box[0] == 1 ? 12u : 8u))
            t->next_dts = box[0] == 1 ? rb64(box + 4) : mr_rb32(box + 4);
        while ((box = next_box(&q, qend, &type, &n)) != NULL) {
            mr_status st;
            if (type != BOX('t','r','u','n')) continue;
            st = read_trun(t, box, n, base, &data, duration, sample_size, flags);
            if (st != MR_OK) return st;
        }
    }
    return MR_OK;
}

static void clear_samples(mr_fmp4 *f)
{
    f->video_track.count = f->video_track.cursor = 0;
    f->audio_track.count = f->audio_track.cursor = 0;
}

/* Step over the mdat that follows a moof now, while its header is the next
 * thing in the stream. Left until its samples have been played, it lies a
 * whole fragment back: over 600 KB at 720p, which the HTTP buffer no longer
 * holds, so that one 8-byte read reconnected and fetched megabytes again. A
 * header that cannot be read here is simply met by next_top_box() later. */
static void skip_mdat_header(mr_fmp4 *f)
{
    uint8_t head[16];
    uint64_t size;
    if (f->len != MR_SOURCE_LEN_UNKNOWN &&
        (f->cursor > f->len || f->len - f->cursor < sizeof head))
        return;
    if (!mr_source_read_at(f->source, f->cursor, head, 8) ||
        mr_rb32(head + 4) != BOX('m','d','a','t'))
        return;
    size = mr_rb32(head);
    if (size == 1) {
        if (!mr_source_read_at(f->source, f->cursor + 8, head + 8, 8)) return;
        size = rb64(head + 8);
        if (size < 16) return;
    }
    if (size >= 8 && size <= 0x7fffffffu) f->cursor += (size_t)size;
}

/* Read one top-level box. */
static mr_status next_top_box(mr_fmp4 *f)
{
    uint8_t head[16];
    uint64_t size;
    uint32_t type;
    size_t start = f->cursor, header = 8;
    mr_status st = MR_OK;
    if (f->len != MR_SOURCE_LEN_UNKNOWN && (start > f->len || f->len - start < 8))
        return FMP4_END;                          /* the real end            */
    if (!mr_source_read_at(f->source, start, head, 8))
        return READ_FAILED(f, start);
    size = mr_rb32(head);
    type = mr_rb32(head + 4);
    if (size == 1) {
        if (!mr_source_read_at(f->source, start + 8, head + 8, 8))
            return READ_FAILED(f, start + 8);
        size = rb64(head + 8);
        header = 16;
    }
    if (size < header || size > 0x7fffffffu) return MR_EFORMAT;
    f->cursor = start + (size_t)size;
    if (type == BOX('m','o','o','v') || type == BOX('m','o','o','f')) {
        uint32_t len = (uint32_t)size - (uint32_t)header;
        if (len > FMP4_HEADER_MAX) return MR_EFORMAT;
        if (type == BOX('m','o','o','v')) {
            uint8_t *moov = (uint8_t *)malloc(len ? len : 1);
            int first = f->audio_only ? !f->audio.valid : !f->video.valid;
            if (!moov) return MR_ENOMEM;
            if (!mr_source_read_at(f->source, start + header, moov, len)) {
                free(moov);
                return READ_FAILED(f, start + header);
            }
            st = f->audio_only ? read_audio_moov(f, moov, len)
                               : read_moov(f, moov, len);
            /* The first header owns its bytes from here on. */
            if (first && (f->audio_only ? f->header.audio.valid
                                        : f->header.video.valid))
                f->header.metadata = moov;
            else free(moov);
        } else {
            if (!(f->audio_only ? f->audio.valid : f->video.valid))
                return MR_EFORMAT;
            if (!reserve(&f->scratch, &f->scratch_cap, len + 1)) return MR_ENOMEM;
            if (!mr_source_read_at(f->source, start + header, f->scratch, len))
                return READ_FAILED(f, start + header);
            clear_samples(f);
            st = read_moof(f, f->scratch, len, start);
            if (st != MR_OK) clear_samples(f);
            else skip_mdat_header(f);
        }
    }
    return st;
}

mr_status mr_fmp4_open_source(mr_fmp4 *f, mr_source *source, size_t len)
{
    unsigned boxes;
    memset(f, 0, sizeof *f);
    f->source = source;
    f->len = len;
    for (boxes = 0; boxes < 64 && !f->video.valid; boxes++) {
        mr_status st = next_top_box(f);
        if (st != MR_OK) return st == FMP4_END ? MR_EFORMAT : st;
    }
    if (!f->video.valid || !f->video_track.id) return MR_EFORMAT;
    /* The frame rate is only certain once there are pictures. Their fragment
     * stays queued for the first packets. */
    for (boxes = 0; boxes < 64 && !f->video_track.count; boxes++)
        if (next_top_box(f) != MR_OK) break;
    if (f->video_track.count) {
        mr_fmp4_track *t = &f->video_track;
        uint32_t total = (uint32_t)(t->next_dts - t->first_dts);
        uint32_t average = (total + t->count / 2) / t->count;
        if (average && t->timescale / average < 1000) {
            f->video.rate = t->timescale;
            f->video.scale = t->count > 1 || !t->default_duration
                ? average : t->default_duration;
        }
    }
    return MR_OK;
}

mr_status mr_fmp4_open_audio_source(mr_fmp4 *f, mr_source *source, size_t len)
{
    unsigned boxes;
    memset(f, 0, sizeof *f);
    f->source = source;
    f->len = len;
    f->audio_only = 1;
    for (boxes = 0; boxes < 64 && !f->audio.valid; boxes++) {
        mr_status st = next_top_box(f);
        if (st != MR_OK) return st == FMP4_END ? MR_EFORMAT : st;
    }
    return f->audio.valid && f->audio_track.id ? MR_OK : MR_EFORMAT;
}

static mr_status video_packet(mr_fmp4 *f, const mr_fmp4_sample *s, mr_packet *pkt)
{
    uint32_t lead = f->parameter_sets_len, len = s->size;
    uint8_t *body;
    if (!reserve(&f->packet, &f->packet_cap, (size_t)lead + len + 1))
        return MR_ENOMEM;
    body = f->packet + lead;
    if (f->nal_length_size == 4) {
        uint32_t at = 0;
        if (!mr_source_read_at(f->source, s->off, body, len)) return READ_FAILED(f, s->off);
        while (at < len) {
            uint32_t n;
            if (len - at < 4) return MR_EFORMAT;
            n = mr_rb32(body + at);
            if (!n || n > len - at - 4) return MR_EFORMAT;    /* damaged */
            body[at] = body[at + 1] = body[at + 2] = 0;
            body[at + 3] = 1;
            at += 4 + n;
        }
    } else {
        uint32_t out = 0;
        mr_status st;
        if (!reserve(&f->scratch, &f->scratch_cap, (size_t)len + 1)) return MR_ENOMEM;
        if (!mr_source_read_at(f->source, s->off, f->scratch, len)) return READ_FAILED(f, s->off);
        st = mr_avcc_sample_to_annexb(f->scratch, len, f->nal_length_size, body,
                                      (uint32_t)(f->packet_cap - lead), &out);
        if (st == MR_ENOMEM) {
            if (!reserve(&f->packet, &f->packet_cap, (size_t)lead + out))
                return MR_ENOMEM;
            body = f->packet + lead;
            st = mr_avcc_sample_to_annexb(f->scratch, len, f->nal_length_size,
                                          body, (uint32_t)(f->packet_cap - lead),
                                          &out);
        }
        if (st != MR_OK) return MR_EFORMAT;
        len = out;
    }
    if (s->key) memcpy(f->packet, f->parameter_sets, lead);
    pkt->data = s->key ? f->packet : body;
    pkt->len = s->key ? lead + len : len;
    pkt->is_video = 1;
    pkt->is_annexb = 1;
    return MR_OK;
}

static mr_status audio_packet(mr_fmp4 *f, const mr_fmp4_sample *s, mr_packet *pkt)
{
    uint32_t total = s->size + 7;
    uint8_t *p;
    if (total > 0x1fffu) return MR_EFORMAT;           /* ADTS length field    */
    if (!reserve(&f->packet, &f->packet_cap, total)) return MR_ENOMEM;
    p = f->packet;
    memcpy(p, f->adts, 7);
    p[3] |= (uint8_t)(total >> 11);
    p[4] = (uint8_t)(total >> 3);
    p[5] |= (uint8_t)((total & 7u) << 5);
    if (!mr_source_read_at(f->source, s->off, p + 7, s->size)) return READ_FAILED(f, s->off);
    pkt->data = p;
    pkt->len = total;
    pkt->is_video = 0;
    return MR_OK;
}

mr_status mr_fmp4_next_packet(mr_fmp4 *f, mr_packet *pkt)
{
    for (;;) {
        mr_fmp4_track *v = &f->video_track, *a = &f->audio_track;
        mr_fmp4_track *t;
        const mr_fmp4_sample *s;
        mr_status st;
        if (v->cursor == v->count && a->cursor == a->count) {
            size_t before = f->cursor;
            st = next_top_box(f);
            /* One bad fragment is not the end of a live stream, as long as
             * the next box can still be found. */
            if (st == MR_OK || (st == MR_EFORMAT && f->cursor > before))
                continue;
            return st;
        }
        /* In time order, sound first: a fragment may hold seconds of each. */
        t = a->cursor < a->count &&
            (v->cursor == v->count ||
             a->samples[a->cursor].dts_us <= v->samples[v->cursor].dts_us) ? a : v;
        s = &t->samples[t->cursor++];
        if (!s->size) continue;
        st = t == v ? video_packet(f, s, pkt) : audio_packet(f, s, pkt);
        if (st == MR_EFORMAT) continue;
        pkt->has_pts = 1;
        pkt->pts_us = s->pts_us;
        return st;
    }
}

void mr_fmp4_rewind(mr_fmp4 *f)
{
    clear_samples(f);
    f->cursor = 0;
}

void mr_fmp4_close(mr_fmp4 *f)
{
    mr_mov_close(&f->header);
    free(f->video_track.samples);
    free(f->audio_track.samples);
    free(f->parameter_sets);
    free(f->packet);
    free(f->scratch);
    memset(f, 0, sizeof *f);
}
