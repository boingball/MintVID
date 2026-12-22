/* YouTube's anonymous visitor ID, kept between videos as a browser keeps its
 * cookie (see mr_youtube.h). A small text file of its own, like
 * mr_tls_pref.h. Deleting it just makes MintVID take a new one. */
#ifndef MR_VISITOR_FILE_H
#define MR_VISITOR_FILE_H

#include <dos/dos.h>
#include <proto/dos.h>
#include <string.h>
#include "../core/mr_youtube.h"

#define MR_VISITOR_FILE "ENVARC:MintVID.visitor"

static inline void mr_visitor_load(void)
{
    char text[MR_YOUTUBE_VISITOR_MAX];
    BPTR file = Open((CONST_STRPTR)MR_VISITOR_FILE, MODE_OLDFILE);
    LONG got;
    if (!file) return;
    got = Read(file, text, (LONG)sizeof text - 1);
    Close(file);
    if (got <= 0) return;
    text[got] = '\0';
    text[strcspn(text, "\r\n")] = '\0';
    mr_youtube_set_visitor(text);          /* (ignored if it is damaged) */
}

static inline void mr_visitor_save(const char *visitor)
{
    LONG n = (LONG)strlen(visitor), written;
    BPTR file;
    if (!n || !(file = Open((CONST_STRPTR)MR_VISITOR_FILE, MODE_NEWFILE))) return;
    written = Write(file, (APTR)visitor, n);
    Close(file);
    if (written != n) DeleteFile((CONST_STRPTR)MR_VISITOR_FILE);
}

static inline void mr_visitor_forget(void)
{
    DeleteFile((CONST_STRPTR)MR_VISITOR_FILE);
}

#endif /* MR_VISITOR_FILE_H */
