# 小ファイルの性能とメモリ使用量

比較元は `178a055`（base）と Action が検証した同梱版（bundled）。
採用候補 `608600c`（owner）は 4 KiB チャンクに付けていた8バイトのヘッダと
共通の登録表・再利用表・mutex を削除。ChunkedVec が所有する領域を drop で
解放し、上限は atomic カウンタで維持。解放漏れはモジュール終了時に警告する。
従来の登録表による終了時の救済解放はなくなる。失敗した tar マウント、
遅延解放した clone、容量不足後のチャンク残数を回帰試験に追加した。

## 計測条件

GitHub-hosted Ubuntu 24.04 Linux 7.0、x86_64 と arm64 各2台、各5反復。
同じランナー・反復・処理で順序をランダム化し、10組の変化率の中央値を比較。
ext4 と tmpfs も同じ試験に含む。通常マウントで tree は501バイト×1万件、
churn は同期前に削除。npm は実パッケージの tar 展開、seq は64 MiB。
これらの total は syncfs と通常ファイル backing の明示的な fsync を含む。
SQLite は50トランザクションの時間。読み取り内容と SQLite integrity_check を検査。
デバイスの written は同居処理を含む。PMU は測定していない。

| 試験 | commit | 行数 | 内容 |
|---|---|---:|---|
| [index](https://github.com/yoshi-taka/tmpdskfs/actions/runs/52097180112) | f5aa0e7 | 700 | メタデータ直接索引、時刻更新の変更、両者併用 |
| [owner](https://github.com/yoshi-taka/tmpdskfs/actions/runs/52097481432) | f27441d | 700 | 空 extent の短絡、ヘッダ削除、両者併用 |
| [final](https://github.com/yoshi-taka/tmpdskfs/actions/runs/52097905819) | 281a819 | 500 | 製品候補単体、別途10万件のメモリ比較 |

直接索引で tree の合計は −1.6% / −2.3%。checkpoint 用と通常用で管理方法を
分ける負担がある。時刻更新と空 extent 短絡も時間差が小さく、3案は見送った。

## 最終比較

左が x86_64、右が arm64。正は時間増。旧同梱版には遅延割り当てや
同期保証の違いもある。旧版比の差を今回の変更の効果と解釈しないこと。

| 時間 | base 比 | bundled 比 |
|---|---:|---:|
| tree 合計 | −0.8% / −0.2% | +77.4% / +61.9% |
| churn 合計 | +0.1% / −1.9% | +40.4% / +19.9% |
| npm 合計 | −0.2% / 0.0% | +24.0% / +8.6% |
| seq 合計 | −0.7% / −1.4% | +48.4% / +18.8% |
| SQLite db | −3.1% / −0.8% | −52.1% / −39.0% |

base 比の backing 割り当て中央値は全処理で同じ。churn は両方とも0バイト。
旧同梱版は churn で5,042,176バイトを割り当てた。旧版比の tree は作成と同期の
両方が遅く、モジュール更新前の課題として残る。

10万件の別試験では書き込みプロセス専用の cgroup の memory.peak が
25.74 / 25.75 MiB 減少（各10/10組）。ホスト全体や別スレッドの使用量は含まない。
`memory` の列は mode、反復、peak、current、slab（バイト）、live chunks。
両版とも6,595チャンク。`owner/*/host` に記録した kmalloc_size_roundup は
4104→8192、4096→4096。モジュールの BSS も別途1.5 MiB減少した。

## 手動判定

研究ブランチのルートで実行する。ワークフローは `experiments/io-round/tiny-final.yml`
に退避し、CIには常設していない。

```sh
bun experiments/io-round/guard.mjs results/investigation/tiny-guard/final owner base
bun experiments/io-round/guard.mjs results/investigation/tiny-guard/final owner bundled
```

出力は中央値（ms）、組ごとの変化率の中央値、遅くなった組数。
暫定基準は時間が5%超増加かつ10組中8組以上で悪化、または base 比で
backing 割り当て中央値かピークメモリの差の中央値が増加した場合に終了コード1。
欠損・重複行もエラーになる。今回 base は0、bundled は1。統計的な有意性を示す検定ではない。
