# 第三者コードの出典とライセンス

DC Audio Track Player のライセンス本文は [LICENSE](LICENSE) を参照してください。同梱したコード、およびリンクされる外部ライブラリの表記を以下に記載します。

## 同梱したコード

| 出典 | 利用箇所 | ライセンスと表記 |
|---|---|---|
| [pleft/PSP2DC](https://github.com/pleft/PSP2DC/tree/650a899aa187df5e9e057c1de4b712354143cda2) の libpsp2dc 1.0 | PSP2DC アダプタとの通信。[third_party/psp2dc](third_party/psp2dc/) に変更せずに同梱。 | MIT。[著作権表示とライセンス](third_party/psp2dc/LICENSE) |

## リンクされる外部ライブラリ

| 出典 | 利用箇所 | ライセンスと表記 |
|---|---|---|
| [KallistiOS](https://github.com/KallistiOS/KallistiOS/tree/5e89c26a2cef753c72d1a13b697335a0c639f3c4) | 起動コード、GD-ROM・サウンド・画面・コントローラの制御、スレッドなど。 | KOS License（BSD-3-Clause 相当）。[著作権表示とライセンス](licenses/kallistios.txt)。著作権者の一覧は KallistiOS の `AUTHORS`。 |
| KallistiOS の addons の libkosfat | SD カード（FAT）へのログ出力。 | KOS License。[著作権表示とライセンス](licenses/kallistios.txt) |
| SH-4 用 GCC 15.2.0 ツールチェーン（[dreamcast-sdk](https://hub.docker.com/r/kazade/dreamcast-sdk)） | Newlib の標準 C ライブラリ・数学関数と GCC ランタイム。 | Newlib は各ファイルのライセンス（BSD 系など）。GCC ランタイムには GPL v3 と GCC Runtime Library Exception 3.1 が適用。 |

## 参考にした資料

以下はコードを取り込まず、形式の資料として参考にしました。

| 出典 | 参考にした内容 |
|---|---|
| [vgmstream](https://github.com/vgmstream/vgmstream) | ADX・SPSD・Yamaha ADPCM・SFD の形式 |
| KallistiOS の `utils/makeip` | IP.BIN のメーカーロゴ（MR 形式） |
