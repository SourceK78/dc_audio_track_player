/* psp_ui.h - PSP2DC companion: PSP の画面に再生リスト・再生情報・画像・ビジュアライザーを出す

   テレビ表示 (ui.c) と同じ app_state_t を受け取り、PSP2DC のウィジェットで表示する。
   PSP のボタンは PSP2DC アダプタがそのまま Dreamcast のコントローラとして送るので、
   入力はこれまでどおり main.c のコントローラ処理で扱う (ここではボタンを取らない)。
   PSP がつながっていなくても、何もせずに普通に動く。 */
#ifndef GDPLAYER_PSP_UI_H
#define GDPLAYER_PSP_UI_H

#include <stdbool.h>
#include <stdint.h>
#include "ui.h"

/* アダプタを探す (メモリーカードのユニットごとに最大 0.5 秒待つ) とウィジェットの作成 */
void psp_ui_init(void);

/* 毎フレーム 1 回、vid_waitvbl() のあとに呼ぶ。psp2dc_update() と表示の更新 */
void psp_ui_update(const app_state_t *st, uint64_t now_ms);

/* 時間のかかる処理 (ディスクの初期化・スキャン、AFS の読み込み) の前後で呼ぶ。
   その間は別のスレッドで PSP との通信を続ける (PSP は約 3 秒通信がないと自分の画面に戻るため)。
   begin と end の間は psp_ui_update() などを呼ばないこと。end は update した回数を返す */
void psp_ui_busy_begin(void);
uint32_t psp_ui_busy_end(void);

/* PSP がつながっているか (アダプタがあり、その先に PSP がある) */
bool psp_ui_connected(void);

/* 終了時: ウィジェットを全部消して送り終えるまで待つ (最大約 1 秒)。
   PSP が「プログラムの画面」から自分の画面へきれいに戻れるようにする */
void psp_ui_shutdown(void);

#endif
