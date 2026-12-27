# inode 間の書き戻し集約

## 目的と範囲

下層への呼び出し回数、dirty データの確保、Core のロック回数を個別に減らし、
遅延割り当てのまま旧同梱版の時間に近づけるかを測った。条件は新規ファイル、
削除前の書き戻しなし、書き手が止まった専用マウント。削除後の割り当て、読み戻し、
部分書き込みと ENOSPC も確認した。**研究用。通常の syncfs のみでは集約は動作しない。**

Linux 7.0、Ubuntu 24.04、GitHub-hosted。数値は x86_64 / arm64。
各回各アーキテクチャ 2 ジョブ、各 5 反復、ジョブ・反復内で条件を無作為に並べた。
時間差は同じジョブ・反復の比の中央値。CPU・ホストが異なるためラウンド間の絶対時間を比較しない。
計 3,520 計時行、別に 448 統計行。全 8 ジョブで同一 package-lock SHA256。

|実行|対象|
|---|---|
|[first 9f64e56](https://github.com/yoshi-taka/tmpdskfs/actions/runs/52139419139)|集約、1件ずつの対照、32 KiB arena|
|[bulk 83946b1](https://github.com/yoshi-taka/tmpdskfs/actions/runs/52139732539)|Core 一括予約・反映、低メモリ試験|

両回の base は `2eb54f4` と同じ製品ソース。bundled は Action が検証して選んだ同梱モジュール、
rc は `v0.1.0-rc3`。ext4 はホストのディレクトリ、tmpfs は RAM 上。
作成、指定分の unlink、任意の集約 ioctl、syncfs、モジュールではさらに backing fsync まで。
検証時間は除外。tar と offline npm ci（scripts 無効）は mount 込み、後で node_modules を diff。
`calls` は検証前の下層呼び出し（読み書き合計、物理 I/O と異なる）。`stats` は検証後。

## 実装と対照条件

- `pack` は通常の上層 folio を維持し、専用 ioctl で s_inodes から最大 16,384 件の参照を取得。
  inode と folio を trylock し、未マップの 1 ページ以内の新規領域を 8 B 整列、
  隙間をゼロ埋めして 64 KiB 以内にコピー。隣接しない予約は分割。書き込み完了した
  ファイルだけ commit し、失敗したものは再 dirty 化。残りは通常の syncfs へ。
  `single` は同経路で 1 件ずつ下層へ出す。
- `tiny` は[前回の改訂版](../upper)で 1 KiB 以下を個別確保。`arena` は 32 KiB の
  compound page に順次配置し、各ファイルとマウント末尾の参照がなくなるとページを解放。
  `combined` / `both` はそれぞれ tiny / arena に pack を組み合わせた。
- `bulk` / `dense` / `shared` は pack / combined / both の Rust 予約・反映を一括化。
  4,088 B までの空の extent map に限定。Core のロックを下層 I/O 中は保持しない。
  4 KiB ファイルは通常書き戻しに戻る。`many.rs` は専用計測用で、汎用 extent 統計の
  加算を通らないため `stats.extents` を実際の extent 数として比較しない。

## 計測結果

501 B × 10,000。first の pack は base 比 −3.74 / −7.18%、single 比 −4.22 / −7.00%。
tiny 単独 −22.65 / −24.98%、arena 単独 −24.80 / −28.90%、both −29.58 / −35.18%。
both は同梱版より +13.66 / +4.94%。少数反復かつ backing fsync の変動が大きい。

|bulk ラウンド、501 B|時間中央値 ms|base 比 %|
|---|---:|---:|
|base|86.51 / 68.62|—|
|pack|79.01 / 68.33|−9.61 / −3.60|
|bulk|77.29 / 67.63|−9.92 / −1.50|
|both|60.11 / 50.37|−30.61 / −27.13|
|shared|58.94 / 48.93|−31.88 / −28.35|
|bundled|53.01 / 46.94|−39.98 / −34.43|

shared は同梱版比 +12.40 / +7.53%。同一ランナーで旧方式に届かなかった。
作成だけなら 47.72 / 31.13 ms で bundled の 50.74 / 34.09 ms より短いが、
集約に 5.40 / 3.68 ms、その後の syncfs に 3.65 / 2.34 ms を要した。
各列の中央値は加算しても総時間の中央値に一致しない。

両回とも 10,000 回 → 77 回（130 件/組、末尾は 120 件）。下層に渡した量は
5,010,000 → 5,039,769 B。追加コピーを伴い、下層ページキャッシュへの呼び出しを減らす。
bulk ラウンドで検証込み Core ロック取得 70,004 → 50,158、差 19,846 = 2 × (10,000 − 77)。
shared は both 比 −1.46 / −1.36%、dense 比 −2.25 / −4.52%。
今回の実負荷の PMU、物理ディスク IOPS、ロック待ち時間は未計測。

|bulk ラウンド shared|base 比 %|
|---|---:|
|半数削除|−28.27 / −26.91|
|全削除|−24.57 / −26.45|
|同期前 pread|−31.07 / −29.36|
|1 B 上書き|−30.53 / −28.76|
|4 KiB|+1.09 / +1.98|
|tar|−4.47 / −2.55|
|npm ci|−0.29 / −0.39|

npm で pack は 4,342 件を 71 組にし、5,869 → 1,598 回。shared は 4,338 件を
70 組にし 1,601 回。base の syncfs は 33.43 / 24.42 ms、総時間は 1,325.73 / 1,221.86 ms。
この段階を全廃したとしても削れる時間の目安は約 2%。npm の全体改善は確認できない。
実ツリーの配置順によって backing 割当も数 KiB 上下し、bulk 回の x86_64 では
base 33,382,400 B に対し shared 33,384,448 B（各中央値）。

## 安全性と採否

- 501 B の削除率 0 / 50 / 100% で全ソース版の割当は 5,042,176 / 2,523,136 / 0 B。
  tmpfs の空きを 8 KiB に絞った 100 件の試験で ENOSPC、失敗直後の読み出し、
  空き回復後の再試行、DONTNEED 後の再読が全 24 ケースで成功。DONTNEED は助言である。
- 384 MiB、swap 無効、10 万件、各アーキ・条件 6 回。全 48 件で OOM kill なし、
  backing 98,440 セクタ、制限外から全件再読成功。writer と同期プロセスの cgroup ピークは
  base / pack が上限 384 MiB、個別確保が約 156.3 MiB、arena が約 154.8 MiB。
  この試験は `many=0`、集約は先頭のスナップショット分まで。システム全体のメモリ値ではない。
- **採用見送り。** `run.sh` は pack モジュールの通常経路で通過。集約中の並行変更、
  reclaim とロック順、cgroup writeback 帰属、予約失敗時の未使用領域、arena の部分残留、
  長時間の inode リストロックは未解決。tiny 系には前回の範囲同期の制約も残る。
  通常の `->writepages` に別 inode の状態を持ち込まず、私用 ioctl で測定した。
  既存の mount オプション、同梱バイナリ、製品ソースには変更なし。

再集計（ルートから）:
```
bun experiments/io-round/packed-report.mjs results/investigation/packed/first
bun experiments/io-round/packed-report.mjs results/investigation/packed/bulk bulk
```
`delta` は順に test、対象、比較元、対比 %、短縮組数、各ジョブ中央値 %。生データと
環境情報は各ジョブのディレクトリ、実行時の workflow とパッチは上記コミットに保存。
