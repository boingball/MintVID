#include "mr_resume.h"

#include <dos/dos.h>
#include <dos/dosextens.h>
#include <proto/dos.h>
#include <proto/exec.h>

#include <stdio.h>
#include <string.h>

#define RESUME_MAGIC UINT32_C(0x4d565231) /* MVR1 */

typedef struct {
    uint32_t magic;
    uint32_t size, date[3];
    char path[512];
    uint32_t position_ms;
} resume_record;

int mr_resume_open(mr_resume *resume, const char *path)
{
    struct Process *process = (struct Process *)FindTask(NULL);
    APTR window = process->pr_WindowPtr;
    struct FileInfoBlock *info;
    BPTR lock;
    int ok = 0;
    uint32_t hash = UINT32_C(2166136261);
    const unsigned char *p;

    memset(resume, 0, sizeof *resume);
    process->pr_WindowPtr = (APTR)-1;
    lock = Lock((CONST_STRPTR)path, ACCESS_READ);
    if (lock) {
        info = AllocDosObject(DOS_FIB, NULL);
        if (info && Examine(lock, info) && info->fib_DirEntryType < 0 &&
            NameFromLock(lock, (STRPTR)resume->path, sizeof resume->path)) {
            resume->size = (uint32_t)info->fib_Size;
            resume->date[0] = (uint32_t)info->fib_Date.ds_Days;
            resume->date[1] = (uint32_t)info->fib_Date.ds_Minute;
            resume->date[2] = (uint32_t)info->fib_Date.ds_Tick;
            ok = 1;
        }
        if (info) FreeDosObject(DOS_FIB, info);
        UnLock(lock);
    }
    process->pr_WindowPtr = window;
    if (!ok) return 0;

    for (p = (const unsigned char *)resume->path; *p; ++p)
        hash = (hash ^ *p) * UINT32_C(16777619);
    snprintf(resume->bookmark, sizeof resume->bookmark, "ENVARC:MintVID.resume.%08lx",
             (unsigned long)hash);
    return 1;
}

uint64_t mr_resume_load(const mr_resume *resume)
{
    struct Process *process = (struct Process *)FindTask(NULL);
    APTR window = process->pr_WindowPtr;
    resume_record record;
    BPTR file;
    LONG got = -1;
    char temp[48];

    process->pr_WindowPtr = (APTR)-1;
    file = Open((CONST_STRPTR)resume->bookmark, MODE_OLDFILE);
    if (!file) {
        snprintf(temp, sizeof temp, "%s.tmp", resume->bookmark);
        file = Open((CONST_STRPTR)temp, MODE_OLDFILE);
    }
    if (file) {
        got = Read(file, &record, sizeof record);
        Close(file);
    }
    process->pr_WindowPtr = window;
    if (got != sizeof record || record.magic != RESUME_MAGIC ||
        record.size != resume->size ||
        memcmp(record.date, resume->date, sizeof record.date) ||
        memcmp(record.path, resume->path, sizeof record.path))
        return 0;
    return (uint64_t)record.position_ms * 1000;
}

void mr_resume_save(const mr_resume *resume, uint64_t pts_us)
{
    struct Process *process = (struct Process *)FindTask(NULL);
    APTR window = process->pr_WindowPtr;
    resume_record record;
    char temp[48];
    BPTR file;

    if (pts_us / 1000 > UINT32_MAX) return;
    memset(&record, 0, sizeof record);
    record.magic = RESUME_MAGIC;
    record.size = resume->size;
    memcpy(record.date, resume->date, sizeof record.date);
    memcpy(record.path, resume->path, sizeof record.path);
    record.position_ms = (uint32_t)(pts_us / 1000);
    snprintf(temp, sizeof temp, "%s.tmp", resume->bookmark);

    process->pr_WindowPtr = (APTR)-1;
    file = Open((CONST_STRPTR)temp, MODE_NEWFILE);
    if (file) {
        LONG done = Write(file, &record, sizeof record);
        int closed = Close(file);
        if (done == sizeof record && closed) {
            DeleteFile((CONST_STRPTR)resume->bookmark);
            /* The completed temp record also serves as recovery if rename
             * cannot finish after the previous file has been removed. */
            Rename((CONST_STRPTR)temp, (CONST_STRPTR)resume->bookmark);
        } else {
            DeleteFile((CONST_STRPTR)temp);
        }
    }
    process->pr_WindowPtr = window;
}

void mr_resume_clear(const mr_resume *resume)
{
    struct Process *process = (struct Process *)FindTask(NULL);
    APTR window = process->pr_WindowPtr;
    char temp[48];
    snprintf(temp, sizeof temp, "%s.tmp", resume->bookmark);
    process->pr_WindowPtr = (APTR)-1;
    DeleteFile((CONST_STRPTR)resume->bookmark);
    DeleteFile((CONST_STRPTR)temp);
    process->pr_WindowPtr = window;
}
