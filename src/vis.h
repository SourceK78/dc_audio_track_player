/* vis.h - ビジュアライザー: 256 サンプルを FFT して、帯域ごとのレベル (0〜255) にする */
#ifndef GDPLAYER_VIS_H
#define GDPLAYER_VIS_H

#include <stdint.h>

#define VIS_N      256      /* FFT の点数 */
#define VIS_BANDS  16       /* 表示する帯域の数 */

/* in: VIS_N 個のサンプル (-32768〜32767)。out: VIS_BANDS 個のレベル。
   低い帯域から高い帯域へ、対数の間隔で分ける */
void vis_compute(const int16_t *in, uint8_t *out);

#endif
