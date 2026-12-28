# 集約後の inode 同期

## 目的と方法

前回の [packed](../packed) で残った inode の走査、ロック、集約後の同期を分離した。
採用の前提は書き戻し前の全削除で backing 0 B、読み戻し、エラー通知と同期の互換性。
対象は同じファイルへの並行変更がない専用マウント。研究用モジュールのみに注入した。

Ubuntu 24.04、Linux 7.0、x86_64 / arm64 の順。各回各 CPU 4 ジョブ × 5 反復。
同一ジョブ・反復内で順序を無作為化。時間の比と差はペアごとの中央値。各段階の
中央値の和は合計の中央値とは一致しない。501 B × 1 万件は作成・指定割合の unlink・
任意の ioctl・syncfs・backing fsync までを時間に含め、その後に DONTNEED と再読。
tar、offline npm ci は mount も含み、検証は node_modules の diff。統計は別試行。
base は `2eb54f4` と同じソース、bundled は Action 検証済み同梱物、rc は rc3。
同梱版は比較目標であり速度の下限ではない。

## 最初の比較

[aa15067 / 52195081445](https://github.com/yoshi-taka/tmpdskfs/actions/runs/52195081445)。
下記の変更は直前の条件と比較する。全条件で 1 KiB 以下の初回書き込みに 32 KiB の
共有ページを使い、64 KiB 内で 8 B 整列して領域予約と結果反映をまとめる。

|条件|変更|501 B の総時間変化 %|
|---|---|---:|
|shared|前回の全 inode 走査と ioctl、対 base|−30.92 / −31.79|
|index|書き込み時に inode 参照を配列に追加|+1.45 / −2.11|
|quiet|index から小ファイルごとの明示的な mark_inode_dirty を省略|−8.11 / −3.23|
|fast|quiet から inode_trylock を省略。invalidate_lock は残す|+1.32 / −3.11|
|auto|fast の ioctl を省き、sync_fs(wait=1) から集約|+1.43 / +1.90|

- index では計装時の列挙が 0.698 → 0.005 / 0.500 → 0.006 ms。作成に
  +0.284 / +0.153 ms、参照解放にも時間が移り、通算では安定して勝てない。
  16,384 ポインタ（128 KiB）をマウント時に追加し、同期時の配列コピーと集約バッファも必要。
  マイクロベンチの作成時間にはマウント時の確保を含まない。
- lean は index から inode_trylock だけを省いた対照。集約時間 −0.129 / −0.313 ms、
  総時間 −0.41 / +1.05%。ロック省略の一貫した利得はない。
- quiet の集約**後**の syncfs は 3.037 → 0.058 / 2.655 → 0.063 ms。
  すでに出力済みの各 inode が dirty リストに残るコストが大きい。集約時間自体は別に掛かる。
- auto は全削除で 40 計時 + 8 統計すべて 4〜16 KiB 割当。半数削除でも 8/48 で
  4 KiB 超過。`report.txt` の allocation-failure に記録した。全削除の集約対象は 0。
  [Linux 7.0 の sync_filesystem](https://github.com/torvalds/linux/blob/v7.0/fs/sync.c)
  は `sync_fs(wait=1)` の前に通常の inode 書き戻しを実行する。配列内の参照は
  unlink 後も残るため、タイムスタンプ等で dirty になった inode もそこから到達可能。
  この版は不採用。Actions の成功は事後集計の割り当て判定を含まない。

## 再試験

[bf63446 / 52196066394](https://github.com/yoshi-taka/tmpdskfs/actions/runs/52196066394)。
`auto` は通常の writepages に来たリンク数ゼロの小バッファを除外するよう変更。
`stamp` は除外を入れず、空ファイルの FS_UPD_CMTIME で inode_update_time を実行し、
その戻り値による dirty 登録だけ省略。`safe` は両方を有効にした実験名で安全性を保証しない。
`locked` は両方を有効にし inode_trylock も維持する。この 4 版は ioctl なし。

全削除時に auto の計装でタイムスタンプ dirty 要求数・通常 writepages 経由の
小バッファ検出数・リンク数ゼロでの除外数は 8 ジョブとも一致（2〜16件）。
stamp ではタイムスタンプ dirty 要求があっても後者 2 つはゼロ。4 版それぞれ
48/48 試行で全削除 0 B、半数削除 2,523,136 B、削除なし 5,042,176 B。
削除なしの auto は 82〜98 回、stamp / safe / locked は全計装で 77 回。
タイムスタンプ対策単独を一般化すると、他の理由で dirty になる場合をカバーできない。

|locked、501 B × 1万件|x86_64|arm64|
|---|---:|---:|
|base の中央値 ms|76.47|78.40|
|locked の中央値 ms|47.97|51.45|
|bundled の中央値 ms|48.06|52.27|
|対 base、ペア比|−38.25%|−35.81%|
|対 shared、ペア比|−10.98%|−4.10%|
|対 bundled、ペア比|+1.70%|−0.35%|
|対 bundled、短縮組数|7/20|11/20|

両アーキで base に 20/20 組勝った。bundled 比は一貫した優位を示さない。
locked の対 base は半数削除 −32.36 / −32.46%、全削除 −27.85 / −27.94%、
同期前 pread −37.59 / −35.58%、1 B 上書き −37.70 / −35.41%、4 KiB +0.17 / +0.69%。
全削除時の参照解放は 7.12 / 5.83 ms（計装）で、unlink の仕事が同期時に移る。
4 KiB 試験の割当は x86_64 の 1 ジョブで base を含む 7 行が想定より 4 KiB 多かった。
該当行は fix.txt に残した。locked には発生していない。原因未特定。

tar は −1.61 / −1.43%、npm ci は −0.76 / −0.12%（12/20、11/20 組短縮）。
npm の下層呼び出しは 5,869 → 3,330。1 KiB 以内のバッファだけを登録するので、
通常 folio も収集していた shared より集約の対象は狭い。

## 採否と検証範囲

研究ブランチに限定。再試験の check は locked と safe 計 16 ケースで、空き 8 KiB での
syncfs の ENOSPC、失敗後の読み出し、空き回復後の再同期、全件再読、1 万件全削除、
配列上限を超える 2 万件の同期・再読を通過。一方で全 16 ケースの sync_file_range は
成功しても backing_calls が 202 → 202 のまま、次の fsync で 203。通常の dirty タグが
ない問題は解消しない。未送信データの確認を ioctl の有無だけで判断できない。
同時書き込み・reclaim・長時間の参照保持・ロック取得失敗時の再同期・時刻メタデータの
永続性・開いたままの unlink・clone・O_DIRECT は保証しない。特に wait=1 から別の
inode を dirty に戻しても同じ syncfs 内で再訪される保証はない。

合計 8,000 計時行、1,088 統計行。実験時のファイル一式は上記コミットを参照。
`delta` は test、対象、比較元、時間変化 %、短縮組数、ジョブ別中央値 %、段階別差 ms。
`scan_ms` 等は統計有効時のみ。再集計:

```
bun experiments/io-round/drain-report.mjs results/investigation/drain/raw initial
bun experiments/io-round/drain-report.mjs results/investigation/drain/fix
```
