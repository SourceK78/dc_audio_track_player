/* discmeta.h - ディスクのタイトルと画像 (IP.BIN と 0GDTEX.PVR)

   タイトル: データトラック先頭の IP.BIN (16 セクタ) の 0x80 からのソフト名 (128 バイト、英数字)。
   画像:     ルートの 0GDTEX.PVR (ディスクのラベル画像。入っていないゲームもある) を縮小する。
             なければ IP.BIN の中のメーカーロゴ (0x3820 からの MR 形式) を使う。 */
#ifndef GDPLAYER_DISCMETA_H
#define GDPLAYER_DISCMETA_H

#include <stdbool.h>
#include <stdint.h>
#include "gdrom.h"
#include "isoscan.h"

#define META_ART_W 96
#define META_ART_H 96

typedef struct {
    bool     ok;              /* IP.BIN が読めた */
    char     title[64];       /* ソフト名 (末尾の空白を除く) */
    char     product[12];     /* 品番 ("HDR-0001" など) */
    char     maker[20];       /* ソフト会社名 */
    char     device[20];      /* IP.BIN 0x20 の機器情報 ("xxxx GD-ROM1/4" など) */
    uint8_t  disc_no;         /* 何枚目か (機器情報の "n/m" の n)。読めなければ 0 */
    uint8_t  disc_total;      /* 全部で何枚か (同じく m)。読めなければ 0 */

    bool     art_ok;
    char     art_src[8];      /* "PVR" / "MR" */
    uint16_t art[META_ART_W * META_ART_H];   /* RGB565。枠いっぱいに縮小し、余白は黒 */
} disc_meta_t;

/* スキャン済みの list (fs_base, gdtex_*) を使って読む。セクタを読むので CDDA は止まる */
void discmeta_read(const afile_list_t *list, disc_meta_t *m);

#endif
