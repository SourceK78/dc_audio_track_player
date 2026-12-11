/* main.c - DC Audio Track Player

   1. 起動 (SD 上のプログラムを実行、または CD-R から起動)
   2. ふたを開けて GD-ROM に入れ替え → 自動で TOC と ADX/AFS をスキャン
   3. トラック (CDDA) または ADX を選んで A で再生
   4. PSP2DC アダプタに PSP がつながっていれば、PSP の画面にも一覧と再生状態を出す

   ログは SD カードの /sd/gdplayer.log に追記される (SD がなければ省略)。 */
#include <kos.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#include "adx.h"
#include "discmeta.h"
#include "gdrom.h"
#include "isoscan.h"
#include "psp_ui.h"
#include "sdlog.h"
#include "ui.h"

KOS_INIT_FLAGS(INIT_DEFAULT);

static app_state_t st;

/* ふたを閉めた直後は cdrom_reinit が ERR_NO_DISC (1) を返すことがある (実機で確認)。
   失敗したら RESCAN_RETRY_MS ごとに RESCAN_RETRY_MAX 回までやり直す。 */
#define RESCAN_RETRY_MS  1000
#define RESCAN_RETRY_MAX 10
static uint64_t s_retry_at;     /* 0 = 予定なし */
static int      s_retry_count;

/* CDDA の再生位置はサブコード Q から POS_POLL_MS ごとに読む。
   再生開始直後は前の曲の「終了」状態が残っているかもしれないので、POS_END_GUARD_MS は終了とみなさない。 */
#define POS_POLL_MS       250
#define POS_END_GUARD_MS  2000
#define POS_LOG_FIRST     3       /* 再生ごとに最初の数回は生データをログに出す */
static uint64_t s_pos_next;
static int      s_pos_logged;
static int      s_pos_last_status;
static bool     s_pos_ever_valid;  /* この再生でサブコードの位置が一度でも読めた */
static uint64_t s_pos_guard_until; /* この時刻までは終了とみなさない (再生開始・早送りの直後) */

static void set_msg(const char *m) {
    strncpy(st.message, m, sizeof(st.message) - 1);
    st.message[sizeof(st.message) - 1] = '\0';
}

static int list_len(void) {
    return ui_list_count(&st);
}

static void fix_scroll(void) {
    int n = list_len();
    if(st.cursor >= n) st.cursor = n - 1;
    if(st.cursor < 0)  st.cursor = 0;
    if(st.cursor < st.scroll)
        st.scroll = st.cursor;
    if(st.cursor >= st.scroll + UI_LIST_ROWS)
        st.scroll = st.cursor - UI_LIST_ROWS + 1;
}

/* ADX / AFS の一覧を作り直す。カーソルはできるだけ同じファイルに置いたままにする */
static void rebuild_view(void) {
    int keep = ui_row_file(&st, st.cursor);
    ui_rebuild_view(&st);
    if(keep >= 0) {
        for(int r = 0; r < st.view_count; r++) {
            if(st.view_idx[r] == keep) { st.cursor = r; break; }
        }
    }
    fix_scroll();
}

/* 時間のかかる処理の前に: メッセージをテレビと PSP の両方に出し、
   終わるまで別のスレッドで PSP との通信を続ける (終わったら busy_end) */
static void busy_begin(const char *m, uint64_t now) {
    set_msg(m);
    ui_draw(&st, now);
    psp_ui_update(&st, now);
    psp_ui_busy_begin();
}

static void busy_end(const char *what, uint64_t since) {
    uint32_t n = psp_ui_busy_end();
    sdlog_printf("%s: psp keepalive updates=%lu (%lu ms)\n", what, (unsigned long)n,
                 (unsigned long)(timer_ms_gettime64() - since));
}

/* ビジュアライザー: VIS_MS ごとにレベルを計算する。再生ごとに 1 秒後の値をログに出す */
#define VIS_MS    33
#define VIS_DECAY 14        /* 1 回 (VIS_MS) に下がる量。上がるときはすぐ、下がるときはゆっくり */
static uint64_t s_vis_next;
static int      s_vis_count;

static void stop_playback(void) {
    if(st.play_state != PS_STOPPED) {
        if(st.play_kind == PK_ADX)
            adx_stop();
        else
            disc_stop();
    }
    st.play_state    = PS_STOPPED;
    st.playing_index = -1;
}

static void start_play_state(play_kind_t kind, int index, uint32_t total_ms,
                             bool loop, uint64_t now) {
    st.play_state      = PS_PLAYING;
    st.play_kind       = kind;
    st.playing_index   = index;
    st.play_total_ms   = total_ms;
    st.play_loop       = loop;
    st.play_started_ms = now;
    st.paused_total_ms = 0;
    st.play_pos_valid  = false;
    st.play_pos_ms     = 0;

    s_pos_next        = now + POS_POLL_MS;
    s_pos_logged      = 0;
    s_pos_last_status = -1;
    s_pos_ever_valid  = false;
    s_pos_guard_until = now + POS_END_GUARD_MS;

    s_vis_next  = now;
    s_vis_count = 0;
    memset(st.vis, 0, sizeof(st.vis));

}

/* CDDA の再生位置をサブコードから読んで st に入れる。曲が終わっていれば true */
static bool update_cdda_position(uint64_t now) {
    const track_t *t = &st.disc.tracks[st.playing_index];
    cdda_pos_t p;
    int rv = disc_read_position(t, &p);

    if(rv != 0) {
        if(s_pos_logged < POS_LOG_FIRST) {
            sdlog_printf("subcode: get_subcode failed: %d\n", rv);
            s_pos_logged++;
        }
        st.play_pos_valid = false;
        return false;
    }

    if(s_pos_logged < POS_LOG_FIRST || p.audio_status != s_pos_last_status) {
        char hex[14 * 3 + 1];
        for(int i = 0; i < 14; i++)
            snprintf(hex + i * 3, 4, "%02x ", p.raw[i]);
        sdlog_printf("subcode: st=0x%02x fmt=%c fad=%lu (track %d %lu-%lu) raw=%s\n",
                     p.audio_status, p.format, (unsigned long)p.fad, t->number,
                     (unsigned long)t->fad_start, (unsigned long)t->fad_end, hex);
        if(s_pos_logged < POS_LOG_FIRST)
            s_pos_logged++;
        s_pos_last_status = p.audio_status;
    }

    if(p.fad) {
        uint32_t f = (p.fad > t->fad_start) ? p.fad - t->fad_start : 0;
        st.play_pos_ms    = f * 1000 / 75;
        st.play_pos_valid = true;
        s_pos_ever_valid  = true;
    }
    else {
        st.play_pos_valid = false;
    }

    if(st.play_state != PS_PLAYING || now < s_pos_guard_until)
        return false;

    /* 終了: 再生中でなくなって (「終了」を含む)、位置がトラックの終わり近く。
       以前は「終了」の状態だけで終わりとみなしていたが、1 トラックだけの GD で
       鳴っている途中に終わりと判定され、音が鳴ったまま停止の扱いになった
       (B・L/R が効かなくなった)。実機の終了時の位置は fad_end - 150 なので、
       位置も見る (余裕 1 秒)。位置が読めていないときは終わりとみなさない */
    if(p.audio_status != CD_SUB_AUDIO_STATUS_PLAYING && p.fad &&
       p.fad + CDDA_END_GAP + 75 >= t->fad_end) {
        sdlog_printf("subcode: end st=0x%02x fad=%lu (track %d end %lu)\n", p.audio_status,
                     (unsigned long)p.fad, t->number, (unsigned long)t->fad_end);
        return true;
    }
    if(p.audio_status == CD_SUB_AUDIO_STATUS_ENDED && s_pos_logged < POS_LOG_FIRST + 4) {
        s_pos_logged++;                     /* 終わりではない位置での「終了」: 調査用に数回 */
        sdlog_printf("subcode: ENDED ignored fad=%lu (track %d %lu-%lu)\n",
                     (unsigned long)p.fad, t->number,
                     (unsigned long)t->fad_start, (unsigned long)t->fad_end);
    }
    return false;
}

/* AFS の行で A: 閉じていれば中の ADX を直後に展開し、開いていれば閉じる */
static void toggle_afs(int idx, uint64_t now) {
    afile_t *f = &st.files.files[idx];
    char m[80];

    if(!f->valid) {
        set_msg("Not a valid AFS header.");
        return;
    }

    if(f->expanded) {
        int k = isoscan_collapse_afs(&st.files, idx);
        if(st.play_state != PS_STOPPED && st.play_kind == PK_ADX && st.playing_index > idx) {
            if(st.playing_index <= idx + k)
                stop_playback();            /* 再生中のエントリを閉じた */
            else
                st.playing_index -= k;
        }
        sdlog_printf("afs: collapse %s (%d rows)\n", f->path, k);
        set_msg("AFS closed.");
        rebuild_view();
        return;
    }

    /* 中身を読むと CDDA は止まり、ADX は読み込みの間に供給が途切れるので、先に止める */
    if(st.play_state != PS_STOPPED)
        stop_playback();

    snprintf(m, sizeof(m), "Reading AFS (%lu entries)...", (unsigned long)f->afs_entries);
    busy_begin(m, now);
    int added = isoscan_expand_afs(&st.files, idx);
    busy_end("afs", now);
    if(added < 0)
        snprintf(m, sizeof(m), "AFS read failed (%d, see log).", added);
    else if(added == 0)
        snprintf(m, sizeof(m), "No ADX in this AFS (now hidden).");
    else
        snprintf(m, sizeof(m), "AFS: %d ADX found.", added);
    set_msg(m);
    rebuild_view();
}

/* files[idx] の ADX を鳴らす。鳴らせたら true */
static bool play_adx_file(int idx, uint64_t now) {
    const afile_t *f = &st.files.files[idx];
    if(f->kind != AFILE_ADX || !f->valid) {
        set_msg("Not a valid ADX header.");
        return false;
    }

    stop_playback();    /* CDDA と同時には鳴らせない (セクタを読むと CDDA が止まる) */

    adx_result_t r = adx_play(f);
    if(r != ADX_OK) {
        char m[80];
        snprintf(m, sizeof(m), "ADX play failed: %s", adx_result_str(r));
        set_msg(m);
        return false;
    }

    /* 経過時間の起点は鳴り始めた今。adx_play はセクタを読むので時間がかかることがあり
       (CDDA の再生中から切り替えると約 0.9 秒。ドライブが移動するため)、ループの頭の now を
       使うと経過時間がその分先に進み、ビジュアライザーが音より先の位置を見てカクついた */
    (void)now;
    start_play_state(PK_ADX, idx, adx_duration_ms(), adx_has_loop(), timer_ms_gettime64());
    set_msg(adx_has_loop() ? "Playing ADX (loop + fade out)." : "Playing ADX.");
    return true;
}

static void play_adx(uint64_t now) {
    int idx = ui_row_file(&st, st.cursor);
    if(idx < 0) return;

    if(st.files.files[idx].kind == AFILE_AFS)
        toggle_afs(idx, now);
    else
        play_adx_file(idx, now);
}

static void rescan(uint64_t now) {
    stop_playback();

    busy_begin("Scanning disc...", now);
    st.disc_ok = (disc_read_info(&st.disc) == 0);
    st.files.count = 0;
    st.files.fs_base = st.files.gdtex_fad = st.files.gdtex_size = 0;
    if(st.disc_ok)
        isoscan_find_audio_files(&st.disc, &st.files);
    discmeta_read(&st.files, &st.meta);       /* タイトルと画像 (データトラックがなければ空) */
    st.meta_gen++;
    busy_end("rescan", now);

    st.cursor = 0;
    st.scroll = 0;
    ui_rebuild_view(&st);

    /* トラックの一覧では最初のオーディオトラックにカーソルを合わせる */
    if(st.view == VIEW_TRACKS) {
        for(int i = 0; i < st.disc.count; i++) {
            if(st.disc.tracks[i].is_audio) { st.cursor = i; break; }
        }
    }
    fix_scroll();

    if(!st.disc_ok) {
        if(s_retry_count < RESCAN_RETRY_MAX) {
            s_retry_count++;
            s_retry_at = now + RESCAN_RETRY_MS;
            sdlog_printf("rescan: retry %d/%d in %d ms\n",
                         s_retry_count, RESCAN_RETRY_MAX, RESCAN_RETRY_MS);
            set_msg("Disc not ready, retrying...");
        }
        else {
            s_retry_at = 0;
            set_msg("Disc read failed. Open and close the lid to retry.");
        }
    }
    else
        set_msg(st.disc.disc_type == CD_GDROM ? "GD-ROM ready." : "Disc ready. Swap to a GD-ROM.");
}

static void move_cursor(int delta) {
    int n = list_len();
    if(n == 0) return;

    st.cursor += delta;
    fix_scroll();
}

/* disc.tracks[i] の CDDA を鳴らす。鳴らせたら true */
static bool play_cdda_track(int i, uint64_t now) {
    if(i < 0 || i >= st.disc.count) return false;

    const track_t *t = &st.disc.tracks[i];
    if(!t->is_audio) {
        set_msg("Data track - cannot play.");
        return false;
    }

    if(st.play_state != PS_STOPPED && st.play_kind == PK_ADX)
        stop_playback();

    play_result_t r = disc_play_track(t, 0);
    if(r == PLAY_FAILED) {
        set_msg("CDDA play failed (see log).");
        st.play_state = PS_STOPPED;
        st.playing_index = -1;
        return false;
    }

    (void)now;
    start_play_state(PK_CDDA, i, track_frames(t) * 1000 / 75, false, timer_ms_gettime64());
    set_msg(r == PLAY_OK_TRACKS ? "Playing." : "Playing (sector mode).");
    return true;
}

static void play_selected(uint64_t now) {
    if(st.view != VIEW_TRACKS)
        play_adx(now);
    else
        play_cdda_track(st.cursor, now);
}

/* ---- 前後の曲・再生モード -----------------------------------------------

   「並び」は再生中の曲の種類で決める (表示中の一覧とは関係ない):
     CDDA                   オーディオトラック (ディスクの順)
     ISO9660 上の ADX       ISO9660 上の ADX 全部 (ADX の一覧の順)
     AFS の中の ADX         同じ AFS の中の ADX */

static int s_plist[MAX_AUDIO_FILES];

static int build_playlist(play_kind_t kind, int index) {
    int n = 0;

    if(kind == PK_CDDA) {
        for(int i = 0; i < st.disc.count; i++)
            if(st.disc.tracks[i].is_audio)
                s_plist[n++] = i;
        return n;
    }

    const afile_t *fs = st.files.files;
    if(fs[index].depth == 0) {
        for(int i = 0; i < st.files.count; i++)
            if(fs[i].depth == 0 && fs[i].kind == AFILE_ADX && fs[i].valid)
                s_plist[n++] = i;
    }
    else {
        int p = index;
        while(p > 0 && fs[p].depth == 1)    /* 親の AFS */
            p--;
        for(int i = p + 1; i < st.files.count && fs[i].depth == 1; i++)
            if(fs[i].kind == AFILE_ADX && fs[i].valid)
                s_plist[n++] = i;
    }
    return n;
}

/* 並びの中で index から dir (+1 / -1) 進んだ曲。wrap で端から反対の端へ。
   random なら今の曲以外からランダム。なければ -1 */
static int pick_neighbor(play_kind_t kind, int index, int dir, bool wrap, bool random) {
    int n = build_playlist(kind, index);
    int pos = -1;

    if(n == 0)
        return -1;
    for(int k = 0; k < n; k++)
        if(s_plist[k] == index) { pos = k; break; }

    if(random) {
        if(n == 1)
            return s_plist[0];
        int r = rand() % (n - 1);           /* 今の曲を除いた n-1 曲から選ぶ */
        if(pos >= 0 && r >= pos)
            r++;
        return s_plist[r];
    }

    int next = (pos < 0) ? 0 : pos + dir;
    if(next < 0 || next >= n) {
        if(!wrap)
            return -1;
        next = (next < 0) ? n - 1 : 0;
    }
    return s_plist[next];
}

/* 再生中の曲が見えている一覧なら、カーソルをその行に合わせる */
static void follow_cursor(void) {
    if(st.play_state == PS_STOPPED || st.playing_index < 0)
        return;
    if(st.play_kind == PK_CDDA && st.view == VIEW_TRACKS)
        st.cursor = st.playing_index;
    else if(st.play_kind == PK_ADX && st.view != VIEW_TRACKS) {
        for(int r = 0; r < st.view_count; r++)
            if(st.view_idx[r] == st.playing_index) { st.cursor = r; break; }
    }
    fix_scroll();
}

static bool play_index(play_kind_t kind, int index, uint64_t now) {
    bool ok = (kind == PK_CDDA) ? play_cdda_track(index, now) : play_adx_file(index, now);
    if(ok)
        follow_cursor();
    return ok;
}

/* 曲が鳴り終わったとき: 再生モードに従って次を決める */
static void on_track_end(uint64_t now) {
    play_kind_t kind = st.play_kind;
    int idx = st.playing_index;
    int next = -1;

    /* 状態を「停止」にするなら音も止める (終わりの判定が間違っていても、鳴ったまま
       停止の扱いになって B などが効かなくならないように) */
    if(kind == PK_ADX)
        adx_stop();
    else
        disc_stop();
    st.play_state = PS_STOPPED;
    st.playing_index = -1;

    switch(st.play_mode) {
        case PM_REPEAT_ONE: next = idx; break;
        case PM_ALL:        next = pick_neighbor(kind, idx, +1, false, false); break;
        case PM_REPEAT_ALL: next = pick_neighbor(kind, idx, +1, true, false); break;
        case PM_RANDOM:     next = pick_neighbor(kind, idx, +1, true, true); break;
        default:            break;
    }
    sdlog_printf("end: mode=%s kind=%d index=%d -> next=%d\n",
                 ui_mode_name(st.play_mode), kind, idx, next);

    if(next < 0 || !play_index(kind, next, now))
        set_msg("Finished.");
}

/* L / R の短押し: 前 / 次の曲。前は、3 秒以上鳴っていたら今の曲の頭から */
#define SKIP_RESTART_MS 3000
static void skip_track(int dir, uint64_t now) {
    if(st.play_state == PS_STOPPED || st.playing_index < 0) {
        set_msg("Nothing playing (A: play).");
        return;
    }

    play_kind_t kind = st.play_kind;
    int idx = st.playing_index, next;

    if(dir < 0 && ui_elapsed_ms(&st, now) >= SKIP_RESTART_MS)
        next = idx;
    else
        next = pick_neighbor(kind, idx, dir, true, dir > 0 && st.play_mode == PM_RANDOM);
    sdlog_printf("skip: dir=%d kind=%d index=%d -> %d\n", dir, kind, idx, next);
    if(next >= 0)
        play_index(kind, next, now);
}

/* L / R の長押し: SEEK_REPEAT_MS ごとに SEEK_STEP_MS ずつ戻す / 進める (約 8 倍速) */
#define SEEK_HOLD_MS    500
#define SEEK_REPEAT_MS  250
#define SEEK_STEP_MS    2000
static uint32_t s_seek_pos;     /* 長押しの間は前回移った位置から数える
                                   (CDDA はサブコードが移る前の位置を返すことがあるため) */
static void seek_step(int dir, uint64_t now, bool first) {
    if(st.play_state != PS_PLAYING || st.playing_index < 0)
        return;

    uint32_t base = first ? ui_elapsed_ms(&st, now) : s_seek_pos;
    int64_t t = (int64_t)base + dir * SEEK_STEP_MS;
    int64_t last = (int64_t)st.play_total_ms - 1000;   /* 終わりの直前まで */
    if(t > last) t = last;
    if(t < 0)    t = 0;

    uint32_t pos = (uint32_t)t;
    if(st.play_kind == PK_CDDA) {
        const track_t *tr = &st.disc.tracks[st.playing_index];
        uint32_t fad = tr->fad_start + pos * 75 / 1000;
        int rv = disc_play_from(tr, fad);
        if(first || rv != 0)
            sdlog_printf("seek: cdda track %d fad=%lu -> %d\n", tr->number,
                         (unsigned long)fad, rv);
        st.play_pos_ms    = pos;
        st.play_pos_valid = true;
        s_pos_guard_until = now + POS_END_GUARD_MS;
    }
    else if(!adx_can_seek()) {
        if(first) {
            sdlog_printf("seek: not supported for this file\n");
            set_msg("Seek not supported (movie).");
        }
        return;
    }
    else {
        pos = adx_seek_ms(pos);
        if(first)
            sdlog_printf("seek: adx -> %lu ms\n", (unsigned long)pos);
    }

    /* 経過時間の基準を移った位置に合わせる (移るのに時間がかかることがあるので今の時刻で) */
    now = timer_ms_gettime64();
    s_seek_pos = pos;
    st.play_started_ms = now - pos;
    st.paused_total_ms = 0;
    s_vis_next = now;

    char m[40];
    snprintf(m, sizeof(m), "%s %02lu:%02lu", dir < 0 ? "<<" : ">>",
             (unsigned long)(pos / 60000), (unsigned long)(pos / 1000 % 60));
    set_msg(m);
}

/* L / R トリガーの状態 (アナログ値なので、押す >128 と離す <64 の間にすき間を置く)。
   PSP の L / R がこの ltrig / rtrig として届くかは未検証 */
typedef struct {
    bool     down;
    bool     seeking;      /* 長押しで早送り・早戻し中 */
    uint64_t down_at;
    uint64_t last_seek;
} trig_t;

static bool handle_trigger(trig_t *tg, int value, int dir, uint64_t now) {
    if(!tg->down) {
        if(value > 128) {
            tg->down = true;
            tg->seeking = false;
            tg->down_at = now;
        }
        return false;
    }

    if(value < 64) {                        /* 離した */
        tg->down = false;
        if(tg->seeking) {
            sdlog_printf("seek: released at %lu ms\n", (unsigned long)ui_elapsed_ms(&st, now));
            set_msg(st.play_state == PS_PLAYING ? "Playing." : "");
        }
        else
            skip_track(dir, now);
        return true;
    }

    if(!tg->seeking && now - tg->down_at >= SEEK_HOLD_MS && st.play_state == PS_PLAYING) {
        tg->seeking = true;
        tg->last_seek = now;
        seek_step(dir, now, true);
        return true;
    }
    if(tg->seeking && now - tg->last_seek >= SEEK_REPEAT_MS) {
        tg->last_seek = now;
        seek_step(dir, now, false);
        return true;
    }
    return false;
}

static void toggle_pause(uint64_t now) {
    (void)now;
    if(st.play_state == PS_PLAYING) {
        if(st.play_kind == PK_ADX) adx_pause(); else disc_pause();
        st.play_state = PS_PAUSED;
        st.pause_began_ms = timer_ms_gettime64();   /* play_started_ms と同じ時計で取る */
    }
    else if(st.play_state == PS_PAUSED) {
        if(st.play_kind == PK_ADX) adx_resume(); else disc_resume();
        st.play_state = PS_PLAYING;
        uint64_t t = timer_ms_gettime64();
        if(t > st.pause_began_ms)
            st.paused_total_ms += t - st.pause_began_ms;
    }
}

int main(int argc, char **argv) {
    uint32_t prev = 0;
    trig_t trig_l = { 0 }, trig_r = { 0 };
    uint64_t last_draw = 0;
    bool dirty = true;

    (void)argc; (void)argv;

    /* SD カードアダプタはシリアル (SCIF) を使うので、デバッグ出力はシリアルに出さない */
    dbgio_dev_select("null");

    /* 終了したら本体メニュー (BIOS) に戻る。既定の ARCH_EXIT_RETURN は呼び出し元へ戻るが、
       ローダーから .bin を実行するとローダーは上書きされていて戻れず、画面が真っ暗に
       なった (実機で確認)。本体メニューからディスクを起動し直せる */
    arch_set_exit_path(ARCH_EXIT_MENU);

    memset(&st, 0, sizeof(st));
    st.playing_index = -1;
    st.play_mode = PM_SINGLE;
    srand((unsigned)timer_us_gettime64());    /* ランダム再生用 */

    ui_init();
    st.sd_ok = sdlog_init();
    if(adx_init() != 0)
        set_msg("Sound stream init failed (ADX disabled).");
    else
        set_msg("Open the lid and insert a GD-ROM.");

    /* PSP2DC アダプタを探す (メモリーカードのユニットごとに最大 0.5 秒) */
    psp_ui_init();
    st.psp_ok = psp_ui_connected();

    for(;;) {
        uint64_t now = timer_ms_gettime64();

        /* ディスク交換の検出 */
        if(disc_status() == CD_STATUS_OPEN && st.play_state != PS_STOPPED) {
            if(st.play_kind == PK_ADX)
                adx_stop();
            st.play_state = PS_STOPPED;
            st.playing_index = -1;
            dirty = true;
        }
        if(disc_status() == CD_STATUS_OPEN)
            s_retry_at = 0;               /* ふたが開いたら再試行はやめる (閉めたら poll で検出) */
        if(disc_poll_changed()) {
            s_retry_count = 0;
            rescan(now);
            dirty = true;
        }
        else if(s_retry_at && now >= s_retry_at) {
            s_retry_at = 0;
            rescan(now);
            dirty = true;
        }

        /* 入力 (押された瞬間だけ反応) */
        maple_device_t *dev = maple_enum_type(0, MAPLE_FUNC_CONTROLLER);
        if(dev) {
            cont_state_t *c = (cont_state_t *)maple_dev_status(dev);
            if(c) {
                uint32_t b = c->buttons;
                uint32_t pressed = b & ~prev;
                prev = b;

                /* A+B+X+Y+START 同時押しで終了 */
                if((b & CONT_RESET_BUTTONS) == CONT_RESET_BUTTONS)
                    break;

                if(pressed & CONT_DPAD_UP)    { move_cursor(-1); dirty = true; }
                if(pressed & CONT_DPAD_DOWN)  { move_cursor(+1); dirty = true; }
                if(pressed & CONT_DPAD_LEFT)  { move_cursor(-UI_LIST_ROWS); dirty = true; }
                if(pressed & CONT_DPAD_RIGHT) { move_cursor(+UI_LIST_ROWS); dirty = true; }
                if(pressed & CONT_A)          { play_selected(now); dirty = true; }
                if(pressed & CONT_B) {
                    /* 停止の扱いでも CDDA が鳴っていることがあるので、そのときも止める */
                    if(st.play_state == PS_STOPPED)
                        disc_stop();
                    stop_playback();
                    set_msg("Stopped.");
                    dirty = true;
                }
                if(pressed & CONT_START)      { toggle_pause(now); dirty = true; }
                if(pressed & CONT_X) {     /* Tracks → ADX → AFS → Tracks */
                    st.view = (view_t)((st.view + 1) % VIEW_COUNT);
                    st.cursor = 0;
                    st.scroll = 0;
                    ui_rebuild_view(&st);
                    dirty = true;
                }

                /* Y: 再生モードの切り替え (ディスクのスキャンはふたの開け閉めで自動) */
                if(pressed & CONT_Y) {
                    st.play_mode = (play_mode_t)((st.play_mode + 1) % PM_COUNT);
                    char m[40];
                    snprintf(m, sizeof(m), "Mode: %s", ui_mode_name(st.play_mode));
                    set_msg(m);
                    sdlog_printf("input: mode -> %s\n", ui_mode_name(st.play_mode));
                    dirty = true;
                }

                /* L / R: 短押しで前 / 次の曲、長押しで早戻し / 早送り */
                if(handle_trigger(&trig_l, c->ltrig, -1, now)) dirty = true;
                if(handle_trigger(&trig_r, c->rtrig, +1, now)) dirty = true;
            }
        }

        /* ADX: 先読みと AICA への供給 */
        adx_update();

        /* CDDA の再生位置 (サブコード) */
        bool cdda_ended = false;
        if(st.play_state != PS_STOPPED && st.play_kind == PK_CDDA &&
           st.playing_index >= 0 && now >= s_pos_next) {
            s_pos_next = now + POS_POLL_MS;
            cdda_ended = update_cdda_position(now);
            if(cdda_ended)
                sdlog_printf("subcode: track %d ended\n",
                             st.disc.tracks[st.playing_index].number);
        }

        /* 曲の終わり。ADX はデコーダが鳴り終えたら、CDDA はサブコードが終了を示したら。
           サブコードで位置が一度も読めていない CDDA は、経過時間がトラック長を超えたら */
        if(st.play_state == PS_PLAYING && st.playing_index >= 0) {
            bool done;
            if(st.play_kind == PK_ADX)
                done = adx_finished();
            else {
                /* 再生開始の時刻 (play_started_ms) は鳴り始めたときに取り直すので、ループの頭の
                   now より後のことがある。そのまま引くと符号なしで巨大な値になり、再生した直後に
                   「終わった」と判定していた (CDDA が鳴ったまま停止の扱いになり、L/R・B が
                   効かず、ALL では次の曲へ進んだ。実機のログで確認)。マイナスは 0 にする */
                uint64_t base = st.play_started_ms + st.paused_total_ms;
                uint64_t el = (now > base) ? (now - base) / 1000 : 0;
                if(s_pos_ever_valid)    /* 途中でサブコードが読めなくなったときの保険で +5 秒 */
                    done = cdda_ended || el > st.play_total_ms / 1000 + 5;
                else
                    done = el > st.play_total_ms / 1000 + 1;
            }
            if(done) {
                on_track_end(now);
                dirty = true;
            }
        }

        /* ビジュアライザー: ADX の再生中だけ (一時停止中は止めたまま出しておく) */
        bool vis_updated = false;
        bool vis_on = st.play_kind == PK_ADX && st.play_state != PS_STOPPED;
        if(vis_on != st.vis_on) {
            st.vis_on = vis_on;
            dirty = true;
        }
        if(vis_on && st.play_state == PS_PLAYING && now >= s_vis_next) {
            s_vis_next = now + VIS_MS;
            uint8_t lv[VIS_BANDS];
            if(adx_vis_levels(ui_elapsed_ms(&st, now), lv)) {
                vis_updated = true;
                for(int i = 0; i < VIS_BANDS; i++) {
                    int down = st.vis[i] > VIS_DECAY ? st.vis[i] - VIS_DECAY : 0;
                    st.vis[i] = (uint8_t)(lv[i] > down ? lv[i] : down);
                }
                if(++s_vis_count == 1000 / VIS_MS) {
                    char hex[VIS_BANDS * 3 + 1];
                    for(int i = 0; i < VIS_BANDS; i++)
                        snprintf(hex + i * 3, 4, "%02x ", st.vis[i]);
                    sdlog_printf("vis: levels at 1s: %s\n", hex);
                }
            }
        }

        /* 再描画: 変化があったとき + 再生中は 0.5 秒ごと (経過時間表示)。
           それ以外でビジュアライザーが変わったときはその部分だけ */
        if(dirty || (st.play_state == PS_PLAYING && now - last_draw >= 500)) {
            ui_draw(&st, now);
            last_draw = now;
            dirty = false;
        }
        else if(vis_updated)
            ui_draw_vis(&st);

        vid_waitvbl();

        /* PSP2DC: 1 フレームに 1 回。PSP の画面の更新 (変わったところだけ送られる) */
        psp_ui_update(&st, now);
        if(psp_ui_connected() != st.psp_ok) {
            st.psp_ok = psp_ui_connected();
            dirty = true;
        }

    }

    stop_playback();
    psp_ui_shutdown();
    sdlog_printf("exit\n");
    sdlog_shutdown();
    return 0;
}
