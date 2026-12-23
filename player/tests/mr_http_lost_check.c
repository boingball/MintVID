/* For check_http_lost.py: fetch one URL as the YouTube search ("text") or the
 * IPTV refresh ("file") does, and print the length and checksum, or why not. */
#include "../core/mr_alloc.h"
#include "../core/mr_http.h"
#include "../core/mr_source.h"

#include <stdio.h>
#include <string.h>

int main(int argc, char **argv)
{
    unsigned long sum = 0;
    size_t len = 0, i;
    if (argc != 4) return 2;
    if (!strcmp(argv[1], "text")) {
        char *text = NULL;
        if (!mr_http_fetch_text(argv[2], NULL, &text, &len, 8u << 20)) {
            printf("error: %s\n", mr_source_last_error());
            return 1;
        }
        for (i = 0; i < len; i++) sum = sum * 31u + (unsigned char)text[i];
        mr_free(text);
    } else {
        FILE *f;
        int c;
        if (!mr_http_download_file(argv[2], argv[3], 8u << 20)) {
            printf("error: %s\n", mr_source_last_error());
            return 1;
        }
        f = fopen(argv[3], "rb");
        if (!f) return 2;
        for (; (c = getc(f)) != EOF; len++) sum = sum * 31u + (unsigned)c;
        fclose(f);
    }
    printf("%lu %lu\n", (unsigned long)len, sum & 0xffffffffUL);
    return 0;
}
