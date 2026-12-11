/* isoscan.c - GD-ROM 高密度領域の ISO9660 を直接読んで ADX / AFS を探す */
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <dc/cdrom.h>
#include <arch/timer.h>

#include "isoscan.h"
#include "sdlog.h"
#include "sfd.h"

#define SECTOR_SIZE  2048
#define MAX_DEPTH    8
#define MAX_DIR_SECTORS 64   /* 1 ディレクトリあたり読む上限 (暴走防止) */

static uint8_t s_sec[SECTOR_SIZE] __attribute__((aligned(32)));
static uint8_t s_hdr[SECTOR_SIZE] __attribute__((aligned(32)));

static uint32_t le32(const uint8_t *p) {
    return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint32_t be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3];
}

/* FAD を 1 セクタ読む。ISO9660 の LBA は FAD = LBA + 150 */
static int read_fad(uint8_t *buf, uint32_t fad) {
    int rv = cdrom_read_sectors(buf, fad, 1);
    if(rv != ERR_OK)
        sdlog_printf("read_sectors(fad=%lu) failed: %d\n", (unsigned long)fad, rv);
    return rv;
}

/* ファイルシステムが入っているデータトラックの開始 FAD を返す */
static uint32_t find_fs_track(const disc_info_t *info) {
    int i;

    if(info->disc_type == CD_GDROM) {
        /* GD: 高密度領域の最初のデータトラック (通常 track 3) */
        for(i = 0; i < info->count; i++)
            if(info->tracks[i].high_density && !info->tracks[i].is_audio)
                return info->tracks[i].fad_start;
        return 0;
    }

    /* CD / CD-R: 最後のデータトラック (マルチセッション対応) */
    for(i = info->count - 1; i >= 0; i--)
        if(!info->tracks[i].is_audio)
            return info->tracks[i].fad_start;
    return 0;
}

/* 拡張子 (大文字小文字無視) の判定 */
static bool has_ext(const char *name, const char *ext) {
    size_t n = strlen(name), e = strlen(ext);
    if(n < e) return false;
    for(size_t i = 0; i < e; i++)
        if(toupper((unsigned char)name[n - e + i]) != ext[i])
            return false;
    return true;
}

/* AFS の中のエントリが ADX か: 0x80 0x00, ブロック 18 バイト, 4 bit, 1〜2ch
   (ISO9660 の .ADX より厳しく見る。拡張子がないので他のデータと区別するため) */
static bool is_adx_header(const uint8_t *h) {
    return h[0] == 0x80 && h[1] == 0x00 && h[5] == 18 && h[6] == 4 && h[7] >= 1 && h[7] <= 2;
}

/* SPSD: Naomi / 初期の Dreamcast のストリーム (AICA ADPCM)。形式は vgmstream の spsd.c による。
     0x00 "SPSD" / 0x04 版 (01 01 00 04 か 00 01 00 04)
     0x08 codec (0 = PCM16, 1 = PCM8, 3 = AICA ADPCM。対応は 3 だけ)
     0x09 flags (0x01 か 0x02 = ステレオ, 0x80 = ループあり)
     0x0A インターリーブ (LE16。0 = モノラル, 0x0D = 1ch 0x2000 バイトごとに交互, 0xFF = 前半 L 後半 R)
     0x0C データのバイト数 (LE) / 0x2A サンプルレート (LE16) / 0x2C ループ開始 (LE, +0x4000 サンプルして使う)
     0x40 から データ
   シェンムーの STREAM の AFS では codec 3, flags 0, インターリーブ 0 (モノラル) だった。
   サンプルレートの位置・ステレオ・ループは実機では未検証 (vgmstream のとおり) */
bool isoscan_spsd_info(const uint8_t *h, uint32_t entry_size, spsd_info_t *out) {
    uint32_t ver = be32(h + 4);
    if(memcmp(h, "SPSD", 4) != 0 || (ver != 0x01010004 && ver != 0x00010004))
        return false;

    uint8_t  codec = h[8];
    uint8_t  flags = h[9];
    uint32_t index = h[10] | (h[11] << 8);
    uint32_t dsize = le32(h + 12);
    uint32_t rate  = h[0x2a] | (h[0x2b] << 8);
    int      ch    = (flags & 0x03) ? 2 : 1;

    if(codec != 3 || rate < 4000 || rate > 48000)
        return false;
    if(dsize == 0 || dsize > entry_size || entry_size - dsize < SPSD_HEADER_SIZE)
        return false;
    /* モノラルは区切りなし。ステレオは 0x0D (1ch 0x2000 バイトごとの交互) と
       0xFF (前半 L 後半 R。交互の単位がデータの半分の 1 組と同じ) に対応。
       0xFF はシェンムー 4 枚目の /PASSPORT/SOUND/DDR22K.STR にあった。再生も実機確認済み (2026-12-11) */
    bool split = (ch == 2 && index == 0xff);
    if(!((ch == 1 && index == 0) || (ch == 2 && index == 0x0d) || (split && (dsize & 1) == 0)))
        return false;

    out->channels    = (uint8_t)ch;
    out->sample_rate = rate;
    out->data_size   = dsize;
    out->interleave  = ch == 2 ? (split ? dsize / 2 : 0x2000) : 0;
    out->total       = dsize * 2 / ch;
    out->loop        = (flags & 0x80) != 0;
    out->loop_start  = le32(h + 0x2c) + 0x4000;
    if(out->loop_start >= out->total)
        out->loop = false;
    return true;
}

/* WAV (RIFF): "RIFF" size "WAVE" のあとにチャンク { id 4, サイズ LE32, 中身 (偶数に詰める) } が並ぶ。
     fmt : 0x00 形式 (LE16) / 0x02 チャンネル数 / 0x04 レート (LE32) / 0x0E ビット数
     data: 音声データ (PCM はリトルエンディアン、8bit は符号なし)
   形式 0x20 (Yamaha ADPCM) は AICA と同じ方式で、下位 4 bit が先 (vgmstream の riff.c による)。
   ADPCM のステレオは並び方が分からないので未対応。どれも実機では未検証 */
bool isoscan_wav_info(const uint8_t *h, uint32_t hlen, uint32_t file_size, wav_info_t *out) {
    if(hlen < 12 || memcmp(h, "RIFF", 4) != 0 || memcmp(h + 8, "WAVE", 4) != 0)
        return false;

    bool have_fmt = false;
    uint32_t pos = 12;
    memset(out, 0, sizeof(*out));
    while(pos + 8 <= hlen) {
        const uint8_t *c = h + pos;
        uint32_t len = le32(c + 4);
        if(memcmp(c, "fmt ", 4) == 0 && len >= 16 && pos + 8 + 16 <= hlen) {
            out->format      = (uint16_t)(c[8] | (c[9] << 8));
            out->channels    = c[10];
            out->sample_rate = le32(c + 12);
            out->bits        = c[22];
            have_fmt = true;
        }
        else if(memcmp(c, "data", 4) == 0) {
            if(!have_fmt)
                return false;
            out->data_off  = pos + 8;
            out->data_size = len;
            break;
        }
        if(len > file_size)
            return false;
        pos += 8 + len + (len & 1);
    }
    if(out->data_off == 0 || out->data_off >= file_size)
        return false;
    if(out->data_size > file_size - out->data_off)
        out->data_size = file_size - out->data_off;

    if(out->sample_rate < 4000 || out->sample_rate > 48000 || out->channels < 1 || out->channels > 2)
        return false;
    if(out->format == 1 && out->bits == 16)
        out->total = out->data_size / (2u * out->channels);
    else if(out->format == 1 && out->bits == 8)
        out->total = out->data_size / out->channels;
    else if(out->format == 0x20 && out->bits == 4 && out->channels == 1)
        out->total = out->data_size * 2;
    else
        return false;
    return out->total > 0;
}

/* 16 バイトを "xx xx .. |asc|" の形にする (調査用ログ) */
static void hex16(const uint8_t *p, int n, char *hex, char *asc) {
    if(n > 16) n = 16;
    hex[0] = asc[0] = '\0';
    for(int k = 0; k < n; k++) {
        snprintf(hex + k * 3, 4, "%02x ", p[k]);
        asc[k] = (p[k] >= 0x20 && p[k] < 0x7f) ? (char)p[k] : '.';
    }
    asc[n] = '\0';
}

static uint8_t s_two[2 * SECTOR_SIZE] __attribute__((aligned(32)));

/* AFS の中の off バイト目から size バイトのエントリが再生できる形式 (ADX / SPSD) か。
   先頭 0x40 バイトを s_two に読む (2 セクタ)。ADX でも SPSD でもなければ先頭をログに出す */
static bool probe_afs_entry(const afile_t *afs, uint32_t i, uint32_t off, uint32_t size) {
    if(off < 8 || off >= afs->size || size < 32 || size > afs->size - off)
        return false;
    int rv = cdrom_read_sectors(s_two, afs->fad + off / SECTOR_SIZE, 2);
    if(rv != ERR_OK) {
        sdlog_printf("read_sectors(fad=%lu, n=2) failed: %d\n",
                     (unsigned long)(afs->fad + off / SECTOR_SIZE), rv);
        return false;
    }
    const uint8_t *e = s_two + off % SECTOR_SIZE;
    spsd_info_t sp;
    if(is_adx_header(e))
        return true;
    if(isoscan_spsd_info(e, size, &sp)) {
        sdlog_printf("  afs #%lu of %s: SPSD ch=%u rate=%lu data=%lu loop=%d(%lu) hdr+0x10: "
                     "%02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x\n",
                     (unsigned long)i, afs->path, sp.channels, (unsigned long)sp.sample_rate,
                     (unsigned long)sp.data_size, sp.loop, (unsigned long)sp.loop_start,
                     e[16], e[17], e[18], e[19], e[20], e[21], e[22], e[23],
                     e[24], e[25], e[26], e[27], e[28], e[29], e[30], e[31]);
        sdlog_printf("  afs #%lu SPSD hdr+0x20: %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x "
                     "%02x%02x%02x%02x  +0x30: %02x%02x%02x%02x %02x%02x%02x%02x\n",
                     (unsigned long)i, e[32], e[33], e[34], e[35], e[36], e[37], e[38], e[39],
                     e[40], e[41], e[42], e[43], e[44], e[45], e[46], e[47],
                     e[48], e[49], e[50], e[51], e[52], e[53], e[54], e[55]);
        return true;
    }

    char hex[16 * 3 + 1], asc[17];
    hex16(e, 16, hex, asc);
    sdlog_printf("  afs #%lu of %s: size=%lu %s|%s|\n", (unsigned long)i, afs->path,
                 (unsigned long)size, hex, asc);
    return false;
}

/* SFD: 先頭 SFD_PROBE_SECTORS セクタからストリーム 0xC0 (音声) の最初の中身を集め、
   ADX のヘッダならチャンネル数・レート・サンプル数を f に入れる */
#define SFD_PROBE_SECTORS 16
static uint8_t s_sfd[SFD_PROBE_SECTORS * SECTOR_SIZE] __attribute__((aligned(32)));

static void probe_sfd(afile_t *f) {
    uint32_t nsec = (f->size + SECTOR_SIZE - 1) / SECTOR_SIZE;
    if(nsec > SFD_PROBE_SECTORS)
        nsec = SFD_PROBE_SECTORS;
    if(nsec == 0)
        return;
    int rv = cdrom_read_sectors(s_sfd, f->fad, nsec);
    if(rv != ERR_OK) {
        sdlog_printf("sfd: read_sectors(fad=%lu, n=%lu) failed: %d\n",
                     (unsigned long)f->fad, (unsigned long)nsec, rv);
        return;
    }

    uint32_t len = nsec * SECTOR_SIZE, pos = 0;
    uint8_t  h[16];
    int      hn = 0, pkts = 0, apkts = 0, skips = 0;
    uint32_t first_audio = 0;
    while(hn < 16 && pkts < 256) {
        sfd_pkt_t p;
        sfd_result_t r = sfd_parse(s_sfd, len, pos, &p);
        if(r == SFD_MORE || r == SFD_END)
            break;
        if(r == SFD_SKIP)
            skips++;
        else {
            pkts++;
            if(p.id == SFD_AUDIO_ID && p.pay_len) {
                if(apkts++ == 0)
                    first_audio = pos;
                for(uint32_t k = 0; k < p.pay_len && hn < 16; k++)
                    h[hn++] = s_sfd[p.pay_off + k];
            }
        }
        pos = p.next;
    }

    if(hn >= 16 && is_adx_header(h)) {
        f->valid         = true;
        f->channels      = h[7];
        f->sample_rate   = be32(h + 8);
        f->total_samples = be32(h + 12);
    }
    char hex[16 * 3 + 1], asc[17];
    hex16(h, hn, hex, asc);
    sdlog_printf("  sfd %s: pkts=%d audio=%d (first at %lu) skips=%d head=%s|%s|\n",
                 f->path, pkts, apkts, (unsigned long)first_audio, skips, hex, asc);
}

/* WAV: 先頭セクタを読んでヘッダを解析する。再生できなければ先頭と形式をログに出す */
static void probe_wav(afile_t *f) {
    if(read_fad(s_hdr, f->fad) != ERR_OK)
        return;
    wav_info_t w;
    memset(&w, 0, sizeof(w));
    if(isoscan_wav_info(s_hdr, SECTOR_SIZE, f->size, &w)) {
        f->valid         = true;
        f->channels      = w.channels;
        f->sample_rate   = w.sample_rate;
        f->total_samples = w.total;
    }
    char hex[16 * 3 + 1], asc[17];
    hex16(s_hdr, 16, hex, asc);
    sdlog_printf("  wav %s: ok=%d fmt=0x%x ch=%u bits=%u rate=%lu data=%lu+%lu head=%s|%s|\n",
                 f->path, f->valid, w.format, w.channels, w.bits, (unsigned long)w.sample_rate,
                 (unsigned long)w.data_off, (unsigned long)w.data_size, hex, asc);
}

/* AIX: 再生はせず、ヘッダの中身をログに出すだけ (形式の確認用。最初の AIX_LOG_MAX 件)。
   形式は vgmstream の aix.c による (すべて BE):
     0x00 "AIXF" / 0x04 データ開始 - 8 / 0x08 0x01000014 / 0x0C 0x800 / 0x18 セグメント数 (u16)
     0x20 からセグメント表 { オフセット, サイズ, サンプル数, レート } x 数
     その後ろ 0x10 からレイヤー数 (u8)、+8 からレイヤー表 { レート, チャンネル数 ... } (8 バイトずつ)
     データは "AIXP" チャンク: +8 レイヤー番号, +9 レイヤー数, +0x0A 中身のサイズ (u16), +0x10 中身 */
#define AIX_LOG_MAX 8
static int s_aix_logged;

static uint16_t be16(const uint8_t *p) { return (uint16_t)((p[0] << 8) | p[1]); }

static void probe_aix(const char *path, uint32_t fad, uint32_t size) {
    if(s_aix_logged >= AIX_LOG_MAX)
        return;
    s_aix_logged++;

    int rv = cdrom_read_sectors(s_two, fad, 2);
    if(rv != ERR_OK) {
        sdlog_printf("aix: read_sectors(fad=%lu, n=2) failed: %d\n", (unsigned long)fad, rv);
        return;
    }
    const uint8_t *h = s_two;
    char hex[16 * 3 + 1], asc[17];
    hex16(h, 16, hex, asc);
    if(memcmp(h, "AIXF", 4) != 0) {
        sdlog_printf("aix %s: not AIXF %s|%s|\n", path, hex, asc);
        return;
    }

    uint32_t data_off = be32(h + 4) + 8;
    uint32_t nseg     = be16(h + 0x18);
    sdlog_printf("aix %s: size=%lu data=0x%lx v8=%08lx vc=%08lx seg=%lu\n", path,
                 (unsigned long)size, (unsigned long)data_off, (unsigned long)be32(h + 8),
                 (unsigned long)be32(h + 0x0c), (unsigned long)nseg);
    for(uint32_t s = 0; s < nseg && s < 8; s++) {
        const uint8_t *e = h + 0x20 + s * 0x10;
        sdlog_printf("aix   seg %lu: off=0x%lx size=%lu samples=%lu rate=%lu\n", (unsigned long)s,
                     (unsigned long)be32(e), (unsigned long)be32(e + 4),
                     (unsigned long)be32(e + 8), (unsigned long)be32(e + 12));
    }

    uint32_t sub = 0x20 + nseg * 0x10;
    if(nseg <= 120 && sub + 0x18 + 4 * 8 <= sizeof(s_two)) {
        uint32_t nl = h[sub + 0x10];
        sdlog_printf("aix   sub[0]=%u layers=%lu\n", h[sub], (unsigned long)nl);
        for(uint32_t l = 0; l < nl && l < 4; l++) {
            const uint8_t *e = h + sub + 0x18 + l * 8;
            sdlog_printf("aix   layer %lu: rate=%lu ch=%u %02x %02x %02x\n", (unsigned long)l,
                         (unsigned long)be32(e), e[4], e[5], e[6], e[7]);
        }
    }

    /* 最初の AIXP チャンクとその中身の先頭 (ADX のヘッダのはず) */
    if(data_off + 0x20 > size)
        return;
    rv = cdrom_read_sectors(s_two, fad + data_off / SECTOR_SIZE, 2);
    if(rv != ERR_OK) {
        sdlog_printf("aix: read_sectors(fad=%lu, n=2) failed: %d\n",
                     (unsigned long)(fad + data_off / SECTOR_SIZE), rv);
        return;
    }
    const uint8_t *p = s_two + data_off % SECTOR_SIZE;
    hex16(p, 16, hex, asc);
    sdlog_printf("aix   chunk: %s|%s| layer=%d/%u pay=%u\n", hex, asc, (int8_t)p[8], p[9],
                 be16(p + 10));
    hex16(p + 0x10, 16, hex, asc);
    sdlog_printf("aix   payload: %s|%s| adx=%d\n", hex, asc, is_adx_header(p + 0x10));
}

/* 見つけたファイルの先頭セクタを読んでヘッダを解析する */
static void probe_file(afile_t *f) {
    if(read_fad(s_hdr, f->fad) != ERR_OK)
        return;

    if(f->kind == AFILE_ADX) {
        /* ADX: 0x80 0x00 で始まり、+7 チャンネル数, +8 サンプルレート(BE), +12 総サンプル数(BE) */
        if(s_hdr[0] == 0x80 && s_hdr[1] == 0x00) {
            f->valid         = true;
            f->channels      = s_hdr[7];
            f->sample_rate   = be32(s_hdr + 8);
            f->total_samples = be32(s_hdr + 12);
        }
    }
    else {
        /* AFS: "AFS\0" で始まり、+4 エントリ数(LE) */
        if(memcmp(s_hdr, "AFS\0", 4) == 0) {
            f->valid       = true;
            f->afs_entries = le32(s_hdr + 4);

            /* 最初のエントリの先頭だけ読んで ADX / SPSD か調べる (AFS ごとに 2 セクタ)。
               中身は同じ種類のファイルでそろっていることが多い (実機の GD で、
               VOC_*.AFS は全部 ADX、シェンムーの STREAM はほぼ SPSD) ので、一覧での目安にする。
               シェンムーには最初のエントリだけ別のデータ ("AKIR" など) の AFS があるので、
               だめなら 2 件目も見る (2 件目に音声が入っているかは未検証) */
            uint32_t n   = f->afs_entries;
            uint32_t o0  = le32(s_hdr + 8),  s0 = le32(s_hdr + 12);
            uint32_t o1  = le32(s_hdr + 16), s1 = le32(s_hdr + 20);
            if(n > 0)
                f->afs_first_adx = probe_afs_entry(f, 0, o0, s0);
            if(n > 1 && !f->afs_first_adx)
                f->afs_first_adx = probe_afs_entry(f, 1, o1, s1);
        }
    }
}

/* .STR: シェンムーでは SPSD (AFS の中の .str は ADX のことも SPSD のこともある) なので、
   先頭を見て SPSD か ADX なら一覧に入れる。どちらでもなければ先頭をログに出して入れない。
   単独の .STR の SPSD は 4 枚目の /PASSPORT/SOUND/DDR22K.STR (ステレオ、前半 L 後半 R)。
   再生は未検証 */
static void probe_str(afile_t *f) {
    if(f->size < SPSD_HEADER_SIZE || read_fad(s_hdr, f->fad) != ERR_OK)
        return;

    spsd_info_t sp;
    if(isoscan_spsd_info(s_hdr, f->size, &sp)) {
        f->codec         = ACODEC_SPSD;
        f->valid         = true;
        f->channels      = sp.channels;
        f->sample_rate   = sp.sample_rate;
        f->total_samples = sp.total;
        sdlog_printf("  str %s: SPSD ch=%u rate=%lu data=%lu il=%lu loop=%d(%lu) flags=0x%02x index=0x%02x%02x\n",
                     f->path, sp.channels, (unsigned long)sp.sample_rate, (unsigned long)sp.data_size,
                     (unsigned long)sp.interleave, sp.loop, (unsigned long)sp.loop_start,
                     s_hdr[9], s_hdr[11], s_hdr[10]);
        return;
    }
    if(is_adx_header(s_hdr)) {
        f->codec         = ACODEC_ADX;
        f->valid         = true;
        f->channels      = s_hdr[7];
        f->sample_rate   = be32(s_hdr + 8);
        f->total_samples = be32(s_hdr + 12);
        sdlog_printf("  str %s: ADX\n", f->path);
        return;
    }

    char hex[16 * 3 + 1], asc[17];
    hex16(s_hdr, 16, hex, asc);
    sdlog_printf("  str %s: not audio %s|%s| (+0x20: %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x)\n",
                 f->path, hex, asc, s_hdr[0x20], s_hdr[0x21], s_hdr[0x22], s_hdr[0x23],
                 s_hdr[0x24], s_hdr[0x25], s_hdr[0x26], s_hdr[0x27],
                 s_hdr[0x28], s_hdr[0x29], s_hdr[0x2a], s_hdr[0x2b]);
}

/* ---- 拡張子ごとの集計 (調査用) --------------------------------------------
   ADX / AFS 以外にどんな形式が入っているかを知るため、全ファイルを拡張子ごとに数え、
   それぞれ最初のファイルの先頭 16 バイトをログに出す (形式の目印を見るため)。
   読むのは拡張子 1 種類につき 1 セクタだけ */
#define EXT_MAX 48
typedef struct {
    char     ext[8];           /* "SFD" など (大文字)。拡張子なしは "" */
    uint32_t count;
    uint32_t total_kb;
    char     first[MAX_PATH_LEN];
    uint32_t first_fad, first_size;
} ext_stat_t;
static ext_stat_t s_ext[EXT_MAX];
static int        s_ext_n, s_ext_over;

static void ext_note(const char *name, const char *path, uint32_t fad, uint32_t size) {
    const char *dot = strrchr(name, '.');
    char e[8];
    size_t k = 0;

    if(dot)
        for(dot++; *dot && k + 1 < sizeof(e); dot++)
            e[k++] = (char)toupper((unsigned char)*dot);
    e[k] = '\0';

    for(int i = 0; i < s_ext_n; i++) {
        if(strcmp(s_ext[i].ext, e) == 0) {
            s_ext[i].count++;
            s_ext[i].total_kb += (size + 1023) / 1024;
            return;
        }
    }
    if(s_ext_n >= EXT_MAX) {
        s_ext_over++;
        return;
    }
    ext_stat_t *x = &s_ext[s_ext_n++];
    snprintf(x->ext, sizeof(x->ext), "%s", e);
    x->count = 1;
    x->total_kb = (size + 1023) / 1024;
    snprintf(x->first, sizeof(x->first), "%s", path);
    x->first_fad = fad;
    x->first_size = size;
}

static void ext_log(void) {
    sdlog_printf("ext: %d kind(s)%s\n", s_ext_n, s_ext_over ? " (more not counted)" : "");
    for(int i = 0; i < s_ext_n; i++) {
        ext_stat_t *x = &s_ext[i];
        char hex[16 * 3 + 1], asc[17];

        hex[0] = asc[0] = '\0';
        if(x->first_size > 0 && read_fad(s_hdr, x->first_fad) == ERR_OK) {
            for(int k = 0; k < 16; k++) {
                uint8_t c = s_hdr[k];
                snprintf(hex + k * 3, 4, "%02x ", c);
                asc[k] = (c >= 0x20 && c < 0x7f) ? (char)c : '.';
            }
            asc[16] = '\0';
        }
        sdlog_printf("ext: .%-4s x%-4lu %7lu KB  e.g. %s (%lu B) %s|%s|\n",
                     x->ext[0] ? x->ext : "-", (unsigned long)x->count,
                     (unsigned long)x->total_kb, x->first, (unsigned long)x->first_size,
                     hex, asc);
    }
}

static void walk_dir(uint32_t extent_lba, uint32_t size, const char *path,
                     int depth, afile_list_t *list) {
    uint32_t nsec = (size + SECTOR_SIZE - 1) / SECTOR_SIZE;
    char child[MAX_PATH_LEN];

    if(depth > MAX_DEPTH)
        return;
    if(nsec > MAX_DIR_SECTORS)
        nsec = MAX_DIR_SECTORS;

    for(uint32_t s = 0; s < nsec; s++) {
        /* 再帰呼び出しで s_sec が上書きされるので、セクタごとにローカルへコピー */
        uint8_t buf[SECTOR_SIZE];
        uint32_t off = 0;

        if(read_fad(s_sec, extent_lba + 150 + s) != ERR_OK)
            return;
        memcpy(buf, s_sec, SECTOR_SIZE);

        while(off < SECTOR_SIZE) {
            const uint8_t *r = buf + off;
            uint8_t  len = r[0];
            uint32_t ext, fsize;
            uint8_t  flags, nlen;
            char     name[64];

            if(len == 0)          /* このセクタの残りは空き */
                break;
            if(off + len > SECTOR_SIZE || len < 34)
                break;

            ext   = le32(r + 2);
            fsize = le32(r + 10);
            flags = r[25];
            nlen  = r[32];
            off  += len;

            /* "." と ".." を飛ばす */
            if(nlen == 1 && (r[33] == 0 || r[33] == 1))
                continue;

            if(nlen >= sizeof(name)) nlen = sizeof(name) - 1;
            memcpy(name, r + 33, nlen);
            name[nlen] = '\0';
            char *semi = strchr(name, ';');      /* ";1" を除去 */
            if(semi) *semi = '\0';

            snprintf(child, sizeof(child), "%s/%s", path, name);

            if(flags & 0x02) {
                walk_dir(ext, fsize, child, depth + 1, list);
                continue;
            }

            ext_note(name, child, ext + 150, fsize);

            /* ルートの 0GDTEX.PVR: ディスクのラベル画像 (一覧には入れない) */
            if(depth == 0 && strcasecmp(name, "0GDTEX.PVR") == 0) {
                list->gdtex_fad  = ext + 150;
                list->gdtex_size = fsize;
                sdlog_printf("  PVR %s fad=%lu size=%lu\n", child,
                             (unsigned long)list->gdtex_fad, (unsigned long)fsize);
                continue;
            }

            if(has_ext(name, ".AIX")) {     /* ログだけ (一覧には入れない) */
                probe_aix(child, ext + 150, fsize);
                continue;
            }

            if(list->count >= MAX_AUDIO_FILES)
                continue;

            afile_kind_t kind;
            bool sfd = false, wav = false, str = false;
            if(has_ext(name, ".ADX"))      kind = AFILE_ADX;
            else if(has_ext(name, ".AFS")) kind = AFILE_AFS;
            else if(has_ext(name, ".SFD")) { kind = AFILE_ADX; sfd = true; }
            else if(has_ext(name, ".WAV")) { kind = AFILE_ADX; wav = true; }
            else if(has_ext(name, ".STR")) { kind = AFILE_ADX; str = true; }
            else continue;

            afile_t *f = &list->files[list->count++];
            memset(f, 0, sizeof(*f));
            f->kind = kind;
            f->fad  = ext + 150;
            f->size = fsize;
            snprintf(f->path, sizeof(f->path), "%s", child);
            if(str) {
                probe_str(f);
                if(!f->valid) {
                    list->count--;
                    continue;
                }
            }
            else if(sfd || wav) {
                /* ムービー・WAV は ADX の一覧に入れる。再生できる音声がなければ入れない */
                f->codec = sfd ? ACODEC_SFD : ACODEC_WAV;
                if(sfd)
                    probe_sfd(f);
                else
                    probe_wav(f);
                if(!f->valid) {
                    list->count--;
                    continue;
                }
            }
            else
                probe_file(f);

            sdlog_printf("  %s %s fad=%lu size=%lu valid=%d ch=%u rate=%lu samples=%lu afs=%lu first_adx=%d\n",
                         sfd ? "SFD" : wav ? "WAV" : str ? "STR" : kind == AFILE_ADX ? "ADX" : "AFS", f->path,
                         (unsigned long)f->fad, (unsigned long)f->size, f->valid,
                         f->channels, (unsigned long)f->sample_rate,
                         (unsigned long)f->total_samples, (unsigned long)f->afs_entries,
                         f->afs_first_adx);
        }
    }
}

/* ---- AFS の中身 ----------------------------------------------------------

   AFS の形式:
     0x00 "AFS\0" / 0x04 エントリ数 n (LE)
     0x08 から n 個の { オフセット (LE, AFS 先頭から), サイズ (LE) }
     ファイル名テーブルの位置 { オフセット, サイズ } は表の直後 (0x08 + 8n)。
     そこが 0 のときは最初のエントリの直前 (最初のオフセット - 8) にあることがある。
     ファイル名テーブルは 1 件 48 バイト: 名前 32 バイト + 日時 (u16 x 6) + サイズ (u32)。
   ファイル名テーブルの位置: 実機の GD 1 枚では全部「最初のエントリの直前」にあった。
   「表の直後」の場合は未検証。 */

#define AFS_MAX_ENTRIES 4096
#define AFS_TBL_BYTES   (8 + 8 * AFS_MAX_ENTRIES + 8)
#define AFS_TBL_SECTORS ((AFS_TBL_BYTES + SECTOR_SIZE - 1) / SECTOR_SIZE)
#define AFS_NAME_LEN    32
#define AFS_NAME_REC    48

static uint8_t  s_tbl[AFS_TBL_SECTORS * SECTOR_SIZE] __attribute__((aligned(32)));
static uint8_t  s_names[2 * SECTOR_SIZE]             __attribute__((aligned(32)));
static uint32_t s_names_sec;     /* s_names に入っている先頭セクタ (AFS 内), 0xffffffff = なし */

/* AFS 内の sec 番目のセクタから 2 セクタを buf に読む */
static int read_afs_2(const afile_t *afs, uint8_t *buf, uint32_t sec) {
    int rv = cdrom_read_sectors(buf, afs->fad + sec, 2);
    if(rv != ERR_OK)
        sdlog_printf("afs: read_sectors(fad=%lu, n=2) failed: %d\n",
                     (unsigned long)(afs->fad + sec), rv);
    return rv;
}

/* ファイル名テーブルの i 番目のレコード (48 バイト) を指すポインタ。読めなければ NULL */
static const uint8_t *afs_name_rec(const afile_t *afs, uint32_t name_off, uint32_t i) {
    uint32_t pos = name_off + i * AFS_NAME_REC;
    uint32_t sec = pos / SECTOR_SIZE;

    if(sec != s_names_sec) {
        if(read_afs_2(afs, s_names, sec) != ERR_OK) {
            s_names_sec = 0xffffffff;
            return NULL;
        }
        s_names_sec = sec;
    }
    return s_names + (pos - sec * SECTOR_SIZE);
}

/* ファイル名テーブルのレコードを 16 進でログに出す (名前の形式の調査用) */
static void log_name_rec(const afile_t *afs, uint32_t name_off, uint32_t i) {
    const uint8_t *p = afs_name_rec(afs, name_off, i);
    char hex[AFS_NAME_REC * 2 + 1];

    if(!p) return;
    for(int k = 0; k < AFS_NAME_REC; k++)
        snprintf(hex + k * 2, 3, "%02x", p[k]);
    sdlog_printf("afs:   name #%lu at %lu: %s\n", (unsigned long)i,
                 (unsigned long)(name_off + i * AFS_NAME_REC), hex);
}

/* ファイル名テーブルの i 番目の名前を out に入れる。読めない・空なら false */
static bool afs_entry_name(const afile_t *afs, uint32_t name_off, uint32_t i,
                           char *out, size_t n) {
    const uint8_t *p = afs_name_rec(afs, name_off, i);
    if(!p)
        return false;

    size_t k = 0;
    for(; k < AFS_NAME_LEN && k + 1 < n && p[k]; k++) {
        if(p[k] < 0x20 || p[k] > 0x7e)   /* 表示できない文字があれば名前なしとする */
            return false;
        out[k] = (char)p[k];
    }
    out[k] = '\0';
    return k > 0;
}

/* a[lo..hi) を逆順にする (挿入のための回転に使う) */
static void reverse_files(afile_t *a, int lo, int hi) {
    afile_t tmp;
    for(hi--; lo < hi; lo++, hi--) {
        tmp = a[lo]; a[lo] = a[hi]; a[hi] = tmp;
    }
}

int isoscan_expand_afs(afile_list_t *list, int index) {
    if(index < 0 || index >= list->count)
        return -1;

    afile_t *afs = &list->files[index];
    if(afs->kind != AFILE_AFS || !afs->valid || afs->depth != 0)
        return -1;
    if(afs->expanded)
        return 0;

    uint64_t t0 = timer_ms_gettime64();

    /* エントリ表を読む (最初のセクタでエントリ数を確かめてから残りを読む) */
    if(read_fad(s_tbl, afs->fad) != ERR_OK)
        return -2;
    if(memcmp(s_tbl, "AFS\0", 4) != 0) {
        sdlog_printf("afs: %s: bad magic\n", afs->path);
        return -3;
    }

    uint32_t n_all = le32(s_tbl + 4);
    uint32_t n = n_all > AFS_MAX_ENTRIES ? AFS_MAX_ENTRIES : n_all;
    uint32_t tbl_bytes = 8 + 8 * n + 8;
    uint32_t tbl_secs  = (tbl_bytes + SECTOR_SIZE - 1) / SECTOR_SIZE;
    if(tbl_secs > 1) {
        int rv = cdrom_read_sectors(s_tbl + SECTOR_SIZE, afs->fad + 1, tbl_secs - 1);
        if(rv != ERR_OK) {
            sdlog_printf("afs: table read (fad=%lu, n=%lu) failed: %d\n",
                         (unsigned long)(afs->fad + 1), (unsigned long)(tbl_secs - 1), rv);
            return -2;
        }
    }

    /* ファイル名テーブルを探す */
    uint32_t first_off = 0xffffffff;
    for(uint32_t i = 0; i < n; i++) {
        uint32_t off = le32(s_tbl + 8 + 8 * i);
        if(off && off < first_off)
            first_off = off;
    }

    uint32_t name_off = 0, name_size = 0;
    const char *name_where = "none";
    if(n == n_all) {
        name_off  = le32(s_tbl + 8 + 8 * n);
        name_size = le32(s_tbl + 8 + 8 * n + 4);
        name_where = "after table";
        if(name_off == 0 && first_off != 0xffffffff && first_off >= 8) {
            uint32_t p = first_off - 8;
            if(p + 8 <= tbl_secs * SECTOR_SIZE) {
                name_off  = le32(s_tbl + p);
                name_size = le32(s_tbl + p + 4);
            }
            else if(read_afs_2(afs, s_two, p / SECTOR_SIZE) == ERR_OK) {
                name_off  = le32(s_two + p % SECTOR_SIZE);
                name_size = le32(s_two + p % SECTOR_SIZE + 4);
            }
            name_where = "before first entry";
        }
        if(name_off == 0 || name_off + n * AFS_NAME_REC > afs->size ||
           name_size < n * AFS_NAME_REC) {
            name_off = 0;
            name_where = "none";
        }
    }
    sdlog_printf("afs: expand %s entries=%lu (used %lu) first_off=%lu names=%s off=%lu size=%lu\n",
                 afs->path, (unsigned long)n_all, (unsigned long)n,
                 (unsigned long)first_off, name_where,
                 (unsigned long)name_off, (unsigned long)name_size);

    /* 各エントリの先頭を読んで ADX か調べ、見つかったものをリストの末尾に足す */
    int old_count = list->count;
    int added = 0, other = 0, bad = 0, logged = 0;
    bool full = false;
    s_names_sec = 0xffffffff;

    for(uint32_t i = 0; i < n; i++) {
        uint32_t off = le32(s_tbl + 8 + 8 * i);
        uint32_t sz  = le32(s_tbl + 8 + 8 * i + 4);

        if(sz < 32 || off < 8 || off > afs->size || sz > afs->size - off) {
            bad++;
            continue;
        }

        uint32_t sec = off / SECTOR_SIZE;
        uint32_t bo  = off % SECTOR_SIZE;
        int rv = (bo > SECTOR_SIZE - SPSD_HEADER_SIZE) ? read_afs_2(afs, s_two, sec)
                                                       : read_fad(s_two, afs->fad + sec);
        if(rv != ERR_OK) {
            bad++;
            continue;
        }

        /* 名前テーブルの確認用に最初の 1 件をログに出す。実機の GD 1 枚では
           名前 32 バイト + 日時 12 バイト + サイズ 4 バイト (エントリのサイズと一致) で、
           名前はほとんどが空 (全部 0) だった */
        if(name_off && i == 0)
            log_name_rec(afs, name_off, i);

        const uint8_t *h = s_two + bo;
        spsd_info_t sp;
        bool is_adx  = is_adx_header(h);
        bool is_spsd = !is_adx && isoscan_spsd_info(h, sz, &sp);
        if(!is_adx && !is_spsd) {
            other++;
            if(logged < 3) {
                sdlog_printf("afs:   #%lu off=%lu size=%lu not audio (%02x %02x %02x %02x)\n",
                             (unsigned long)i, (unsigned long)off, (unsigned long)sz,
                             h[0], h[1], h[2], h[3]);
                logged++;
            }
            continue;
        }

        if(list->count >= MAX_AUDIO_FILES) {
            full = true;
            break;
        }

        afile_t *f = &list->files[list->count++];
        memset(f, 0, sizeof(*f));
        f->kind          = AFILE_ADX;
        f->fad           = afs->fad + sec;
        f->byte_off      = (uint16_t)bo;
        f->size          = sz;
        f->valid         = true;
        if(is_spsd) {
            f->codec         = ACODEC_SPSD;
            f->channels      = sp.channels;
            f->sample_rate   = sp.sample_rate;
            f->total_samples = sp.total;
        }
        else {
            f->codec         = ACODEC_ADX;
            f->channels      = h[7];
            f->sample_rate   = be32(h + 8);
            f->total_samples = be32(h + 12);
        }
        f->depth         = 1;
        f->afs_entry_no  = (uint16_t)i;

        char name[AFS_NAME_LEN + 1];
        if(name_off && afs_entry_name(afs, name_off, i, name, sizeof(name)))
            snprintf(f->path, sizeof(f->path), "%s/#%03lu %s", afs->path, (unsigned long)i, name);
        else
            snprintf(f->path, sizeof(f->path), "%s/#%03lu", afs->path, (unsigned long)i);

        added++;
        sdlog_printf("afs:   #%lu %s off=%lu size=%lu fad=%lu+%lu ch=%u rate=%lu samples=%lu %s\n",
                     (unsigned long)i, is_spsd ? "SPSD" : "ADX", (unsigned long)off, (unsigned long)sz,
                     (unsigned long)f->fad, (unsigned long)bo, f->channels,
                     (unsigned long)f->sample_rate, (unsigned long)f->total_samples, f->path);
    }

    /* 末尾に足した分を AFS の行の直後へ回転で移す: [index+1, old) [old, new) → [old, new) [index+1, old) */
    afs = &list->files[index];
    reverse_files(list->files, index + 1, old_count);
    reverse_files(list->files, old_count, list->count);
    reverse_files(list->files, index + 1, list->count);

    afs->expanded    = true;
    afs->afs_checked = true;
    afs->afs_adx     = (uint16_t)added;

    sdlog_printf("afs: %s: %d audio, %d other, %d bad%s (%lu ms)\n",
                 afs->path, added, other, bad, full ? ", list full" : "",
                 (unsigned long)(timer_ms_gettime64() - t0));
    return added;
}

int isoscan_collapse_afs(afile_list_t *list, int index) {
    if(index < 0 || index >= list->count)
        return 0;

    afile_t *afs = &list->files[index];
    if(afs->kind != AFILE_AFS || !afs->expanded)
        return 0;

    int k = 0;
    while(index + 1 + k < list->count && list->files[index + 1 + k].depth == 1)
        k++;

    memmove(&list->files[index + 1], &list->files[index + 1 + k],
            (size_t)(list->count - index - 1 - k) * sizeof(afile_t));
    list->count -= k;
    afs->expanded = false;
    return k;
}

int isoscan_find_audio_files(const disc_info_t *info, afile_list_t *list) {
    uint32_t base;

    list->count = 0;
    list->fs_base = list->gdtex_fad = list->gdtex_size = 0;

    base = find_fs_track(info);
    if(base == 0) {
        sdlog_printf("isoscan: no data track\n");
        return -1;
    }

    list->fs_base = base;

    /* Primary Volume Descriptor はデータトラック先頭 + 16 セクタ */
    if(read_fad(s_sec, base + 16) != ERR_OK)
        return -1;

    if(s_sec[0] != 1 || memcmp(s_sec + 1, "CD001", 5) != 0) {
        sdlog_printf("isoscan: PVD not found at fad %lu\n", (unsigned long)(base + 16));
        return -1;
    }

    /* ルートディレクトリレコードは PVD の +156。
       GD-ROM の ISO はディスク先頭からの絶対 LBA で書かれている。 */
    uint32_t root_lba  = le32(s_sec + 156 + 2);
    uint32_t root_size = le32(s_sec + 156 + 10);
    sdlog_printf("isoscan: PVD ok, root lba=%lu size=%lu\n",
                 (unsigned long)root_lba, (unsigned long)root_size);

    s_ext_n = s_ext_over = 0;
    s_aix_logged = 0;
    walk_dir(root_lba, root_size, "", 0, list);
    sdlog_printf("isoscan: %d file(s) found\n", list->count);
    ext_log();
    return list->count;
}
