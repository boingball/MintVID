/* MintVID - Twitch emotes; see mr_emotes.h. */
#include "mr_emotes.h"
#include "mr_alloc.h"

#define LODEPNG_NO_COMPILE_ENCODER
#define LODEPNG_NO_COMPILE_DISK
#define LODEPNG_NO_COMPILE_ANCILLARY_CHUNKS
#define LODEPNG_NO_COMPILE_ERROR_TEXT
#define LODEPNG_NO_COMPILE_CPP
#include "../vendor/MintAMP/lodepng.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PACK_MAGIC "MVEM1\n"
#define PICTURE_BYTES_MAX 65536         /* a 28x28 PNG has one to four KB    */
#define PICTURE_SIZE_MAX  256
#define FAILURES_MAX      3

/* Common emotes anyone can use, so that they need no list of their own. */
static const struct { const char *id, *word; } common[] = {
    { "25", "Kappa" }, { "425618", "LUL" }, { "305954156", "PogChamp" },
    { "58765", "NotLikeThis" }, { "245", "ResidentSleeper" },
    { "30259", "HeyGuys" }, { "64138", "SeemsGood" }, { "9", "<3" },
    { "41", "Kreygasm" }, { "28087", "WutFace" }, { "354", "4Head" },
    { "360", "FailFish" }, { "33", "DansGame" }, { "81274", "VoHiYo" },
    { "114836", "Jebaited" }, { "34", "SwiftRage" }, { "36", "PJSalt" },
    { "22639", "BabyRage" }, { "120232", "TriHard" }, { "1902", "Keepo" },
    { "58127", "CoolCat" }, { "69", "BloodTrail" }, { "28", "MrDestructoid" },
    { "724216", "PopCorn" }
};

static int id_char(int c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_';
}

/* Copies a JSON string up to its closing quote. Only the escapes that can
 * stand in an emote's word; anything else makes it unusable. */
static const char *json_string(const char *p, char *out, size_t size)
{
    size_t n = 0;
    int ok = 1;
    while (*p && *p != '"') {
        int c = (unsigned char)*p++;
        if (c == '\\') {
            if (!strncmp(p, "u00", 3) && strchr("234567", p[3]) && p[3] &&
                p[4] && strchr("0123456789abcdefABCDEF", p[4])) {
                int low = p[4] <= '9' ? p[4] - '0' : (p[4] | 32) - 'a' + 10;
                c = (p[3] - '0') * 16 + low;
                p += 5;
            } else {
                ok = 0;
                if (*p) p++;
                continue;
            }
        }
        if (c <= ' ' || c >= 127 || n + 1 >= size) ok = 0;
        else out[n++] = (char)c;
    }
    out[ok ? n : 0] = 0;
    return *p ? p + 1 : p;
}

int mr_emotes_next(const char **json, char *id, char *word)
{
    const char *p = *json;
    while ((p = strstr(p, "\"id\":\"")) != NULL) {
        const char *k;
        p = json_string(p + 6, id, MR_EMOTE_ID_MAX);
        /* The user's own id has no word after it. */
        if (strncmp(p, ",\"token\":\"", 10)) continue;
        p = json_string(p + 10, word, MR_EMOTE_WORD_MAX);
        for (k = id; id_char((unsigned char)*k); k++) ;
        if (!id[0] || *k || !word[0]) continue;
        *json = p;
        return 1;
    }
    *json += strlen(*json);
    return 0;
}

/* Averages the picture down to fit 16x16, keeping its shape, over black. */
int mr_emotes_shrink(const unsigned char *png, size_t len, uint8_t *rgb)
{
    unsigned char *px = NULL;
    unsigned w = 0, h = 0, big, ow, oh, x, y;
    LodePNGState state;
    lodepng_state_init(&state);
    /* Look at the size before decoding anything. */
    if (lodepng_inspect(&w, &h, &state, png, len) || !w || !h ||
        w > PICTURE_SIZE_MAX || h > PICTURE_SIZE_MAX) {
        lodepng_state_cleanup(&state);
        return 0;
    }
    lodepng_state_cleanup(&state);
    if (lodepng_decode32(&px, &w, &h, png, len)) {
        free(px);
        return 0;
    }
    big = w > h ? w : h;
    ow = (w * MR_EMOTE_SIZE + big / 2) / big;
    oh = (h * MR_EMOTE_SIZE + big / 2) / big;
    if (!ow) ow = 1;
    if (!oh) oh = 1;
    memset(rgb, 0, MR_EMOTE_SIZE * MR_EMOTE_SIZE * 3);
    for (y = 0; y < oh; y++)
        for (x = 0; x < ow; x++) {
            /* In units of 1/ow and 1/oh of a source pixel. */
            unsigned long x0 = (unsigned long)x * w, x1 = x0 + w;
            unsigned long y0 = (unsigned long)y * h, y1 = y0 + h;
            unsigned long sx, sy, sum[3] = { 0, 0, 0 }, area = 0;
            uint8_t *out = rgb + ((y + (MR_EMOTE_SIZE - oh) / 2) *
                                  MR_EMOTE_SIZE +
                                  x + (MR_EMOTE_SIZE - ow) / 2) * 3;
            int c;
            for (sy = y0 / oh; sy * oh < y1; sy++) {
                unsigned long a = sy * oh > y0 ? sy * oh : y0;
                unsigned long b = (sy + 1) * oh < y1 ? (sy + 1) * oh : y1;
                for (sx = x0 / ow; sx * ow < x1; sx++) {
                    unsigned long l = sx * ow > x0 ? sx * ow : x0;
                    unsigned long r = (sx + 1) * ow < x1 ? (sx + 1) * ow : x1;
                    const unsigned char *p = px + (sy * w + sx) * 4;
                    unsigned long part = (b - a) * (r - l);
                    for (c = 0; c < 3; c++)
                        sum[c] += part * ((p[c] * p[3] + 127u) / 255u);
                    area += part;
                }
            }
            for (c = 0; c < 3; c++)
                out[c] = (uint8_t)((sum[c] + area / 2) / area);
        }
    free(px);
    return 1;
}

static mr_emote *add(mr_emotes *set)
{
    if (set->count >= MR_EMOTES_MAX) return NULL;
    if (set->count == set->room) {
        int room = set->room ? set->room * 2 : 32;
        mr_emote *e = (mr_emote *)realloc(set->e, (size_t)room * sizeof *e);
        if (!e) return NULL;
        set->e = e;
        set->room = room;
    }
    return &set->e[set->count];
}

void mr_emotes_free(mr_emotes *set)
{
    free(set->e);
    memset(set, 0, sizeof *set);
}

int mr_emotes_find(const mr_emotes *set, const char *word, size_t n)
{
    int i;
    if (!n || n >= MR_EMOTE_WORD_MAX) return -1;
    for (i = 0; i < set->count; i++)
        if (set->e[i].word[0] == word[0] && !set->e[i].word[n] &&
            !memcmp(set->e[i].word, word, n))
            return i;
    return -1;
}

/* Adds the file's emotes to the set. A damaged file gives what is good. */
int mr_emotes_load(mr_emotes *set, const char *path, unsigned long *day)
{
    char head[40];
    unsigned long d = 0;
    unsigned n = 0, i;
    FILE *f = fopen(path, "rb");
    *day = 0;
    if (!f) return 0;
    if (!fgets(head, sizeof head, f) || strcmp(head, PACK_MAGIC) ||
        !fgets(head, sizeof head, f) ||
        sscanf(head, "%lu %u", &d, &n) != 2) {
        fclose(f);
        return 0;
    }
    for (i = 0; i < n; i++) {
        mr_emote *e = add(set);
        if (!e || fread(e->word, sizeof e->word, 1, f) != 1 ||
            fread(e->rgb, sizeof e->rgb, 1, f) != 1) break;
        e->word[sizeof e->word - 1] = 0;
        if (e->word[0] && mr_emotes_find(set, e->word, strlen(e->word)) < 0)
            set->count++;
    }
    fclose(f);
    if (i == n) *day = d;
    return 1;
}

int mr_emotes_save(const mr_emotes *set, int first, const char *path,
                   unsigned long day)
{
    FILE *f = fopen(path, "wb");
    int i, ok;
    if (!f) return 0;
    ok = fprintf(f, PACK_MAGIC "%lu %d\n", day, set->count - first) > 0;
    for (i = first; ok && i < set->count; i++)
        ok = fwrite(set->e[i].word, sizeof set->e[i].word, 1, f) == 1 &&
             fwrite(set->e[i].rgb, sizeof set->e[i].rgb, 1, f) == 1;
    if (fclose(f)) ok = 0;
    if (!ok) remove(path);
    return ok;
}

/* One picture. 0 when the connection, rather than the picture, is bad. */
static int fetch_one(mr_emotes *set, const char *id, const char *word,
                     const mr_emotes_source *source)
{
    char url[128];
    unsigned char *png;
    size_t len = 0;
    mr_emote *e;
    snprintf(url, sizeof url, "https://static-cdn.jtvnw.net/emoticons/v2/"
             "%s/static/dark/1.0", id);
    png = source->get(source->opaque, url, NULL, &len);
    if (!png) return 0;
    e = len <= PICTURE_BYTES_MAX ? add(set) : NULL;
    if (e && mr_emotes_shrink(png, len, e->rgb)) {
        memset(e->word, 0, sizeof e->word);
        strcpy(e->word, word);
        set->count++;
    }
    mr_free(png);
    return 1;
}

/* Fetches what a list names and the set lacks. 1 when nothing is missing. */
static int fetch_list(mr_emotes *set, const char *json,
                      const mr_emotes_source *source)
{
    char id[MR_EMOTE_ID_MAX], word[MR_EMOTE_WORD_MAX];
    const char *p = json;
    int total = 0, done = 0, failures = 0, missing = 0;
    size_t i;
    if (json)
        while (mr_emotes_next(&p, id, word)) total++;
    else
        total = (int)(sizeof common / sizeof common[0]);
    for (p = json, i = 0; done < total; i++, done++) {
        if (json) {
            if (!mr_emotes_next(&p, id, word)) break;
        } else {
            strcpy(id, common[i].id);
            strcpy(word, common[i].word);
        }
        if (mr_emotes_find(set, word, strlen(word)) >= 0) continue;
        if (failures >= FAILURES_MAX ||
            !source->keep_going(source->opaque, done, total)) return 0;
        if (!fetch_one(set, id, word, source)) {
            failures++;
            missing = 1;
        }
    }
    return !missing;
}

/* One file's worth: load it, and bring it up to date if it is time. */
static void prepare_part(mr_emotes *set, const char *channel, const char *path,
                         const mr_emotes_source *source)
{
    unsigned long day;
    int first = set->count, had, complete;
    unsigned char *list = NULL;
    mr_emotes_load(set, path, &day);
    if (day && source->today - day < MR_EMOTE_REFRESH_DAYS) return;
    had = set->count;
    if (!source->keep_going(source->opaque, 0, 0)) return;
    if (channel) {
        char json[192];
        size_t len = 0;
        snprintf(json, sizeof json, "{\"query\":\"query{user(login:\\\"%s\\\")"
                 "{subscriptionProducts{emotes{id token}}}}\"}", channel);
        list = source->get(source->opaque, NULL, json, &len);
        /* No answer, or no such user: try again the next time. */
        if (!list || !strstr((char *)list, "\"subscriptionProducts\"")) {
            mr_free(list);
            return;
        }
    }
    complete = fetch_list(set, (const char *)list, source);
    mr_free(list);
    if (complete || set->count > had)
        mr_emotes_save(set, first, path, complete ? source->today : 0);
}

int mr_emotes_prepare(mr_emotes *set, const char *channel, const char *dir,
                      const mr_emotes_source *source)
{
    char path[256];
    const char *k;
    memset(set, 0, sizeof *set);
    for (k = channel; id_char((unsigned char)*k); k++) ;
    if (!channel[0] || *k || strlen(dir) + strlen(channel) + 16 > sizeof path)
        return 0;
    /* The channel's own first: they matter most if time runs out. A channel
     * name has no dot, so the common file cannot be one. */
    strcat(strcpy(path, dir), channel);
    prepare_part(set, channel, path, source);
    strcat(strcpy(path, dir), "common.set");
    prepare_part(set, NULL, path, source);
    return set->count;
}
