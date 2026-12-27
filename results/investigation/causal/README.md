# 小ファイル作成と書き戻しの実験

対象は通常ファイルを backing に使う Linux 版。旧同梱版に対して
`6e3dc3d` が遅い理由を、空ファイルの生成、データ書き込み、上層の
`syncfs`、下層の `fsync` に分けて調べた。採用したのは
[`47c9f00`](https://github.com/yoshi-taka/tmpdskfs/commit/47c9f005239011074516d2159d59f6b585c4e71f)
の拡張属性（xattr）読み込み変更。遅延割り当て、権限確認、同期方式、
ディスク配置は維持した。署名済みモジュールの更新は含まない。

## 比較方法

GitHub-hosted Ubuntu 24.04、Linux 7.0 Azure。各 VM のカーネル、ビルド、
CPU、npm などは各ディレクトリの `host` に記録。x86_64 / arm64 の順に記す。
主試験では各アーキテクチャ4台、1台5反復。各反復内で処理と版の組を
シャッフル。各割合は同じ VM・反復の時間比から求めた変化率の中央値。
正は遅くなったことを示す。各20組は4台での反復なので、20台の独立標本と
みなせない。`paired.txt` に短縮した回数と各 VM 別の中央値を掲載した。
絶対時間の中央値の比は変化率の中央値と一致するとは限らない。

| 試験 | 実行時の研究ブランチ | 内訳 |
|---|---|---|
| [first](https://github.com/yoshi-taka/tmpdskfs/actions/runs/52100082051) | `78e81de` | 2,200件＋計測器付き56件。遅延割り当ての切り分け |
| [xattr](https://github.com/yoshi-taka/tmpdskfs/actions/runs/52100522192) | `a9a2f0c` | 2,160件＋計測器付き80件。修正の単独比較とVFS回帰試験 |
| [confirm](https://github.com/yoshi-taka/tmpdskfs/actions/runs/52101347367) | `47ecaee` | 別の各2台、500件。再読・SQLite・連続書き込み、メモリ、PMU |
| [repeat](https://github.com/yoshi-taka/tmpdskfs/actions/runs/52101738548) | `2068af1` | 別の各2台で10万件のメモリ再試験、同一バイナリ対照、384 MiB 制限 |

`base` は `6e3dc3d`、`bundled` は Action が検証した同梱版、`rc` は
`v0.1.0-rc3`（`10fa425`）、`candidate` は `47c9f00`。ext4 はホスト上、
tmpfs はメモリ上。ext4 の `syncfs` は同じマウントの他の処理も待つ。
各版の永続化保証は同一ではない。特に旧同梱版との比較だけで原因は決められない。

`phases.c` は1ディレクトリに1万件を排他的に作成し、各ファイルに1回書いて
閉じる（0 B は write なし）。半数または全件削除の試験は同期前に unlink。
`syncfs` 後に backing の `fsync` も実行。tmpdskfs の `syncfs` 自体は各ファイルの
`->fsync` を呼ばず、`->sync_fs` も未実装のため、この2段階を区別した。
計時外で残存ファイルに DONTNEED を要求し全バイト照合。完全なキャッシュ排除は
保証しない。`alloc` は backing の `st_blocks × 512`。物理 SSD 書き込み量は不明。

実データは ESLint、webpack、Express、React の依存ツリー。全16台でロックファイル
の SHA-256 は一致。`tar` はインストール済みツリーから作った GNU tar 展開、
`ci` はキャッシュ投入後の `npm ci --offline --ignore-scripts --no-audit --no-fund`。
両者の total はマウント、展開またはインストール、同期を含む。検証は
`diff -qr --no-dereference`。所有者・時刻・モードはこの比較の対象外。
ネットワーク取得、ライフサイクルスクリプト、アンマウント、CI全体は含まない。

## 拡張属性の影響

Linux 7.0 の [`file_modified` と `dentry_needs_remove_privs`](https://github.com/torvalds/linux/blob/v7.0/fs/inode.c#L2286-L2339)
から、[`cap_inode_need_killpriv`](https://github.com/torvalds/linux/blob/v7.0/security/commoncap.c)
が `security.capability` の有無を問い合わせる。対応する拡張属性ハンドラが
入った後の tmpdskfs は get/list で**属性が存在するかを調べる前**に64 KiBの
作業領域を確保していた。`tmpdskfs_xattr_load` で一度だけハンドルを取得し、
空ならそこで返し、存在すれば長さを検査してその分だけ確保するよう変更した。
属性を更新するときの新しい出力領域は従来どおり。権限検査の省略やキャッシュの
追加はない。空の一覧、欠落時の errno、長さ0と60,000の値、最後の属性の削除を
通常の回帰試験に追加した。

診断版で get/list の旧確保箇所と修正後の読み込み確保箇所に要求バイト数を記録。
501 B × 1万件は8台すべてで655,360,000 B（64 KiB × 1万回）→0。
空ファイルではどちらも0。これは繰り返し使われる一時領域の累積要求量で、
625 MiB の常駐メモリやディスク I/O を削減したという意味ではない。
属性名別の回数までは計測していない。

| 処理 | 修正前比 x86_64 / arm64 | 各20組中の短縮回数 |
|---|---:|---:|
| 空ファイル、同期まで | +0.04% / +0.58% | 10 / 6 |
| 1 B、同期まで | −11.46% / −11.09% | 18 / 20 |
| 501 B、作成・write・close | −16.25% / −14.20% | 20 / 20 |
| 501 B、同期まで | −14.63% / −9.17% | 18 / 18 |
| 4 KiB、同期まで | −6.47% / −3.54% | 15 / 18 |
| 16 KiB、同期まで | −2.00% / −0.73% | 16 / 14 |
| 501 B、半数削除・同期 | −14.64% / −9.12% | 20 / 19 |
| 501 B、全削除・同期 | −10.72% / −10.53% | 20 / 20 |
| npm tar 展開のみ | −18.18% / −13.94% | 20 / 20 |
| npm tar 展開・同期まで | −8.77% / −3.96% | 17 / 16 |
| オフライン npm ci・同期まで | −0.44% / −0.47% | 12 / 11 |

501 B の同期込みは各 VM の中央値でも全台で短縮。4 KiB は x86_64 の1台で
+13.42% と割れた。npm ci 全体には一貫した改善が見られない。npm ci の割り当て
中央値は約33.4 MBに対して +6,144 / +2,048 B。並行展開の配置は試行で変わる。
501 B の割り当ては5,042,176 B、全削除は0 Bで同じ。

旧同梱版に対しては修正後も501 Bの同期込みが **+46.93% / +54.75%**。
tar 展開のみは −6.20% / −4.23% だが同期込みで +4.47% / +6.07%。
npm ci は −0.33% / +0.38%。小ファイルの合成試験の差を CI 時間に外挿しない。

## 遅延割り当てと直接取り込み

`first` の `control` と `eager` は同一モジュール。空・未マップで先頭への
1ページ以下の初回書き込みを直接 backing に送る分岐だけを切り替えた。
この診断用の分岐は製品に含めない。以下の結果は xattr 修正前。効果を足し合わせない。

501 B の同期込みは即時書き込みで −26.36% / −27.89%。一方、全削除では
−3.78% / +1.01% にとどまる。半数削除で割り当てが2,523,136→5,042,176 B、
全削除で0→5,042,176 Bに増えた。npm ci 全体は −0.59% / −1.44%。
全体の既定としては棄却。短命ファイルを backing に送らない性質を維持する。

別途 `ktime_get_ns` で測った区間の合計時間（診断版、各4台の中央値、501 B）。
`generic_perform_write` 18.83 / 13.74 ms のうち `__filemap_get_folio` が
10.74 / 8.94 ms、`folio_mark_dirty` が4.91 / 2.30 ms。`writepages_common`
25.28 / 17.78 ms のうち backing 書き込みが10.39 / 7.31 ms。
区間は入れ子で、計測負荷、待ち、割り込みを含む。`first.txt` の8列は順に
generic write、folio取得、write_end前半、dirty化、backing書き込み、
wp_flush開始から直接書き込み終了、wp_flush後半、writepages全体。
検証の読み戻しも `stats` に入るため `backing_calls` を書き込み専用の回数とは扱わない。

入力が既に信頼できる対応形式の tar で、新規マウントを作る場面では
既存の `-o build=/absolute/path/to/npm.tar` を使う余地がある。`tar xf` と比較して
マウントから同期まで −46.02% / −41.17%（20/20、19/20）。検証前の
backing 呼び出しは5,866→681 / 670。マウント公開前に隣接データをまとめられる。
既存ディレクトリへの上書き、任意形式の tar、npm ci の代替としては未検証。

一般の writeback では Linux の [`__writeback_single_inode`](https://github.com/torvalds/linux/blob/v7.0/fs/fs-writeback.c#L1751-L1832)
が inode ごとに `do_writepages` を呼ぶ。現行の16 folio バッチは別 inode を
束ねない。[`sync_filesystem`](https://github.com/torvalds/linux/blob/v7.0/fs/sync.c)
では最初の `sync_fs` より先に書き戻しが始まる。後続ファイルを待つために
書き込み完了を偽ると、並行読み取り・truncate・再書き込み・エラー通知と矛盾する。
逆に最終 `sync_fs` まで writeback 状態を保持すると、その前の待ちと循環しうる。
現時点ではマウント共通のキューや未書き込み extent の先行公開を採用しない。

## 再試験と測定誤差

`confirm` では従来の別ハーネスで501 B同期込み −14.0% / −9.6%、
npm tar同期込み −11.8% / −6.0%。64 MiB連続書き込み同期込み +0.8% / −0.3%。
arm64 の `perf stat` は1万件を作成するプロセス全体を対象とし、各10組で
全て命令数とサイクルが減少した。1件当たりの中央値は36,712→28,312命令、
19,300→16,539 cycles。組ごとの変化率中央値は −22.86%、−14.10%。
汎用 cache-misses は122.8→102.1件/ファイル。ユーザー空間とカーネルを含み、
別の書き戻しスレッドは含まない。キャッシュ階層や TLB、Core 単体の内訳は不明。
x86_64 は PMU 非対応。

`guard.mjs` は10万件の書き込みプロセスの cgroup memory.peak の差が
両方 +4 KiB で**終了コード1**。CI上の計測成功とは区別する。判定条件を維持し、
同じバイナリを複製した `sham` も含む別試験を実施。各20組のピーク差の中央値は
同一版同士が0 / +2 KiB、変更版が0 / −4 KiB。差の絶対値の中央値は同一版同士で
24 / 12 KiB。slab 差の中央値は0。初回の差は再現せず、測定の揺れの範囲と判断した。
さらに書き込みプロセスを384 MiB、swapなしに制限し、各版各 arch 10回すべてで
10万件の作成を完走。同期後に制限外から全件の内容を検証。システム全体や
書き戻しスレッドを含めた上限の保証はない。

## 関連研究

- [Baker ほか, SOSP 1991](https://doi.org/10.1145/121133.121164)
  は Sprite のトレースでファイル寿命とバイト寿命を区別した。削除率を変えた理由。
  当時の寿命分布が CI と同じとは仮定していない。
- [Sweeney ほか, USENIX 1996](https://cs.columbia.edu/~nieh/teaching/e6118_s00/papers/sweeney_xfs96.pdf)
  は XFS の遅延割り当てと連続配置を説明する。単一 backing の下層 FS からは
  論理ファイルの unlink が見えないため、上層での書き込み回避を別に評価した。
- [Ganger & Kaashoek, USENIX 1997](https://www.usenix.org/legacy/publications/library/proceedings/ana97/full_papers/ganger/ganger.pdf)
  の小ファイルのグループ化と、[Zhang ほか, FAST 2016](https://www.usenix.org/system/files/conference/fast16/fast16-papers-zhang-shuanglong.pdf)
  の複数ファイルを共有物理ファイルに置く手法は、配置と呼び出し単位を分ける手掛かり。
  下層で隣接しても上層の inode 別の処理は残る。
- [Woo ほか, FAST 2023](https://www.usenix.org/system/files/fast23-woo.pdf)
  は積層 FS の二重キャッシュを論じる。永続メモリを使う同論文の性能値を
  本環境に移さず、上層 folio を通さない比較版で実測した。
- [Cao ほか, FAST 2017](https://www.usenix.org/system/files/conference/fast17/fast17-cao.pdf)
  はストレージ性能の反復間の変動を分析。ここでは同一 VM 内の対比較、
  別 VM での追試、同一バイナリでの対照を併用した。

## 再集計

研究ブランチのルートから実行。ワークフローは常設せず `experiments/io-round`
に退避した。実行時点のソースは表の各 commit を参照。

```sh
d=results/investigation/causal
bun experiments/io-round/analyze.mjs "$d/first" first
bun experiments/io-round/analyze.mjs "$d/xattr"
bun experiments/io-round/paired.mjs "$d/xattr"
bun experiments/io-round/resources.mjs "$d"
bun experiments/io-round/guard.mjs "$d/confirm" candidate base
```
