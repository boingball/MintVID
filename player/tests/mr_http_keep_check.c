/* Fetches each URL in turn, as the HLS worker does, and prints what came:
 * length and checksum, or "failed". The last line counts the connections and
 * the fetches that used the one before. tests/check_http_keep.py runs it. */
#include "../core/mr_http.h"
#include "../core/mr_alloc.h"

#include <stdio.h>

int main(int argc, char **argv)
{
    mr_http_timing timing;
    int i;
    for (i = 1; i < argc; i++) {
        char *data = NULL;
        size_t len = 0, k;
        unsigned long sum = 0;
        if (!mr_http_fetch_text_direct(argv[i], NULL, &data, &len, 1 << 20)) {
            printf("failed\n");
            continue;
        }
        for (k = 0; k < len; k++)
            sum = (sum * 31 + (unsigned char)data[k]) & 0xffffffUL;
        printf("%lu %lu\n", (unsigned long)len, sum);
        mr_free(data);
    }
    mr_http_timing_get(&timing);
    printf("connects=%lu kept=%lu\n", timing.connects, timing.kept);
    mr_http_net_shutdown();
    return 0;
}
