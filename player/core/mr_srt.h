#ifndef MR_SRT_H
#define MR_SRT_H

#include <stdint.h>

typedef struct mr_srt mr_srt;

/* Loads a bounded SubRip sidecar. Empty or unreadable files return NULL. */
mr_srt *mr_srt_open(const char *path);
void mr_srt_close(mr_srt *srt);

/* Text remains valid until close. Later starts take precedence on overlap. */
const char *mr_srt_at(const mr_srt *srt, uint64_t pts_us);

#endif
