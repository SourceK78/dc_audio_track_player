/* sfd.h - Sofdec ムービー (.SFD, MPEG-1 プログラムストリーム) のパケット分解

   SFD の音声はストリーム ID 0xC0 のパケットに入った ADX (CRI)。映像 (0xE0) は捨て、
   0xC0 の中身をつなげると普通の ADX ファイルになる (vgmstream の sfd.c と同じ考え方)。
   パケットの形 (MPEG-1):
     00 00 01 BA  パックヘッダ (MPEG-1 は 12 バイト、MPEG-2 は 14 + 詰め物)
     00 00 01 xx  長さ (BE16) / 0xFF の詰め物 / STD バッファ (01xx xxxx, 2 バイト) /
                  PTS (0010...., 5 バイト) か PTS+DTS (0011...., 10 バイト) か 0x0F (1 バイト) / 中身
     00 00 01 B9  終わり */
#ifndef GDPLAYER_SFD_H
#define GDPLAYER_SFD_H

#include <stdint.h>

#define SFD_AUDIO_ID 0xC0

typedef enum {
    SFD_PKT = 0,    /* パケットを 1 つ読んだ (p->next に進む) */
    SFD_SKIP,       /* 開始コードでないバイトを飛ばした (p->next に進む) */
    SFD_MORE,       /* buf の残りが足りない (もっと読んでからもう一度) */
    SFD_END         /* 00 00 01 B9 (終わり) */
} sfd_result_t;

typedef struct {
    uint8_t  id;        /* ストリーム ID (0xBA = パックヘッダ) */
    uint32_t next;      /* 次のパケットの位置 (buf 内) */
    uint32_t pay_off;   /* 中身の位置と長さ (音声・映像のパケットのとき。ほかは 0) */
    uint32_t pay_len;
} sfd_pkt_t;

/* buf[pos..len) の先頭のパケットを調べる */
sfd_result_t sfd_parse(const uint8_t *buf, uint32_t len, uint32_t pos, sfd_pkt_t *p);

#endif
