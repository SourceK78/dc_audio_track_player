/* isoscan.h - GD-ROM 高密度領域の ISO9660 を直接読んで ADX / AFS を探す

   KOS 標準の /cd (fs_iso9660) は低密度領域の TOC しか見ないため、
   GD-ROM ではゲーム本体のファイル (高密度領域) が見えない。
   そこで高密度領域のデータトラックを直接読んでディレクトリをたどる。 */
#ifndef GDPLAYER_ISOSCAN_H
#define GDPLAYER_ISOSCAN_H

#include <stdint.h>
#include <stdbool.h>
#include "gdrom.h"

#define MAX_AUDIO_FILES 1024   /* AFS を開いて中の ADX を加えた後の合計 */
#define MAX_PATH_LEN    128

typedef enum {
    AFILE_ADX = 0,
    AFILE_AFS
} afile_kind_t;

/* kind == AFILE_ADX の行の音声形式 (AFS の中身は ADX 以外もある) */
typedef enum {
    ACODEC_ADX = 0,        /* CRI ADX */
    ACODEC_SPSD,           /* "SPSD" ヘッダ + AICA ADPCM (シェンムーの SCENE/01/STREAM の AFS の中身) */
    ACODEC_SFD,            /* Sofdec ムービー (.SFD) の音声 (ストリーム 0xC0 の ADX)。映像は捨てる */
    ACODEC_WAV             /* RIFF WAVE (PCM16 / PCM8 / Yamaha AICA ADPCM のモノラル)。実機では未検証 */
} acodec_t;

typedef struct {
    afile_kind_t kind;
    uint8_t  codec;        /* acodec_t */
    char     path[MAX_PATH_LEN];  /* AFS の中の ADX は "/SND.AFS/#003 名前" */
    uint32_t fad;          /* ファイル先頭を含むセクタの FAD */
    uint16_t byte_off;     /* そのセクタ内でのファイル先頭の位置 (AFS の中身は 0 以外もありうる) */
    uint32_t size;         /* バイト数 */

    /* ADX ヘッダ情報 (kind == AFILE_ADX かつ valid のとき) */
    bool     valid;        /* ヘッダが ADX / AFS として妥当か */
    uint8_t  channels;
    uint32_t sample_rate;
    uint32_t total_samples;

    /* AFS 情報 (kind == AFILE_AFS かつ valid のとき) */
    uint32_t afs_entries;
    bool     afs_first_adx;/* 先頭のエントリ (最初の 2 件) が再生できる形式 (ADX / SPSD)。
                              スキャン時に調べる。音声が入っていそうかの目安 */
    bool     afs_checked;  /* 一度展開して中身を調べた (afs_adx が有効) */
    bool     expanded;     /* 中の音声を直後の行に展開している */
    uint16_t afs_adx;      /* 展開したときに見つかった音声 (ADX / SPSD) の数 */

    /* AFS の中の ADX */
    uint8_t  depth;        /* 0 = ISO9660 のファイル, 1 = AFS の中のエントリ */
    uint16_t afs_entry_no; /* AFS 内のエントリ番号 (0 から) */
} afile_t;

typedef struct {
    int     count;
    afile_t files[MAX_AUDIO_FILES];

    /* スキャンのついでに覚えておくもの (discmeta.c が使う) */
    uint32_t fs_base;      /* ファイルシステムのデータトラックの開始 FAD (IP.BIN はここから 16 セクタ)。0 = なし */
    uint32_t gdtex_fad;    /* ルートの 0GDTEX.PVR (ディスクのラベル画像) の FAD。0 = なし */
    uint32_t gdtex_size;
} afile_list_t;

/* SPSD ヘッダの内容 (isoscan_spsd_info が返す) */
#define SPSD_HEADER_SIZE 0x40
typedef struct {
    uint8_t  channels;
    uint32_t sample_rate;
    uint32_t data_size;    /* 0x40 から後の音声データのバイト数 */
    uint32_t interleave;   /* ステレオで L / R が交互に並ぶ単位 (1ch あたりのバイト数)。モノラルは 0 */
    uint32_t total;        /* 1ch あたりのサンプル数 (4bit なので 1 バイト 2 サンプル) */
    bool     loop;
    uint32_t loop_start;   /* サンプル番号。ループの終わりは曲の終わり */
} spsd_info_t;

/* h (SPSD_HEADER_SIZE バイト以上) が再生できる SPSD のヘッダなら out に入れて true。
   entry_size はファイル (AFS のエントリ) のバイト数 */
bool isoscan_spsd_info(const uint8_t *h, uint32_t entry_size, spsd_info_t *out);

/* WAV (RIFF) のヘッダの内容 (isoscan_wav_info が返す) */
typedef struct {
    uint16_t format;       /* 1 = PCM, 0x20 = Yamaha (AICA) ADPCM */
    uint8_t  channels;
    uint8_t  bits;         /* 16 / 8 / 4 */
    uint32_t sample_rate;
    uint32_t data_off;     /* ファイル先頭からの音声データの位置 */
    uint32_t data_size;    /* 音声データのバイト数 (ファイルの終わりで切り詰め済み) */
    uint32_t total;        /* 1ch あたりのサンプル数 */
} wav_info_t;

/* h (hlen バイト) が再生できる WAV のヘッダなら out に入れて true。
   data チャンクの頭が hlen の中にないと false。file_size はファイルのバイト数 */
bool isoscan_wav_info(const uint8_t *h, uint32_t hlen, uint32_t file_size, wav_info_t *out);

/* info のデータトラックから ISO9660 をたどり、.ADX / .AFS を list に集める。
   見つかった件数 (0 以上) を返す。ファイルシステムが見つからなければ負の値。
   ※ セクタ読み出し中は CDDA 再生が止まる。 */
int isoscan_find_audio_files(const disc_info_t *info, afile_list_t *list);

/* list->files[index] (AFS) のエントリ表を読み、中の ADX を直後の行に挿入する。
   挿入した件数 (0 以上) を返す。AFS でない・読めないときは負の値。
   エントリごとに先頭セクタを 1 回読むので、エントリが多いと数秒かかる。
   ※ セクタ読み出し中は CDDA 再生が止まる。 */
int isoscan_expand_afs(afile_list_t *list, int index);

/* list->files[index] (展開済みの AFS) の直後の中身の行を取り除く。取り除いた件数を返す */
int isoscan_collapse_afs(afile_list_t *list, int index);

#endif
