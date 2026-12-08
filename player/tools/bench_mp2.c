/* Run the same Layer II kernels as mrplay with an elementary MP2 stream.
 * The optional profile adds clock reads to each synthesis sub-block. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#ifdef MP2_PROFILE
enum { MP2_IDLE, MP2_READ, MP2_IDCT, MP2_WINDOW, MP2_PCM, MP2_STAGES };
static clock_t stamp, stages[MP2_STAGES];
static int active;

static void mark_stage(int next)
{
    clock_t now = clock();
    stages[active] += now - stamp;
    stamp = now;
    active = next;
}

#define PLM_MP2_PROFILE_MARK(stage) mark_stage(stage)
#endif
#define PL_MPEG_IMPLEMENTATION
#define MR_PL_MPEG_SKIP_AUDIO_TIME 1
#include "../core/pl_mpeg.h"

static unsigned long elapsed_ms(clock_t ticks)
{
    return (unsigned long)((uint64_t)ticks * 1000u / CLOCKS_PER_SEC);
}

int main(int argc, char **argv)
{
    plm_audio_t *audio;
    plm_buffer_t *input;
    plm_samples_t *frame;
    uint8_t *media;
    FILE *file;
    long length;
    int decim, mono, repeats;
    unsigned long frames = 0, samples = 0;
    unsigned channels = 0;
    uint32_t hash = 2166136261u;
    clock_t start, finish;

    if (argc != 5) {
        puts("usage: bench_mp2 FILE.mp2 DECIM MONO REPEATS");
        return 2;
    }
    decim = atoi(argv[2]);
    mono = atoi(argv[3]);
    repeats = atoi(argv[4]);
    if ((decim != 1 && decim != 2 && decim != 4) ||
        (mono != 0 && mono != 1) || repeats < 1 || repeats > 1000) return 2;
    file = fopen(argv[1], "rb");
    if (!file) return 2;
    if (fseek(file, 0, SEEK_END) || (length = ftell(file)) < 1 ||
        fseek(file, 0, SEEK_SET)) { fclose(file); return 2; }
    media = malloc((size_t)length);
    if (!media || fread(media, 1, (size_t)length, file) != (size_t)length) {
        fclose(file);
        free(media);
        return 2;
    }
    fclose(file);
    start = clock();
#ifdef MP2_PROFILE
    stamp = start;
#endif
    for (int i = 0; i < repeats; ++i) {
        input = plm_buffer_create_with_memory(media, (size_t)length, 0);
        audio = input ? plm_audio_create_with_buffer(input, 1) : NULL;
        if (!audio) {
            if (input) plm_buffer_destroy(input);
            free(media);
            return 2;
        }
        plm_audio_set_mono(audio, mono);
        plm_audio_set_decim(audio, decim);
        while ((frame = plm_audio_decode(audio)) != NULL) {
            channels = (unsigned)plm_audio_get_channels(audio);
            for (unsigned j = 0; j < frame->count * channels; ++j)
                hash = (hash ^ (uint16_t)frame->interleaved[j]) * 16777619u;
            samples += frame->count;
            frames++;
        }
        plm_audio_destroy(audio);
    }
    finish = clock();
    free(media);
    printf("MP2 frames=%lu samples=%lu channels=%u decim=%d elapsed=%lu ms pcm=%08lx\n",
           frames, samples, channels, decim, elapsed_ms(finish - start),
           (unsigned long)hash);
#ifdef MP2_PROFILE
    printf("MP2 stages: input=%lu idct=%lu window=%lu pcm=%lu ms\n",
           elapsed_ms(stages[MP2_READ]), elapsed_ms(stages[MP2_IDCT]),
           elapsed_ms(stages[MP2_WINDOW]), elapsed_ms(stages[MP2_PCM]));
#endif
    return frames ? 0 : 1;
}
