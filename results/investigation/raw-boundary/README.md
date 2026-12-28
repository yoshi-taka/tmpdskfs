# Raw device の容量超過と 4 KiB 書き込み

## 再現

固定容量を超える buffered write は、書けた分を返した後、次の新規書き込みで
ENOSPC になることを期待する。同期前の削除、既存領域の上書き、疎なファイル、
同期後の内容を保つ。通常の backing ファイルは初期サイズを超えて拡張可能。

[29bfe8f の再現実験](https://github.com/yoshi-taka/tmpdskfs/actions/runs/52248892470)
では使い捨て runner 上で dirty_bytes 16 MiB、dirty_background_bytes 4 MiB に制限。
新規の 32 / 256 MiB loop に対して 32 MiB 余分に dd を試みた。両 CPU の全 4 例で
15 秒後も dd は未完了。`before/*/raw` の stack は generic_perform_write →
balance_dirty_pages_ratelimited → balance_dirty_pages。停止させた後の fsync は
ENOSPC。df は /dev のホスト側容量を表示していた。最初に報告された実機の
420 秒停止時のスタックは未採取。ここでの診断は再現した loop に対するもの。

## 実装と再検証

- [最初の修正](https://github.com/yoshi-taka/tmpdskfs/actions/runs/52249994105)
  は格納先を決める前に raw デバイスの空きを dirty folio に予約。マッピング済みの
  部分は課金しない。書き戻し時に予約分を実際の割り当てへ振り替え、全破棄時には返却。
  raw では通常ファイル向けの疎な先行予約をせず、8 B 単位で配置する。新しい
  ファイルごとの別バッファや常駐テーブルは設けず、folio の private に予約量と
  対象長を置く。マウントごとに上限と予約合計を保持。通常ファイルの拡張方式は維持。
- [追加試験](https://github.com/yoshi-taka/tmpdskfs/actions/runs/52251093075)
  で最初の修正 756210a に問題を確認。共有 mmap のまま 501 → 4,096 B に拡張し、
  1,024 B 位置に書くと、同期・DONTNEED 後に 2 が 0 になった（両 CPU）。
  同じページの writable PTE は拡張後も有効なため、書き込み fault 時には
  folio 全体を予約。private 保持中の分割・解放を拒否し、失敗後は未消費の
  予約を再試行対象に残す。`run.sh` に回帰テストを追加した。
- [f8cfcb8 最終確認](https://github.com/yoshi-taka/tmpdskfs/actions/runs/52251465303)
  は x86_64 / arm64 各 2 台。全 4 台で上記の再読結果が一致。
  32 / 256 MiB は全 8 件で境界ちょうどで ENOSPC、続く fsync は成功。
  通常の dirty 設定でも **20 GiB loop へ 22 GiB**、bs=1M で試験。
  4 件とも 21,474,836,480 B、dd 終了コード 1、No space left on device。
  時間は x86_64 47.14 / 75.80 秒、arm64 54.17 / 54.10 秒。sync、df 空き 0、
  umount を確認。最終版で VFS 一式も 4 台とも成功。

実機の raw デバイスやホストの縮小、デバイス障害・メモリ割り当て失敗の網羅的な
注入は未試験。書き戻し済みデータは bump allocation のため unlink で容量を再利用しない。
一部切り詰め時には残存 folio の同期まで予約が多めに残り得る。共有 mmap の
書き込みは folio 分の余裕がなければ SIGBUS になり得る。

## fio

`raw-fio.sh` の fio 3.36、psync、4 KiB、512 MiB、fallocate=none、end_fsync=1、
randseed=42。新規と直後の上書きを区別。モードと方向を無作為化、3 反復。
`base` は 29bfe8f、`fix` は修正版。rawbase/rawfix は ext4 上の loop、実物の
ブロックデバイスとは異なる。ファイルは既定の同期方式を使う disposable マウント。
`skip` は folio 全体を書き換える際の事前読込を常に省く案、`pipe` は
pipeline の対象を WB_SYNC_ALL に広げる案。性能試験専用で製品には未採用。

|最終 4 台、同一ジョブ・反復での IOPS 差の中央値 %|x86_64|arm64|
|---|---:|---:|
|変更前 file 対 ext4、新規連続|−8.11|−7.03|
|変更前 file 対 ext4、新規ランダム|−6.07|−6.81|
|raw 修正前比、新規連続|−0.48|−0.89|
|raw 修正前比、新規ランダム|+0.26|+0.25|
|raw 修正前比、上書き連続|−1.46|−1.78|
|raw 修正前比、上書きランダム|−0.41|−0.02|

初回 4 台と最終 4 台の計 768 行。提供された約 20% 差はこの条件では再現できず、
ホスト FS、ストレージ、fio オプション別の因果は未確定。`skip` と `pipe` は
方向やランナーによって効果が異なった。実デバイスの発行数と PMU は未計測。

再集計: `bun experiments/io-round/raw-report.mjs results/investigation/raw-boundary/final`
（初回は末尾を `after` に変更）。IOPS は絶対値の中央値、比較は対象、基準、
個別の IOPS 比の変化率の中央値、ジョブ別の変化率の順。
