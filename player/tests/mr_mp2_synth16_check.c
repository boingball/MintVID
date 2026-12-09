/* The 16-bit MP2 synthesis window (plm_audio_synth16() in core/pl_mpeg.h)
 * against the exact one, over real decoded audio: every channel layout and
 * decimation, with the error bounded well below what Paula can reproduce.
 *
 * usage: mr_mp2_synth16_check FILE.mp2|FILE.mpg MAX_ERROR */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#define PLM_AUDIO_SYNTH16 1
#define PL_MPEG_IMPLEMENTATION
#include "../core/pl_mpeg.h"

static int worst, v_max;
static double error2, signal2;

/* Recompute each block exactly from the same transform output. */
static void check_block(plm_audio_t *a, int ch, const int16_t *got, int step)
{
    int64_t u[32];
    int i, lanes = 32 / a->decim;
    plm_audio_synth_window_decim(a->D, a->V[ch], a->v_pos, u, a->decim);
    for (i = 0; i < lanes; ++i) {
        int want = plm_audio_clamp(u[i] / -66562);
        int diff = abs(want - got[i * step]);
        if (diff > worst) worst = diff;
        error2 += (double)diff * diff;
        signal2 += (double)want * want;
    }
    for (i = 0; i < 1024; ++i)
        if (abs(a->V[ch][i]) > v_max) v_max = abs(a->V[ch][i]);
}

/* Keep only the MP2 packets of an MPEG program stream. */
static size_t extract_audio(uint8_t *media, size_t len)
{
    static uint8_t copy[4 << 20];
    size_t used = 0;
    plm_buffer_t *b;
    plm_demux_t *d;
    plm_packet_t *p;
    if (len < 4 || media[0] || media[1] || media[2] != 1 || media[3] != 0xba)
        return len;
    memcpy(copy, media, len);
    b = plm_buffer_create_with_memory(copy, len, 0);
    d = plm_demux_create(b, 1);
    while ((p = plm_demux_decode(d)) != NULL)
        if (p->type == PLM_DEMUX_PACKET_AUDIO_1) {
            memcpy(media + used, p->data, p->length);
            used += p->length;
        }
    plm_demux_destroy(d);
    return used;
}

int main(int argc, char **argv)
{
    FILE *f = argc == 3 ? fopen(argv[1], "rb") : NULL;
    int limit = argc == 3 ? atoi(argv[2]) : 0, mono, decim, failed = 0;
    static uint8_t media[4 << 20];
    size_t len = f ? fread(media, 1, sizeof media, f) : 0;
    if (!len) { fprintf(stderr, "usage: FILE.mp2 MAX_ERROR\n"); return 2; }
    fclose(f);
    len = extract_audio(media, len);
    for (mono = 0; mono < 2; ++mono)
        for (decim = 1; decim <= 4; decim *= 2) {
            plm_buffer_t *b = plm_buffer_create_with_memory(media, len, 0);
            plm_audio_t *a = plm_audio_create_with_buffer(b, 1);
            plm_samples_t *s;
            unsigned long blocks = 0;
            worst = v_max = 0; error2 = signal2 = 0;
            plm_audio_set_mono(a, mono);
            plm_audio_set_decim(a, decim);
            while ((s = plm_audio_decode(a)) != NULL) {
                /* Only the frame's last block still has its history. */
                int channels = plm_audio_get_channels(a), ch;
                for (ch = 0; ch < channels; ++ch)
                    check_block(a, ch, s->interleaved +
                                (s->count - 32 / decim) * channels + ch, channels);
                blocks++;
            }
            plm_audio_destroy(a);
            printf("channels=%d decim=%d blocks=%lu worst=%d rms=%.2f snr=%.1f dB history-max=%d\n",
                   mono ? 1 : 2, decim, blocks, worst,
                   sqrt(error2 / (blocks * (double)(mono ? 1 : 2) * 32 / decim)),
                   10 * log10(signal2 / (error2 + 1e-9)), v_max);
            if (!blocks || worst > limit) failed = 1;
        }
    return failed;
}
