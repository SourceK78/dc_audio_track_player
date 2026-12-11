/* sdlog.c - SD カード (FAT) へのログ出力

   - ログファイルは起動時に 1 回だけ開き、末尾に移動してから書き足す。
     KOS の VFS も libkosfat も O_APPEND を処理しないので、newlib の fopen("a") は使わない。
   - libkosfat は close しても書き出さない (キャッシュから追い出されるかアンマウントまで保留)。
     電源断でもログが残るよう、書き込みごとに fs_fat_sync() でカードに書き出す。
     シリアル接続の SD なので、行数の多いスキャン中は遅くなる (未計測)。
   - 書けたかどうかをテレビ画面でも確かめられるよう、状態を sdlog_status() で返す。 */
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <kos/fs.h>
#include <dc/sd.h>
#include <fat/fs_fat.h>

#include "sdlog.h"

static kos_blockdev_t s_dev;
static bool     s_ok = false;
static file_t   s_fd = FILEHND_INVALID;
static sdlog_status_t s_st;

static void fail(const char *stage, int rv) {
    s_st.stage    = stage;
    s_st.last_rv  = rv;
    s_st.last_errno = errno;
}

bool sdlog_init(void) {
    uint8_t part_type = 0;
    int rv;

    memset(&s_st, 0, sizeof(s_st));
    s_st.stage = "ok";

    if((rv = sd_init()) != 0) {
        fail("sd_init", rv);
        return false;
    }

    if((rv = sd_blockdev_for_partition(0, &s_dev, &part_type)) != 0) {
        fail("partition", rv);
        sd_shutdown();
        return false;
    }
    s_st.part_type = part_type;

    if((rv = fs_fat_init()) != 0) {
        fail("fat_init", rv);
        sd_shutdown();
        return false;
    }

    if((rv = fs_fat_mount("/sd", &s_dev, FS_FAT_MOUNT_READWRITE)) != 0) {
        fail("mount", rv);
        fs_fat_shutdown();
        sd_shutdown();
        return false;
    }

    s_fd = fs_open(SDLOG_PATH, O_RDWR | O_CREAT);
    if(s_fd == FILEHND_INVALID) {
        fail("open", -1);
        fs_fat_unmount("/sd");
        fs_fat_shutdown();
        sd_shutdown();
        return false;
    }

    /* 既存のログの末尾から書き足す */
    s_st.start_size = fs_seek(s_fd, 0, SEEK_END);

    s_ok = true;
    /* どの版で動いたか分かるようにビルド日時も出す (このファイルをコンパイルした日時) */
    sdlog_printf("\n===== gdplayer start (build %s %s, part 0x%02x, log was %ld bytes) =====\n",
                 __DATE__, __TIME__, part_type, (long)s_st.start_size);
    return true;
}

void sdlog_shutdown(void) {
    if(!s_ok)
        return;
    fs_close(s_fd);
    s_fd = FILEHND_INVALID;
    fs_fat_unmount("/sd");      /* アンマウント時にも書き出される */
    fs_fat_shutdown();
    sd_shutdown();
    s_ok = false;
}

bool sdlog_available(void) {
    return s_ok;
}

const sdlog_status_t *sdlog_status(void) {
    return &s_st;
}

void sdlog_printf(const char *fmt, ...) {
    char buf[256];
    va_list ap;
    ssize_t n, w;

    if(!s_ok)
        return;

    va_start(ap, fmt);
    n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if(n <= 0)
        return;
    if(n >= (ssize_t)sizeof(buf))
        n = sizeof(buf) - 1;    /* 長すぎる行は切り詰める */

    w = fs_write(s_fd, buf, n);
    if(w != n) {
        fail("write", (int)w);
        return;
    }
    s_st.bytes_written += w;

    if(fs_fat_sync("/sd") != 0) {
        fail("sync", -1);
        return;
    }
    s_st.syncs++;
}
