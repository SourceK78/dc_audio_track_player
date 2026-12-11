/* ui.h - テレビ画面への表示 (BIOS フォント + 図形)。app_state_t は PSP 表示 (psp_ui.c) と共通 */
#ifndef GDPLAYER_UI_H
#define GDPLAYER_UI_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include "gdrom.h"
#include "discmeta.h"
#include "isoscan.h"
#include "vis.h"

#define UI_APP_NAME "DC Audio Track Player"

typedef enum {
    VIEW_TRACKS = 0,   /* CDDA / データトラック */
    VIEW_ADX,          /* ISO9660 上の .ADX */
    VIEW_AFS,          /* .AFS と、展開した中の ADX */
    VIEW_COUNT
} view_t;

/* 再生モード (Y で切り替え)。曲が終わったときの動き */
typedef enum {
    PM_SINGLE = 0,     /* 1 曲で止まる */
    PM_ALL,            /* 一覧の順に最後まで */
    PM_REPEAT_ONE,     /* 同じ曲をくり返す */
    PM_REPEAT_ALL,     /* 一覧の順に、最後まで行ったら最初から */
    PM_RANDOM,         /* ランダムに次の曲 */
    PM_COUNT
} play_mode_t;

typedef enum {
    PS_STOPPED = 0,
    PS_PLAYING,
    PS_PAUSED
} play_state_t;

typedef enum {
    PK_CDDA = 0,   /* playing_index は disc.tracks[] の番号 */
    PK_ADX         /* playing_index は files.files[] の番号 */
} play_kind_t;

typedef struct {
    disc_info_t   disc;
    afile_list_t  files;
    disc_meta_t   meta;          /* ディスクのタイトルと画像 */
    uint32_t      meta_gen;      /* スキャンのたびに増える (PSP に画像を送り直す目印) */
    bool          disc_ok;
    bool          sd_ok;
    bool          psp_ok;        /* PSP2DC の先に PSP がつながっている */

    view_t        view;
    int           cursor;        /* 現在のビューでのカーソル位置 */
    int           scroll;        /* 先頭に表示している行 */

    /* ADX / AFS の一覧の行 → files.files[] の番号 (ui_rebuild_view が作る) */
    int           view_count;
    int16_t       view_idx[MAX_AUDIO_FILES];

    play_mode_t   play_mode;
    play_state_t  play_state;
    play_kind_t   play_kind;
    int           playing_index; /* play_kind に応じた一覧のインデックス (-1 = なし) */
    uint32_t      play_total_ms; /* 再生する長さ (ADX はループの繰り返しを含む) */
    bool          play_loop;     /* ADX にループ情報がある */
    bool          play_pos_valid;/* play_pos_ms がサブコードから読めた (CDDA) */
    uint32_t      play_pos_ms;   /* CDDA の現在位置 (トラックの先頭から) */
    uint64_t      play_started_ms;
    uint64_t      paused_total_ms;
    uint64_t      pause_began_ms;

    char          message[80];   /* 最下部の一時メッセージ */

    /* ビジュアライザー (ADX の再生中だけ) */
    bool          vis_on;
    uint8_t       vis[VIS_BANDS];/* 帯域ごとのレベル 0〜255 */
} app_state_t;

void ui_init(void);
void ui_draw(const app_state_t *st, uint64_t now_ms);
/* ビジュアライザーの部分だけ描き直す (毎フレーム呼んでも軽い) */
void ui_draw_vis(const app_state_t *st);

/* 1 画面に表示するリストの行数 (テレビと PSP で共通。st->scroll もこの行数で動く) */
#define UI_LIST_ROWS 8

#define UI_HELP_TEXT "A:Play B:Stop ST:Pause X:View Y:Mode L/R:Skip"

/* ---- テレビ表示と PSP 表示 (psp_ui.c) で共通の文字列 ---- */

typedef enum {
    ROW_NORMAL = 0,
    ROW_DIM,        /* データトラック、ADX のなさそうな AFS */
    ROW_PLAYING     /* 再生中の行 */
} ui_row_style_t;

/* ADX / AFS の一覧の行と files.files[] の対応を作り直す。files を変えたとき、
   ビューを変えたときに呼ぶ */
void ui_rebuild_view(app_state_t *st);
/* 現在のビューの row 行目の files.files[] の番号 (トラックの一覧・範囲外は -1) */
int ui_row_file(const app_state_t *st, int row);
/* AFS を一覧に出すか (ADX が入っている、または入っていそう) */
bool ui_afs_visible(const app_state_t *st, const afile_t *f);
/* 再生モードの名前 ("SINGLE" / "ALL" / "REPEAT1" / "REPEAT" / "RANDOM") */
const char *ui_mode_name(play_mode_t m);
/* ビューの名前 ("Tracks" / "ADX" / "AFS") */
const char *ui_view_name(view_t v);

/* 現在のビューの一覧の件数 */
int ui_list_count(const app_state_t *st);
/* 一覧の i 番目の行の文字列 (カーソル記号なし) と表示の種類 */
ui_row_style_t ui_row_text(const app_state_t *st, int i, char *out, size_t n);
/* 再生状態の行 ("PLAY  Track 04  01:23 / 02:30 (Q)" など)。停止中は "STOP" で false */
bool ui_status_text(const app_state_t *st, uint64_t now_ms, char *out, size_t n);
/* 一覧の切り替えの行 ("[*] Tracks (2)  [ ] ADX (31)  [ ] AFS (8/23)") */
void ui_tabs_text(const app_state_t *st, char *out, size_t n);
/* ADX / AFS の一覧が空のときの説明。空でなければ NULL */
const char *ui_empty_text(const app_state_t *st, char *out, size_t n);
/* ディスクのタイトルと、品番・会社名・ディスクの種類の行 */
void ui_disc_text(const app_state_t *st, char *title, size_t tn, char *sub, size_t sn);

/* 経過時間 (CDDA はサブコードの位置を優先) */
uint32_t ui_elapsed_ms(const app_state_t *st, uint64_t now_ms);
uint32_t ui_elapsed_sec(const app_state_t *st, uint64_t now_ms);

#endif
