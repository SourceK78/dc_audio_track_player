/* psp_ui.c - PSP2DC companion: PSP の画面 (480x272) を音楽プレイヤー風にする

   文字はウィジェット、画像・アイコン・ビジュアライザーはリージョン (描画領域) で作る
   (通信は約 59 KB/s なので、画面全体のビットマップは送らない)。
   ライブラリはウィジェットの値を覚えていて、変わったものだけを送り、PSP がつなぎ直された
   ときは全部を送り直す。リージョンの中身は覚えていないので、セッションが変わったら描き直す。

   画面の配置 (PSP の文字は 1 文字 7x8 ピクセル、リストの行は 12 ピクセル):
     (6,6) 96x96   ディスクの画像 (リージョン R_ART)
     x=110 から右: y=6 ディスクのタイトル / y=20 品番など / y=34 再生状態 / y=58 バー
                   y=70 ビジュアライザー (R_VIS) と 再生・一時停止・停止のアイコン (R_BTN)
     y=110  一覧の切り替えと再生モード
     y=124  一覧 UI_LIST_ROWS 行 (1 行ずつ 1 行だけの LIST ウィジェット。カーソル行を印で示す)
     y=240  メッセージ / y=256 操作説明とアプリ名

   一覧を 1 つの LIST ウィジェットにしないのは、ウィジェットの文字列が 200 文字までで
   全部の行が入らないため。1 行ずつにすると、カーソルを動かしたときも変わった行だけが送られる。 */
#include <stdio.h>
#include <string.h>
#include <dc/video.h>
#include <arch/timer.h>
#include <kos/thread.h>

#include "psp2dc.h"
#include "psp_ui.h"
#include "sdlog.h"

enum {
    W_DTITLE = 0,
    W_DSUB,
    W_STATUS,
    W_BAR,
    W_TABS,
    W_MODE,
    W_APP,
    W_ROW0,                                 /* W_ROW0 .. W_ROW0 + UI_LIST_ROWS - 1 */
    W_MSG = W_ROW0 + UI_LIST_ROWS,
    W_HELP
};

enum { R_ART = 0, R_VIS, R_BTN };

#define PANEL_X     110
#define PANEL_W     364
#define ART_X       6
#define ART_Y       6
#define VIS_X       PANEL_X
#define VIS_Y       70
#define VIS_W       248
#define VIS_H       34
#define BTN_X       366
#define BTN_Y       70
#define BTN_W       108
#define BTN_H       34
#define ROW_Y0      124
#define ROW_PITCH   14
#define VIS_EVERY   2                       /* ビジュアライザーは 2 フレームに 1 回 (約 30 回/秒) */

#define COL_PLAY    PSP2DC_RGB565(120, 255, 140)
#define COL_PAUSE   PSP2DC_RGB565(255, 220,  80)
#define COL_STOP    PSP2DC_RGB565(255, 110, 110)
#define COL_DIM     PSP2DC_RGB565(130, 130, 130)
#define COL_OFF     PSP2DC_RGB565( 60,  60,  60)
#define COL_FRAME   PSP2DC_RGB565( 70,  70,  80)
#define COL_BLACK   PSP2DC_RGB565(  0,   0,   0)
#define COL_WHITE   PSP2DC_RGB565(240, 240, 240)

#define EVENT_LOG_MAX 5                     /* PSP から来た記録のうち、ログに出す数 */

static int  s_last_found = -1, s_last_psp = -1, s_last_session = -1;
static bool s_caps_logged;
static int  s_events_logged;

/* リージョンに描いたもの (セッションが変わったら全部描き直す) */
static int      s_draw_session = -1;
static uint32_t s_art_gen = (uint32_t)-1;   /* 描き終えた画像の meta_gen */
static int      s_art_row = -1;             /* 送っている途中の行 (-1 = 送っていない) */
static int      s_btn_state = -1;           /* 描いたアイコンの play_state */
static bool     s_vis_drawn_on;             /* ビジュアライザーの棒を描いてある */
static bool     s_vis_cleared;
static uint32_t s_frame;
static int      s_draw_fail;                /* リージョンの描画が失敗した回数 (ログ用) */

/* スキャン中に PSP との通信を続けるスレッド */
static kthread_t *s_bg;
static volatile bool s_bg_run;
static volatile uint32_t s_bg_count;

void psp_ui_init(void) {
    int rv = psp2dc_init();
    int port = -1, unit = -1;
    psp2dc_where(&port, &unit);
    sdlog_printf("psp2dc: init -> %d (found=%d psp=%d version=%d port=%d unit=%d)\n",
                 rv, psp2dc_found(), psp2dc_psp(), psp2dc_version(), port, unit);

    /* PSP がなくても作ってよい (ライブラリが覚えておき、PSP が来たら送る) */
    psp2dc_widget_create(W_DTITLE, PSP2DC_WIDGET_LABEL, 0, PANEL_X, 6, PANEL_W, 12, UI_APP_NAME);
    psp2dc_widget_set_colour(W_DTITLE, COL_WHITE);
    psp2dc_widget_create(W_DSUB, PSP2DC_WIDGET_LABEL, 0, PANEL_X, 20, PANEL_W, 12, "");
    psp2dc_widget_set_colour(W_DSUB, COL_DIM);
    psp2dc_widget_create(W_STATUS, PSP2DC_WIDGET_LABEL, PSP2DC_WF_PANEL, PANEL_X - 4, 34,
                         PANEL_W + 4, 20, "STOP");
    psp2dc_widget_create(W_BAR, PSP2DC_WIDGET_BAR, 0, PANEL_X, 58, PANEL_W, 6, "");
    psp2dc_widget_create(W_TABS, PSP2DC_WIDGET_LABEL, 0, 8, 110, 300, 12, "");
    psp2dc_widget_create(W_MODE, PSP2DC_WIDGET_LABEL, PSP2DC_WF_RIGHT, 310, 110, 164, 12, "");
    psp2dc_widget_create(W_APP, PSP2DC_WIDGET_LABEL, PSP2DC_WF_RIGHT, 328, 256, 148, 12, UI_APP_NAME);
    psp2dc_widget_set_colour(W_APP, COL_DIM);
    for(int r = 0; r < UI_LIST_ROWS; r++) {
        psp2dc_widget_create(W_ROW0 + r, PSP2DC_WIDGET_LIST, 0, 4, ROW_Y0 + r * ROW_PITCH,
                             472, 12, "");
        psp2dc_widget_set_u32(W_ROW0 + r, (uint32_t)-1);
    }
    psp2dc_widget_create(W_MSG, PSP2DC_WIDGET_LABEL, 0, 8, 240, 464, 12, "");
    psp2dc_widget_create(W_HELP, PSP2DC_WIDGET_LABEL, 0, 4, 256, 324, 12, UI_HELP_TEXT);
    psp2dc_widget_set_colour(W_HELP, COL_DIM);

    /* リージョン (作るたびに全部のリージョンが空になるので、最初にまとめて作る) */
    int r1 = psp2dc_region_create(R_ART, ART_X, ART_Y, META_ART_W, META_ART_H);
    int r2 = psp2dc_region_create(R_VIS, VIS_X, VIS_Y, VIS_W, VIS_H);
    int r3 = psp2dc_region_create(R_BTN, BTN_X, BTN_Y, BTN_W, BTN_H);
    sdlog_printf("psp2dc: regions -> %d %d %d\n", r1, r2, r3);
}

bool psp_ui_connected(void) {
    return psp2dc_found() && psp2dc_psp();
}

void psp_ui_shutdown(void) {
    int frames = 0;

    if(!psp_ui_connected()) {
        sdlog_printf("psp2dc: shutdown (no PSP)\n");
        return;
    }

    /* 画面を空にし、ボタンの横取りもやめる (使っていないが念のため) */
    psp2dc_screen_reset();
    psp2dc_focus(0);
    psp2dc_notify(UI_APP_NAME ": exit");

    /* 送り終えるまで 1 フレームに 1 回 update (最大 60 フレーム) */
    do {
        vid_waitvbl();
        psp2dc_update();
        frames++;
    } while(frames < 60 && (!psp2dc_idle() || frames < 3));

    sdlog_printf("psp2dc: shutdown idle=%d after %d frames\n", psp2dc_idle(), frames);
}

/* つながり方が変わったときと、PSP の能力 (CAPS) が届いたときにログに出す */
static void log_link(void) {
    int found = psp2dc_found(), psp = psp2dc_psp(), session = psp2dc_session();

    if(found != s_last_found || psp != s_last_psp || session != s_last_session) {
        int port = -1, unit = -1;
        psp2dc_where(&port, &unit);
        sdlog_printf("psp2dc: found=%d psp=%d session=%d version=%d port=%d unit=%d\n",
                     found, psp, session, psp2dc_version(), port, unit);
        if(session != s_last_session)
            s_caps_logged = false;
        s_last_found = found;
        s_last_psp = psp;
        s_last_session = session;
    }

    psp2dc_caps_t c;
    if(!s_caps_logged && psp2dc_get_caps(&c)) {
        sdlog_printf("psp2dc: caps level=%d screen=%dx%d widgets=%d regions=%d text_max=%d\n",
                     c.level, c.width, c.height, c.widgets, c.regions, c.text_max);
        s_caps_logged = true;
    }
}

/* PSP から来た記録を読み捨てる (ボタンはコントローラとして届くので使わない)。
   最初の数件はログに出して、届いていることを確かめられるようにする (スキャン中のスレッドからは出さない) */
static void drain_events(bool log) {
    psp2dc_event_t ev;
    while(psp2dc_poll(&ev)) {
        if(log && s_events_logged < EVENT_LOG_MAX) {
            sdlog_printf("psp2dc: event type=0x%02x len=%d data=%02x %02x %02x %02x\n",
                         ev.type, ev.len, ev.data[0], ev.data[1], ev.data[2], ev.data[3]);
            s_events_logged++;
        }
    }
}

/* ---- リージョン (画像・アイコン・ビジュアライザー) -------------------------
   どの描画も、キューがいっぱい (-1) や PSP の画面がまだ (-2) なら次のフレームでやり直す */

static bool ok_or_retry(int rv) {
    if(rv >= 0)
        return true;
    s_draw_fail++;
    return false;
}

/* 画像: 何フレームかに分けて送る (96x96x2 = 18KB、約 0.3 秒) */
static void draw_art(const app_state_t *st) {
    if(s_art_gen == st->meta_gen && s_art_row < 0)
        return;                                     /* 描き終えている */

    if(!(st->disc_ok && st->meta.art_ok)) {         /* 画像なし: 枠と文字 */
        if(ok_or_retry(psp2dc_draw_rect(R_ART, 0, 0, META_ART_W, META_ART_H, COL_FRAME)) &&
           ok_or_retry(psp2dc_draw_rect(R_ART, 2, 2, META_ART_W - 4, META_ART_H - 4, COL_BLACK)) &&
           ok_or_retry(psp2dc_draw_text(R_ART, 20, 44, COL_DIM, 1, "NO IMAGE")) &&
           ok_or_retry(psp2dc_present(R_ART))) {
            s_art_gen = st->meta_gen;
            s_art_row = -1;
        }
        return;
    }

    if(s_art_gen != st->meta_gen || s_art_row < 0) {    /* 新しい画像: 先頭から */
        s_art_gen = st->meta_gen;
        s_art_row = 0;
    }
    int n = psp2dc_draw_bitmap(R_ART, 0, s_art_row, META_ART_W, META_ART_H - s_art_row,
                               PSP2DC_FMT_565, st->meta.art + s_art_row * META_ART_W,
                               META_ART_W * 2);
    if(n > 0)
        s_art_row += n;
    else if(n < 0)
        s_draw_fail++;
    if(s_art_row >= META_ART_H && ok_or_retry(psp2dc_present(R_ART))) {
        sdlog_printf("psp2dc: art sent (%s)\n", st->meta.art_src);
        s_art_row = -1;
    }
}

/* 再生 (A)・一時停止 (START)・停止 (B) のアイコン。今の状態のものを色付きにする */
static void draw_buttons(const app_state_t *st) {
    static const char *label[3] = { "A", "START", "B" };
    int state = st->play_state;

    if(state == s_btn_state)
        return;
    /* 途中で 1 つでも送れなかったら、次のフレームで全部描き直す */
    bool ok = ok_or_retry(psp2dc_draw_rect(R_BTN, 0, 0, BTN_W, BTN_H, COL_BLACK));

    for(int k = 0; k < 3; k++) {
        int x = k * 36 + 6, sz = 24, m = 6;
        bool on = (k == 0 && state == PS_PLAYING) || (k == 1 && state == PS_PAUSED) ||
                  (k == 2 && state == PS_STOPPED);
        int c = !on ? COL_OFF : k == 0 ? COL_PLAY : k == 1 ? COL_PAUSE : COL_STOP;
        int ix = x + m, iw = sz - 2 * m;

        ok &= ok_or_retry(psp2dc_draw_rect(R_BTN, x, 0, sz, sz, on ? c : COL_FRAME));
        ok &= ok_or_retry(psp2dc_draw_rect(R_BTN, x + 1, 1, sz - 2, sz - 2, COL_BLACK));
        if(k == 0) {                                /* 右向きの三角 */
            for(int i = 0; i < iw; i++) {
                int h = iw * (iw - i) / iw;
                int y0 = m + (iw - h) / 2;
                ok &= ok_or_retry(psp2dc_draw_line(R_BTN, ix + i, y0, ix + i, y0 + h - 1, c));
            }
        }
        else if(k == 1) {                           /* 縦棒 2 本 */
            ok &= ok_or_retry(psp2dc_draw_rect(R_BTN, ix + 1, m, iw / 3, iw, c));
            ok &= ok_or_retry(psp2dc_draw_rect(R_BTN, ix + iw - 1 - iw / 3, m, iw / 3, iw, c));
        }
        else
            ok &= ok_or_retry(psp2dc_draw_rect(R_BTN, ix + 1, m + 1, iw - 2, iw - 2, c));

        int tw = (int)strlen(label[k]) * 7;
        ok &= ok_or_retry(psp2dc_draw_text(R_BTN, x + (sz - tw) / 2, 26, on ? c : COL_DIM, 1, label[k]));
    }
    if(ok && ok_or_retry(psp2dc_present(R_BTN)))
        s_btn_state = state;
}

/* ビジュアライザー: 帯域ごとの棒 (レベルで緑→黄→赤) */
static void draw_vis(const app_state_t *st) {
    const int pitch = VIS_W / VIS_BANDS, bw = pitch - 3;

    if(!st->vis_on) {
        if(s_vis_cleared)
            return;
        if(ok_or_retry(psp2dc_draw_rect(R_VIS, 0, 0, VIS_W, VIS_H, COL_BLACK)) &&
           ok_or_retry(psp2dc_draw_rect(R_VIS, 0, VIS_H - 1, VIS_W - 3, 1, COL_OFF)) &&
           ok_or_retry(psp2dc_present(R_VIS))) {
            s_vis_cleared = true;
            s_vis_drawn_on = false;
        }
        return;
    }

    if(s_frame % VIS_EVERY != 0 && s_vis_drawn_on)
        return;
    if(!ok_or_retry(psp2dc_draw_rect(R_VIS, 0, 0, VIS_W, VIS_H, COL_BLACK)))
        return;
    for(int k = 0; k < VIS_BANDS; k++) {
        int lv = st->vis[k];
        int h = lv * VIS_H / 255;
        if(h < 1) h = 1;
        int r = lv < 128 ? lv * 2 : 255;
        int g = lv < 128 ? 255 : 255 - (lv - 128) * 2;
        if(!ok_or_retry(psp2dc_draw_rect(R_VIS, k * pitch, VIS_H - h, bw, h,
                                         PSP2DC_RGB565(r, g, 60))))
            return;                                 /* 送れなかった: 次の回に描き直す */
    }
    if(ok_or_retry(psp2dc_present(R_VIS))) {
        s_vis_drawn_on = true;
        s_vis_cleared = false;
    }
}

static void draw_regions(const app_state_t *st) {
    if(!psp_ui_connected())
        return;

    int session = psp2dc_session();
    if(session != s_draw_session) {                 /* PSP が始め直した: 全部描き直す */
        if(s_draw_session >= 0)
            sdlog_printf("psp2dc: session %d -> %d, redraw regions (fails so far %d)\n",
                         s_draw_session, session, s_draw_fail);
        s_draw_session = session;
        s_art_gen = st->meta_gen - 1;
        s_art_row = -1;
        s_btn_state = -1;
        s_vis_cleared = false;
        s_vis_drawn_on = false;
    }

    draw_art(st);
    draw_buttons(st);
    draw_vis(st);
}

/* ---- 毎フレームの更新 ---------------------------------------------------- */

void psp_ui_update(const app_state_t *st, uint64_t now_ms) {
    char line[96], sub[64], text[80];

    s_frame++;
    psp2dc_update();
    log_link();
    drain_events(true);

    /* ディスクのタイトルと品番など */
    ui_disc_text(st, line, sizeof(line), sub, sizeof(sub));
    psp2dc_widget_set_text(W_DTITLE, line);
    psp2dc_widget_set_text(W_DSUB, sub);

    /* 再生状態と進み具合。0.1 秒単位 (秒単位だと、9.4 秒の曲で 9 秒の時点でバーが端に着く) */
    bool playing = ui_status_text(st, now_ms, line, sizeof(line));
    psp2dc_widget_set_text(W_STATUS, line);
    psp2dc_widget_set_colour(W_STATUS, playing ? COL_PLAY : -1);

    uint32_t total = st->play_total_ms / 100;
    uint32_t el = playing ? ui_elapsed_ms(st, now_ms) / 100 : 0;
    if(total == 0) total = 1;
    if(el > total) el = total;
    psp2dc_widget_set_range(W_BAR, total);
    psp2dc_widget_set_u32(W_BAR, el);

    /* 一覧の切り替え */
    ui_tabs_text(st, line, sizeof(line));
    psp2dc_widget_set_text(W_TABS, line);
    snprintf(line, sizeof(line), "Mode: %s", ui_mode_name(st->play_mode));
    psp2dc_widget_set_text(W_MODE, line);

    /* 一覧: テレビと同じ st->scroll から UI_LIST_ROWS 行 */
    const char *empty = ui_empty_text(st, text, sizeof(text));
    for(int r = 0; r < UI_LIST_ROWS; r++) {
        int i = st->scroll + r;
        int id = W_ROW0 + r;

        if(empty || i >= ui_list_count(st)) {
            psp2dc_widget_set_text(id, (empty && r == 0) ? empty : "");
            psp2dc_widget_set_u32(id, (uint32_t)-1);
            psp2dc_widget_set_colour(id, (empty && r == 0) ? COL_DIM : -1);
            continue;
        }

        ui_row_style_t style = ui_row_text(st, i, text, sizeof(text));
        psp2dc_widget_set_text(id, text);
        psp2dc_widget_set_u32(id, i == st->cursor ? 0 : (uint32_t)-1);   /* 1 行だけの LIST: 0 で印 */
        psp2dc_widget_set_colour(id, style == ROW_PLAYING ? COL_PLAY :
                                     style == ROW_DIM     ? COL_DIM  : -1);
    }

    psp2dc_widget_set_text(W_MSG, st->message);

    draw_regions(st);
}

/* ---- スキャン中の通信 ----------------------------------------------------

   ディスクの初期化 (cdrom_reinit) やスキャンの間はメインループが止まる。PSP は約 3 秒通信が
   ないと自分の画面に戻るので、その間は別のスレッドで psp2dc_update() を呼び続ける。
   メインスレッドはその間 psp2dc の関数を呼ばない (psp2dc はスレッドに対応していないため)。
   KOS のスレッドは割り込みで切り替わる (プリエンプティブ) ので、cdrom の待ちの間にも動く
   はず (未検証) */

static void *bg_thread(void *arg) {
    (void)arg;
    while(s_bg_run) {
        psp2dc_update();
        drain_events(false);
        s_bg_count++;
        thd_sleep(16);
    }
    return NULL;
}

void psp_ui_busy_begin(void) {
    if(s_bg)
        return;
    s_bg_count = 0;
    s_bg_run = true;
    s_bg = thd_create(false, bg_thread, NULL);
    if(!s_bg)
        sdlog_printf("psp2dc: keepalive thread create failed\n");
}

uint32_t psp_ui_busy_end(void) {
    if(!s_bg)
        return 0;
    s_bg_run = false;
    thd_join(s_bg, NULL);
    s_bg = NULL;
    return s_bg_count;
}
