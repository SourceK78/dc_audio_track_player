# DC Audio Track Player

## プロジェクト概要

ドリームキャスト実機で、GD-ROM に収録された音楽を一覧表示して再生する homebrew です。  
CDDA トラックに加え、GD-ROM の高密度領域にある ADX などの音声ファイルを検索して再生できます。  
[PSP2DC](https://github.com/pleft/PSP2DC) のアダプタで PSP をつなぐと、PSP の画面にも一覧と再生状態を表示します。

## 対応している音声

| 種類 | 内容 |
|---|---|
| CDDA | 低密度領域・高密度領域のオーディオトラック |
| ADX | 標準の ADX（type 3、4bit、1〜2ch）。ループ情報に対応 |
| AFS | 中に入っている ADX / SPSD を一覧に展開して再生 |
| SPSD | AICA ADPCM（`.STR` などの単体ファイルと AFS の中身） |
| SFD | ムービーの音声だけを再生（映像は出しません） |
| WAV | PCM 16bit / 8bit、Yamaha ADPCM のモノラル（未検証） |

画面には、ディスクのタイトル・品番・何枚目か（IP.BIN から取得）と、ディスクの画像（`0GDTEX.PVR` またはメーカーロゴ）、ADX 再生中のビジュアライザーを表示します。

## 使い方

1. `gdplayer.bin` を SD カードなどから起動するか、`gdplayer.cdi` を焼いた CD-R から起動します（CD-R からの起動は MIL-CD 対応の本体が必要です）。
2. 起動するとまず、そのとき入っているディスク（起動に使ったディスク）を読み込みます。
3. ふたを開けて再生したい GD-ROM に入れ替え、ふたを閉じると、自動でディスクを読み込んで一覧を表示します。ディスクを入れ替えるたびに読み直します。

ローダーによっては `gdplayer.elf` を起動できないことがあります。その場合は `gdplayer.bin` を使ってください。

SD カードアダプタを挿していると、SD カードのルートの `gdplayer.log` に動作ログを追記します。

### 操作

| ボタン | 動作 |
|---|---|
| 十字キー 上 / 下 | カーソル移動 |
| 十字キー 左 / 右 | 1 ページ移動 |
| A | 再生。AFS の行では中身を開く / 閉じる |
| B | 停止 |
| START | 一時停止 / 再開 |
| X | 一覧の切り替え（Tracks → ADX → AFS） |
| Y | 再生モードの切り替え（SINGLE → ALL → REPEAT1 → REPEAT → RANDOM） |
| L / R（短押し） | 前の曲 / 次の曲 |
| L / R（長押し） | 早戻し / 早送り |
| A + B + X + Y + START | 終了（本体メニューに戻ります） |

PSP2DC を使う場合、PSP のボタンはそのままコントローラとして使えます。PSP をつないだまま本体の電源を切ると PSP が止まることがあるため、電源を切る前に終了操作をしてください。

## ビルド

[KallistiOS](https://github.com/KallistiOS/KallistiOS)（2.3 系）でビルドします。Docker の `kazade/dreamcast-sdk` イメージを使う場合:

```sh
./scripts/build.sh          # gdplayer.elf / gdplayer.bin
./scripts/build.sh cdi      # CD-R 用の gdplayer.cdi も作る
```

Windows では、WSL の Ubuntu に Docker（`docker.io`）を入れておき、次を実行します。

```powershell
powershell -ExecutionPolicy Bypass -File scripts\build.ps1 [-Cdi] [-DebugBuild]
```

KallistiOS を手元に入れてある場合は `. /opt/toolchains/dc/kos/environ.sh && make bin` でもビルドできます。SD カードへのログ出力のため、KallistiOS の addons（`libkosfat`）をリンクします。

## 既知の制限

- ADX と CDDA は同時に鳴らせません。ディスクの読み込み中（スキャン、AFS を開くとき）は再生が止まります。
- 暗号化 ADX、ADX type 4、AHX、AIX、PCM の SPSD には対応していません。
- SFD の音声は早送り・早戻しできません。
- ビジュアライザーは ADX 系の再生中だけ動きます（CDDA の音はプログラムから読めないため）。
- 一覧に出せるのは 1024 件まで、AFS の中身は先頭 4096 件までです。

## 謝辞

PSP を第 2 画面にする PSP2DC と libpsp2dc を開発した pleft と PSP2DC の開発者に感謝します。[PSP2DC](https://github.com/pleft/PSP2DC)

ドリームキャスト用の開発環境 KallistiOS と libkosfat の開発者、およびビルド用の Docker イメージ dreamcast-sdk の開発者に感謝します。[KallistiOS](https://github.com/KallistiOS/KallistiOS) · [dreamcast-sdk](https://hub.docker.com/r/kazade/dreamcast-sdk)

ADX・SPSD・SFD などの形式は、vgmstream の実装と資料を参考にしました。vgmstream の開発者に感謝します。[vgmstream](https://github.com/vgmstream/vgmstream)

## ライセンス

本プロジェクトは **MIT License** です。第三者のコードには各出典のライセンスと著作権表示が適用されます。[ライセンス本文](LICENSE) · [第三者コードの表記](THIRD_PARTY_NOTICES.md)
