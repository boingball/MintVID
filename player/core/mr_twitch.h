/*
 * MintVID - Twitch live channel resolver (experimental).
 *
 * Turns a channel URL (https://www.twitch.tv/<channel>) into the channel's
 * signed live HLS playlist, through the playback-token request Twitch's own
 * web player makes, and hands that to the existing HLS path. Live channels
 * only; no VODs, clips or chat.
 */
#ifndef MR_TWITCH_H
#define MR_TWITCH_H

#include <stddef.h>

struct mr_http_options;

/* True only for HTTP(S) URLs of a channel on twitch.tv's own hosts. */
int mr_twitch_is_url(const char *url);

/* The channel name of such a URL, lower-cased (1-25 of a-z, 0-9, _). */
int mr_twitch_extract_channel(const char *url, char *out, size_t out_size);

/* Pull the token value and signature out of a GQL reply. 0 with an error
 * ("offline" when the reply has no token) otherwise. Exposed for host tests. */
int mr_twitch_extract_token(const char *json, char *value, size_t value_size,
                            char *sig, size_t sig_size);

/* Build the usher playlist URL for a channel and token. */
int mr_twitch_playlist_url(const char *channel, const char *value,
                           const char *sig, char *out, size_t out_size);

/* Is the master playlist playable within max_width x max_height (0: no
 * limit)? 0 with a plain reason in why (offline, or only bigger streams). */
int mr_twitch_check_playlist(const char *channel, const char *master,
                             unsigned max_width, unsigned max_height,
                             char *why, size_t why_size);

/* Browser identity used for every request of a Twitch chain; HLS quality
 * limits of base are kept. */
int mr_twitch_http_options_init(struct mr_http_options *out,
                                 const struct mr_http_options *base);

/* Resolve a channel URL to its live HLS playlist URL. */
/* Posts a query to Twitch's GraphQL address, as its web player does. The reply
 * is for mr_free(). */
int mr_twitch_query(const char *json, const struct mr_http_options *options,
                    char **reply, size_t *reply_len, size_t max_size);

int mr_twitch_resolve(const char *url, const struct mr_http_options *options,
                      char *out, size_t out_size);

#endif /* MR_TWITCH_H */
