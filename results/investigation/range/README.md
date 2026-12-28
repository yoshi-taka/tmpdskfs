# 範囲同期と小ファイルの集約

## 条件

Linux 7.0 で通常の dirty folio を残し、範囲同期の対象外には書かず、syncfs 時には inode を
またぐ集約を試みた。書き戻し前の全削除は 0 B、下層不足は ENOSPC、空き回復後は全件読めること。
並行変更のない専用マウントで測った。製品向けの変更はエラー伝播だけで、集約は実験用。

## 通常版で見つかったエラー

[初回 aeab5dd](https://github.com/yoshi-taka/tmpdskfs/actions/runs/52197923021)。
`2eb54f4` の通常版で tmpfs の空きを 8 KiB に制限。100 件 × 501 B を書き、
書き込み前から開いたディレクトリで syncfs を呼ぶと 8/8 ジョブで 0 を返した。
backing は 16 セクタしか割り当てられなかった。`before.txt` はログ抜粋。
この失敗後にパイプラインが続行し insmod も失敗した。再試験は `shell: bash` で
pipefail を有効にし、先行試験の失敗で停止する。

`->writepages` が返すエラーだけでは、別タスクによる書き戻し失敗を syncfs 呼び出し元が
受け取れない。[a1fad82](https://github.com/yoshi-taka/tmpdskfs/commit/a1fad82)
で writeback 終了前に `mapping_set_error` で通知し、fsync は `file_write_and_wait_range`
で各 open file description のエラーカーソルを進める。WB_SYNC_ALL で再試行される
一時的な ENOMEM は記録対象外。既存の書き込み済み部分の commit と未完部分の再 dirty 化は維持。
通常の `run.sh` に、同じファイルを独立に開いた 2 つの FD が空き回復・再同期後も
それぞれ一度エラーを観測する試験を追加した。これは下層の物理デバイスの永続化保証を変更しない。

## 実験の構成

[32d5f12 / 52198281856](https://github.com/yoshi-taka/tmpdskfs/actions/runs/52198281856)。
Ubuntu 24.04、Linux 7.0、x86_64 / arm64 各 4 ジョブ × 5 反復。3,520 計時行、
384 統計行。全ジョブで同じ npm lock ハッシュ。各反復で条件を無作為化し、同一ジョブと
反復の時間比の中央値を報告。絶対時間の中央値の比と異なる。501 B は 1 万件を作成し
必要分を削除、syncfs と backing fsync まで。再読は別計時。tar と offline npm ci は
mount 込み、検証は node_modules の diff。統計の calls は検証前の下層呼び出し、物理 I/O は未計測。

- old は `2eb54f4`、base は `a1fad82`、bundled は署名検証済み同梱モジュール、
  rc は rc3。比較用の locked は[前回](../drain)の範囲同期に制約のある小バッファ版。
- 実験版は新規の 4,088 B 以下を候補配列に記録。参照を保持せず eviction で取り消す。
  tagged WB_SYNC_NONE の全範囲書き戻しの際に候補を確保し、trylock で取れる通常 folio を
  同期的に集約。通常の fsync、sync_file_range、強制 writeback は元の単一ファイル経路。
  配列が満杯なら通常経路。前回の ioctl は使わない。通常 folio 分のメモリが必要。
- control は同一バイナリで候補機能を無効化。solo は同じ経路で 1 件ずつ出力。
  pack は隣接した新規領域への出力のみ一括化、batch は Core の予約・反映もまとめる。

## 結果

|base 比、総時間 %|x86_64|arm64|
|---|---:|---:|
|501 B、pack|−8.30|−3.72|
|501 B、batch|−10.34|−3.96|
|501 B、locked（範囲同期不適合）|−37.64|−36.09|
|半数削除、batch|−4.61|−0.43|
|全削除、batch|+0.61|+1.29|
|同期前 pread、batch|−9.98|−7.24|
|1 B 上書き、batch|−7.84|−3.12|
|4 KiB、batch|+0.27|−0.04|
|tar、batch|−2.44|−0.27|
|npm ci、batch|−0.18|−0.36|

501 B の batch は 20/20、13/20 組短縮。対 bundled は +39.08 / +51.42%。
全統計ジョブで下層書き込み 10,000 → 77 回、半数削除 39 回、全削除 0 回。
割当量 5,042,176 / 2,523,136 / 0 B。npm は約 1,600 回まで下がっても全体時間は横ばい。
エラー通知修正単独の base 対 old は 501 B −0.07 / −1.59%、npm +0.02 / +0.31%。
高速化の根拠にはしない。

8 ジョブの base と batch はいずれも 100 件 dirty の状態で EOF 外の範囲の書き込み 0 回、
対象ファイルだけの WRITE+WAIT 1 回、再編集後 WRITE 1 回、別 FD の fsync 1 回を確認。
mmap 更新、splice、同期後の再読、空き 8 KiB の syncfs で ENOSPC、空き回復後の再同期と
全件再読も通過。`run.sh` 一式は batch で実行。これらは並行性の一般的保証ではない。

## 判定

集約は不採用。小ファイル全削除のコストが増え、実負荷に一貫した利得がない。
専用配列は 128 KiB/マウント、同期時にはさらに候補の参照配列とコピー用バッファが必要。
tagged writeback は syncfs 専用ではない。別 inode の処理を呼び出し元の書き戻し予算から
引いており、失敗分も開始枚数に含む。複数ロックを下層 I/O 中に保持し、コールバック内で
他 inode の最終 iput が起き得る。並行 eviction、回収、cgroup 帰属やロック待ちの検証は未完。

Linux 7.0 の [sync_file_range](https://github.com/torvalds/linux/blob/v7.0/fs/sync.c) は
`->fsync` を経由せず、[filemap_writeback](https://github.com/torvalds/linux/blob/v7.0/mm/filemap.c#L370)
は dirty タグなしで戻る。待機も同じ mapping の writeback タグを使う。
小バッファ単独でこの入口と待機を保つ、公開 API のみの経路は見つからなかった。

再集計: `bun experiments/io-round/range-report.mjs results/investigation/range/raw`。
`delta` は test、対象、比較元、時間比の変化 %、短縮組数、ジョブごとの中央値 %、段階別の差 ms。
