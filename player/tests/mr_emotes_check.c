/* Host checks for the Twitch emotes (core/mr_emotes.c): the list in Twitch's
 * reply, shrinking a PNG, the file per channel, and fetching with a source
 * that fails, stops early or answers rubbish. */
#include "../core/mr_emotes.h"
#include "../core/mr_alloc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* 32x16: the left half red, the right half green at half opacity. */
static const unsigned char picture[] = {
    0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x00, 0x00, 0x00, 0x0d,
    0x49, 0x48, 0x44, 0x52, 0x00, 0x00, 0x00, 0x20, 0x00, 0x00, 0x00, 0x10,
    0x08, 0x06, 0x00, 0x00, 0x00, 0x77, 0x00, 0x7d, 0x59, 0x00, 0x00, 0x00,
    0x28, 0x49, 0x44, 0x41, 0x54, 0x78, 0xda, 0x63, 0x38, 0xc1, 0xc0, 0xf0,
    0x9f, 0x12, 0xcc, 0x70, 0x82, 0xa1, 0x81, 0x42, 0x3c, 0xea, 0x80, 0x51,
    0x07, 0x8c, 0x3a, 0x60, 0xd4, 0x01, 0xa3, 0x0e, 0x18, 0x75, 0xc0, 0xa8,
    0x03, 0x06, 0xd6, 0x01, 0x00, 0x6b, 0x6c, 0x0f, 0x2e, 0xd0, 0x9a, 0x80,
    0x98, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45, 0x4e, 0x44, 0xae, 0x42, 0x60,
    0x82
};

static const char *reply =
    "{\"data\":{\"user\":{\"id\":\"121\",\"subscriptionProducts\":["
    "{\"emotes\":[{\"id\":\"emotesv2_ab12\",\"token\":\"kimjusArgh\"},"
    "{\"id\":\"9\",\"token\":\"\\u003c3\"},"
    "{\"id\":\"../x\",\"token\":\"badId\"},"
    "{\"id\":\"5\",\"token\":\"a\\\\b\"},"
    "{\"id\":\"6\",\"token\":\"two words\"}]},"
    "{\"emotes\":[{\"id\":\"77\",\"token\":\"kimjusLad\"}]}]}}}";

static int failures, gets, posts, fail_from, stop_after, rubbish;

static void expect(int ok, const char *what)
{
    if (!ok) {
        printf("FAIL: %s\n", what);
        failures++;
    }
}

static unsigned char *copy(const void *data, size_t len, size_t *out_len)
{
    unsigned char *out = (unsigned char *)mr_alloc(len + 1);
    memcpy(out, data, len);
    out[len] = 0;
    *out_len = len;
    return out;
}

static unsigned char *get(void *opaque, const char *url, const char *json,
                          size_t *len)
{
    (void)opaque;
    if (json) {
        posts++;
        expect(strstr(json, "login:\\\"kim\\\"") != NULL, "query");
        return rubbish ? copy("<html>", 6, len)
                       : copy(reply, strlen(reply), len);
    }
    gets++;
    expect(!strncmp(url, "https://static-cdn.jtvnw.net/emoticons/v2/", 42) &&
           !strstr(url, ".."), "picture address");
    if (fail_from && gets >= fail_from) return NULL;
    return rubbish ? copy("<html>", 6, len)
                   : copy(picture, sizeof picture, len);
}

static int keep_going(void *opaque, int done, int total)
{
    (void)opaque;
    (void)done;
    (void)total;
    return !stop_after || gets < stop_after;
}

static int prepare(mr_emotes *set, const char *dir, unsigned long today)
{
    mr_emotes_source source;
    source.opaque = NULL;
    source.get = get;
    source.keep_going = keep_going;
    source.today = today;
    gets = posts = 0;
    return mr_emotes_prepare(set, "kim", dir, &source);
}

static void check_parts(void)
{
    const char *p = reply;
    char id[MR_EMOTE_ID_MAX], word[MR_EMOTE_WORD_MAX], words[200] = "";
    uint8_t rgb[768];
    size_t n;

    while (mr_emotes_next(&p, id, word)) {
        strcat(words, id);
        strcat(words, "=");
        strcat(words, word);
        strcat(words, " ");
    }
    expect(!strcmp(words, "emotesv2_ab12=kimjusArgh 9=<3 77=kimjusLad "),
           "usable emotes of a reply");

    expect(mr_emotes_shrink(picture, sizeof picture, rgb), "PNG");
    /* Twice as wide as high: 16x8 in the middle. */
    expect(!rgb[3 * (16 * 3 + 4)] && rgb[3 * (16 * 4 + 4)] == 200 &&
           rgb[3 * (16 * 11 + 4)] == 200 && !rgb[3 * (16 * 12 + 4)],
           "shape kept");
    expect(abs(rgb[3 * (16 * 8 + 12) + 1] - 100) <= 1, "laid over black");
    for (n = 0; n < sizeof picture; n++)
        mr_emotes_shrink(picture, n, rgb);
    for (n = 0; n < sizeof picture * 8; n++) {
        unsigned char bad[sizeof picture];
        memcpy(bad, picture, sizeof bad);
        bad[n / 8] ^= (unsigned char)(1 << n % 8);
        mr_emotes_shrink(bad, sizeof bad, rgb);
    }
}

static void check_files(const char *dir)
{
    char path[300], common[300];
    mr_emotes set;
    unsigned char *data;
    unsigned long day;
    long len, cut;
    int n;
    FILE *f;

    snprintf(path, sizeof path, "%skim", dir);
    snprintf(common, sizeof common, "%scommon.set", dir);

    n = prepare(&set, dir, 100);
    expect(posts == 1 && n > 20 && gets == n, "first time: all fetched");
    expect(mr_emotes_find(&set, "kimjusLad", 9) >= 0 &&
           mr_emotes_find(&set, "Kappa and", 5) >= 0 &&
           mr_emotes_find(&set, "<3", 2) >= 0 &&
           mr_emotes_find(&set, "kimjusLa", 8) < 0 &&
           mr_emotes_find(&set, "", 0) < 0, "words");
    mr_emotes_free(&set);
    expect(prepare(&set, dir, 110) == n && !posts && !gets,
           "second time: from the files");
    mr_emotes_free(&set);
    expect(prepare(&set, dir, 100 + MR_EMOTE_REFRESH_DAYS) == n &&
           posts == 1 && !gets, "later: the list again, known pictures kept");
    mr_emotes_free(&set);

    /* Every cut of the file loads what is whole. */
    f = fopen(path, "rb");
    fseek(f, 0, SEEK_END);
    len = ftell(f);
    rewind(f);
    data = (unsigned char *)malloc((size_t)len);
    expect(fread(data, 1, (size_t)len, f) == (size_t)len, "read back");
    fclose(f);
    for (cut = 0; cut < len; cut += 7) {
        f = fopen(path, "wb");
        fwrite(data, 1, (size_t)cut, f);
        fclose(f);
        memset(&set, 0, sizeof set);
        mr_emotes_load(&set, path, &day);
        if (day || set.count > 2) { expect(0, "cut file"); break; }
        mr_emotes_free(&set);
    }
    free(data);

    remove(path);
    remove(common);
    stop_after = 2;
    expect(prepare(&set, dir, 100) == 2, "stopped early");
    mr_emotes_free(&set);
    stop_after = 0;
    expect(prepare(&set, dir, 100) == n && gets == n - 2, "then continued");
    mr_emotes_free(&set);

    remove(path);
    remove(common);
    fail_from = 1;
    expect(prepare(&set, dir, 100) == 0 && gets <= 6, "no connection: gives up");
    mr_emotes_free(&set);
    fail_from = 0;
    rubbish = 1;
    expect(prepare(&set, dir, 100) == 0, "rubbish is not an emote");
    mr_emotes_free(&set);
    rubbish = 0;
    remove(path);
    remove(common);
    expect(prepare(&set, "/nonexistent/", 100) == n, "nowhere to save");
    mr_emotes_free(&set);
}

int main(void)
{
    char dir[] = "/tmp/mr_emotes.XXXXXX", slash[64];
    if (!mkdtemp(dir)) return 1;
    snprintf(slash, sizeof slash, "%s/", dir);
    check_parts();
    check_files(slash);
    rmdir(dir);
    if (!failures) printf("emote checks passed\n");
    return failures != 0;
}
