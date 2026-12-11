/* adx.c - GD-ROM 上の CRI ADX を読みながらデコードして snd_stream で鳴らす

   データの流れ:
     GD-ROM --(cdrom_read_sectors, 16 セクタずつ)--> s_cbuf (圧縮データ 128KB)
            --(stream_cb でデコード)--> s_out (16bit PCM, LRLR) --> snd_stream (AICA)

   ADX の形式 (標準 type 3):
     ヘッダ  0x00 0x8000 / 0x02 著作権表示のオフセット (データ開始 = これ + 4)
             0x04 encoding type / 0x05 ブロックサイズ (18) / 0x06 ビット数 (4)
             0x07 チャンネル数 / 0x08 サンプルレート / 0x0C 総サンプル数
             0x10 ハイパス周波数 / 0x12 バージョン (3 or 4) / 0x13 フラグ (暗号化)
             ループ: v3 は 0x18 有効, 0x1C 開始サンプル, 0x24 終了サンプル
                     v4 は 0x24 有効, 0x28 開始サンプル, 0x30 終了サンプル
     データ  1 フレーム = チャンネルごとに 18 バイト (2 バイトのスケール + 32 サンプル x 4bit)。
             フレーム内はチャンネル順に並ぶ (L の 18 バイト, R の 18 バイト)。
     デコード  s = nibble * scale + ((coef1 * hist1 + coef2 * hist2) >> 12)
             係数はハイパス周波数とサンプルレートから求める。

   読み込みは専用のスレッド (reader_thread) で行う。メインループで読むと、読み込みが遅いとき
   (CDDA の再生中に ADX に切り替えた直後など) に画面の更新が止まり、ビジュアライザーが
   カクついたため。圧縮データバッファ (a.cb_*) は s_lock で守る。コールバック (メインスレッドの
   snd_stream_poll から呼ばれる) で足りないときだけ、その場で読む。

   SPSD (AICA ADPCM。シェンムーの STREAM の AFS の中身) も同じ流れで鳴らす。
     データ  4bit、1 バイトに 2 サンプル (下位ニブルが先)。モノラルは続けて並ぶ。
             ステレオは 1ch 0x2000 バイトずつ L, R と交互に並ぶ (未検証)。
             インデックス 0xFF はデータの前半が L、後半が R (シェンムーの .STR。実機確認済み 2026-12-11)。
             この形は L と R が離れているので、ファイル全体を RAM に読んで鳴らす (s_ram)。
     デコード  hist = hist * 254 / 256; delta = ((code & 7) * 2 + 1) * step / 8 (code & 8 で負);
             s = hist + delta; step = step * 表[code] / 256 (0x7f〜0x6000)。vgmstream の
             yamaha_decoder.c による。32 サンプルずつ ADX と同じ「フレーム」として扱う。

   SFD (Sofdec ムービー) は、圧縮データバッファにファイルを読むところまでは同じで、そこから
   ストリーム 0xC0 (音声) のパケットの中身だけを s_afifo に移し、それを ADX として
   デコードする (sfd_fill)。映像のパケットは捨てる。位置からファイルの場所が決まらないので、
   早送り・早戻しとループはしない。

   snd_stream のコールバックに渡される要求量は「バイト数 (全チャンネル分)」
   (KOS 2.3 の snd_stream.c の snd_stream_fill で確認。ヘッダのコメントは samples と書いている)。 */
#include <math.h>
#include <malloc.h>
#include <stdlib.h>
#include <string.h>
#include <dc/cdrom.h>
#include <dc/spu.h>
#include <dc/sound/stream.h>
#include <arch/timer.h>
#include <kos/thread.h>
#include <kos/mutex.h>

#include "adx.h"
#include "vis.h"
#include "sdlog.h"
#include "sfd.h"

#define SECTOR_SIZE     2048
#define CBUF_SECTORS    64                          /* 圧縮データバッファ 128KB (ステレオで約 2.6 秒分) */
#define CBUF_SIZE       (CBUF_SECTORS * SECTOR_SIZE)
#define READ_SECTORS    16                          /* 1 回に読むセクタ数 (32KB) */
#define STREAM_BUF      SND_STREAM_BUFFER_MAX       /* AICA 側のバッファ (1 チャンネルあたりバイト数, 64KB = 約 0.74 秒) */
#define OUT_BUF_BYTES   (STREAM_BUF * 2)            /* コールバック 1 回で要求される最大量 (ステレオ) */
#define FRAME_SAMPLES   32
#define BLOCK_BYTES     18

static uint8_t s_cbuf[CBUF_SIZE]          __attribute__((aligned(32)));
#define AFIFO_SIZE      (64 * 1024 + 4096)          /* SFD の音声 (パケット 1 つは最大 64KB) */
static uint8_t s_afifo[AFIFO_SIZE];
static int16_t s_out[OUT_BUF_BYTES / 2]   __attribute__((aligned(32)));

static snd_stream_hnd_t s_hnd = SND_STREAM_INVALID;

/* ビジュアライザー用: 出したサンプル (モノラルにまとめたもの) を out_pos の番号で覚えておく。
   AICA 側のバッファ (最大 32768 サンプル) より先までデコードしているので、それより大きくする */
#define VIS_RING      65536
#define VIS_RING_MASK (VIS_RING - 1)
static int16_t s_ring[VIS_RING];

/* 読み込みスレッド。snd_stream_start がコールバックを呼ぶことがあるので再帰ロックにする */
static mutex_t   s_lock = RECURSIVE_MUTEX_INITIALIZER;
static kthread_t *s_reader;
static volatile bool s_reading;             /* スレッドが cdrom_read_sectors の最中 */
static uint8_t   s_rbuf[READ_SECTORS * SECTOR_SIZE] __attribute__((aligned(32)));
static int       s_rd_err;                  /* スレッドで起きた読み込みエラー (ログはメインで出す) */

typedef struct {
    bool     active;        /* adx_play 済みで adx_stop されていない */
    uint8_t  codec;         /* acodec_t */
    uint32_t sp_dsize;      /* SPSD: 音声データのバイト数 */
    uint32_t sp_il;         /* SPSD: ステレオの交互の単位 (1ch あたりのバイト数) */
    uint32_t af_len, af_pos;/* SFD: s_afifo の中身 [af_pos, af_len) */
    bool     sfd_eof;       /* SFD: ファイルの終わりまで分解した */
    uint32_t sfd_pkts, sfd_apkts, sfd_skips;  /* SFD: 分解したパケット数 (ログ用) */
    uint8_t  wav_bits;      /* WAV: 16 / 8 (PCM) か 4 (Yamaha ADPCM) */
    bool     paused;

    /* ファイル */
    uint32_t fad;           /* ファイル先頭の FAD */
    uint32_t size;          /* ファイルのバイト数 */
    uint32_t data_off;      /* 音声データの開始オフセット */
    int      ch;
    uint32_t rate;
    uint32_t total;         /* 総サンプル数 (1 チャンネルあたり) */
    int      coef1, coef2;
    bool     loop;
    uint32_t loop_start, loop_end;

    /* 圧縮データバッファ: s_cbuf にファイルの [cb_file_off, cb_file_off + cb_len) が入っている */
    uint32_t cb_file_off;   /* セクタ境界 */
    uint32_t cb_len;        /* セクタの倍数 */
    uint32_t cb_pos;        /* 次に読むバイトの s_cbuf 内の位置 */

    /* デコーダ */
    int16_t  frame[2][FRAME_SAMPLES];
    int      frame_pos;     /* frame[] の次に出すサンプル (FRAME_SAMPLES ならフレームを読む) */
    uint32_t frame_idx;     /* 次にデコードするフレーム番号 */
    int      hist1[2], hist2[2];  /* SPSD では hist1 = 前のサンプル, hist2 = step */
    bool     loop_hist_saved;
    int      loop_hist1[2], loop_hist2[2];
    uint32_t smp;           /* ファイル内で次に出すサンプル番号 */
    uint32_t out_pos;       /* ループを含めて出したサンプル数 */
    uint32_t end_pos;       /* ここまで出したら終わり (ループを含む) */
    uint32_t fade_len;      /* 終わりのフェードアウトのサンプル数 (0 = なし) */
    int      repeats_left;  /* 残りのループ回数 */

    bool     ended;         /* デコードが終わった (以降は無音を渡す) */
    uint32_t tail;          /* 終わってから渡した無音のサンプル数 */
    bool     io_error;
} adx_t;

static adx_t a;

/* SPSD の「前半 L 後半 R」のステレオは L と R が離れていて s_cbuf に両方入らないので、
   ファイル全体を RAM に読んでおいてそこからデコードする (s_ram)。大きすぎるものは鳴らさない。
   s_ram があるあいだ圧縮データバッファ (s_cbuf) は使わない */
#define RAM_MAX_BYTES   (4 * 1024 * 1024)
static uint8_t  *s_ram;

static void ram_free(void) {
    free(s_ram);
    s_ram = NULL;
}

/* ファイル全体 (a.size バイト) を s_ram に読む。読めなければ false */
static bool ram_load(void) {
    uint32_t nsec = (a.size + SECTOR_SIZE - 1) / SECTOR_SIZE;
    if((uint64_t)nsec * SECTOR_SIZE > RAM_MAX_BYTES) {
        sdlog_printf("adx: file too big for RAM load (%lu bytes)\n", (unsigned long)a.size);
        return false;
    }
    s_ram = memalign(32, nsec * SECTOR_SIZE);
    if(!s_ram) {
        sdlog_printf("adx: RAM load: memalign(%lu) failed\n", (unsigned long)(nsec * SECTOR_SIZE));
        return false;
    }
    uint64_t t0 = timer_ms_gettime64();
    for(uint32_t s = 0; s < nsec; s += READ_SECTORS) {
        uint32_t n = nsec - s < READ_SECTORS ? nsec - s : READ_SECTORS;
        int rv = cdrom_read_sectors(s_ram + s * SECTOR_SIZE, a.fad + s, n);
        if(rv != ERR_OK) {
            sdlog_printf("adx: RAM load: read_sectors(fad=%lu, n=%lu) failed: %d\n",
                         (unsigned long)(a.fad + s), (unsigned long)n, rv);
            ram_free();
            return false;
        }
    }
    sdlog_printf("adx: RAM load %lu sectors (%lu ms)\n", (unsigned long)nsec,
                 (unsigned long)(timer_ms_gettime64() - t0));
    return true;
}

static uint16_t be16(const uint8_t *p) { return (uint16_t)((p[0] << 8) | p[1]); }
static uint32_t be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

/* ---- 圧縮データバッファ ------------------------------------------------ */

/* もう使わない先頭のセクタを捨てて詰める (s_lock を持って呼ぶ) */
static void cb_compact(void) {
    if(a.cb_pos >= SECTOR_SIZE && a.cb_pos <= a.cb_len) {
        uint32_t drop = a.cb_pos & ~(uint32_t)(SECTOR_SIZE - 1);
        memmove(s_cbuf, s_cbuf + drop, a.cb_len - drop);
        a.cb_len      -= drop;
        a.cb_pos      -= drop;
        a.cb_file_off += drop;
    }
}

/* 次に読むセクタ (ファイル内) とセクタ数。もう読むものがなければ false */
static bool cb_plan(uint32_t *next_sector, uint32_t *nsec) {
    uint32_t file_sectors = (a.size + SECTOR_SIZE - 1) / SECTOR_SIZE;

    *nsec = (CBUF_SIZE - a.cb_len) / SECTOR_SIZE;
    if(*nsec > READ_SECTORS)
        *nsec = READ_SECTORS;

    *next_sector = (a.cb_file_off + a.cb_len) / SECTOR_SIZE;
    if(s_ram || *next_sector >= file_sectors || *nsec == 0)   /* RAM から鳴らすときは読まない */
        return false;
    if(*nsec > file_sectors - *next_sector)
        *nsec = file_sectors - *next_sector;
    return true;
}

/* 次の READ_SECTORS セクタ (以下) をバッファの後ろにその場で読み足す (s_lock を持って呼ぶ)。
   読めなければ false */
static bool cb_read_more(void) {
    uint32_t next_sector, nsec;
    int rv;

    cb_compact();
    if(!cb_plan(&next_sector, &nsec))
        return false;

    rv = cdrom_read_sectors(s_cbuf + a.cb_len, a.fad + next_sector, nsec);
    if(rv != ERR_OK) {
        sdlog_printf("adx: read_sectors(fad=%lu, n=%lu) failed: %d\n",
                     (unsigned long)(a.fad + next_sector), (unsigned long)nsec, rv);
        a.io_error = true;
        return false;
    }

    a.cb_len += nsec * SECTOR_SIZE;
    return true;
}

/* 現在位置から n バイトがバッファにある状態にする */
static bool cb_ensure(uint32_t n) {
    while(a.cb_len < a.cb_pos + n) {
        if(!cb_read_more())
            return false;
    }
    return true;
}

/* ファイル内のオフセット file_off に移動する (バッファになければ捨てて読み直す) */
static void cb_seek(uint32_t file_off) {
    if(file_off >= a.cb_file_off && file_off < a.cb_file_off + a.cb_len) {
        a.cb_pos = file_off - a.cb_file_off;
    }
    else {
        a.cb_file_off = file_off & ~(uint32_t)(SECTOR_SIZE - 1);
        a.cb_len      = 0;
        a.cb_pos      = file_off - a.cb_file_off;
    }
}

/* ---- SFD の分解 -------------------------------------------------------- */

/* s_afifo に need バイト以上たまるまで、圧縮データバッファのパケットを分解する (s_lock を持って呼ぶ) */
static bool sfd_fill(uint32_t need) {
    if(need > AFIFO_SIZE)
        return false;
    while(a.af_len - a.af_pos < need) {
        if(a.sfd_eof)
            return false;

        sfd_pkt_t p;
        sfd_result_t r = sfd_parse(s_cbuf, a.cb_len, a.cb_pos, &p);
        if(r == SFD_MORE) {
            if(!cb_read_more()) {           /* ファイルの終わり (か読み込みエラー) */
                a.sfd_eof = true;
                return false;
            }
            continue;
        }
        if(r == SFD_END) {
            a.sfd_eof = true;
            return false;
        }
        if(r == SFD_SKIP)
            a.sfd_skips++;
        else {
            a.sfd_pkts++;
            if(p.id == SFD_AUDIO_ID && p.pay_len) {
                /* 使い終わった分を詰めてから足す */
                if(a.af_pos) {
                    memmove(s_afifo, s_afifo + a.af_pos, a.af_len - a.af_pos);
                    a.af_len -= a.af_pos;
                    a.af_pos  = 0;
                }
                if(p.pay_len > AFIFO_SIZE - a.af_len) {
                    sdlog_printf("sfd: audio packet too big (%lu)\n", (unsigned long)p.pay_len);
                    a.sfd_eof = true;
                    return false;
                }
                memcpy(s_afifo + a.af_len, s_cbuf + p.pay_off, p.pay_len);
                a.af_len += p.pay_len;
                a.sfd_apkts++;
            }
        }
        a.cb_pos = p.next;
    }
    return true;
}

/* ---- デコーダ ---------------------------------------------------------- */

static void calc_coefs(uint32_t highpass, uint32_t rate) {
    double x = M_SQRT2 - cos(2.0 * M_PI * (double)highpass / (double)rate);
    double y = M_SQRT2 - 1.0;
    double z = (x - sqrt((x + y) * (x - y))) / y;

    a.coef1 = (int)floor(z * 8192.0);
    a.coef2 = (int)floor(-z * z * 4096.0);
}

static bool decode_frame_adx(void);
static bool decode_frame_spsd(void);
static bool decode_frame_wav(void);

/* フレーム a.frame_idx をデコードして a.frame[] に入れる */
static bool decode_frame(void) {
    /* ループ開始フレームの直前の履歴を覚えておく (ループで戻ったときに使う) */
    if(a.loop && !a.loop_hist_saved && a.frame_idx == a.loop_start / FRAME_SAMPLES) {
        for(int c = 0; c < a.ch; c++) {
            a.loop_hist1[c] = a.hist1[c];
            a.loop_hist2[c] = a.hist2[c];
        }
        a.loop_hist_saved = true;
    }
    if(a.codec == ACODEC_SPSD)
        return decode_frame_spsd();
    if(a.codec == ACODEC_WAV)
        return decode_frame_wav();
    return decode_frame_adx();
}

static bool decode_frame_adx(void) {
    uint32_t fbytes = BLOCK_BYTES * a.ch;
    const uint8_t *p;

    if(a.codec == ACODEC_SFD) {
        /* SFD は前から順にしか読めない (frame_idx は使わない) */
        if(!sfd_fill(fbytes))
            return false;
        p = s_afifo + a.af_pos;
    }
    else {
        cb_seek(a.data_off + a.frame_idx * fbytes);
        if(!cb_ensure(fbytes))
            return false;
        p = s_cbuf + a.cb_pos;
    }
    for(int c = 0; c < a.ch; c++) {
        const uint8_t *b = p + BLOCK_BYTES * c;
        int scale = be16(b);
        int h1 = a.hist1[c], h2 = a.hist2[c];
        int16_t *o = a.frame[c];

        if(scale & 0x8000)          /* 終端マーカー (0x8001 など) */
            return false;

        for(int i = 0; i < 16; i++) {
            int byte = b[2 + i];
            for(int k = 0; k < 2; k++) {
                int d = (k == 0) ? (byte >> 4) : (byte & 15);
                if(d & 8) d -= 16;
                int s = d * scale + ((a.coef1 * h1 + a.coef2 * h2) >> 12);
                if(s > 32767)  s = 32767;
                if(s < -32768) s = -32768;
                *o++ = (int16_t)s;
                h2 = h1;
                h1 = s;
            }
        }
        a.hist1[c] = h1;
        a.hist2[c] = h2;
    }

    if(a.codec == ACODEC_SFD)
        a.af_pos += fbytes;
    else
        a.cb_pos += fbytes;
    a.frame_idx++;
    a.frame_pos = 0;
    return true;
}

/* ---- SPSD (AICA ADPCM) ------------------------------------------------ */

static const int s_aica_scale[16] = {
    230, 230, 230, 230, 307, 409, 512, 614,
    230, 230, 230, 230, 307, 409, 512, 614
};

static inline int16_t aica_nibble(int code, int *hist, int *step) {
    int h = *hist * 254 / 256;
    int d = (((code & 7) * 2 + 1) * *step) >> 3;
    if(d > 32767) d = 32767;
    if(code & 8)  d = -d;
    int s = h + d;
    if(s > 32767)  s = 32767;
    if(s < -32768) s = -32768;
    int st = (*step * s_aica_scale[code]) >> 8;
    if(st < 0x7f)   st = 0x7f;
    if(st > 0x6000) st = 0x6000;
    *step = st;
    *hist = s;
    return (int16_t)s;
}

/* SPSD のフレーム (1ch あたり 16 バイト = 32 サンプル) a.frame_idx をデコードする */
static bool decode_frame_spsd(void) {
    const uint32_t fb = FRAME_SAMPLES / 2;
    uint32_t pos = a.frame_idx * fb;            /* 1ch 分のデータの中での位置 */
    uint32_t base, stride = 0, avail;

    if(a.ch == 1) {
        if(pos >= a.sp_dsize)
            return false;
        base  = a.data_off + pos;
        avail = a.sp_dsize - pos;
    }
    else {
        uint32_t grp  = a.sp_il * a.ch;         /* L, R 1 組のバイト数 */
        uint32_t g    = pos / a.sp_il, in = pos % a.sp_il;
        uint32_t full = a.sp_dsize / grp;
        stride = (g < full) ? a.sp_il : (a.sp_dsize % grp) / a.ch;   /* 最後の組は短い */
        if(in >= stride)
            return false;
        base  = a.data_off + g * grp + in;
        avail = stride - in;
    }
    uint32_t n = avail < fb ? avail : fb;
    const uint8_t *src;

    if(s_ram) {
        if(base + stride * (a.ch - 1) + n > a.size)
            return false;
        src = s_ram + base;
    }
    else {
        cb_seek(base);
        if(!cb_ensure(stride * (a.ch - 1) + n))
            return false;
        src = s_cbuf + a.cb_pos;
    }

    for(int c = 0; c < a.ch; c++) {
        const uint8_t *b = src + stride * c;
        int h = a.hist1[c], st = a.hist2[c];
        if(st < 0x7f) st = 0x7f;                /* 最初・早送りの後は 0 になっている */
        int16_t *o = a.frame[c];
        for(uint32_t i = 0; i < n; i++) {
            *o++ = aica_nibble(b[i] & 15, &h, &st);
            *o++ = aica_nibble(b[i] >> 4, &h, &st);
        }
        for(uint32_t i = n * 2; i < FRAME_SAMPLES; i++)
            *o++ = 0;
        a.hist1[c] = h;
        a.hist2[c] = st;
    }

    if(!s_ram)
        a.cb_pos += n;
    a.frame_idx++;
    a.frame_pos = 0;
    return true;
}

/* ---- WAV (PCM16 / PCM8 / Yamaha ADPCM モノラル) --------------------------
   FRAME_SAMPLES サンプルずつ切り出す。実機では未検証 */
static bool decode_frame_wav(void) {
    uint32_t first = a.frame_idx * FRAME_SAMPLES;
    if(first >= a.total)
        return false;
    uint32_t n = a.total - first;
    if(n > FRAME_SAMPLES)
        n = FRAME_SAMPLES;
    uint32_t done = 0;

    if(a.wav_bits == 4) {
        /* 1 バイト 2 サンプル (下位 4 bit が先)。FRAME_SAMPLES は偶数なのでフレームはバイト境界 */
        uint32_t nb = (n + 1) / 2;
        cb_seek(a.data_off + first / 2);
        if(!cb_ensure(nb))
            return false;
        const uint8_t *b = s_cbuf + a.cb_pos;
        int h = a.hist1[0], st = a.hist2[0];
        if(st < 0x7f) st = 0x7f;                /* 最初・早送りの後は 0 になっている */
        int16_t *o = a.frame[0];
        for(uint32_t i = 0; i < nb; i++) {
            *o++ = aica_nibble(b[i] & 15, &h, &st);
            *o++ = aica_nibble(b[i] >> 4, &h, &st);
        }
        a.hist1[0] = h;
        a.hist2[0] = st;
        a.cb_pos  += nb;
        done = nb * 2;
    }
    else {
        uint32_t bps = (uint32_t)a.ch * (a.wav_bits / 8);   /* 1 サンプル (全チャンネル) のバイト数 */
        cb_seek(a.data_off + first * bps);
        if(!cb_ensure(n * bps))
            return false;
        const uint8_t *b = s_cbuf + a.cb_pos;
        for(uint32_t i = 0; i < n; i++) {
            for(int c = 0; c < a.ch; c++) {
                if(a.wav_bits == 16) {
                    a.frame[c][i] = (int16_t)(b[0] | (b[1] << 8));
                    b += 2;
                }
                else {
                    a.frame[c][i] = (int16_t)((b[0] - 128) * 256);
                    b++;
                }
            }
        }
        a.cb_pos += n * bps;
        done = n;
    }
    for(int c = 0; c < a.ch; c++)
        for(uint32_t i = done; i < FRAME_SAMPLES; i++)
            a.frame[c][i] = 0;

    a.frame_idx++;
    a.frame_pos = 0;
    return true;
}

/* ループの終わりに来たら開始位置に戻る */
static bool do_loop(void) {
    a.repeats_left--;
    a.smp       = a.loop_start;
    a.frame_idx = a.loop_start / FRAME_SAMPLES;
    if(a.loop_hist_saved) {
        for(int c = 0; c < a.ch; c++) {
            a.hist1[c] = a.loop_hist1[c];
            a.hist2[c] = a.loop_hist2[c];
        }
    }
    if(!decode_frame())
        return false;
    a.frame_pos = a.loop_start % FRAME_SAMPLES;
    return true;
}

/* 1 サンプル (全チャンネル) を out に書く。終わりなら false */
static bool next_sample(int16_t *out) {
    if(a.out_pos >= a.end_pos)
        return false;

    /* ループの終わりが曲の終わりと同じ (SPSD) こともあるので、終わりの判定より先に見る */
    if(a.loop && a.repeats_left > 0 && a.smp == a.loop_end) {
        if(!do_loop())
            return false;
    }
    else if(a.smp >= a.total)
        return false;
    else if(a.frame_pos >= FRAME_SAMPLES) {
        if(!decode_frame())
            return false;
    }

    int gain = 256;     /* 8bit 固定小数点 */
    if(a.fade_len && a.out_pos + a.fade_len > a.end_pos)
        gain = (int)(((uint64_t)(a.end_pos - a.out_pos) << 8) / a.fade_len);

    for(int c = 0; c < a.ch; c++)
        out[c] = (int16_t)((a.frame[c][a.frame_pos] * gain) >> 8);

    a.frame_pos++;
    a.smp++;
    a.out_pos++;
    return true;
}

/* snd_stream のコールバック。req_bytes は全チャンネル分のバイト数 */
static void *stream_cb(snd_stream_hnd_t hnd, int req_bytes, int *recv) {
    int frame_bytes = 2 * (a.ch > 0 ? a.ch : 1);
    int n = req_bytes / frame_bytes;
    int max = OUT_BUF_BYTES / frame_bytes;
    int16_t *o = s_out;

    (void)hnd;
    if(n > max)
        n = max;

    mutex_lock(&s_lock);

    for(int i = 0; i < n; i++, o += a.ch) {
        if(!a.ended && next_sample(o)) {
            s_ring[(a.out_pos - 1) & VIS_RING_MASK] =
                (int16_t)(a.ch == 2 ? (o[0] + o[1]) >> 1 : o[0]);
            continue;
        }

        if(!a.ended) {
            a.ended = true;
            sdlog_printf("adx: decode end at sample %lu (out %lu, io_error=%d)\n",
                         (unsigned long)a.smp, (unsigned long)a.out_pos, a.io_error);
            if(a.codec == ACODEC_SFD)
                sdlog_printf("adx: SFD pkts=%lu audio=%lu skips=%lu eof=%d\n",
                             (unsigned long)a.sfd_pkts, (unsigned long)a.sfd_apkts,
                             (unsigned long)a.sfd_skips, a.sfd_eof);
        }
        for(int c = 0; c < a.ch; c++)
            o[c] = 0;
        a.tail++;
    }

    mutex_unlock(&s_lock);

    *recv = n * frame_bytes;
    return s_out;
}

/* ---- 読み込みスレッド ------------------------------------------------- */

static void *reader_thread(void *arg) {
    (void)arg;
    for(;;) {
        uint32_t sec = 0, nsec = 0, fad = 0;
        bool go = false;

        mutex_lock(&s_lock);
        if(a.active && !a.paused && !a.ended && !a.io_error && a.cb_pos <= a.cb_len &&
           CBUF_SIZE - (a.cb_len - a.cb_pos) >= (READ_SECTORS + 1) * SECTOR_SIZE) {
            cb_compact();
            go = cb_plan(&sec, &nsec);
            if(go) {
                fad = a.fad;
                s_reading = true;
            }
        }
        mutex_unlock(&s_lock);

        if(!go) {
            thd_sleep(5);
            continue;
        }

        /* ロックを持たずに読む (その間もコールバックはデコードできる) */
        int rv = cdrom_read_sectors(s_rbuf, fad + sec, nsec);

        mutex_lock(&s_lock);
        bool same = a.active && a.fad == fad &&
                    sec * SECTOR_SIZE == a.cb_file_off + a.cb_len &&
                    a.cb_len + nsec * SECTOR_SIZE <= CBUF_SIZE;
        if(rv != ERR_OK) {
            if(same) {
                a.io_error = true;
                s_rd_err = rv;
            }
        }
        else if(same) {
            memcpy(s_cbuf + a.cb_len, s_rbuf, nsec * SECTOR_SIZE);
            a.cb_len += nsec * SECTOR_SIZE;
        }
        /* same でなければ捨てる (曲が変わった・ループで戻った・その場で読まれた) */
        s_reading = false;
        mutex_unlock(&s_lock);
    }
    return NULL;
}

/* ---- 公開関数 ---------------------------------------------------------- */

int adx_init(void) {
    int rv = snd_stream_init();
    if(rv != 0) {
        sdlog_printf("adx: snd_stream_init failed: %d\n", rv);
        return -1;
    }

    s_hnd = snd_stream_alloc(stream_cb, STREAM_BUF);
    if(s_hnd == SND_STREAM_INVALID) {
        sdlog_printf("adx: snd_stream_alloc failed\n");
        return -1;
    }

    /* snd_stream_init は AICA を初期化し直すので、CDDA の音量・パンを spu_init と同じ値に戻す
       (CDDA の音量レジスタが初期化で消えるかは未検証。念のため) */
    spu_cdda_volume(15, 15);
    spu_cdda_pan(0, 31);

    s_reader = thd_create(true, reader_thread, NULL);
    sdlog_printf("adx: init ok (stream buf %d bytes/ch, reader thread %s)\n", STREAM_BUF,
                 s_reader ? "ok" : "FAILED");
    if(!s_reader)
        return -1;
    return 0;
}

static adx_result_t adx_play_locked(const afile_t *f);

adx_result_t adx_play(const afile_t *f) {
    adx_stop();                     /* 読み込みスレッドの読み込みが終わるのも待つ */

    mutex_lock(&s_lock);
    adx_result_t r = adx_play_locked(f);
    mutex_unlock(&s_lock);
    return r;
}

static adx_result_t adx_play_locked(const afile_t *f) {
    ram_free();                     /* 前の曲の分 (adx_stop のあとなので誰も使っていない) */
    memset(&a, 0, sizeof(a));

    if(s_hnd == SND_STREAM_INVALID)
        return ADX_ERR_STREAM;

    /* AFS の中のエントリはセクタの途中から始まることがある (byte_off)。
       以降の「ファイル内のオフセット」は fad のセクタの先頭から数え、ADX は base から始まる。 */
    uint32_t base = f->byte_off;
    a.fad  = f->fad;
    a.size = f->size + base;

    /* ヘッダ (先頭 2 セクタ) を読む */
    int rv = cdrom_read_sectors(s_cbuf, a.fad, 2);
    if(rv != ERR_OK) {
        sdlog_printf("adx: header read (fad=%lu) failed: %d\n", (unsigned long)a.fad, rv);
        return ADX_ERR_READ;
    }
    a.cb_file_off = 0;
    a.cb_len      = 2 * SECTOR_SIZE;

    const uint8_t *h = s_cbuf + base;
    if(f->codec == ACODEC_SPSD) {
        spsd_info_t sp;
        if(!isoscan_spsd_info(h, f->size, &sp)) {
            sdlog_printf("adx: %s: bad SPSD header %02x %02x %02x %02x\n", f->path,
                         h[0], h[1], h[2], h[3]);
            return ADX_ERR_HEADER;
        }
        a.codec      = ACODEC_SPSD;
        a.data_off   = base + SPSD_HEADER_SIZE;
        a.ch         = sp.channels;
        a.rate       = sp.sample_rate;
        a.total      = sp.total;
        a.sp_dsize   = sp.data_size;
        a.sp_il      = sp.interleave;
        a.loop       = sp.loop;
        a.loop_start = sp.loop_start;
        a.loop_end   = sp.total;
        sdlog_printf("adx: play SPSD %s fad=%lu+%lu size=%lu ch=%d rate=%lu data=%lu il=%lu "
                     "total=%lu loop=%d %lu-%lu\n",
                     f->path, (unsigned long)a.fad, (unsigned long)base, (unsigned long)f->size,
                     a.ch, (unsigned long)a.rate, (unsigned long)a.sp_dsize,
                     (unsigned long)a.sp_il, (unsigned long)a.total, a.loop,
                     (unsigned long)a.loop_start, (unsigned long)a.loop_end);

        /* L と R が圧縮データバッファに同時に入らない並び (前半 L 後半 R) はファイルごと RAM に読む */
        if(a.ch == 2 && a.sp_il + FRAME_SAMPLES > CBUF_SIZE - READ_SECTORS * SECTOR_SIZE) {
            if(!ram_load())
                return ADX_ERR_READ;
        }
    }
    else if(f->codec == ACODEC_WAV) {
        wav_info_t w;
        memset(&w, 0, sizeof(w));
        if(!isoscan_wav_info(h, 2 * SECTOR_SIZE - base, f->size, &w)) {
            sdlog_printf("adx: %s: bad WAV header %02x %02x %02x %02x\n", f->path,
                         h[0], h[1], h[2], h[3]);
            return ADX_ERR_HEADER;
        }
        a.codec    = ACODEC_WAV;
        a.data_off = base + w.data_off;
        a.ch       = w.channels;
        a.rate     = w.sample_rate;
        a.total    = w.total;
        a.wav_bits = w.bits;
        a.loop     = false;            /* smpl チャンクのループは見ない */
        sdlog_printf("adx: play WAV %s fad=%lu+%lu size=%lu fmt=0x%x ch=%d bits=%u rate=%lu "
                     "data=%lu+%lu total=%lu\n",
                     f->path, (unsigned long)a.fad, (unsigned long)base, (unsigned long)f->size,
                     w.format, a.ch, w.bits, (unsigned long)a.rate, (unsigned long)w.data_off,
                     (unsigned long)w.data_size, (unsigned long)a.total);
    }
    else {
        if(f->codec == ACODEC_SFD) {
            /* ムービーの先頭から音声パケットを集め、ADX のヘッダ (著作権表示まで) をそろえる */
            a.codec = ACODEC_SFD;
            uint32_t hl = 0;
            if(sfd_fill(4))
                hl = be16(s_afifo + 2) + 4u;
            if(hl == 0 || !sfd_fill(hl)) {
                sdlog_printf("adx: %s: SFD audio header not found (hl=%lu pkts=%lu audio=%lu skips=%lu)\n",
                             f->path, (unsigned long)hl, (unsigned long)a.sfd_pkts,
                             (unsigned long)a.sfd_apkts, (unsigned long)a.sfd_skips);
                return ADX_ERR_HEADER;
            }
            h = s_afifo;
        }
        if(h[0] != 0x80 || h[1] != 0x00) {
            sdlog_printf("adx: %s: bad magic %02x %02x\n", f->path, h[0], h[1]);
            return ADX_ERR_HEADER;
        }

        uint32_t copy_off = be16(h + 2);
        uint8_t  enc      = h[4];
        uint8_t  blk      = h[5];
        uint8_t  bits     = h[6];
        uint32_t highpass = be16(h + 16);
        uint8_t  ver      = h[18];
        uint8_t  flags    = h[19];

        uint32_t hdr_len = copy_off + 4;
        a.data_off = base + hdr_len;
        a.ch       = h[7];
        a.rate     = be32(h + 8);
        a.total    = be32(h + 12);

        /* ループ情報 (ヘッダがその位置まであるときだけ) */
        uint32_t lflag = 0;
        if(ver == 3 && hdr_len >= 0x2C) {
            lflag        = be32(h + 0x18);
            a.loop_start = be32(h + 0x1C);
            a.loop_end   = be32(h + 0x24);
        }
        else if(ver == 4 && hdr_len >= 0x38) {
            lflag        = be32(h + 0x24);
            a.loop_start = be32(h + 0x28);
            a.loop_end   = be32(h + 0x30);
        }
        a.loop = (lflag != 0 && a.loop_start < a.loop_end && a.loop_end <= a.total);

        sdlog_printf("adx: play %s fad=%lu+%lu size=%lu data_off=%lu enc=%u blk=%u bits=%u ch=%d "
                     "rate=%lu total=%lu hp=%lu ver=%u flags=0x%02x loop=%d(%lu) %lu-%lu\n",
                     f->path, (unsigned long)a.fad, (unsigned long)base, (unsigned long)f->size,
                     (unsigned long)a.data_off, enc, blk, bits, a.ch,
                     (unsigned long)a.rate, (unsigned long)a.total, (unsigned long)highpass,
                     ver, flags, a.loop, (unsigned long)lflag,
                     (unsigned long)a.loop_start, (unsigned long)a.loop_end);

        if(enc != 3 || blk != BLOCK_BYTES || bits != 4 || a.ch < 1 || a.ch > 2 ||
           a.rate < 8000 || a.rate > 48000 || flags != 0 || a.data_off > a.size) {
            sdlog_printf("adx: unsupported format\n");
            return ADX_ERR_UNSUPPORTED;
        }

        calc_coefs(highpass, a.rate);

        if(a.codec == ACODEC_SFD) {
            /* 音声はヘッダの後ろから。ループはしない (ムービーの音声にループ情報はないはず。未検証) */
            a.af_pos = hdr_len;
            a.loop   = false;
            sdlog_printf("adx: SFD header ok (pkts=%lu audio=%lu skips=%lu fifo=%lu)\n",
                         (unsigned long)a.sfd_pkts, (unsigned long)a.sfd_apkts,
                         (unsigned long)a.sfd_skips, (unsigned long)a.af_len);
        }
    }

    a.frame_pos    = FRAME_SAMPLES;     /* 最初のサンプルでフレームを読む */
    a.repeats_left = a.loop ? ADX_LOOP_REPEAT : 0;
    if(a.loop) {
        uint32_t loop_len = a.loop_end - a.loop_start;
        a.end_pos  = a.loop_end + loop_len * ADX_LOOP_REPEAT;
        a.fade_len = (uint32_t)((uint64_t)a.rate * ADX_FADE_MS / 1000);
        if(a.fade_len > loop_len)
            a.fade_len = loop_len;
    }
    else {
        a.end_pos  = a.total;
        a.fade_len = 0;
    }
    sdlog_printf("adx: coef=%d,%d end_pos=%lu fade=%lu\n", a.coef1, a.coef2,
                 (unsigned long)a.end_pos, (unsigned long)a.fade_len);

    /* 最初のデータを先に読んでおく (snd_stream_start がすぐにコールバックを呼ぶ) */
    if(a.codec != ACODEC_SFD)       /* SFD は分解した位置から続けて読む */
        cb_seek(a.data_off);
    cb_read_more();
    cb_read_more();

    a.active = true;
    snd_stream_start(s_hnd, a.rate, a.ch == 2);
    return ADX_OK;
}

void adx_update(void) {
    if(!a.active || a.paused)
        return;

    /* 先読みは読み込みスレッドが行う。ここではエラーのログだけ (スレッドからは書かない) */
    if(s_rd_err) {
        sdlog_printf("adx: reader read_sectors failed: %d\n", s_rd_err);
        s_rd_err = 0;
    }

    snd_stream_poll(s_hnd);
}

void adx_pause(void) {
    if(!a.active || a.paused)
        return;
    /* 止めると AICA のバッファに残っていた分 (最大約 0.74 秒) は捨てられ、再開時はその先から鳴る */
    snd_stream_stop(s_hnd);
    mutex_lock(&s_lock);
    a.paused = true;
    mutex_unlock(&s_lock);
}

void adx_resume(void) {
    if(!a.active || !a.paused)
        return;
    mutex_lock(&s_lock);
    a.paused = false;
    mutex_unlock(&s_lock);
    snd_stream_start(s_hnd, a.rate, a.ch == 2);
}

void adx_stop(void) {
    if(!a.active)
        return;
    snd_stream_stop(s_hnd);
    mutex_lock(&s_lock);
    a.active = false;
    a.paused = false;
    mutex_unlock(&s_lock);

    /* 読み込みスレッドがまだ読んでいたら終わるまで待つ (このあと CDDA を鳴らしたり
       別の場所を読んだりするため) */
    while(s_reading)
        thd_sleep(1);

    mutex_lock(&s_lock);
    ram_free();
    mutex_unlock(&s_lock);
}

bool adx_finished(void) {
    /* 終わってから AICA のバッファ 1 杯分の無音を渡したら、鳴り終えたとみなす */
    return a.active && a.ended && a.tail >= STREAM_BUF / 2;
}

uint32_t adx_duration_ms(void) {
    if(a.rate == 0)
        return 0;
    return (uint32_t)((uint64_t)a.end_pos * 1000 / a.rate);
}

bool adx_has_loop(void) {
    return a.loop;
}

static uint32_t adx_seek_locked(uint32_t ms);

uint32_t adx_seek_ms(uint32_t ms) {
    mutex_lock(&s_lock);
    uint32_t r = adx_seek_locked(ms);
    mutex_unlock(&s_lock);
    return r;
}

bool adx_can_seek(void) {
    return a.active && a.codec != ACODEC_SFD;
}

static uint32_t adx_seek_locked(uint32_t ms) {
    if(!a.active || a.rate == 0 || a.end_pos == 0)
        return 0;
    if(a.codec == ACODEC_SFD)       /* 動かせない。今の位置 (デコードした所) を返す */
        return (uint32_t)((uint64_t)a.out_pos * 1000 / a.rate);

    uint64_t target = (uint64_t)ms * a.rate / 1000;
    if(target >= a.end_pos)
        target = a.end_pos - 1;

    /* ループを含む位置 (out_pos) → ファイル内のサンプル番号と残りのループ回数 */
    uint32_t smp = (uint32_t)target;
    int rep = a.loop ? ADX_LOOP_REPEAT : 0;
    if(a.loop && target >= a.loop_end) {
        uint32_t len = a.loop_end - a.loop_start;
        uint32_t k = (uint32_t)((target - a.loop_end) / len) + 1;
        smp = a.loop_start + (uint32_t)((target - a.loop_end) % len);
        rep = ADX_LOOP_REPEAT - (int)k;
        if(rep < 0) rep = 0;
    }
    if(smp >= a.total)
        smp = a.total - 1;

    if(!a.paused)
        snd_stream_stop(s_hnd);             /* AICA に残っている前の位置の音を捨てる */

    /* フレームの頭から読み直す。予測の履歴は分からないので 0 にする
       (移った直後に小さな雑音が出るかもしれない) */
    a.smp          = smp;
    a.out_pos      = (uint32_t)target;
    a.repeats_left = rep;
    a.frame_idx    = smp / FRAME_SAMPLES;
    for(int c = 0; c < a.ch; c++)
        a.hist1[c] = a.hist2[c] = 0;
    a.ended = false;
    a.tail  = 0;
    if(decode_frame())
        a.frame_pos = smp % FRAME_SAMPLES;
    else
        a.ended = true;

    if(!a.paused)
        snd_stream_start(s_hnd, a.rate, a.ch == 2);
    return (uint32_t)(target * 1000 / a.rate);
}

bool adx_vis_levels(uint32_t play_ms, uint8_t *out) {
    static int16_t win[VIS_N];

    if(!a.active || a.rate == 0)
        return false;

    /* 聞こえているはずのサンプル番号。まだデコードしていない・もう上書きした位置なら近い端に寄せる */
    uint32_t pos = (uint32_t)((uint64_t)play_ms * a.rate / 1000);
    if(pos > a.out_pos)
        pos = a.out_pos;
    if(a.out_pos - pos > VIS_RING - VIS_N)
        pos = a.out_pos - (VIS_RING - VIS_N);

    for(int i = 0; i < VIS_N; i++) {
        uint32_t k = pos - VIS_N + i;           /* pos < VIS_N のときは 0 で埋める */
        win[i] = (pos >= (uint32_t)(VIS_N - i)) ? s_ring[k & VIS_RING_MASK] : 0;
    }
    if(a.ended && pos >= a.out_pos)             /* 鳴り終えた後は無音 */
        memset(win, 0, sizeof(win));

    vis_compute(win, out);
    return true;
}

const char *adx_result_str(adx_result_t r) {
    switch(r) {
        case ADX_OK:              return "ok";
        case ADX_ERR_READ:        return "read error";
        case ADX_ERR_HEADER:      return "not ADX";
        case ADX_ERR_UNSUPPORTED: return "unsupported ADX type";
        case ADX_ERR_STREAM:      return "sound init failed";
        default:                  return "error";
    }
}
