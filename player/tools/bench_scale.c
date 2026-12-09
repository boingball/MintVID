/* Byte-exact scaler microbenchmark. Build against either revision's mr_scale.c. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "mr_scale.h"

int main(int argc, char **argv)
{
    enum { W = 720, H = 480, MAX_W = 640, DH = 200, STRIP = 16 };
    static uint8_t src[W * H * 3], dst[MAX_W * DH * 3];
    int dw = argc > 1 ? atoi(argv[1]) : 320;
    int runs = argc > 2 ? atoi(argv[2]) : 160;
    int bytes = argc > 3 && !strcmp(argv[3], "u16") ? 2 : 3;
    void (*resize)(const uint8_t *, int, int, int, uint8_t *,
                   int, int, int, int, int) = bytes == 2 ?
        mr_scale_resize_u16_strip : mr_scale_resize_rgb24_strip;
    uint32_t hash = 2166136261u;
    clock_t start, end;

    if (dw < 1 || dw > MAX_W || runs < 1) return 2;
    for (size_t i = 0; i < sizeof src; ++i)
        src[i] = (uint8_t)(i * 73u ^ (i >> 8));
    start = clock();
    for (int i = 0; i < runs; ++i) {
        src[(unsigned)i % sizeof src] ^= (uint8_t)i;
        for (int y = 0; y < DH; y += STRIP)
            resize(src, W, H, W * bytes, dst + y * dw * bytes,
                   dw, DH, dw * bytes, y, STRIP);
    }
    end = clock();
    for (int i = 0; i < dw * DH * bytes; ++i)
        hash = (hash ^ dst[i]) * 16777619u;
    printf("%s %dx%d -> %dx%d, %d frames: %.6f s CPU, hash %08lx\n",
           bytes == 2 ? "u16" : "rgb24", W, H, dw, DH, runs,
           (double)(end - start) / CLOCKS_PER_SEC,
           (unsigned long)hash);
    return 0;
}
