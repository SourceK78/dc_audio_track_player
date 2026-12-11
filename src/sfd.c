/* sfd.c - Sofdec ムービー (.SFD) のパケット分解。形式は sfd.h を参照 */
#include "sfd.h"

static int is_start(const uint8_t *b) {
    return b[0] == 0 && b[1] == 0 && b[2] == 1 && b[3] >= 0xB9;
}

sfd_result_t sfd_parse(const uint8_t *b, uint32_t len, uint32_t pos, sfd_pkt_t *p) {
    if(pos > len || len - pos < 6)
        return SFD_MORE;

    p->pay_off = p->pay_len = 0;

    /* 開始コードでなければ次の開始コードまで飛ばす (ファイル末尾の 0 の詰め物など) */
    if(!is_start(b + pos)) {
        uint32_t i = pos + 1;
        while(i + 4 <= len && !is_start(b + i))
            i++;
        p->id   = 0;
        p->next = i;
        return SFD_SKIP;
    }

    uint8_t id = b[pos + 3];
    p->id = id;

    if(id == 0xB9) {
        p->next = pos + 4;
        return SFD_END;
    }

    if(id == 0xBA) {
        uint32_t n;
        if((b[pos + 4] & 0xF0) == 0x20)          /* MPEG-1 */
            n = 12;
        else if((b[pos + 4] & 0xC0) == 0x40) {   /* MPEG-2 */
            if(len - pos < 14)
                return SFD_MORE;
            n = 14 + (b[pos + 13] & 7);
        }
        else {
            p->next = pos + 4;
            return SFD_SKIP;
        }
        if(len - pos < n)
            return SFD_MORE;
        p->next = pos + n;
        return SFD_PKT;
    }

    uint32_t end = pos + 6 + (((uint32_t)b[pos + 4] << 8) | b[pos + 5]);
    if(end > len)
        return SFD_MORE;
    p->next = end;

    /* 音声 (0xC0〜0xDF)・映像 (0xE0〜0xEF) のパケットだけ中身の位置を求める */
    if(id >= 0xC0 && id <= 0xEF) {
        uint32_t q = pos + 6;
        int k = 0;
        while(q < end && b[q] == 0xFF && k++ < 16)       /* 詰め物 */
            q++;
        if(q < end && (b[q] & 0xC0) == 0x40)              /* STD バッファ */
            q += 2;
        if(q < end) {
            if((b[q] & 0xF0) == 0x20)       q += 5;       /* PTS */
            else if((b[q] & 0xF0) == 0x30)  q += 10;      /* PTS + DTS */
            else if(b[q] == 0x0F)           q += 1;       /* なし */
            else if((b[q] & 0xC0) == 0x80 && q + 3 <= end)
                q += 3 + b[q + 2];                        /* MPEG-2 の PES ヘッダ */
        }
        if(q > end)
            q = end;
        p->pay_off = q;
        p->pay_len = end - q;
    }
    return SFD_PKT;
}
