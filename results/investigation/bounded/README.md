# 使い捨てマウントの小ファイル書き戻し

目的は遅延割り当てを維持し、実際の CI の所要時間とメモリを減らすこと。
同期前の全削除で割り当てゼロ、同期後の内容一致、容量不足の報告と再試行を要求した。
同一ファイルの並行更新なし、書き手が止まってから syncfs を呼ぶ専用マウントを想定。
実験版は採用しない。通常版と署名済みモジュールは変更していない。

## 手順

- [上限比較 91c94ac](https://github.com/yoshi-taka/tmpdskfs/actions/runs/52201986493):
  各 CPU 2 ジョブ。raw/ と report.txt。初回の pnpm は生成スクリプトの絶対パスと
  インストール条件が違ったため除外し、同じパス・オフライン条件の ext4 で正解を生成した。
- [先行書き戻し比較 aca09ab](https://github.com/yoshi-taka/tmpdskfs/actions/runs/52202735475):
  各 CPU 4 ジョブ。hold/ と hold.txt。2 回合計 3,500 計時行、304 診断行、180 メモリ試験。
  全ジョブで npm、pnpm のロックファイルと Git tree のハッシュが一致。
- base は a1fad82 のソースビルド。bundled は Action が署名検証した同梱版。
  rc3、ext4、tmpfs も測定。base と試作は disposable、旧版は既定マウント。
  ext4 はホスト上のディレクトリで、削除は再帰 unlink、syncfs はホスト全体に及ぶ。
- 新規の 1 KiB 以下の書き込みを専用領域へ入れ、上限以降は通常 folio に戻す。
  medium と hold はともに 16,384 枠。hold だけが通常の writepages からの
  専用領域の書き戻しを見送り、syncfs(wait=1) で 64 KiB までまとめる。
  枠は inode 参照を保持し、同期または破棄まで使用。メモリ全体の上限ではない。
- 5 反復ずつ順序を無作為化。同一ジョブ・反復ごとの総時間比の変化の中央値（%）。
  mount、作業、syncfs とモジュールの backing fsync、破棄を合算。モジュールロード、
  入力の事前配置、検証は除外。discard は同期と内容比較を省略。
  Git は npm ツリーの checkout-index、並列は別ディレクトリ 4 個。編集は JS 1,000 件の
  一時ファイル経由の置換と別の一時ファイルの作成・削除。npm/pnpm は offline、scripts 無効、
  pnpm は copy。Cargo はこのリポジトリの 2 ライブラリの debug build、成果物の存在とサイズを確認。

## 総時間

|hold|対 base x86_64 / arm64|対 bundled x86_64 / arm64|
|---|---:|---:|
|Git|−2.89 / −2.10|+6.34 / +5.30|
|Git 並列|−3.90 / −2.30|+9.53 / −5.35|
|編集|−6.01 / −3.23|−1.28 / −11.29|
|tar|−6.54 / −2.81|+7.68 / +5.10|
|tar 後すぐ破棄|−3.83 / −3.46|−0.28 / +2.02|
|npm|−0.76 / −0.13|+1.33 / +0.77|
|pnpm|−0.72 / −1.03|+4.23 / +2.78|
|Cargo|+0.06 / +0.30|+0.44 / −0.86|

tar では medium の通常書き戻しが 2,550〜2,554 件を処理し、集約対象はゼロ。
hold は同数を 15 組にまとめ、下層呼び出しが 5,866 → 3,327〜3,331 回。
medium 比の総時間は −1.89 / −0.51%。npm は 2,560 件を 14 組にまとめても
medium 比 −0.21 / −0.06%。呼び出し数は物理 I/O 回数を表さない。PMU は可用性確認のみ。

## メモリと同期

384 MiB、swap なしの cgroup で 501 B × 10 万件を作成して同期。後半 8 ジョブ各 3 反復。
base と 16,384 枠は両 CPU ともピーク中央値が上限に到達。65,536 枠は約 274 MiB、
131,072 枠は約 156 MiB。最大枠では全 24 回で同期前の下層割り当て 0、base は約 37.6 MiB。
同期後は両者とも 98,440 セクタ。DONTNEED 後に全件を 3 回読み内容確認。
mount と再読は cgroup 外。ピークは作成・同期プロセスの cgroup の値でシステム全体の値ではない。

全ジョブで 100 件全削除、破棄、ENOSPC と再同期、128 枠超過分 9,872 件の通常経路を検査。
通常マウントの sync_file_range は下層へ書き、専用領域では成功しても書かないことも確認。
Linux の [filemap_writeback](https://github.com/torvalds/linux/blob/v7.0/mm/filemap.c#L370)
は dirty タグを前提とする。専用領域は通常の回収・dirty 抑制の対象外。並行 mmap、
同一ファイル更新中の同期、繰り返す ENOSPC 時の未反映予約の消費も未解決。
実負荷での利得と旧版との差を考慮し、この制約を導入する根拠は不足している。

```sh
bun experiments/io-round/ci-report.mjs results/investigation/bounded/raw
bun experiments/io-round/ci-report.mjs results/investigation/bounded/hold hold
```

delta は base 比、vsMedium と vsBundled は各比較元との差。比率、短縮組数、
各ジョブの比率、段階別の差（ms、alloc はバイト）の順。memory は枠数、ピーク、
同期後使用量、同期前後の割当量（MiB）。各回の正確な手順は上記コミットの workflow を参照。
