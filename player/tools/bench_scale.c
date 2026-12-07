/* Byte-exact scaler microbenchmark. Build against either revision's mr_scale.c. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include "mr_scale.h"

int main(int argc, char **argv)
{
    enum { W = 720, H = 480, MAX_W = 640, DH = 200, STRIP = 16 };
    static uint8_t src[W * H * 3], dst[MAX_W * DH * 3];
    int dw = argc > 1 ? atoi(argv[1]) : 320;
    int runs = argc > 2 ? atoi(argv[2]) : 160;
    uint32_t hash = 2166136261u;
    clock_t start, end;

    if (dw < 1 || dw > MAX_W || runs < 1) return 2;
    for (size_t i = 0; i < sizeof src; ++i)
        src[i] = (uint8_t)(i * 73u ^ (i >> 8));
    start = clock();
    for (int i = 0; i < runs; ++i) {
        src[(unsigned)i % sizeof src] ^= (uint8_t)i;
        for (int y = 0; y < DH; y += STRIP)
            mr_scale_resize_rgb24_strip(src, W, H, W * 3, dst + y * dw * 3,
                                       dw, DH, dw * 3, y, STRIP);
    }
    end = clock();
    for (int i = 0; i < dw * DH * 3; ++i)
        hash = (hash ^ dst[i]) * 16777619u;
    printf("rgb24 %dx%d -> %dx%d, %d frames: %.6f s CPU, hash %08lx\n",
           W, H, dw, DH, runs, (double)(end - start) / CLOCKS_PER_SEC,
           (unsigned long)hash);
    return 0;
}
