/* vis.c - ビジュアライザー用の FFT (256 点、float、基数 2)

   窓関数はハン窓。振幅 A の正弦波で |X| は約 A * N / 4 になるので、それを 0 dB とし、
   -60 dB〜0 dB を 0〜255 に割り当てる。帯域は FFT の 1〜127 番目のビンを対数の間隔で分け、
   帯域内の最大値を使う。 */
#include <math.h>
#include <stdbool.h>

#include "vis.h"

static float s_win[VIS_N];
static float s_cos[VIS_N / 2], s_sin[VIS_N / 2];
static uint16_t s_rev[VIS_N];
static int   s_edge[VIS_BANDS + 1];
static bool  s_ready;

static void vis_init(void) {
    int bits = 0;
    while((1 << bits) < VIS_N) bits++;

    for(int i = 0; i < VIS_N; i++) {
        s_win[i] = 0.5f - 0.5f * cosf(2.0f * (float)M_PI * i / (VIS_N - 1));
        int r = 0;
        for(int b = 0; b < bits; b++)
            if(i & (1 << b)) r |= 1 << (bits - 1 - b);
        s_rev[i] = (uint16_t)r;
    }
    for(int i = 0; i < VIS_N / 2; i++) {
        s_cos[i] = cosf(2.0f * (float)M_PI * i / VIS_N);
        s_sin[i] = -sinf(2.0f * (float)M_PI * i / VIS_N);
    }

    /* 帯域の境界 (ビン番号)。1 から VIS_N/2 まで対数の間隔、最低 1 ビンずつ */
    s_edge[0] = 1;
    for(int k = 1; k <= VIS_BANDS; k++) {
        int e = (int)(powf((float)(VIS_N / 2), (float)k / VIS_BANDS) + 0.5f);
        if(e <= s_edge[k - 1]) e = s_edge[k - 1] + 1;
        if(e > VIS_N / 2) e = VIS_N / 2;
        s_edge[k] = e;
    }
    s_ready = true;
}

void vis_compute(const int16_t *in, uint8_t *out) {
    static float re[VIS_N], im[VIS_N];

    if(!s_ready)
        vis_init();

    for(int i = 0; i < VIS_N; i++) {
        re[s_rev[i]] = in[i] * s_win[i];
        im[s_rev[i]] = 0.0f;
    }

    for(int len = 2; len <= VIS_N; len <<= 1) {
        int half = len >> 1, step = VIS_N / len;
        for(int i = 0; i < VIS_N; i += len) {
            for(int j = 0; j < half; j++) {
                float wr = s_cos[j * step], wi = s_sin[j * step];
                int a = i + j, b = a + half;
                float tr = re[b] * wr - im[b] * wi;
                float ti = re[b] * wi + im[b] * wr;
                re[b] = re[a] - tr;  im[b] = im[a] - ti;
                re[a] += tr;         im[a] += ti;
            }
        }
    }

    const float ref = 32768.0f * VIS_N / 4.0f;
    for(int k = 0; k < VIS_BANDS; k++) {
        float m2 = 0.0f;
        for(int i = s_edge[k]; i < s_edge[k + 1] && i < VIS_N / 2; i++) {
            float v = re[i] * re[i] + im[i] * im[i];
            if(v > m2) m2 = v;
        }
        float db = 10.0f * log10f(m2 / (ref * ref) + 1e-12f);     /* 0 dB = フルスケール */
        float lv = (db + 60.0f) / 60.0f;
        if(lv < 0.0f) lv = 0.0f;
        if(lv > 1.0f) lv = 1.0f;
        out[k] = (uint8_t)(lv * 255.0f);
    }
}
