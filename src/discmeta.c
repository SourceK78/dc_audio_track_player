/* discmeta.c - ディスクのタイトル (IP.BIN) と画像 (0GDTEX.PVR / IP.BIN のメーカーロゴ)

   IP.BIN (データトラックの先頭 16 セクタ = 32KB):
     0x00 "SEGA SEGAKATANA " / 0x40 品番 (10) / 0x4A バージョン (6) / 0x50 日付 (16)
     0x70 ソフト会社名 (16) / 0x80 ソフト名 (128)。どれも ASCII で空白詰め
     0x3820 メーカーロゴ (MR 形式。起動時に出る画像。最大 320x90、128 色)

   MR 形式 (KOS utils/makeip の mr.c と gimp/file-mr.py に合わせた):
     0x00 "MR" / 0x02 全体のサイズ / 0x0A 画像データの位置 / 0x0E 幅 / 0x12 高さ
     0x1A 色数 / 0x1E パレット (色数 x 4 バイト, B G R 0)
     画像データは 1 バイトずつ:
       c (< 0x80)     → 色 c を 1 個
       0x81 n c       → 色 c を n 個
       0x82 n c (n>=0x80) → 色 c を n - 0x80 + 0x100 個
       0x80|n c       → 色 c を n 個 (n = 2..0x7f)

   PVR 形式 (0GDTEX.PVR。ディスクのラベル画像。未検証):
     ["GBIX" + 長さ + 中身] (省略可) / "PVRT" / 長さ / 画素形式 (1 バイト) / データ形式 (1 バイト)
     / 0 (2 バイト) / 幅 (u16) / 高さ (u16) / データ
     画素形式: 0 = ARGB1555, 1 = RGB565, 2 = ARGB4444
     データ形式: 1 = ツイドル, 2 = ツイドル + ミップマップ, 3 = VQ, 4 = VQ + ミップマップ, 9 = 行の順
     ツイドル: (x, y) の各ビットを交互に並べた順 (y が下位)。VQ: コードブック 256 x 4 画素の後に、
     半分の大きさのツイドルされた番号。ミップマップは小さい順に並び、最大のものが最後。 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <malloc.h>
#include <dc/cdrom.h>

#include "discmeta.h"
#include "sdlog.h"

#define SECTOR_SIZE   2048
#define IPBIN_SECTORS 16
#define MR_OFFSET     0x3820
#define PVR_MAX_BYTES (1536 * 1024)   /* 512x512 16bit + ミップマップ (約 700KB) より大きめ */

static uint8_t s_ip[IPBIN_SECTORS * SECTOR_SIZE] __attribute__((aligned(32)));

static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t le32(const uint8_t *p) {
    return p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* 空白詰めの ASCII を文字列にする (末尾の空白を除き、表示できない文字は '?') */
static void copy_field(char *out, size_t n, const uint8_t *src, size_t len) {
    size_t k = 0;
    for(size_t i = 0; i < len && k + 1 < n; i++) {
        uint8_t c = src[i];
        if(c == 0) break;
        out[k++] = (c >= 0x20 && c < 0x7f) ? (char)c : '?';
    }
    while(k > 0 && out[k - 1] == ' ')
        k--;
    out[k] = '\0';
}

/* 機器情報 (IP.BIN 0x20、16 バイト。例 "6A8F GD-ROM1/4  ") から「何枚目 / 全部で何枚」を読む。
   "ROM" の直後の "n/m" を探す (n, m は 1〜99)。形式は公開資料による。GD-ROM4/4・CD-ROM1/1 で実機確認済み (2026-12-11) */
static void parse_disc_no(disc_meta_t *m) {
    const char *p = strstr(m->device, "ROM");
    m->disc_no = m->disc_total = 0;
    if(!p)
        return;
    p += 3;
    unsigned n = 0, t = 0;
    while(*p >= '0' && *p <= '9' && n < 100) n = n * 10 + (unsigned)(*p++ - '0');
    if(*p++ != '/')
        return;
    while(*p >= '0' && *p <= '9' && t < 100) t = t * 10 + (unsigned)(*p++ - '0');
    if(n >= 1 && t >= 1 && n <= t && t < 100) {
        m->disc_no    = (uint8_t)n;
        m->disc_total = (uint8_t)t;
    }
}

/* ---- 縮小 ---------------------------------------------------------------- */

typedef uint16_t (*pixel_fn)(const void *ctx, uint32_t x, uint32_t y);

/* sw x sh の画像を META_ART_W x META_ART_H に縦横比を保って縮小し、中央に置く */
static void fit_into_art(disc_meta_t *m, uint32_t sw, uint32_t sh, pixel_fn get, const void *ctx) {
    uint32_t dw = META_ART_W, dh = META_ART_H;

    if(sw * META_ART_H > sh * META_ART_W)
        dh = (sh * META_ART_W + sw / 2) / sw;
    else
        dw = (sw * META_ART_H + sh / 2) / sh;
    if(dw == 0) dw = 1;
    if(dh == 0) dh = 1;

    uint32_t ox = (META_ART_W - dw) / 2, oy = (META_ART_H - dh) / 2;

    memset(m->art, 0, sizeof(m->art));
    for(uint32_t y = 0; y < dh; y++) {
        uint32_t sy = (y * 2 + 1) * sh / (dh * 2);       /* 画素の中央で拾う */
        for(uint32_t x = 0; x < dw; x++) {
            uint32_t sx = (x * 2 + 1) * sw / (dw * 2);
            m->art[(oy + y) * META_ART_W + ox + x] = get(ctx, sx, sy);
        }
    }
}

/* ---- MR (IP.BIN のメーカーロゴ) ------------------------------------------ */

typedef struct {
    uint32_t w;
    const uint8_t *idx;       /* w x h の色番号 */
    uint16_t pal[128];
} mr_img_t;

static uint8_t s_mr_idx[320 * 90];

static uint16_t mr_pixel(const void *ctx, uint32_t x, uint32_t y) {
    const mr_img_t *im = ctx;
    return im->pal[im->idx[y * im->w + x] & 127];
}

static bool decode_mr(disc_meta_t *m) {
    const uint8_t *p = s_ip + MR_OFFSET;
    uint32_t avail = sizeof(s_ip) - MR_OFFSET;

    if(p[0] != 'M' || p[1] != 'R') {
        sdlog_printf("meta: no MR logo (%02x %02x)\n", p[0], p[1]);
        return false;
    }

    uint32_t size = le32(p + 2), off = le32(p + 10);
    uint32_t w = le32(p + 14), h = le32(p + 18), colors = le32(p + 26);
    sdlog_printf("meta: MR size=%lu off=%lu %lux%lu colors=%lu\n", (unsigned long)size,
                 (unsigned long)off, (unsigned long)w, (unsigned long)h, (unsigned long)colors);

    if(size > avail || off >= size || w == 0 || h == 0 || w > 320 || h > 90 ||
       colors == 0 || colors > 128 || 30 + colors * 4 > off) {
        sdlog_printf("meta: MR header out of range\n");
        return false;
    }

    static mr_img_t im;
    im.w = w;
    im.idx = s_mr_idx;
    for(uint32_t i = 0; i < 128; i++) {
        const uint8_t *c = p + 30 + (i < colors ? i : 0) * 4;   /* B G R 0 */
        im.pal[i] = (uint16_t)(((c[2] >> 3) << 11) | ((c[1] >> 2) << 5) | (c[0] >> 3));
    }

    uint32_t pos = off, n = 0, total = w * h;
    while(pos < size && n < total) {
        uint32_t run = 1;
        uint8_t  col;
        uint8_t b = p[pos];
        if(b < 0x80)
            col = p[pos++];
        else if(b == 0x82 && pos + 2 < size && p[pos + 1] >= 0x80) {
            run = p[pos + 1] - 0x80 + 0x100;
            col = p[pos + 2];
            pos += 3;
        }
        else if(b == 0x81 && pos + 2 < size) {
            run = p[pos + 1];
            col = p[pos + 2];
            pos += 3;
        }
        else if(pos + 1 < size) {
            run = b - 0x80;          /* 0x80|n 色: 色を n 個 (n = 2..0x7f) */
            col = p[pos + 1];
            pos += 2;
        }
        else
            break;
        while(run-- && n < total)
            s_mr_idx[n++] = col;
    }
    sdlog_printf("meta: MR decoded %lu/%lu pixels\n", (unsigned long)n, (unsigned long)total);
    if(n < total)
        memset(s_mr_idx + n, 0, total - n);

    fit_into_art(m, w, h, mr_pixel, &im);
    return true;
}

/* ---- PVR (0GDTEX.PVR) ---------------------------------------------------- */

typedef struct {
    uint32_t w, h;
    int      pix;              /* 0 = 1555, 1 = 565, 2 = 4444 */
    int      type;             /* 1, 2, 3, 4, 9 */
    const uint8_t *data;       /* 最大のレベルの画素 (VQ のときは番号) */
    const uint8_t *book;       /* VQ のコードブック */
} pvr_img_t;

static uint32_t twiddle(uint32_t x, uint32_t y) {
    uint32_t r = 0;
    for(int b = 0; b < 11; b++) {
        r |= ((y >> b) & 1) << (2 * b);
        r |= ((x >> b) & 1) << (2 * b + 1);
    }
    return r;
}

static uint16_t to565(int pix, uint16_t v) {
    switch(pix) {
        case 0: {                                   /* ARGB1555 (透明は黒) */
            if(!(v & 0x8000)) return 0;
            uint16_t r = (v >> 10) & 31, g = (v >> 5) & 31, b = v & 31;
            return (uint16_t)((r << 11) | (((g << 1) | (g >> 4)) << 5) | b);
        }
        case 2: {                                   /* ARGB4444 (黒の上に重ねる) */
            uint32_t a = v >> 12, r = (v >> 8) & 15, g = (v >> 4) & 15, b = v & 15;
            r = r * a * 31 / 225; g = g * a * 63 / 225; b = b * a * 31 / 225;
            return (uint16_t)((r << 11) | (g << 5) | b);
        }
        default:
            return v;                               /* RGB565 */
    }
}

static uint16_t pvr_pixel(const void *ctx, uint32_t x, uint32_t y) {
    const pvr_img_t *im = ctx;
    uint16_t v;

    if(im->type == 3 || im->type == 4) {
        uint8_t i = im->data[twiddle(x >> 1, y >> 1)];
        v = le16(im->book + (i * 4 + (((x & 1) << 1) | (y & 1))) * 2);
    }
    else if(im->type == 9)
        v = le16(im->data + (y * im->w + x) * 2);
    else
        v = le16(im->data + twiddle(x, y) * 2);
    return to565(im->pix, v);
}

static bool is_pow2(uint32_t v) { return v && !(v & (v - 1)); }

static bool decode_pvr(disc_meta_t *m, const uint8_t *buf, uint32_t len) {
    uint32_t p = 0;

    if(len >= 16 && memcmp(buf, "GBIX", 4) == 0)
        p = 8 + le32(buf + 4);
    if(p + 16 > len || memcmp(buf + p, "PVRT", 4) != 0) {
        sdlog_printf("meta: PVR: no PVRT at %lu\n", (unsigned long)p);
        return false;
    }

    pvr_img_t im;
    im.pix  = buf[p + 8];
    im.type = buf[p + 9];
    im.w    = le16(buf + p + 12);
    im.h    = le16(buf + p + 14);
    const uint8_t *d = buf + p + 16;
    uint32_t dlen = len - (p + 16);

    sdlog_printf("meta: PVR pix=%d type=%d %lux%lu data=%lu\n", im.pix, im.type,
                 (unsigned long)im.w, (unsigned long)im.h, (unsigned long)dlen);

    if(im.pix > 2 || im.w < 8 || im.h < 8 || im.w > 1024 || im.h > 1024) {
        sdlog_printf("meta: PVR unsupported pixel format / size\n");
        return false;
    }

    uint32_t need;
    if(im.type == 9) {                              /* 行の順 */
        im.data = d;
        need = im.w * im.h * 2;
    }
    else {
        if(im.w != im.h || !is_pow2(im.w)) {
            sdlog_printf("meta: PVR twiddled but not square pow2\n");
            return false;
        }
        if(im.type == 1 || im.type == 2) {
            uint32_t off = 0;
            if(im.type == 2) {                      /* 16bit のミップマップ: 1x1 の前に 6 バイト */
                uint32_t mips = 0;
                for(uint32_t s = 1; s < im.w; s <<= 1)
                    mips += s * s * 2;
                off = 6 + mips;
                /* 詰め物が 6 バイトでないファイルがある (シェンムーは 2 バイト: data=174764,
                   縮小画像の合計 174762)。いちばん大きい画像は最後にあるので末尾から取る */
                uint32_t base = im.w * im.h * 2;
                if(off + base > dlen && mips + base <= dlen) {
                    off = dlen - base;
                    sdlog_printf("meta: PVR mipmap pad %lu (not 6), base taken from end\n",
                                 (unsigned long)(off - mips));
                }
            }
            im.data = d + off;
            need = off + im.w * im.h * 2;
        }
        else if(im.type == 3 || im.type == 4) {
            uint32_t off = 0;
            if(im.type == 4) {                      /* VQ のミップマップ: 1x1 と 2x2 で 1 バイトずつ */
                off = 1;
                for(uint32_t s = 2; s < im.w; s <<= 1)
                    off += (s / 2) * (s / 2);     /* 2x2 は 1, 4x4 は 4, ... (256 なら 0x1556) */
            }
            im.book = d;
            im.data = d + 2048 + off;
            need = 2048 + off + (im.w / 2) * (im.h / 2);
        }
        else {
            sdlog_printf("meta: PVR data type %d not supported\n", im.type);
            return false;
        }
    }
    if(need > dlen) {
        sdlog_printf("meta: PVR data short (need %lu, have %lu)\n",
                     (unsigned long)need, (unsigned long)dlen);
        return false;
    }

    fit_into_art(m, im.w, im.h, pvr_pixel, &im);
    return true;
}

static bool load_pvr(disc_meta_t *m, uint32_t fad, uint32_t size) {
    if(size < 32 || size > PVR_MAX_BYTES) {
        sdlog_printf("meta: 0GDTEX.PVR size %lu out of range\n", (unsigned long)size);
        return false;
    }

    uint32_t nsec = (size + SECTOR_SIZE - 1) / SECTOR_SIZE;
    uint8_t *buf = memalign(32, nsec * SECTOR_SIZE);
    if(!buf) {
        sdlog_printf("meta: no memory for PVR (%lu bytes)\n", (unsigned long)size);
        return false;
    }

    bool ok = false;
    int rv = ERR_OK;
    for(uint32_t s = 0; s < nsec && rv == ERR_OK; s += 32) {
        uint32_t n = nsec - s < 32 ? nsec - s : 32;
        rv = cdrom_read_sectors(buf + s * SECTOR_SIZE, fad + s, n);
    }
    if(rv != ERR_OK)
        sdlog_printf("meta: PVR read failed: %d\n", rv);
    else
        ok = decode_pvr(m, buf, size);

    free(buf);
    return ok;
}

/* ---- 公開関数 ------------------------------------------------------------ */

void discmeta_read(const afile_list_t *list, disc_meta_t *m) {
    memset(m, 0, sizeof(*m));

    if(list->fs_base == 0) {
        sdlog_printf("meta: no data track\n");
        return;
    }

    int rv = cdrom_read_sectors(s_ip, list->fs_base, IPBIN_SECTORS);
    if(rv != ERR_OK) {
        sdlog_printf("meta: IP.BIN read (fad=%lu) failed: %d\n", (unsigned long)list->fs_base, rv);
        return;
    }

    char hw[17];
    copy_field(hw, sizeof(hw), s_ip, 16);
    copy_field(m->product, sizeof(m->product), s_ip + 0x40, 10);
    copy_field(m->maker, sizeof(m->maker), s_ip + 0x70, 16);
    copy_field(m->title, sizeof(m->title), s_ip + 0x80, 128);
    copy_field(m->device, sizeof(m->device), s_ip + 0x20, 16);
    m->ok = (memcmp(s_ip, "SEGA", 4) == 0);
    parse_disc_no(m);
    sdlog_printf("meta: IP.BIN hw='%s' product='%s' maker='%s' title='%s' ok=%d\n",
                 hw, m->product, m->maker, m->title, m->ok);
    sdlog_printf("meta: device='%s' disc=%u/%u\n", m->device, m->disc_no, m->disc_total);
    if(!m->ok) {
        m->title[0] = m->product[0] = m->maker[0] = m->device[0] = '\0';
        m->disc_no = m->disc_total = 0;
        return;
    }

    if(list->gdtex_fad && load_pvr(m, list->gdtex_fad, list->gdtex_size)) {
        m->art_ok = true;
        strcpy(m->art_src, "PVR");
    }
    else if(decode_mr(m)) {
        m->art_ok = true;
        strcpy(m->art_src, "MR");
    }
    sdlog_printf("meta: art=%s\n", m->art_ok ? m->art_src : "none");
}
