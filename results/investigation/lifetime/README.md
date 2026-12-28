# 一時マウントの破棄と下層への書き戻し

## 対象と仮説

一時的な CI 作業で、同期しないなら最後の inode キャッシュ登録と後続の走査を省く。
同期するなら、上層の走査中に下層へ書き出しを依頼し、最後の待ちを短くする。
書き戻し前の削除は 0 B、通常の folio と同期 API、ENOSPC と再試行を維持する。
最終版は [29bfe8f](https://github.com/yoshi-taka/tmpdskfs/commit/29bfe8f)。

- `disposable` の最終 detach で `drop_inode` が即時 eviction を選ぶ。
  [Linux の終了順](https://github.com/torvalds/linux/blob/v7.0/fs/super.c)は
  dentry 解放、同期、残存 inode 回収。[iput_final](https://github.com/torvalds/linux/blob/v7.0/fs/inode.c)
  で最後の参照が落ちた時点で処理する。開いた FD が残る lazy unmount はまだ対象外。
  SB_RDONLY を強制設定して同期全体を飛ばす案は採らなかった。
- `disposable,pipeline` は通常ファイルの専用 backing 限定。新規割り当てが 4 MiB 境界を
  越えたら、上層 folio の解放後に終了位置を通知する。対象は tagged writepages であり
  syncfs 専用のフックではない。1 マウントに work 1 個、終了位置 2 個。
  重複した通知をまとめ、最大 32 MiB を `filemap_flush_range` する。下層への書き出しは
  ベストエフォート。完了待ちとエラー検査は従来どおり。終了時に work を停止する。
  書き戻し済みの部分を先にディスクへ送るため、直後に破棄する用途では物理 I/O が増え得る。
  per-file データ、専用キャッシュ、スレッド、コピー、Core の変更は追加していない。

## 実験の経過

1. [13e7dfc](https://github.com/yoshi-taka/tmpdskfs/actions/runs/52218688158) `first`:
   上層処理中の 1/4/16 MiB ごとの直接呼び出し。全 2,000 計時行の後、旧カウンタ
   `drops` の参照で診断が失敗。採用判定には使わない。
2. [dae46b3](https://github.com/yoshi-taka/tmpdskfs/actions/runs/52219412514) `async`:
   3,520 計時行と 448 診断行。4 並列 Git、x86_64、large_folios 併用時、直接呼び出しでは
   上層同期時間が +115 ms、別 worker では −13 ms。直接呼び出しは見送った。
   最初の 2 回の edits は準備時の下層同期を含み得るため、編集単独の結果に使わない。
3. [e3acd83](https://github.com/yoshi-taka/tmpdskfs/actions/runs/52220697773) `prod`:
   製品候補 1ac18f2。編集前に backing まで同期。破棄だけの変更も分離。
4. [e5e426b](https://github.com/yoshi-taka/tmpdskfs/actions/runs/52222078833) `final`:
   29bfe8f。ヒントは前進のみ。下層の一時的な開始失敗をホスト全体のエラーとして
   記録する処理を削除し、終了時の work を無効化。後半 2 回は各 3,600 計時行と
   400 診断行、各 8 ジョブで製品の run.sh も実行。最後の 3 回は npm、pnpm の
   ロックファイルと Git tree のハッシュが一致。

## 最終比較

Ubuntu 24.04、Linux 7.0、各 CPU 4 ジョブ、5 反復。各反復で無作為順。
同一ジョブ・反復の総時間比の変化の中央値（%、x86_64 / arm64）。総時間はマウント、
作業、syncfs、backing fsync、破棄。ロード、準備、検証は除外。Git は npm ツリーを
checkout-index で展開。4 並列は別ディレクトリ。tar 即破棄と 1 万件即破棄は同期なし。
npm/pnpm はオフライン、scripts 無効。Cargo はエンジン 2 ライブラリの debug build。
ext4 はホスト上のディレクトリで syncfs はホスト全体、再帰削除を含む。

base は a1fad82 の disposable。drop は 9768149、plain は 29bfe8f の disposable。
pipe は plain に pipeline、combo はさらに既存の large_folios を指定したもの。
bundled は Action で署名検証した旧同梱版。rc3・ext4・tmpfs の値も final.txt に収録。

|作業|plain 対 base|pipe 対 base|combo 対 base|
|---|---:|---:|---:|
|tar 即破棄|−3.21 / −2.93|−2.55 / −3.28|−3.86 / −4.43|
|501 B × 1 万件即破棄|−3.92 / −4.99|−5.11 / −5.43|−4.53 / −5.56|
|全件 unlink 後同期|−0.83 / −1.53|+1.13 / −0.30|−0.05 / −1.78|
|tar 同期|−1.22 / −1.35|−3.85 / −13.34|−7.40 / −14.04|
|Git|−0.96 / −0.85|−3.87 / −8.17|−7.72 / −9.39|
|Git 4 並列|+0.17 / −1.59|−7.08 / −14.94|−11.05 / −17.00|
|編集|−1.55 / −1.87|−1.18 / −2.00|−1.38 / −4.22|
|npm|+0.74 / −0.11|−0.87 / −2.00|−1.85 / −1.46|
|pnpm|−0.15 / −0.61|−2.96 / −3.06|−4.59 / −5.35|
|Cargo|+0.30 / +0.25|−1.39 / +1.20|−0.78 / +0.36|

4 並列の pipe 対 plain は −6.71 / −13.69%、各 20/20 組短縮。pipe 対 base では
上層同期 +2.46 / +2.12 ms、最後の下層同期 −42.94 / −123.04 ms。総割当差は
+18 / +16 KiB（約 127 MiB 中）。combo は base より約 0.6 MiB 少ない。
単独の Git、tar では pipe と base の割当差中央値は 0 B。

4 並列の combo 対 bundled は前回 −13.12 / −21.86%、最終 +1.48 / −20.05%。
x86_64 の最終 4 ジョブ別では +7.93 / −4.07 / +4.30 / −18.13%。
1・3 番は bundled の上下同期合計中央値 86 / 90 ms に対し combo の上層だけで
155 / 108 ms。破棄も +38 / +19 ms。ディスク待ちが短い環境で上層コストを隠しきれない。
CPU 型番やデバイス単独の因果は特定していない。大きい folio は点更新の増幅があるため選択制を維持。

## 正しさと制限

最終 8 ジョブで 384 MiB、swap なし、501 B × 10 万件、4 条件 × 3 反復。
全 96 試行がピーク上限到達、OOM kill なし。同期後は全て 98,440 セクタ、DONTNEED と
全件 3 回再読を通過。mount と再読は cgroup 外。メモリ削減の証拠はない。
1 万件の全削除と即破棄は全ソース版で割当 0 B。run.sh は遅延アンマウント後の
mmap・fsync、並行書き込みと同期、容量不足後の再試行等を含む。デバイス障害注入、
物理 I/O 量、PMU による命令数やキャッシュミスの測定は未実施。

再集計は `bun experiments/io-round/lifetime-report.mjs results/investigation/lifetime/final`。
末尾を first、async、prod に置換可能。delta は対象、比較元、変化率、短縮数、ジョブ別 %、
各段階の差（ms、alloc はバイト）。各段階の中央値は加算できない。

## 参考資料

- [PostgreSQL の書き戻し間隔の導入](https://www.postgresql.org/message-id/E1aeBt7-0005jO-Id%40gemulon.postgresql.org)
  と [Matsunobu の実測](https://yoshinorimatsunobu.blogspot.com/2014/03/how-syncfilerange-really-works.html)
  を参考に、書き戻し開始と待機を分離した。
- [Linux filemap.c](https://github.com/torvalds/linux/blob/v7.0/mm/filemap.c)、
  [LSF/MM での議論](https://lwn.net/Articles/752952/)、[VFS の同期と終了処理](https://lwn.net/Articles/636133/)。
- [OLS 2012 の二重キャッシュ研究](https://kernel.org/doc/ols/2012/ols2012-wang.pdf)、
  [WSBuffer](https://www.usenix.org/conference/fast26/presentation/zhan) の代替経路は
  [前回の小バッファ実験](../bounded)と併せて検討。今回は独自の dirty データを持たずに済んだ。
