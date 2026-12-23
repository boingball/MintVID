#include "mr_iptv.h"
#include "../core/mr_text.h"
#include <ctype.h>
#include <stdlib.h>
#include <string.h>

static void copy(char *d, size_t n, const char *s, size_t z) {
  if (z >= n)
    z = n - 1;
  memcpy(d, s, z);
  d[z] = 0;
}
/* Display text: converted to Latin-1 for the Amiga fonts. */
static void copy_text(char *d, size_t n, const char *s, size_t z) {
  mr_text_from_utf8(d, n, s, z);
}
static int compare_nocase(const char *a, const char *b) {
  for (; *a && tolower((unsigned char)*a) == tolower((unsigned char)*b); a++)
    b++;
  return *a != *b;
}
static int starts(const char *p, const char *e, const char *word) {
  size_t n = strlen(word);
  return (size_t)(e - p) >= n && !memcmp(p, word, n);
}
/* A key="value" of this line only: the text is one long string, and looking
 * past the end of the line took the next channel's. */
static void attr(const char *p, const char *e, const char *key, char *out,
                 size_t cap, int display) {
  size_t n = strlen(key);
  const char *v;
  for (; (size_t)(e - p) > n; p++)
    if ((p[-1] == ' ' || p[-1] == '\t') && p[n] == '=' && !memcmp(p, key, n))
      break;
  if ((size_t)(e - p) <= n)
    return;
  p += n + 1;
  if (p < e && *p == '"') {
    p++;
    v = memchr(p, '"', (size_t)(e - p));
  } else
    v = memchr(p, ' ', (size_t)(e - p));
  if (!v)
    v = e;
  if (display)
    copy_text(out, cap, p, (size_t)(v - p));
  else
    copy(out, cap, p, (size_t)(v - p));
}
/* The name follows the first comma that is not inside a quoted value. */
static const char *name_comma(const char *p, const char *e) {
  int quoted = 0;
  for (; p < e; p++) {
    if (*p == '"')
      quoted = !quoted;
    else if (*p == ',' && !quoted)
      return p;
  }
  return NULL;
}
/* group-title="News;Public": each is a category. */
static int add_categories(mr_iptv_channel *c, const char *group) {
  unsigned n = 1;
  const char *p;
  for (p = group; *p; p++)
    n += *p == ';';
  if (n > MR_IPTV_CATEGORY_MAX)
    n = MR_IPTV_CATEGORY_MAX;
  c->categories = calloc(n, sizeof(*c->categories));
  if (!c->categories)
    return 0;
  for (p = group; c->category_count < n; p++) {
    size_t length = strcspn(p, ";");
    copy(c->categories[c->category_count], sizeof(c->categories[0]), p, length);
    c->category_count++;
    p += length;
    if (!*p)
      break;
  }
  return 1;
}
static int append(mr_iptv_directory *d, const mr_iptv_channel *c) {
  void *p;
  size_t cap;
  if (d->channel_count == d->channel_capacity) {
    cap = d->channel_capacity ? d->channel_capacity * 2 : 32;
    p = realloc(d->channels, cap * sizeof(*d->channels));
    if (!p)
      return 0;
    d->channels = p;
    d->channel_capacity = cap;
  }
  d->channels[d->channel_count++] = *c;
  return 1;
}

int mr_iptv_parse_m3u(mr_iptv_directory *out, const char *data, size_t len) {
  const char *p = data, *end = data + len, *e;
  mr_iptv_directory d;
  mr_iptv_channel pending;
  mr_iptv_stream stream;
  int have = 0, header = 0;
  mr_iptv_init(&d);
  memset(&pending, 0, sizeof(pending));
  if (len >= 3 && !memcmp(p, "\xef\xbb\xbf", 3))
    p += 3; /* UTF-8 byte order mark */
  while (p < end) {
    const char *next;
    e = memchr(p, '\n', (size_t)(end - p));
    if (!e)
      e = end;
    next = e < end ? e + 1 : end;
    while (e > p && (e[-1] == '\r' || e[-1] == ' ' || e[-1] == '\t'))
      e--;
    if (!header) {
      /* Options may follow: #EXTM3U x-tvg-url="..." */
      if (!starts(p, e, "#EXTM3U") || (e - p > 7 && p[7] != ' ' && p[7] != '\t'))
        goto fail;
      header = 1;
    } else if (starts(p, e, "#EXTINF:")) {
      const char *comma = name_comma(p, e), *tags = comma ? comma : e;
      char group[MR_IPTV_NAME_MAX];
      free(pending.categories);
      free(pending.streams);
      memset(&pending, 0, sizeof(pending));
      memset(&stream, 0, sizeof(stream));
      group[0] = 0;
      p += 8;
      attr(p, tags, "tvg-id", pending.id, sizeof(pending.id), 0);
      attr(p, tags, "tvg-name", pending.name, sizeof(pending.name), 1);
      attr(p, tags, "group-title", group, sizeof(group), 1);
      attr(p, tags, "http-referrer", stream.http_referrer,
           sizeof(stream.http_referrer), 0);
      attr(p, tags, "http-user-agent", stream.user_agent,
           sizeof(stream.user_agent), 0);
      if (group[0] && !add_categories(&pending, group))
        goto fail;
      if (comma && comma + 1 < e && !pending.name[0])
        copy_text(pending.name, sizeof(pending.name), comma + 1,
                  (size_t)(e - comma - 1));
      have = 1;
    } else if (have && starts(p, e, "#EXTVLCOPT:http-referrer=")) {
      p += 25;
      copy(stream.http_referrer, sizeof(stream.http_referrer), p,
           (size_t)(e - p));
    } else if (have && starts(p, e, "#EXTVLCOPT:http-user-agent=")) {
      p += 27;
      copy(stream.user_agent, sizeof(stream.user_agent), p, (size_t)(e - p));
    } else if (have && e > p && *p != '#') {
      copy(stream.url, sizeof(stream.url), p, (size_t)(e - p));
      /* A URL too long to hold would only fail when played. */
      if ((size_t)(e - p) < sizeof(stream.url) &&
          mr_iptv_supported_url(stream.url)) {
        if (!pending.id[0])
          copy(pending.id, sizeof(pending.id), pending.name,
               strlen(pending.name));
        pending.streams = (mr_iptv_stream *)calloc(1, sizeof(*pending.streams));
        if (!pending.streams)
          goto fail;
        pending.streams[0] = stream;
        pending.stream_count = 1;
        if (!append(&d, &pending))
          goto fail;
        pending.streams = NULL;
        pending.categories = NULL;
      }
      have = 0;
    }
    p = next;
  }
  if (!header)
    goto fail;
  free(pending.categories);
  free(pending.streams);
  mr_iptv_free(out);
  *out = d;
  return 1;
fail:
  free(pending.categories);
  free(pending.streams);
  mr_iptv_free(&d);
  return 0;
}

int mr_iptv_is_playlist(const char *where) {
  size_t n = 0;
  if (!where || !*where)
    return 0;
  if (!strstr(where, "://")) {
    n = strlen(where);
    return (n > 4 && !compare_nocase(where + n - 4, ".m3u")) ||
           (n > 5 && !compare_nocase(where + n - 5, ".m3u8"));
  }
  if (!mr_iptv_valid_url(where))
    return 0;
  /* Providers' own links: get.php?username=...&type=m3u_plus */
  if (strstr(where, "type=m3u"))
    return 1;
  n = strcspn(where, "?#");
  return n > 4 && where[n - 4] == '.' &&
         (where[n - 3] == 'm' || where[n - 3] == 'M') && where[n - 2] == '3' &&
         (where[n - 1] == 'u' || where[n - 1] == 'U');
}

int mr_iptv_is_hls(const char *data, size_t len) {
  const char *p = data, *end = data + len;
  while (p && p < end) {
    if (starts(p, end, "#EXT-X-TARGETDURATION") ||
        starts(p, end, "#EXT-X-STREAM-INF"))
      return 1;
    p = memchr(p, '\n', (size_t)(end - p));
    if (p)
      p++;
  }
  return 0;
}
