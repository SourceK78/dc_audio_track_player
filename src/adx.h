/* adx.h - GD-ROM 上の CRI ADX を読みながらデコードして snd_stream で鳴らす

   対応: 標準 ADX (encoding type 3, 18 バイトブロック, 4bit, 1-2ch)、ヘッダ v3 / v4 のループ。
   SFD (Sofdec ムービー) の音声 (ストリーム 0xC0 の ADX) も鳴らす。早送り・早戻し・ループはしない。
   SPSD (AICA ADPCM, 1ch / 0x2000 バイト交互の 2ch) も鳴らす (afile_t の codec で切り替える)。
   非対応: 暗号化 ADX (flags 0x08/0x09)、指数スケール (type 4)、固定係数 (type 2)、AHX (0x10/0x11)。

   使い方: adx_init() を起動時に 1 回 → adx_play() → 毎フレーム adx_update()。
   ※ 再生中はセクタを読むので CDDA は鳴らせない (呼ぶ側で CDDA を止めておく)。 */
#ifndef GDPLAYER_ADX_H
#define GDPLAYER_ADX_H

#include <stdbool.h>
#include <stdint.h>
#include "isoscan.h"

/* ループのある曲で、ループ区間を何回繰り返すか (最後の回の終わりでフェードアウト) */
#define ADX_LOOP_REPEAT   1
#define ADX_FADE_MS       5000

typedef enum {
    ADX_OK = 0,
    ADX_ERR_READ    = -1,   /* セクタ読み出し失敗 */
    ADX_ERR_HEADER  = -2,   /* ADX ヘッダではない */
    ADX_ERR_UNSUPPORTED = -3, /* 暗号化・type 4・AHX など */
    ADX_ERR_STREAM  = -4    /* snd_stream が使えない */
} adx_result_t;

/* snd_stream を初期化する (AICA を初期化し直すので CDDA の音量も設定し直す)。成功で 0 */
int  adx_init(void);

/* f (kind == AFILE_ADX) の再生を始める。前の再生は止める */
adx_result_t adx_play(const afile_t *f);

/* 毎フレーム呼ぶ。先読みと snd_stream_poll() を行う */
void adx_update(void);

void adx_pause(void);
void adx_resume(void);
void adx_stop(void);

/* 再生が最後まで終わった (バッファの残りも鳴り終えた) */
bool adx_finished(void);

/* 表示用: 再生する長さ (ループの繰り返しを含む、ミリ秒) と、ループの有無 */
uint32_t adx_duration_ms(void);
bool     adx_has_loop(void);

/* ビジュアライザー: 再生開始から play_ms ミリ秒の位置あたりの音を帯域ごとのレベル
   (VIS_BANDS 個, 0〜255) にする。ADX を鳴らしていなければ false (out はそのまま)。
   位置はタイマーからの推定 (一時停止すると AICA のバッファ分ずれる) */
bool adx_vis_levels(uint32_t play_ms, uint8_t *out);

/* 早送り・早戻し: 再生開始から ms ミリ秒 (ループの繰り返しを含む) の位置に移る。
   移った位置 (ms) を返す。AICA のバッファに残っていた音は捨てる */
uint32_t adx_seek_ms(uint32_t ms);

/* 早送り・早戻しができるか (SFD はできない) */
bool     adx_can_seek(void);


/* 表示用: 結果コードの短い説明 */
const char *adx_result_str(adx_result_t r);

#endif
