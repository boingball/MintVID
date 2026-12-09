#ifndef MR_RESUME_H
#define MR_RESUME_H

#include <stdint.h>

typedef struct {
    char path[512];
    char bookmark[40];
    uint32_t size, date[3];
} mr_resume;

int mr_resume_open(mr_resume *resume, const char *path);
uint64_t mr_resume_load(const mr_resume *resume);
void mr_resume_save(const mr_resume *resume, uint64_t pts_us);
void mr_resume_clear(const mr_resume *resume);

#endif
