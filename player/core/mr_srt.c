#include "mr_srt.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SRT_MAX_CUES 4096u
#define SRT_MAX_TEXT (256u * 1024u)
#define SRT_MAX_FILE (1024L * 1024L)
#define SRT_LINE 512u

typedef struct {
    uint32_t start, end, prefix_end;
    size_t text;
} srt_cue;

struct mr_srt {
    srt_cue *cues;
    char *text;
    size_t count, cue_cap, used, text_cap;
};

static int timestamp(const char *p, uint32_t *ms)
{
    unsigned h, m, s, f;
    unsigned i;
    static const int positions[] = {0, 1, 3, 4, 6, 7, 9, 10, 11};
    if (strlen(p) < 12 || p[2] != ':' || p[5] != ':' ||
        (p[8] != ',' && p[8] != '.'))
        return 0;
    for (i = 0; i < sizeof positions / sizeof positions[0]; ++i)
        if (p[positions[i]] < '0' || p[positions[i]] > '9') return 0;

    h = (p[0] - '0') * 10 + p[1] - '0';
    m = (p[3] - '0') * 10 + p[4] - '0';
    s = (p[6] - '0') * 10 + p[7] - '0';
    f = (p[9] - '0') * 100 + (p[10] - '0') * 10 + p[11] - '0';
    if (m >= 60 || s >= 60) return 0;
    *ms = ((h * 60 + m) * 60 + s) * 1000 + f;
    return 1;
}

static int timing_line(const char *line, uint32_t *start, uint32_t *end)
{
    const char *arrow = strstr(line, "-->");
    if (!arrow || !timestamp(line, start)) return 0;
    arrow += 3;
    while (*arrow == ' ' || *arrow == '\t') ++arrow;
    return timestamp(arrow, end) && *end > *start;
}

static int add_cue(mr_srt *srt, uint32_t start, uint32_t end, const char *text)
{
    size_t len = strlen(text) + 1;
    if (srt->count == SRT_MAX_CUES || len > SRT_MAX_TEXT - srt->used) return 0;
    if (srt->count == srt->cue_cap) {
        size_t cap = srt->cue_cap ? srt->cue_cap * 2 : 32;
        srt_cue *grown = realloc(srt->cues, cap * sizeof *grown);
        if (!grown) return 0;
        srt->cues = grown;
        srt->cue_cap = cap;
    }
    if (len > srt->text_cap - srt->used) {
        size_t cap = srt->text_cap ? srt->text_cap * 2 : 1024;
        char *grown;
        while (cap < srt->used + len) cap *= 2;
        grown = realloc(srt->text, cap);
        if (!grown) return 0;
        srt->text = grown;
        srt->text_cap = cap;
    }
    srt->cues[srt->count++] = (srt_cue){start, end, 0, srt->used};
    memcpy(srt->text + srt->used, text, len);
    srt->used += len;
    return 1;
}

static int compare_cue(const void *left, const void *right)
{
    const srt_cue *a = left, *b = right;
    if (a->start != b->start) return a->start < b->start ? -1 : 1;
    if (a->text == b->text) return 0;
    return a->text < b->text ? -1 : 1;
}

mr_srt *mr_srt_open(const char *path)
{
    FILE *file = fopen(path, "rb");
    mr_srt *srt;
    char line[SRT_LINE], text[SRT_LINE];
    size_t used = 0, i;
    uint32_t start = 0, end = 0, max_end = 0;
    int collecting = 0, ok = 1, first = 1;

    if (!file) return NULL;
    if (fseek(file, 0, SEEK_END) || ftell(file) > SRT_MAX_FILE ||
        fseek(file, 0, SEEK_SET)) { fclose(file); return NULL; }
    srt = calloc(1, sizeof *srt);
    if (!srt) { fclose(file); return NULL; }

    while (fgets(line, sizeof line, file)) {
        char *body = line;
        size_t len = strlen(line);
        if (len == sizeof line - 1 && line[len - 1] != '\n') {
            int c;
            while ((c = fgetc(file)) != EOF && c != '\n') {}
        }
        while (len && (line[len - 1] == '\r' || line[len - 1] == '\n'))
            line[--len] = '\0';
        if (first && len >= 3 && memcmp(line, "\xef\xbb\xbf", 3) == 0) body += 3;
        first = 0;
        while (*body == ' ' || *body == '\t') ++body;
        if (!collecting) {
            if (timing_line(body, &start, &end)) collecting = 1;
        } else if (!*body) {
            if (used && !add_cue(srt, start, end, text)) { ok = 0; break; }
            collecting = 0;
            used = 0;
        } else if (used + 1 < sizeof text) {
            size_t n;
            if (used) text[used++] = '\n';
            n = strlen(body);
            if (n > sizeof text - used - 1) n = sizeof text - used - 1;
            memcpy(text + used, body, n);
            used += n;
            text[used] = '\0';
        }
    }
    if (ok && collecting && used) ok = add_cue(srt, start, end, text);
    if (ferror(file)) ok = 0;
    fclose(file);
    if (!ok || !srt->count) { mr_srt_close(srt); return NULL; }

    qsort(srt->cues, srt->count, sizeof *srt->cues, compare_cue);
    for (i = 0; i < srt->count; ++i) {
        if (srt->cues[i].end > max_end) max_end = srt->cues[i].end;
        srt->cues[i].prefix_end = max_end;
    }
    return srt;
}

void mr_srt_close(mr_srt *srt)
{
    if (!srt) return;
    free(srt->text);
    free(srt->cues);
    free(srt);
}

const char *mr_srt_at(const mr_srt *srt, uint64_t pts_us)
{
    uint64_t ms = pts_us / 1000;
    size_t lo = 0, hi;
    if (!srt) return NULL;
    hi = srt->count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (srt->cues[mid].start <= ms) lo = mid + 1;
        else hi = mid;
    }
    while (lo) {
        const srt_cue *cue = &srt->cues[--lo];
        if (cue->prefix_end <= ms) break;
        if (cue->end > ms) return srt->text + cue->text;
    }
    return NULL;
}
