/* ui.c - テレビ画面への表示 (BIOS フォント + 図形, 640x480 RGB565)

   ちらつき対策: 表示中の VRAM を消してから描くと、消えた瞬間が見える。
   そこで RAM 上の裏画面 s_back に描き、できあがってからストアキューで VRAM に一括転送する。 */
#include <stdio.h>
#include <string.h>
#include <dc/video.h>
#include <dc/sq.h>
#include <dc/biosfont.h>

#include "ui.h"
#include "sdlog.h"

#define SCREEN_W   640
#define SCREEN_H   480
#define MARGIN_X   24
#define MARGIN_Y   24

#define RGB565(r, g, b) ((((r) >> 3) << 11) | (((g) >> 2) << 5) | ((b) >> 3))

#define COL_TEXT    RGB565(230, 230, 230)
#define COL_DIM     RGB565(130, 130, 130)
#define COL_TITLE   RGB565(120, 200, 255)
#define COL_CURSOR  RGB565(255, 220,  80)
#define COL_PLAYING RGB565(120, 255, 140)
#define COL_BG      RGB565(  0,   0,   0)

/* 裏画面 (640x480x2 = 600KB)。sq_cpy のため 32 バイト境界に置く */
static uint16_t s_back[SCREEN_W * SCREEN_H] __attribute__((aligned(32)));

static void fmt_time(char *out, size_t n, uint32_t sec) {
    snprintf(out, n, "%02lu:%02lu", (unsigned long)(sec / 60), (unsigned long)(sec % 60));
}

void ui_init(void) {
    vid_set_mode(DM_640x480, PM_RGB565);
    bfont_set_background_color(COL_BG);
    vid_clear(0, 0, 0);
}

uint32_t ui_elapsed_ms(const app_state_t *st, uint64_t now_ms) {
    /* CDDA はサブコードから読めた位置を優先する (読めないときはタイマーの推定値) */
    if(st->play_kind == PK_CDDA && st->play_pos_valid && st->play_state != PS_STOPPED)
        return st->play_pos_ms;

    uint64_t end = (st->play_state == PS_PAUSED) ? st->pause_began_ms : now_ms;
    if(st->play_state == PS_STOPPED || end < st->play_started_ms + st->paused_total_ms)
        return 0;
    return (uint32_t)(end - st->play_started_ms - st->paused_total_ms);
}

uint32_t ui_elapsed_sec(const app_state_t *st, uint64_t now_ms) {
    return ui_elapsed_ms(st, now_ms) / 1000;
}

const char *ui_view_name(view_t v) {
    switch(v) {
        case VIEW_TRACKS: return "Tracks";
        case VIEW_ADX:    return "ADX";
        case VIEW_AFS:    return "AFS";
        default:          return "?";
    }
}

const char *ui_mode_name(play_mode_t m) {
    switch(m) {
        case PM_SINGLE:     return "SINGLE";
        case PM_ALL:        return "ALL";
        case PM_REPEAT_ONE: return "REPEAT1";
        case PM_REPEAT_ALL: return "REPEAT";
        case PM_RANDOM:     return "RANDOM";
        default:            return "?";
    }
}

bool ui_afs_visible(const app_state_t *st, const afile_t *f) {
    (void)st;
    if(!f->valid)
        return false;
    /* 展開して調べたものは実際の数、まだのものは最初のエントリで判断 */
    return f->afs_checked ? f->afs_adx > 0 : f->afs_first_adx;
}

void ui_rebuild_view(app_state_t *st) {
    int n = 0;
    bool parent_visible = false;

    for(int i = 0; i < st->files.count && n < MAX_AUDIO_FILES; i++) {
        const afile_t *f = &st->files.files[i];
        bool show = false;

        if(f->depth == 0 && f->kind == AFILE_AFS) {
            parent_visible = ui_afs_visible(st, f);
            show = (st->view == VIEW_AFS) && parent_visible;
        }
        else if(f->depth == 1)          /* 展開した AFS の中身 (親の直後に並ぶ) */
            show = (st->view == VIEW_AFS) && parent_visible;
        else                            /* ISO9660 上の ADX */
            show = (st->view == VIEW_ADX);

        if(show)
            st->view_idx[n++] = (int16_t)i;
    }
    st->view_count = n;
}

int ui_row_file(const app_state_t *st, int row) {
    if(st->view == VIEW_TRACKS || row < 0 || row >= st->view_count)
        return -1;
    return st->view_idx[row];
}

int ui_list_count(const app_state_t *st) {
    return st->view == VIEW_TRACKS ? st->disc.count : st->view_count;
}

/* ビューの見出し用: 各一覧の件数。AFS は表示する数と全部の数 */
static void count_views(const app_state_t *st, int *adx, int *afs_shown, int *afs_all) {
    *adx = *afs_shown = *afs_all = 0;
    for(int i = 0; i < st->files.count; i++) {
        const afile_t *f = &st->files.files[i];
        if(f->depth != 0) continue;
        if(f->kind == AFILE_ADX)
            (*adx)++;
        else {
            (*afs_all)++;
            if(ui_afs_visible(st, f))
                (*afs_shown)++;
        }
    }
}

static ui_row_style_t track_row(const app_state_t *st, int i, char *out, size_t n) {
    const track_t *t = &st->disc.tracks[i];
    char len[16];

    fmt_time(len, sizeof(len), track_seconds(t));
    snprintf(out, n, "Track %02d  %-5s %s  %s", t->number, t->is_audio ? "CDDA" : "DATA",
             t->high_density ? "HD" : "LD", len);

    if(st->play_kind == PK_CDDA && i == st->playing_index && st->play_state != PS_STOPPED)
        return ROW_PLAYING;
    return t->is_audio ? ROW_NORMAL : ROW_DIM;
}

static ui_row_style_t file_row(const app_state_t *st, int row, char *out, size_t n) {
    int i = ui_row_file(st, row);
    if(i < 0)
        return ROW_NORMAL;
    const afile_t *f = &st->files.files[i];
    char name[40];

    if(f->depth == 1) {
        /* AFS の中のエントリ: 字下げして "#003 名前" の部分だけ出す */
        const char *leaf = strrchr(f->path, '/');
        snprintf(name, sizeof(name), "  %.26s", leaf ? leaf + 1 : f->path);
    }
    else {
        const char *p = f->path;
        size_t len = strlen(p);
        if(len > 28) p += len - 28;     /* 長いパスは末尾を表示 */
        snprintf(name, sizeof(name), "%.28s", p);
    }

    if(f->kind == AFILE_ADX && f->valid && f->sample_rate) {
        /* 長さはファイル 1 回分 (ループする曲の再生中の表示は、繰り返しとフェードを含む) */
        char len[16];
        fmt_time(len, sizeof(len), f->total_samples / f->sample_rate);
        snprintf(out, n, "%-28s %uch %2luk %s", name, f->channels,
                 (unsigned long)(f->sample_rate / 1000), len);
    }
    else if(f->kind == AFILE_AFS && f->valid && f->afs_checked)
        snprintf(out, n, "%-28s AFS x%lu %s snd %u", name, (unsigned long)f->afs_entries,
                 f->expanded ? "[-]" : "[+]", f->afs_adx);
    else if(f->kind == AFILE_AFS && f->valid)
        snprintf(out, n, "%-28s AFS x%lu [+]%s", name, (unsigned long)f->afs_entries,
                 f->afs_first_adx ? "" : " (no snd?)");
    else
        snprintf(out, n, "%-28s ?", name);

    if(st->play_kind == PK_ADX && i == st->playing_index && st->play_state != PS_STOPPED)
        return ROW_PLAYING;
    /* 音声 (ADX / SPSD) が入っていない (または入っていなさそうな) AFS は暗く表示する */
    if(f->kind == AFILE_AFS && (f->afs_checked ? f->afs_adx == 0 : !f->afs_first_adx))
        return ROW_DIM;
    return ROW_NORMAL;
}

ui_row_style_t ui_row_text(const app_state_t *st, int i, char *out, size_t n) {
    out[0] = '\0';
    if(i < 0 || i >= ui_list_count(st))
        return ROW_NORMAL;
    return st->view == VIEW_TRACKS ? track_row(st, i, out, n) : file_row(st, i, out, n);
}

bool ui_status_text(const app_state_t *st, uint64_t now_ms, char *out, size_t n) {
    char el[16], tot[16];

    if(st->play_state == PS_STOPPED || st->playing_index < 0) {
        snprintf(out, n, "STOP");
        return false;
    }

    const char *ps = st->play_state == PS_PLAYING ? "PLAY " : "PAUSE";
    fmt_time(el, sizeof(el), ui_elapsed_sec(st, now_ms));
    fmt_time(tot, sizeof(tot), st->play_total_ms / 1000);

    if(st->play_kind == PK_ADX) {
        const char *name = st->files.files[st->playing_index].path;
        const char *slash = strrchr(name, '/');
        if(slash) name = slash + 1;
        snprintf(out, n, "%s %-14.14s %s/%s%s", ps, name, el, tot,
                 st->play_loop ? " LOOP" : "");
    }
    else {
        /* (Q) = サブコードから読んだ位置, (est) = タイマーの推定値 */
        snprintf(out, n, "%s Track %02d     %s/%s %s", ps,
                 st->disc.tracks[st->playing_index].number, el, tot,
                 st->play_pos_valid ? "(Q)" : "(est)");
    }
    return true;
}

void ui_tabs_text(const app_state_t *st, char *out, size_t n) {
    int adx, afs_shown, afs_all;

    count_views(st, &adx, &afs_shown, &afs_all);
    snprintf(out, n, "%s Tracks (%d)  %s ADX (%d)  %s AFS (%d)",
             st->view == VIEW_TRACKS ? "[*]" : "[ ]", st->disc.count,
             st->view == VIEW_ADX    ? "[*]" : "[ ]", adx,
             st->view == VIEW_AFS    ? "[*]" : "[ ]", afs_shown);
}

const char *ui_empty_text(const app_state_t *st, char *out, size_t n) {
    int adx, afs_shown, afs_all;

    if(st->view == VIEW_TRACKS || st->view_count > 0)
        return NULL;
    count_views(st, &adx, &afs_shown, &afs_all);
    if(st->view == VIEW_ADX)
        snprintf(out, n, "(no .ADX files found)");
    else if(afs_all == 0)
        snprintf(out, n, "(no .AFS files found)");
    else
        snprintf(out, n, "(no AFS with ADX; %d AFS hidden)", afs_all);
    return out;
}

void ui_disc_text(const app_state_t *st, char *title, size_t tn, char *sub, size_t sn) {
    if(!st->disc_ok) {
        snprintf(title, tn, "No disc");
        snprintf(sub, sn, "Open the lid and insert a GD-ROM");
        return;
    }
    if(st->meta.ok && st->meta.title[0])
        snprintf(title, tn, "%s", st->meta.title);
    else
        snprintf(title, tn, "(no title)");
    if(st->meta.ok && st->meta.disc_total > 1)   /* 複数枚組は何枚目かも出す */
        snprintf(sub, sn, "%s (%u/%u)  %s  [%s]", st->meta.product, st->meta.disc_no,
                 st->meta.disc_total, st->meta.maker, disc_type_name(st->disc.disc_type));
    else if(st->meta.ok)
        snprintf(sub, sn, "%s  %s  [%s]", st->meta.product, st->meta.maker,
                 disc_type_name(st->disc.disc_type));
    else
        snprintf(sub, sn, "[%s]", disc_type_name(st->disc.disc_type));
}

/* ---- テレビの画面 -------------------------------------------------------

   y (ピクセル)
     24   アプリ名・SD・PSP
     54   画像 (96x96, x=24) / 右にディスクのタイトル、品番、再生状態
     132  進み具合のバー
     146  ビジュアライザー (左) と 再生・一時停止・停止のアイコン (右)
     192  一覧の切り替え
     216  一覧 (UI_LIST_ROWS 行)
     408  メッセージ / 432 操作説明 / 456 SD ログの状態 (デバッグビルドだけ) */

#define PANEL_X   136
#define ART_X     24
#define ART_Y     54
#define BAR_Y     132
#define BAR_H     6
#define VIS_X     PANEL_X
#define VIS_Y     146
#define VIS_W     336
#define VIS_H     40
#define BTN_X     496
#define BTN_Y     148
#define BTN_SIZE  36
#define BTN_PITCH 42
#define TABS_Y    192
#define LIST_Y    216

#define COL_FRAME RGB565( 70,  70,  80)
#define COL_OFF   RGB565( 60,  60,  60)
#define COL_PAUSE RGB565(255, 220,  80)
#define COL_STOP  RGB565(255, 110, 110)

static void put_px(int x, int y, uint32_t color, const char *s) {
    bfont_set_foreground_color(color);
    bfont_draw_str(s_back + y * SCREEN_W + x, SCREEN_W, true, s);
}

static void put_row(int y, uint32_t color, const char *s) {
    put_px(MARGIN_X, y, color, s);
}

static void fill(int x, int y, int w, int h, uint16_t c) {
    for(int j = 0; j < h; j++) {
        uint16_t *p = s_back + (y + j) * SCREEN_W + x;
        for(int i = 0; i < w; i++)
            p[i] = c;
    }
}

static void frame(int x, int y, int w, int h, uint16_t c) {
    fill(x, y, w, 1, c);
    fill(x, y + h - 1, w, 1, c);
    fill(x, y, 1, h, c);
    fill(x + w - 1, y, 1, h, c);
}

/* 再生・一時停止・停止のアイコン。今の状態のものを色付きにする */
static void draw_buttons(const app_state_t *st) {
    int s = BTN_SIZE, m = 9;           /* m: 枠の内側の余白 */

    for(int k = 0; k < 3; k++) {
        int x = BTN_X + k * BTN_PITCH, y = BTN_Y;
        bool on = (k == 0 && st->play_state == PS_PLAYING) ||
                  (k == 1 && st->play_state == PS_PAUSED)  ||
                  (k == 2 && st->play_state == PS_STOPPED);
        uint16_t c = !on ? COL_OFF : k == 0 ? COL_PLAYING : k == 1 ? COL_PAUSE : COL_STOP;

        frame(x, y, s, s, on ? c : COL_FRAME);
        int ix = x + m, iy = y + m, iw = s - 2 * m, ih = s - 2 * m;
        if(k == 0) {                   /* 右向きの三角 */
            for(int i = 0; i < iw; i++) {
                int h = ih * (iw - i) / iw;
                fill(ix + i, iy + (ih - h) / 2, 1, h, c);
            }
        }
        else if(k == 1) {              /* 縦棒 2 本 */
            fill(ix + 2, iy, iw / 3, ih, c);
            fill(ix + iw - 2 - iw / 3, iy, iw / 3, ih, c);
        }
        else
            fill(ix + 1, iy + 1, iw - 2, ih - 2, c);
    }
}

/* ビジュアライザーの棒 (下から緑→黄→赤) */
static uint16_t vis_colour(int y) {     /* y: 下から 0 .. VIS_H-1 */
    int t = y * 255 / (VIS_H - 1);
    int r = t < 128 ? t * 2 : 255;
    int g = t < 128 ? 255 : 255 - (t - 128) * 2;
    return RGB565(r, g, 60);
}

static void draw_vis(const app_state_t *st) {
    const int pitch = VIS_W / VIS_BANDS, bw = pitch - 3;

    fill(VIS_X, VIS_Y, VIS_W, VIS_H, COL_BG);
    if(!st->vis_on) {
        fill(VIS_X, VIS_Y + VIS_H - 1, VIS_W - 3, 1, COL_OFF);     /* ADX 以外は線だけ */
        return;
    }
    for(int k = 0; k < VIS_BANDS; k++) {
        int h = st->vis[k] * VIS_H / 255;
        if(h < 1) h = 1;
        for(int j = 0; j < h; j++)
            fill(VIS_X + k * pitch, VIS_Y + VIS_H - 1 - j, bw, 1, vis_colour(j));
    }
}

void ui_draw_vis(const app_state_t *st) {
    draw_vis(st);
    /* その行だけ VRAM へ (1 行 1280 バイトで 32 の倍数なので sq_cpy できる) */
    sq_cpy((uint8_t *)vram_s + VIS_Y * SCREEN_W * 2, s_back + VIS_Y * SCREEN_W,
           VIS_H * SCREEN_W * 2);
}

static void draw_list(const app_state_t *st, int top) {
    char text[80], line[84];

    if(ui_empty_text(st, text, sizeof(text))) {
        snprintf(line, sizeof(line), "  %s", text);
        put_row(top, COL_DIM, line);
        return;
    }

    for(int r = 0; r < UI_LIST_ROWS; r++) {
        int i = st->scroll + r;
        if(i >= ui_list_count(st))
            break;

        ui_row_style_t style = ui_row_text(st, i, text, sizeof(text));
        snprintf(line, sizeof(line), "%c %s", (i == st->cursor) ? '>' : ' ', text);

        uint32_t col = style == ROW_PLAYING ? COL_PLAYING :
                       (i == st->cursor)    ? COL_CURSOR  :
                       style == ROW_DIM     ? COL_DIM     : COL_TEXT;
        put_row(top + r * BFONT_HEIGHT, col, line);
    }
}

void ui_draw(const app_state_t *st, uint64_t now_ms) {
    char line[96], sub[64];

    memset(s_back, 0, sizeof(s_back));      /* COL_BG = 黒 */

    /* アプリ名と SD・PSP */
    snprintf(line, sizeof(line), UI_APP_NAME "  Mode:%-7s SD:%s PSP:%s",
             ui_mode_name(st->play_mode), st->sd_ok ? "ON" : "--", st->psp_ok ? "ON" : "--");
    put_row(MARGIN_Y, COL_TITLE, line);

    /* 画像 (なければ枠だけ) */
    frame(ART_X - 1, ART_Y - 1, META_ART_W + 2, META_ART_H + 2, COL_FRAME);
    if(st->disc_ok && st->meta.art_ok) {
        for(int y = 0; y < META_ART_H; y++)
            memcpy(s_back + (ART_Y + y) * SCREEN_W + ART_X, st->meta.art + y * META_ART_W,
                   META_ART_W * 2);
    }
    else
        put_px(ART_X + 24, ART_Y + 36, COL_OFF, "----");

    /* ディスクのタイトル、品番など (右の幅は 40 文字) */
    ui_disc_text(st, line, sizeof(line), sub, sizeof(sub));
    line[40] = '\0';
    sub[40] = '\0';
    put_px(PANEL_X, ART_Y, COL_TEXT, line);
    put_px(PANEL_X, ART_Y + 24, COL_DIM, sub);

    /* 再生状態とバー */
    bool playing = ui_status_text(st, now_ms, line, sizeof(line));
    line[40] = '\0';
    put_px(PANEL_X, ART_Y + 48, playing ? COL_PLAYING : COL_DIM, line);

    int bw = SCREEN_W - MARGIN_X - PANEL_X;
    fill(PANEL_X, BAR_Y, bw, BAR_H, COL_OFF);
    if(playing && st->play_total_ms) {
        uint32_t el = ui_elapsed_ms(st, now_ms);
        if(el > st->play_total_ms) el = st->play_total_ms;
        fill(PANEL_X, BAR_Y, (int)((uint64_t)bw * el / st->play_total_ms), BAR_H, COL_PLAYING);
    }

    draw_vis(st);
    draw_buttons(st);

    /* 一覧の切り替えと一覧 */
    ui_tabs_text(st, line, sizeof(line));
    put_row(TABS_Y, COL_TEXT, line);
    draw_list(st, LIST_Y);

    /* 最下部: メッセージと操作説明 */
    int y = LIST_Y + UI_LIST_ROWS * BFONT_HEIGHT;
    if(st->message[0])
        put_row(y, COL_CURSOR, st->message);
    put_row(y + BFONT_HEIGHT, COL_DIM, UI_HELP_TEXT);

#ifdef GDPLAYER_DEBUG
    /* 最下行: SD ログの状態 (ログが空のときの原因調査用。デバッグビルドだけ) */
    const sdlog_status_t *ls = sdlog_status();
    if(strcmp(ls->stage, "ok") == 0)
        snprintf(line, sizeof(line), "SD log: ok part=%02x was=%ldB +%luB sync=%lu",
                 ls->part_type, ls->start_size,
                 (unsigned long)ls->bytes_written, (unsigned long)ls->syncs);
    else
        snprintf(line, sizeof(line), "SD log: FAIL %s rv=%d errno=%d part=%02x +%luB",
                 ls->stage, ls->last_rv, ls->last_errno, ls->part_type,
                 (unsigned long)ls->bytes_written);
    put_row(y + 2 * BFONT_HEIGHT, COL_DIM, line);
#endif

    /* できあがった画面を VRAM に一括転送 */
    sq_cpy(vram_s, s_back, sizeof(s_back));
}
