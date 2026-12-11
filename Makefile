#
# DC Audio Track Player - KallistiOS Makefile
#

TARGET = gdplayer.elf

OBJS = src/main.o \
       src/adx.o \
       src/discmeta.o \
       src/vis.o \
       src/gdrom.o \
       src/isoscan.o \
       src/sdlog.o \
       src/sfd.o \
       src/ui.o \
       src/psp_ui.o \
       third_party/psp2dc/psp2dc.o

# third_party/psp2dc: PSP2DC companion ライブラリ (pleft/PSP2DC, MIT。SOURCE.md 参照)
KOS_CFLAGS += -Wall -Wextra -std=gnu11 -Ithird_party/psp2dc

# デバッグビルド (make DEBUG=1): テレビ画面の最下行に SD ログの状態を出す
ifeq ($(DEBUG),1)
KOS_CFLAGS += -DGDPLAYER_DEBUG
endif

# 同梱ライブラリはそのまま使い、その 1 ファイルだけ -Wextra の初期化子の警告を止める
# (psp2dc.c の "fo = { 0, PSP2DC_FILE_NONE }"。残りのフィールドが 0 になるので害はない)
third_party/psp2dc/psp2dc.o: KOS_CFLAGS += -Wno-missing-field-initializers

all: rm-elf $(TARGET)

include $(KOS_BASE)/Makefile.rules

clean: rm-elf
	-rm -f $(OBJS) $(DEBUG_ELF) gdplayer.bin 1ST_READ.BIN gdplayer.cdi

rm-elf:
	-rm -f $(TARGET)

# SD カード (FAT) 用に libkosfat をリンクする。
# SD アダプタ (シリアル) は読み込みが遅いので、SD に置く $(TARGET) はデバッグ情報を除く
# (約 2.3MB → 300KB)。ELF ローダーによってはシンボル表を要求するため
# ("elf contains no object string table")、--strip-debug でシンボル表は残す。
# デバッグ情報付きは $(DEBUG_ELF) に残す。
DEBUG_ELF = gdplayer-debug.elf

$(TARGET): $(OBJS)
	kos-cc -o $(DEBUG_ELF) $(OBJS) -lkosfat
	$(KOS_STRIP) --strip-debug -o $(TARGET) $(DEBUG_ELF)

# dcload がある場合: make run
run: $(TARGET)
	$(KOS_LOADER) $(TARGET)

# CD-R 用の非スクランブル BIN (必要な場合のみ)
bin: $(TARGET)
	$(KOS_OBJCOPY) -R .stack -O binary $(TARGET) gdplayer.bin

# CD-R 用の自動起動ディスク (MIL-CD 対応の本体なら無改造で起動できる。実機で確認済み)。
# KOS 同梱の mkdcdisc が、スクランブル・IP.BIN・ISO9660・CDI (DiscJuggler 形式) をまとめて作る。
# 中身はスクランブル前の gdplayer.bin と同じ。
# -N: データトラックの詰め物をしない (既定では外周に寄せるため約 740MB になる。
#     プログラムは約 300KB なので読み込みの速さは問題にならない)
CDI_TITLE = DC Audio Track Player
cdi: bin
	mkdcdisc --no-banner --allow-overwrite -N -b gdplayer.bin -n "$(CDI_TITLE)" -o gdplayer.cdi

.PHONY: all clean rm-elf run bin cdi
