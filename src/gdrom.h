/* gdrom.h - GD-ROM / CD のディスク情報取得と CDDA 再生 */
#ifndef GDPLAYER_GDROM_H
#define GDPLAYER_GDROM_H

#include <stdint.h>
#include <stdbool.h>

#define MAX_TRACKS 99

typedef struct {
    int      number;      /* トラック番号 (1..99) */
    bool     is_audio;    /* true = CDDA, false = データ */
    bool     high_density;/* true = GD の高密度領域 */
    uint32_t fad_start;   /* 開始 FAD (= LBA + 150) */
    uint32_t fad_end;     /* 終了 FAD (次トラックの開始 or リードアウト、含まない) */
} track_t;

typedef struct {
    int     disc_type;    /* CD_GDROM / CD_CDROM / CD_CDDA など (cdrom_get_status) */
    int     count;        /* tracks[] の有効数 */
    track_t tracks[MAX_TRACKS];
} disc_info_t;

/* 再生モード (CDDA_TRACKS で失敗した場合に CDDA_SECTORS で再試行する) */
typedef enum {
    PLAY_OK_TRACKS = 0,
    PLAY_OK_SECTORS,
    PLAY_FAILED
} play_result_t;

/* ディスク交換の監視。新しいディスクが読める状態になったら true を返す。
   毎フレーム呼ぶ。起動直後の最初の呼び出しでも、ディスクがあれば true。 */
bool disc_poll_changed(void);

/* 現在のドライブ状態 (CD_STATUS_*) を返す。取得失敗時は -1 */
int disc_status(void);

/* cdrom_reinit() → TOC (低密度 + GD なら高密度) を読んで info に格納。
   成功で 0、失敗で負の値 */
int disc_read_info(disc_info_t *info);

/* 指定トラックを再生 (loops: 0-15, 15 = 無限) */
play_result_t disc_play_track(const track_t *t, int loops);
/* 早送り・早戻し: トラック t の fad から終わりまでを鳴らす (FAD 指定)。成功で 0 */
int disc_play_from(const track_t *t, uint32_t fad);

/* サブコード Q から読んだ CDDA の現在位置 */
typedef struct {
    int      audio_status;  /* CD_SUB_AUDIO_STATUS_* (0x11 再生中, 0x12 一時停止, 0x13 終了, 0x15 情報なし) */
    uint32_t fad;           /* 現在の絶対 FAD。解釈できなければ 0 */
    char     format;        /* 'B' = fad が有効, '?' = 再生中のトラックの範囲外 (古い値など) */
    uint8_t  raw[14];       /* 生のデータ (ログ用) */
} cdda_pos_t;

/* 再生中のトラック t の現在位置を読む。成功で 0 (pos->fad が 0 なら位置は不明)。
   位置は 2 進の FAD (実機で確認済み)。t の範囲外の値は捨てる。 */
int  disc_read_position(const track_t *t, cdda_pos_t *pos);

int  disc_pause(void);
int  disc_resume(void);
int  disc_stop(void);

/* 表示用: ディスク種別名 */
const char *disc_type_name(int disc_type);

/* オーディオトラックの終わりの無音 (次トラックのプリギャップ、またはリードアウト前の
   すき間)。TOC の fad_end はこれを含むが、ドライブは fad_end - 150 で再生を止める。
   実機で確認済み (2026-12-11): LD track 2 (600-1466, 750-1488) と HD track 5
   (103998-104576) で、いずれも終了 (0x13) 時の位置がちょうど fad_end - 150。
   データトラックの直前のオーディオトラックは未検証。 */
#define CDDA_END_GAP 150

/* 実際に鳴るフレーム数 (オーディオは終わりの無音を除く) */
static inline uint32_t track_frames(const track_t *t) {
    uint32_t n = (t->fad_end > t->fad_start) ? t->fad_end - t->fad_start : 0;
    if(t->is_audio && n > CDDA_END_GAP)
        n -= CDDA_END_GAP;
    return n;
}

/* 表示用: トラック長 (秒) */
static inline uint32_t track_seconds(const track_t *t) {
    return track_frames(t) / 75;
}

#endif
