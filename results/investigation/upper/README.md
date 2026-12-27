# 遅延割り当てと上層ページキャッシュ

## 判定

`main` の通常マウントでは folio を維持する。501 B の新規ファイルを一度だけ書く条件では、
inode から参照する短いバッファで上層の書き戻し対象を 10,000 → 0 枚にできた。
ただし範囲同期の意味が変わる。以下は削減余地の実測で、製品向けパッチでも理論上限でもない。
公開前に固定のツリーを一括展開できる用途には既存の `-o build=/absolute/path/to/archive.tar`
がある。[前回の実測](https://github.com/yoshi-taka/tmpdskfs/tree/91e6a2b/results/investigation/causal)
は別ランナー・別版であり、今回の短縮率とは合算しない。

## 比較方法

仮説は、初回の上層 folio の確保・登録と dirty 管理を外せば、書き戻しまで下層領域を
予約せずに作成と同期を短縮できること。採用には同期前の可視性、範囲同期、エラーと再試行、
メモリ回収、通常 I/O の互換性も必要。実験の対象は専用マウントの新規通常ファイル。
同じ inode の並行変更を仮定しない。実験用パッチを実データに適用しないこと。

Ubuntu 24.04 GitHub-hosted、Linux 7.0。数値の順は x86_64 / arm64。
`base` は `2eb54f4` ソース、`bundled` は Action が検証・選択した同梱物、
`rc` は `v0.1.0-rc3` (`10fa425`)。ext4 はホストのディレクトリ、tmpfs は RAM 上。
各ジョブで各反復の条件順を無作為化し、同一ジョブ・反復の base 比の中央値を取る。
各条件の時間の中央値同士の比とは異なる。ジョブは物理ホストの独立性までは保証しない。
CPU・カーネル・モジュール SHA256・npm lock のハッシュは各 `host` を参照。
例えば first の x86_64 で base のジョブ別中央値は 43.65〜125.64 ms と開く。
このため異なるラウンドの絶対時間を直接比較しない。

|ラウンド|各アーキのジョブ数 × 反復|比較|Actions|
|---|---:|---|---|
|first `3a4451a`|4 × 5|inode.patch、サイズ、dirty、finish|[52134181638](https://github.com/yoshi-taka/tmpdskfs/actions/runs/52134181638)|
|second `33e436c`|2 × 5|inode.patch、fresh、読み出し、互換性|[52134463131](https://github.com/yoshi-taka/tmpdskfs/actions/runs/52134463131)|
|third `968ce4b`|2 × 5|revise.patch、dirty 再試験|[52135337695](https://github.com/yoshi-taka/tmpdskfs/actions/runs/52135337695)|

`phases.c` は 1 万件の作成・書込・close、指定割合の unlink、syncfs、モジュールでは
さらに backing の fsync まで。検証読み出しは別計時。syncfs 単独では下層の永続化を保証しない。
tar と offline npm ci（scripts 無効）は mount を含み、最後に node_modules を diff。
追加の `trace` 行は統計有効、時間集計から除外。マイクロベンチの backing_calls は検証読み出し込み、
tar/ci は diff 前。各ラウンドの exact workflow は上記コミットを参照。
集計はリポジトリルートから `bun experiments/io-round/upper-report.mjs results/investigation/upper first`
（または `second`, `third`）。各 txt の時間は ms、wins は total が base より短い回数。

## 初回書き込みの内訳

first、501 B × 10,000、削除なし。上層バッファは `kmalloc`、上限 1,024 B。
`mark_inode_dirty` で inode を登録し、writepages または fsync から既存の下層 prepare →
write → commit を呼ぶ。下層の 8 B 単位の配置は変更しない。

|条件|x86_64 ms|arm64 ms|base 比 %|
|---|---:|---:|---:|
|base|46.32|81.66|—|
|同一実験バイナリ、上限 0|46.37|81.98|+0.21 / +1.31|
|同じ経路で 4 KiB 確保|41.12|68.71|−11.79 / −15.64|
|必要長のみ要求|33.17|62.48|−27.09 / −23.41|
|bundled|25.85|53.97|−42.03 / −34.11|
|rc3|25.77|53.19|−42.43 / −34.25|
|ext4|137.40|240.48|+204.60 / +196.04|
|tmpfs|28.98|46.00|−35.36 / −43.25|

必要長版は両アーキで各 20/20 組短縮。作成段階 −24.15 / −22.47%、syncfs 段階
−37.77 / −42.36%。4 KiB 対照でも改善するが、アロケータ、ゼロ化、コピー、dirty 会計、
書き戻し経路が一緒に変わるため、この差を XArray や LRU 単独のコストとは解釈できない。
上限を 4 KiB に拡張して 4 KiB ファイルを書くと −5.78 / −6.50% に縮小。
前回の関数別トレースは xattr 修正前かつ計装込み。今回は確保と dirty 化の絶対時間を再計測していない。

base と実験版の backing 割当量は削除 0 / 50 / 100% で各 5,042,176 / 2,523,136 / 0 B。
全削除で bundled と rc3 は 5,042,176 B。実験版は全削除でも −23.43 / −24.70%。
first の `check` は初回 fsync の ENOSPC、失敗後の読み出し、穴あき更新、truncate、
syncfs、dirty unlink を確認。失敗後の自動再試行や並行書き戻しの保証はない。

10 万件の writer cgroup の memory.peak は 497.39 → 156.38 / 497.40 → 156.15 MiB。
これはプロセスを入れた cgroup のピークで、別タスクの backing cache を含むシステム全体の
削減量は不明。second の 384 MiB、swap 無効では両版が完走し、制限外から全件再読。
短いバッファは memcg 課金されても通常の dirty throttling や LRU 回収対象にならない。
10 万件を超えて安全に拡大できる根拠にはならない。

first の `perf stat` は作成プロセス全体、同期前。Intel Xeon 6975P-C (AWS、15 組) と
Neoverse N2 (Azure、20 組) で命令数/件 22,062 → 18,865 / 28,275 → 23,708、
cycles/件 −21.26 / −23.69%。AMD EPYC のジョブはイベント非対応、Intel の cache-misses は
ゼロ報告で除外。arm64 の汎用 cache-misses/件 −27.97%、branch-misses/件 +7.68%。
Core 単独、L1/L2/LLC/TLB 別の値やバックグラウンド書き戻しは測っていない。

## 通常の folio を維持する対照

- `fresh.patch` は空の mapping で最初の検索を省き、`filemap_add_folio` と衝突時の
  フォールバックを残す。second の 501 B は +1.63 / +0.49%。追加の分岐と重複実装を採用しない。
- `light.patch` 後半の finish はロック中、dropbehind なしの完了で参照操作を省く。
  first の 501 B は +0.41 / +0.66%。カーネル内部 API に依存する価値がない。
- 同前半の dirty はロック下で既に dirty かつ reclaim フラグなしなら呼び出しを省く。
  first の 1 B 上書き 15 回で −2.21 / −2.16%、初回のみでは +0.15 / +2.19%。
  Linux の `filemap_dirty_folio` 自体にも既に重複を避ける処理がある。

## 実ワークロードと互換性

first の tar は −3.39 / −1.53%、npm ci は −0.61 / −1.22%（各 13/20 組で短縮）。
npm の上層 writeback folio は 12,095 → 9,542 → 7,959 枚（base → 1 KiB → 4 KiB）。
backing 呼び出しはすべて 5,869 回。4 KiB 版の npm は −0.16 / −0.82%。
対象枚数の減少から実行時間の改善幅を予測できない。

second では最初の pread または再編集で通常 folio に移すと、同期前 pread で +4.62 / +0.52%、
1 B 上書きで +3.55 / +2.97%。4 ジョブすべてで同期前 splice が 501 B のゼロを返し、
mmap は EOPNOTSUPP、sync_file_range(7) は成功しても backing 0 blocks。base と fresh は
同じテストで正しい内容を返し、範囲同期後に 8 blocks。通常の fsync は三者とも 8 blocks。

同期後にキャッシュを破棄せず一巡だけ読む `warm` では再読込みの総時間が −20.04 / −22.57%。
一方、検証を含む backing 呼び出しは 10,000 → 20,000。base では clean folio が残り、
実験版では下層から再取得する。これは下層のページキャッシュにも当たり得るため、物理 I/O が
倍になったとは言えない。長期に反復する読み出しへの外挿は避ける。

## 改訂版

third では 1 KiB 以内をスナップショット経由で読み、128 B 以内のファイル内上書きは
バッファを直接更新する。伸長時は folio に移行。各 10 組で初回のみ −20.33 / −25.37%、
同期前 pread −21.18 / −24.81%、1 B 上書き −17.32 / −26.52%、15 回 −20.17 / −19.08%。
pread と単発上書きでも上層書き戻しは 0 枚。tar は −0.35 / −2.52%、
npm ci は −0.52 / +0.60%（短縮 5/10、4/10）。全削除の割当は引き続き 0 B。

splice と mmap の入口で通常 folio に移すと 4 ジョブとも今回の読み出し検査を通った。
範囲同期は 4/4 で依然 0 blocks。一般のマウントでは不採用。
dirty 単独も 15 回の上書きで −2.81 / −0.37%、npm で −0.65 / +0.92%。
実ワークロードで一貫した利得を確認できず見送る。
合計 6,000 計時行と 240 診断行。`run.sh` の一式は second の fresh と third の dirty が対象。
inode 実験版は限定検査のみで、改訂後の ENOSPC、O_DIRECT、clone、並行変更は未検証。
`boundaries.jsonl` の失敗は記録対象であり、Actions 成功は互換性の合格を意味しない。

## 先行研究と Linux の制約

- [Zhan ほか、FAST ’26、WSBuffer](https://www.usenix.org/system/files/fast26-zhan.pdf)
  は小さい書き込みを scrap buffer に集め、読み出し用ページキャッシュと分離する。
  今回検証したのは所有場所の分離だけで、共有バッファや非同期 read-before-write は実装していない。
- [スタック型 FS のキャッシュ重複、OLS 2012](https://kernel.org/doc/ols/2012/ols2012-wang.pdf)
  の問題意識は共通。ここでは 1 枚の下層ページに複数ファイルの端数が混在し、上層の
  mapping と単純に一対一対応させられない。書き戻し前には下層アドレス自体が未確定。
- Linux 7.0 の [ext4](https://github.com/torvalds/linux/blob/v7.0/fs/ext4/inline.c#L794)
  と [F2FS](https://github.com/torvalds/linux/blob/v7.0/fs/f2fs/inline.c#L264)
  は inline 格納でも folio と dirty 状態の移行を扱う。ディスク上の配置と RAM 内の所有権は別の設計判断。
- [sync_file_range](https://github.com/torvalds/linux/blob/v7.0/fs/sync.c) から
  [filemap_writeback](https://github.com/torvalds/linux/blob/v7.0/mm/filemap.c#L370)
  に進むと PAGECACHE_TAG_DIRTY がなければ `->writepages` の前で戻る。
  [inode のフラッシュ](https://github.com/torvalds/linux/blob/v7.0/fs/fs-writeback.c)
  や独自 `->fsync` が成功してもこの入口には届かない。
  [page-writeback.c](https://github.com/torvalds/linux/blob/v7.0/mm/page-writeback.c) の
  dirty タグ、writeback 開始・完了、待機、再 dirty 化には対応関係があり、folio ロックだけでは代替できない。
