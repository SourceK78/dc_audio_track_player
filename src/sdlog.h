/* sdlog.h - SD カード (FAT) へのログ出力 */
#ifndef GDPLAYER_SDLOG_H
#define GDPLAYER_SDLOG_H

#include <stdbool.h>
#include <stdint.h>

#define SDLOG_PATH "/sd/gdplayer.log"

/* ログが書けているかを画面で確かめるための状態 */
typedef struct {
    const char *stage;        /* "ok" または最後に失敗した段階 (sd_init / partition / fat_init / mount / open / write / sync) */
    int         last_rv;      /* 失敗した関数の戻り値 */
    int         last_errno;   /* そのときの errno */
    uint8_t     part_type;    /* MBR のパーティション種別 (0x06 = FAT16, 0x0b/0x0c = FAT32) */
    long        start_size;   /* 起動時のログの大きさ (バイト) */
    uint32_t    bytes_written;/* 今回書いたバイト数 */
    uint32_t    syncs;        /* fs_fat_sync() が成功した回数 */
} sdlog_status_t;

/* SD カードを /sd にマウントしてログを開始する。失敗しても動作は続ける */
bool sdlog_init(void);
void sdlog_shutdown(void);
bool sdlog_available(void);
const sdlog_status_t *sdlog_status(void);

/* printf 形式でログに追記 (SD がなければ何もしない)。1 回あたり 255 文字まで */
void sdlog_printf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

#endif
