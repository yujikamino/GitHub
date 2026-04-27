# 漢字読み動画 自動生成ツール プラン

## 目的
スキャンした学校のドリルや印刷物(縦書き)から漢字を抽出し、
「漢字を表示 → AI音声で読みを発声」する学習動画を自動生成するツール。

## 動画仕様(確定要件)

- **1動画 = 10問 / 5分以内**
- **背景**: 白(シンプル)
- **BGM**: フリー素材を低音量で常時再生(無音回避)
- **音声キャラ**: 希望なし(VOICEVOX のデフォルトで可)
- **最終運用環境**: Windows
- **動画編集ソフト所有**: Premiere Pro / Final Cut / DaVinci Resolve
  - ただし基本は Python で完全自動生成し、追加演出が必要な時だけ編集ソフトを使う方針

## タイミング設計(1問あたり 約25秒)

```
[0:00-0:05] イントロ「次の漢字の読みは?」(タイトル + BGMフェードイン)

[各問 約25秒] × 10問:
  ├─ 0-3秒   : 問題番号 + 漢字を中央に大きく表示(無音、考える時間)
  ├─ 3-6秒   : カウントダウン 3,2,1(任意、小さく)
  ├─ 6-10秒  : 「正解は…」+ AI音声で読み上げ
  ├─ 10-12秒 : ふりがな(ひらがな)を漢字の上に表示
  └─ 12-15秒 : 次へ切替の余白

[最後 5秒] エンディング
```

合計 ≒ 4〜5分。表示時間は設定ファイルで変更可能にする。

## 技術スタック

| 役割 | 採用技術 | 備考 |
|---|---|---|
| 開発言語 | Python 3.11+ | |
| OCR(縦書き) | Google Cloud Vision (`document_text_detection`) | 縦書き精度が高い。月1000枚まで無料枠あり |
| 形態素解析・読み付与 | pykakasi | OCR結果に読みが無い場合のフォールバック |
| TTS(AI音声) | VOICEVOX(ローカルHTTP API) | 無料・商用可・日本語特化。デフォルト「ずんだもん」等 |
| 動画組立 | MoviePy(内部 FFmpeg) | mp4直接出力 |
| BGM | フリー素材(DOVA-SYNDROME等)を `assets/bgm/` に配置 | 音量 -20dB 程度で合成 |
| フォント | 源ノ角ゴシック等のフリーフォント同梱 | |

## ディレクトリ構成

```
kanji-video-generator/
├─ input/
│   ├─ scans/              # スキャン画像をここに置く
│   └─ questions.csv       # 手動補正後の問題リスト
├─ assets/
│   ├─ bgm/                # BGM (mp3/wav)
│   └─ fonts/              # フォント
├─ output/
│   ├─ audio/              # 生成音声 wav
│   └─ video/              # 完成 mp4
├─ src/
│   ├─ ocr.py              # スキャン → CSV
│   ├─ tts.py              # CSV → wav (VOICEVOX)
│   ├─ video.py            # CSV + wav + BGM → mp4
│   └─ config.py           # タイミング・色・フォント設定
├─ main.py                 # 一括実行
└─ requirements.txt
```

## 入力CSVスキーマ(`input/questions.csv`)

```csv
no,kanji,reading,example
1,漢字,かんじ,日本語の漢字を学ぶ
2,勉強,べんきょう,毎日勉強する
...
```

- `no`: 問題番号
- `kanji`: 表示する漢字(熟語可)
- `reading`: 正解のひらがな読み(TTSにも利用)
- `example`: 例文(任意、字幕等で使う場合)

## 運用ワークフロー

1. スキャン画像を `input/scans/` に投入
2. `python main.py ocr` 実行
   - OCRで `questions.csv` を生成
   - **目視で誤読を修正(ここだけ手動工程)**
3. `python main.py build` 実行
   - VOICEVOX で読み上げ wav を生成
   - MoviePy で動画組立 → `output/video/lesson_YYYYMMDD.mp4`
4. 必要なら DaVinci Resolve / Premiere Pro で追加演出

## 残タスク(次セッションで決定すること)

1. **OCR方式の確定**
   - 案A: Google Cloud Vision(高精度・要APIキー・課金設定)
   - 案B: 最初は CSV 手入力で MVP を作り、OCRは後回し
2. **VOICEVOX セットアップ**
   - Windows 側にインストール済みかどうか
   - 未導入なら開発時は `gTTS` 等で代用
3. **開発・実行環境の切り分け**
   - Linuxで開発 → Windowsで実行 か、Windowsで完結か
   - 両OS対応で書く方針(パス区切り、フォントパス等を抽象化)
4. **BGM の用意**
   - フリー素材の選定とライセンス確認
5. **フォントの選定**
   - 漢字表示用に視認性の高いフォント(源ノ角ゴシック / Noto Sans JP 等)

## 次セッションの開始時にやること

1. 新しい作業フォルダを用意(例: `C:\Users\<user>\kanji-video-generator\`)
2. このリポジトリをcloneするか、本ファイルだけコピー
3. Claude Code を起動し、最初のメッセージで以下のように伝える:

   ```
   kanji-video-generator-plan.md を読んでプランを把握してから、
   骨組み(ディレクトリ構成、main.py、config.py、requirements.txt)
   から実装を始めてください。
   ```

4. 上記「残タスク」のうち、決まっているものから順に回答

## 開発の最小スタート(MVP)

OCRやBGMを後回しにして、最小構成で動くものを先に作るなら以下の順:

1. `requirements.txt` と `config.py` を整備
2. `input/questions.csv` を手書きで3問だけ用意
3. VOICEVOX で読み上げ wav 生成 (`tts.py`)
4. MoviePy で「白背景 + 漢字テキスト3秒 + 音声再生」のシンプル動画を出力 (`video.py`)
5. 動作確認後、BGM・ふりがな表示・OCR を順次追加

これで 1日で「とりあえず動く」状態にできる想定。
