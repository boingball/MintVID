/*
 * MintVID - Twitch emotes for the chat: which words are pictures, and the
 * pictures, kept in one file per channel.
 *
 * Asking Twitch to mark emotes in the chat makes every message about four
 * times as long, and the pictures come over HTTPS, which a 68060 cannot spare
 * during playback. So the channel's list and pictures are fetched before
 * playback, shrunk to 16x16 and saved; the chat then only compares words.
 * Emotes of other services (BTTV, FFZ, 7TV) are not handled.
 *
 * No Amiga calls: tests/mr_emotes_check.c runs on the host.
 */
#ifndef MR_EMOTES_H
#define MR_EMOTES_H

#include <stddef.h>
#include <stdint.h>

#define MR_EMOTE_SIZE     16            /* pixels each way                   */
#define MR_EMOTE_WORD_MAX 40
#define MR_EMOTE_ID_MAX   48
#define MR_EMOTES_MAX     200
#define MR_EMOTE_REFRESH_DAYS 30

typedef struct {
    char    word[MR_EMOTE_WORD_MAX];    /* "" : not used                     */
    uint8_t rgb[MR_EMOTE_SIZE * MR_EMOTE_SIZE * 3];     /* over black        */
} mr_emote;

typedef struct mr_emotes {
    mr_emote *e;
    int       count, room;
} mr_emotes;

/* How to fetch. get() returns a buffer for mr_free(), or NULL; with json it
 * posts that to Twitch's GraphQL address, and url is NULL. keep_going() is
 * asked before every fetch and told how far it is. today is a day number. */
typedef struct {
    void *opaque;
    unsigned char *(*get)(void *opaque, const char *url, const char *json,
                          size_t *len);
    int  (*keep_going)(void *opaque, int done, int total);
    unsigned long today;
} mr_emotes_source;

/* Loads the emotes of a channel and the common ones from files in dir (which
 * ends in ':' or '/'), and fetches what is missing or old first. A set that
 * could not be finished is saved and continued the next time. Returns the
 * number of emotes to use. */
int mr_emotes_prepare(mr_emotes *set, const char *channel, const char *dir,
                      const mr_emotes_source *source);
void mr_emotes_free(mr_emotes *set);

/* The emote for a word of n characters, or -1. */
int mr_emotes_find(const mr_emotes *set, const char *word, size_t n);

/* The parts, for the tests. mr_emotes_next() steps through the pairs of id
 * and word in Twitch's reply: 1 with both filled, 0 at the end. */
int mr_emotes_next(const char **json, char *id, char *word);
int mr_emotes_shrink(const unsigned char *png, size_t len, uint8_t *rgb);
int mr_emotes_load(mr_emotes *set, const char *path, unsigned long *day);
int mr_emotes_save(const mr_emotes *set, int first, const char *path,
                   unsigned long day);

#endif /* MR_EMOTES_H */
