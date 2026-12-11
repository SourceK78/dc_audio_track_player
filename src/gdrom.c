/* gdrom.c - GD-ROM / CD のディスク情報取得と CDDA 再生 */
#include <string.h>
#include <dc/cdrom.h>
#include <kos/dbglog.h>

#include "gdrom.h"
#include "sdlog.h"

/* ---- ディスク交換の監視 ------------------------------------------------ */

static bool s_need_scan = true;   /* 起動直後は一度スキャンする */

int disc_status(void) {
    int status, type;
    if(cdrom_get_status(&status, &type) < 0)
        return -1;
    return status;
}

bool disc_poll_changed(void) {
    int status = disc_status();

    switch(status) {
        case CD_STATUS_OPEN:
        case CD_STATUS_NO_DISC:
            /* ふたが開いた / ディスクなし → 次に読める状態になったら再スキャン */
            s_need_scan = true;
            return false;

        case CD_STATUS_PAUSED:
        case CD_STATUS_STANDBY:
        case CD_STATUS_PLAYING:
            if(s_need_scan) {
                s_need_scan = false;
                return true;
            }
            return false;

        default:
            /* BUSY / SEEKING / 取得失敗など: 落ち着くまで待つ */
            return false;
    }
}

/* ---- TOC 読み出し ------------------------------------------------------ */

/* 1 つの領域 (低密度 or 高密度) の TOC を info に追加する */
static int add_area(disc_info_t *info, bool high_density) {
    cd_toc_t toc;
    int rv, first, last, i;

    memset(&toc, 0, sizeof(toc));
    rv = cdrom_read_toc(&toc, high_density);
    if(rv != ERR_OK) {
        sdlog_printf("read_toc(%s) failed: %d\n", high_density ? "HD" : "LD", rv);
        return -1;
    }

    first = TOC_TRACK(toc.first);
    last  = TOC_TRACK(toc.last);
    sdlog_printf("TOC %s: first=%d last=%d leadout=%lu\n",
                 high_density ? "HD" : "LD", first, last,
                 (unsigned long)TOC_LBA(toc.leadout_sector));

    if(first < 1 || last > MAX_TRACKS || first > last)
        return -1;

    for(i = first; i <= last && info->count < MAX_TRACKS; i++) {
        uint32_t e = toc.entry[i - 1];
        track_t *t = &info->tracks[info->count++];

        t->number       = i;
        t->is_audio     = (TOC_CTRL(e) == 0);   /* 0 = オーディオ, 4 = データ */
        t->high_density = high_density;
        t->fad_start    = TOC_LBA(e);
        t->fad_end      = (i < last) ? TOC_LBA(toc.entry[i]) : TOC_LBA(toc.leadout_sector);

        sdlog_printf("  track %2d %s fad=%lu-%lu (%lus)\n", i,
                     t->is_audio ? "AUDIO" : "DATA ",
                     (unsigned long)t->fad_start, (unsigned long)t->fad_end,
                     (unsigned long)track_seconds(t));
    }
    return 0;
}

int disc_read_info(disc_info_t *info) {
    int rv, status, type;

    memset(info, 0, sizeof(*info));

    rv = cdrom_reinit();
    if(rv != ERR_OK) {
        sdlog_printf("cdrom_reinit failed: %d\n", rv);
        return -1;
    }

    if(cdrom_get_status(&status, &type) < 0) {
        sdlog_printf("cdrom_get_status failed\n");
        return -1;
    }
    info->disc_type = type;
    sdlog_printf("--- disc scan: status=%d type=0x%02x (%s)\n",
                 status, type, disc_type_name(type));

    /* 低密度領域 (通常の CD 全体 / GD の track 1-2) */
    add_area(info, false);

    /* GD-ROM なら高密度領域 (track 3 以降) も読む */
    if(type == CD_GDROM)
        add_area(info, true);

    return info->count > 0 ? 0 : -1;
}

/* ---- 再生制御 ---------------------------------------------------------- */

play_result_t disc_play_track(const track_t *t, int loops) {
    int rv;

    if(!t->is_audio)
        return PLAY_FAILED;

    rv = cdrom_cdda_play(t->number, t->number, loops, CDDA_TRACKS);
    sdlog_printf("cdda_play(track %d, TRACKS) -> %d\n", t->number, rv);
    if(rv == ERR_OK)
        return PLAY_OK_TRACKS;

    /* トラック指定で失敗した場合は FAD 指定で再試行 */
    rv = cdrom_cdda_play(t->fad_start, t->fad_end, loops, CDDA_SECTORS);
    sdlog_printf("cdda_play(fad %lu-%lu, SECTORS) -> %d\n",
                 (unsigned long)t->fad_start, (unsigned long)t->fad_end, rv);
    return rv == ERR_OK ? PLAY_OK_SECTORS : PLAY_FAILED;
}

int disc_play_from(const track_t *t, uint32_t fad) {
    /* FAD 指定 (CDDA_SECTORS) は高密度領域のトラックでは未検証 */
    if(fad < t->fad_start) fad = t->fad_start;
    if(fad >= t->fad_end)  fad = t->fad_end - 1;
    return cdrom_cdda_play(fad, t->fad_end, 0, CDDA_SECTORS) == ERR_OK ? 0 : -1;
}

/* ---- 再生位置 (サブコード Q) ------------------------------------------ */

int disc_read_position(const track_t *t, cdda_pos_t *pos) {
    uint8_t buf[16] __attribute__((aligned(4)));
    int rv;

    memset(pos, 0, sizeof(*pos));
    pos->format = '?';
    memset(buf, 0, sizeof(buf));

    rv = cdrom_get_subcode(buf, 14, CD_SUB_Q_CHANNEL);
    if(rv != ERR_OK)
        return rv;

    memcpy(pos->raw, buf, sizeof(pos->raw));
    pos->audio_status = buf[1];

    /* Q データ: [4] ADR/CTRL, [5] トラック, [6] インデックス, [7..9] トラック内の位置,
       [10] 0, [11..13] 絶対位置 (2 進の FAD、ビッグエンディアン)。
       実機で確認済み (2026-12-11): 例 "00 01 96 5d" = FAD 104029 (track 5 再生中)。
       再生開始の直後は前に読んだデータトラックの値が残っていることがある
       (CTRL=0x41, track 3) ので、再生中のトラックの範囲 (前後 2 秒の余裕) に
       入らない値は捨てる。 */
    uint32_t lo = (t->fad_start > 150) ? t->fad_start - 150 : 0;
    uint32_t hi = t->fad_end + 150;

    uint32_t fad = ((uint32_t)buf[11] << 16) | ((uint32_t)buf[12] << 8) | buf[13];
    if(fad >= lo && fad <= hi) {
        pos->fad = fad;
        pos->format = 'B';
    }
    return 0;
}

int disc_pause(void)  { return cdrom_cdda_pause(); }
int disc_resume(void) { return cdrom_cdda_resume(); }

/* 止めるだけで、ディスクの回転は止めない (cdrom_spin_down しない)。
   以前は spin down していて、CDDA のあとに ADX を鳴らすとビジュアライザーの動きが
   悪くなった (回転を止めたドライブで読むと遅いためと推測。未検証) */
int disc_stop(void) {
    return cdrom_cdda_pause();
}

const char *disc_type_name(int t) {
    switch(t) {
        case CD_CDDA:    return "Audio CD";
        case CD_CDROM:   return "CD-ROM";
        case CD_CDROM_XA:return "CD-ROM XA";
        case CD_CDI:     return "CD-i";
        case CD_GDROM:   return "GD-ROM";
        case CD_FAIL:    return "Fail";
        default:         return "Unknown";
    }
}
