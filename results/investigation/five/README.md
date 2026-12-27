# 読み込み・同期・連続書き込みの比較

## 通常ファイルの既定同期（最終版）

`178a055` は通常ファイルを使う一時マウントで両層の書き戻しを待つ。
保存先のジャーナルコミットやデバイス FLUSH は要求しない。電源断時に
同期済みデータを失うことがある。`-o fsync_full` で従来の同期に戻せる。
checkpoint・clone・ブロックデバイスは従来の同期が既定。以下の初期実験の
`fsync_writeback` オプションは製品版には不要。

[最終試験 52095286460](https://github.com/yoshi-taka/tmpdskfs/actions/runs/52095286460)
（`130172b`、`optout/`）は4台、計280件。各値は x86_64 / arm64 の順。
`base` は直前の `ca15534`、`candidate` は `178a055` の既定、
`full` は同一ビルドの `-o fsync_full`。両 arch とも各10組。

| 指標 | 直前の main 比 | 同一ビルドの full 比 | full より短縮した回数 |
|---|---:|---:|---:|
| SQLite 50トランザクション | −29.98% / −32.77% | −29.88% / −34.20% | 10 / 10 |
| 4 KiB の上書き＋fsync 100回 | −17.94% / −32.49% | −19.73% / −25.77% | 8 / 10 |

SQLite のデバイス書き込み中央値は 2,662 / 2,650 KiB から両方 1,456 KiB。
`integrity_check` は正常終了後の検査であり、電源断の耐久性は評価していない。
同梱モジュールは変更していない。

[修正前 52074619704](https://github.com/yoshi-taka/tmpdskfs/actions/runs/52074619704)
（`b232754`、`default/`）は測定後の容量不足試験が全台で失敗。書き戻しの
途中で一部だけ書けると `EIO` を返していた。残りを同じ予約範囲で再試行し、
実際の `ENOSPC` を返すようにした。試験では既存データを 512 KiB＋4 KiB に
して通常ページでもバッチ途中で容量が尽きる条件を作成。最終版は4台とも
既定・`fsync_full`・`large_folios` の全条件で既存データを保持し試験に合格。

```sh
node experiments/io-round/report.mjs results/investigation/five/optout
REF=full node experiments/io-round/report.mjs results/investigation/five/optout
```

対象は Linux の tmpdskfs VFS。比較元は `c38c662`。`base` はソースから
ビルドし、`bundled` は GitHub Action で検証済みの同梱モジュールを取り出す。
各テストで新しいマウントと 4 GiB の sparse backing を使う。ext4 は
runner 上のディレクトリ、tmpfs は個別に新規マウント。runner の kernel と
モジュールの SHA-256 は各 `host` に記録する。

## 試験内容

`69f5da2` の `five.mjs` で各案を個別に比較する。`five.patch` の
`trial` は実験専用のモジュールパラメータ。`folio.patch` は別ビルド。

| 対象 | 試験 |
|---|---|
| clean | 書き戻し後、mapping にページがあれば `filemap_read` を使用 |
| wait | tmpdskfs と保存先の両方で書き戻しを待ち、後者の `vfs_fsync_range` を省略 |
| noop | 既存の `tmpdskfs_fsync_noop=1`。書き戻しも待たない |
| time | 通常ファイルの保存先に `O_NOATIME` と `FMODE_NOCMTIME` を指定 |
| size | `i_size` は各 folio で更新し、名前空間への反映を `generic_perform_write` 後に集約 |
| folio | 4 KiB ページの最大 order 4、書き込み長に応じて要求 |
| hint | checkpoint clone の保存先先頭 16 MiB に `WILLNEED` |
| ra | tmpdskfs 側の `filemap_read` で各 open の readahead を使用 |

- `tree`: 501 bytes のファイルを4,096件作成し、同期後に open・read・比較・close
  を8周。`evict` は tmpdskfs 側にだけ DONTNEED を要求してから同じ処理。
  `warm` のミリ秒差を 32,768 で割って1回分に換算する。
- `seq`: 1 MiB × 64 回の write、同期、全バイトの読み戻し。`cpu` は
  書き込みプロセスの CPU 時間で、非同期のカーネル処理は含めない。
- `sync`: 4 KiB の上書きと fsync を100回。最後のページを検証する。
  `wait` はジャーナルのコミットや電源断時の耐久性を保証しない。
- `restore`: 64 MiB を checkpoint 化。保存先に DONTNEED を要求し、
  clone マウント開始から先頭 4 KiB (`p`) または全体 (`v`) の検証完了まで。
  ext4 と tmpfs ではマウント済みファイルを読む。`pbytes` と `vbytes`
  はデバイスのセクタ差分で、runner の他の処理も含む。

`c743293` の `check.mjs` は `b51a398` を `candidate` とする。clean の
利用を1ページ以内のファイルに絞り、size と併用。SQLite の `DELETE` +
`synchronous=FULL` で50トランザクションを実行し、再オープン後に整合性と
全レコードを確認する。npm は依存ツリーを tar 展開し同期した後、再アーカイブ
時間と元ファイルとの差分を確認する。npm のインストール時間は含まない。

`750786b` は `boundaries.py` で512回の書き込み・サイズ変更・mmap・穴あけを
メモリ上の正解と照合する。さらに疎ファイルの mmap 更新でのディスク割り当てと、
32 MiB 書いた後に256か所を1 byte ずつ変更したときの書き戻し量を測る。
この試験の `folio` は `candidate` に large folio を追加したもの。

## 初回の結果

[52067905344](https://github.com/yoshi-taka/tmpdskfs/actions/runs/52067905344)
の `screen/`。4台で全計測が終わった後、large folio ビルドの回帰試験が
4台とも `assert fills() == n + 1` で停止。次表は候補選別用の値であり、
このビルドは不採用。Linux 7.0.0-1020-azure と 7.0.0-1018-aws。

| 対象 | 指標 | x86_64 | arm64 |
|---|---|---:|---:|
| clean | 501 bytes の open/read/close | −5.78% | −0.55% |
| clean | 64 MiB の再読込 | +15.32% | +73.62% |
| wait | 上書き＋fsync 100回 | −15.93% | −14.49% |
| noop | 同上 | −95.57% | −98.02% |
| time | 同上 | −11.89% | −9.97% |
| time | 501 bytes の open/read/close | −0.99% | −2.60% |
| size | 64 MiB 書き込み CPU | −3.04% | −2.61% |
| folio | 同上 | −56.30% | −62.90% |
| hint | 復元＋先頭 4 KiB | +5.34% | +31.61% |
| hint | 復元＋全体 | +0.25% | +0.26% |
| ra | 復元＋全体 | +28.47% | +11.71% |

clean の1回当たりの短縮幅はペア差の中央値で 0.074 / 0.008 µs。
wait は各100回のデバイス書き込み量が中央値 400 KiB、noop は 0。
hint では先頭だけの読み込みで 16 KiB → 1,088 / 1,152 KiB に増えた。
time は保存先の時刻更新を省くため、外部から確認できるファイルの意味が変わる。

`9289bb0` の再試験では、`write_begin` に渡る要求長が実際の folio より
長くても、ページ全体を覆い、かつ保存先の連続領域がその folio を覆えば、
上書き前の読み出しを省略する。既存の読み込み回数の判定は維持し、既定と
`large_folios` の両モードで検証する。

[52071025824](https://github.com/yoshi-taka/tmpdskfs/actions/runs/52071025824)
の `stream/`（`6b1e5ac` と同一パッチ）。4台とも上書き時の読み込み回数を
含む回帰試験と512回の編集の照合に成功。表は `c38c662` に対する変化率。

| 指標 | 既定 x86_64 / arm64 | large_folios x86_64 / arm64 |
|---|---:|---:|
| 64 MiB 書き込み CPU | −3.67% / −2.94% | −74.17% / −66.49% |
| 64 MiB 同期完了まで | −2.06% / +0.30% | −44.66% / −11.42% |
| 501 bytes 再読込 | −9.18% / −1.99% | −9.22% / −1.47% |
| 501 bytes × 4,096 作成＋同期 | +0.06% / +2.87% | +0.84% / +3.16% |

64 MiB 同期込みでは large_folios が両 arch とも10組中10組で短縮。
割り当ては全構成とも 64 MiB。部分更新では再び 1 MiB → 16 MiB の
書き戻し増加を確認。`ca15534` で利用条件を README に記載した。

[52068357607](https://github.com/yoshi-taka/tmpdskfs/actions/runs/52068357607)
の `boundary/` は両アーキテクチャで全3構成とも512回の照合を通過。
疎ファイルの mmap 更新で割り当てた容量はいずれも 256 KiB。一方、連続書き込み
直後に256か所を各1 byte 変更すると、tmpdskfs から保存先へ書き戻すデータ量は
通常の 1 MiB から large folio では 16 MiB へ増えた。これは VFS の
writeback バイト数であり、デバイスの書き込み量ではない。既定化は見送る。

## 実アプリケーションでの確認

[52068107147](https://github.com/yoshi-taka/tmpdskfs/actions/runs/52068107147)
の `validation/` は580件。両アーキテクチャの4台で VFS 回帰試験、ツリーの
全件比較、SQLite の再読込と `integrity_check` に成功。各数値は x86_64 / arm64。

| 対象 | 指標 | 変化率 |
|---|---|---:|
| 1ページ以内の clean 利用＋size | 501 bytes の再読込 | −7.23% / +0.89% |
| 同上 | 64 MiB 連続書き込み CPU | −4.28% / −2.06% |
| 同上 | npm ツリー展開＋同期 | +2.58% / −0.40% |
| 同上 | npm ツリー再アーカイブ | −0.13% / +0.43% |
| 同上 | SQLite 50トランザクション | +8.39% / +3.43% |
| 実験用 wait | SQLite 50トランザクション | −12.44% / −29.32% |
| noop | SQLite 50トランザクション | −86.62% / −92.42% |

SQLite の wait は10組中6 / 10組で短縮。デバイス書き込みの中央値は
2,644 KiB → 1,456 KiB、noop は 0。このテストでは電源断後の復旧は未検証。
`64bc9e1` で別途、`-o fsync_writeback` を指定した場合と指定しない場合を
同じモジュールで比較し、容量不足の試験を両モードで実行する。

## マウント単位の同期設定

[52071611659](https://github.com/yoshi-taka/tmpdskfs/actions/runs/52071611659)
の `wait/`。`dc40554` 相当の `wait.patch` を `c38c662` に適用した構成で、
4台とも SQLite の整合性検査と VFS 回帰試験に合格。通常の同期と
`fsync_writeback` の両方で ENOSPC を検出した。large folio と統合する前の計測。

| 対象 | 同一モジュールの既定比 | 短縮回数 | `c38c662` 比 |
|---|---:|---:|---:|
| SQLite 50回 | −22.64% / −39.74% | 7/10・10/10 | −22.04% / −36.11% |
| 4 KiB 上書き＋fsync 100回 | −17.29% / −14.51% | 7/10・7/10 | −23.20% / −36.90% |

SQLite でのデバイス書き込みは `c38c662` の 2,648 / 2,640 KiB から
両方とも 1,456 KiB に減少。`fsync_noop` は 0 KiB で、SQLite の時間は
`c38c662` 比 −90.00% / −95.89%。書き戻し待ちと同期省略には大きな差がある。
時刻更新の省略は上書き＋fsync で −21.16% / −40.59%、SQLite では
+1.97% / +2.74%。保存先の時刻が変わらなくなるため既定化は見送る。

```sh
for d in screen validation stream wait; do
  node experiments/io-round/report.mjs results/investigation/five/"$d"
done
REF=candidate node experiments/io-round/report.mjs results/investigation/five/wait
```

## 集計

各アーキテクチャ2台、各5反復。順序は各反復でシャッフルし、同じ runner の
同じ反復で基準値と比較する。`report.mjs` の表示は中央値（対 base 比の変化率の
中央値、短縮した回数）。時間は ms、容量は bytes。`total` は補助プロセスの起動を
含み、tree・seq・npm は `sync -f` とモジュールの場合は保存先の `fsync` まで。
PMU、SSD 内部の物理書き込み量、電源断時の復旧は測定対象外。
