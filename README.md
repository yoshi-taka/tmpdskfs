# tmpdskfs（Temporary Disk File System）— CI / Coding Agent 向けの短命 Linux ファイルシステム

tmpdskfs は GitHub-hosted Linux runner（x86_64 / arm64）上の CI ジョブや
Coding Agent が使う短命 workspace 向けの、実験的なファイルシステムです。
汎用 FS を目指さず、少数のデータ経路で **disk-backed の小ファイルを密に置き、
DRAM 使用量と管理処理をできるだけ削ること**に集中しています。

`v0.1.0-rc4` は `v0.1.0-rc3` の最小構成に遅延割り当てを加えています。過去の研究で棄却した
fused API、chunked32、sparse index、Node/FileData 統合、sharded backing、
Core mutex 分割は製品経路に含めていません。

## 名称

正式名称は **tmpdskfs（Temporary Disk File System）** です。2026-12-22 に旧称から改名し、リポジトリ・Cargo crate・kernel module・mount type・GitHub Action を次の名前に揃えました。

| 対象 | 名称 |
|---|---|
| リポジトリ | `yoshi-taka/tmpdskfs`（第三者の動作確認用: `yoshi-taka/tmpdskfs-action-test`） |
| Cargo crate | `tmpdskfs-engine`（lib `tmpdskfs_engine`） / `tmpdskfs-engine-kernel`（lib `tmpdskfs_engine_kernel`） |
| kernel module | `tmpdskfs`（ビルド成果物 `tmpdskfs.ko`、`modinfo` name `tmpdskfs`、FS revision `tmpdskfs_fs_rev`） |
| mount type | `tmpdskfs`（`mount -t tmpdskfs` / `findmnt` FSTYPE） |
| GitHub Action | `tmpdskfs`（`.github/tmpdskfs-action/`、workflow `.github/workflows/tmpdskfs-action.yml`） |
| prebuilt bundle | `tmpdskfs-<uname -r>-<arch>-r1.bundle`（同梱先 `.github/tmpdskfs-action/modules/`） |

`results/` 配下の既存の計測レポートと raw data は、計測当時の旧称をそのまま保持しています。数値の意味に変更はありません。

## 最小構成

- **OS 非依存 Core Engine** — `experiments/rust-fs/crates/tmpdskfs-engine`。
  namespace、名前アリーナ、extent map、chunked store を `no_std` /
  ベアメタル target でビルドでき、`target_os` / `target_arch` / `asm!` を
  Core に置かない。Core は Linux 固有処理を持たない。
- **OS 固有 Adapter** — `experiments/rust-freestanding/vfs_probe` の C shim。
  VFS の inode/dentry/file 操作、backing file の page cache / writeback、
  mmap fault、カーネル側のチャンク割り当てと総数制限を担当する。Rust の freestanding
  `no_std` object を kernel module にリンクする。
- **single backing** — workspace のデータは 1 本の backing file に置く。
  checkpoint は共有 base image として読み取り専用で使い、clone の書き込みは
  同じ mount の private backing に COW で置く。base image は clone から変更しない。
- **dense packing** — extent の長さを 8 byte 単位に切り上げ、64 KiB 未満で
  4 KiB の倍数にならないものは隙間を詰めて置く。その他は direct mmap 用に
  page 境界に置く。`tmpdskfs_punch_hole=1` で割り当てる場合は 4 KiB 以上を
  page 境界に揃え、削除時にブロックを返せるようにする。位置が揃わない
  ファイルの mmap は通常の folio 経路を使う。
- **sparse linear direct mapping** — clone でなく、すでに 4 KiB 以上 mapped
  なファイルの未マップ範囲への write は、page-aligned の sparse backing span
  に線形写像する。確保長は mapped 量に応じて 4 KiB から最大 16 MiB まで幾何級数で
  伸ばし、次の既存 extent で上限を切る。未書き込み部分は backing の sparse hole
  のままで、読み出しは zero、disk block は消費しない。clone、base limit 超過、
  割り当て失敗は従来の dense extent 経路へ fallback する。新しい persistent
  field や lock は増やさない。
- **連続書き込み** — `mount -o large_folios` で、通常ファイルに最大16ページ
  （4 KiB ページなら64 KiB）の folio を許可します。大きなファイルをまとめて
  書く作業向けです。書き込み後の部分更新では、1 byte の変更でも最大16ページを
  書き戻します。細かい上書きが多い用途では既定のまま使用してください。
- **cold metadata table** — uid/gid/atime/mtime/ctime は 40 B の `Node` に置かず、
  ino 単位の固定長 record に保存します。record は inode を掴んだ時点で確保し
  （失敗は `ENOMEM` として返す）、eviction では既存 record を更新するだけなので
  メモリ不足で失われません。再読込時に戻し、checkpoint と clone に含めます。
- **inline extent** — `FileData` (40 B) に inline extent を 1 個持ち、
  2 個目以降だけ共有 extent arena に spill する。1 extent のファイルが大半なので
  arena allocation と間接参照を避ける。
- **bump allocation と一括回収** — data offset は `data_next` の単調な bump、
  extent arena / chunk store は chunk 単位でまとめて確保・回収する。ファイル単位の
  allocator free-list や GC は持たない。
- **direct mmap** — page-aligned な extent は backing page を VFS に直接
  map する。dirty/writeback folio がある間は fallback page cache の fault に
  任せ、writeback 後に直接 map する。`MAP_SHARED` の writeback と
  通常 read/write の coherence を保つ。
- **高速 Allocate/Clear** — workspace の Allocate は backing の作成と必要な
  metadata 初期化だけ、Clear は mount の破棄と chunk の一括返却で行う。
  再利用可能な chunk は registry の O(1) free list で回収する。

レイアウトは次の固定値です（trace 用の一時フィールドは持たない）。

| struct | size | 備考 |
|---|---:|---|
| `Node` | 40 B | inode metadata、名前の inline 領域を含む |
| `Child` | 16 B | directory entry。長い名前は NameArena を参照 |
| `FileData` | 40 B | inline extent 1 個を含む。`FileData <= 40 B` をコンパイル時 assert |
| `Extent` | 24 B | `foff` / `doff` / `len` |

## FS 本体性能（Action 導入なし・通常 mount）

FS 本体の性能は、GitHub Action・checkpoint・clone を使わない通常の writer mount で、ext4 / tmpfs / tmpdskfs を同一 runner 内で乱順に 5 reps 比較した値です（`final-fs-eval` run `50902762560`、x86_64 / arm64）。全比較表と生データは **[results/final-eval/README.md](results/final-eval/README.md)** にあります。Action の導入時間・CI 全体の性能は次節で分離しています。通常 ext4 / ext4_nojrnl / ext4_loop / tmpfs / tmpdskfs の 5 FS 比較（metadata、1k–1M、memory、disk）は **[results/investigation/2026-12-22-performance-investigation.md](results/investigation/2026-12-22-performance-investigation.md)**（run `50999509217`）を参照してください。

### 4 KiB / 10k files micro ops（median ns/op）

同じ runner 上で順序をランダム化した計測です（`direct-final-eval` run `50894662573`、raw data は `results/hotpath/direct-final-*`）。x86_64 と arm64 は runner が違うため、同じ行内で比較します。

| FS | x86 create | x86 rename | x86 unlink | x86 readdir | x86 read | x86 write | arm64 create | arm64 rename | arm64 unlink | arm64 readdir | arm64 read | arm64 write |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| tmpdskfs | 3,445 | 1,802 | 1,184 | 10,907 | 769 | 830 | 5,795 | 2,888 | 2,058 | 10,543 | 1,374 | 1,379 |
| ext4 | 8,377 | 10,540 | 4,228 | 27,972 | 1,009 | 981 | 10,837 | 10,289 | 7,031 | 33,698 | 1,539 | 1,595 |
| tmpfs | 2,835 | 1,671 | 1,686 | 20,109 | 699 | 587 | 5,004 | 3,072 | 3,268 | 44,957 | 1,381 | 1,084 |

tmpdskfs は ext4 より create/rename/unlink/readdir/read/write が速く、tmpfs と比べると metadata は同等〜やや遅く、read/write は tmpfs に劣る領域があります。mmap の read fault は ext4 より遅い一方、`MAP_SHARED` の write_msync は ext4 より速い結果です。

### 実 CI workload（median elapsed seconds）

`npm install` / `pnpm install` / Cargo clean build を同じ runner で実行した中央値です（2 reps）。

| arch | FS | npm s | pnpm s | cargo s |
|---|---|---:|---:|---:|
| x86_64 | tmpdskfs | 0.880 | 0.130 | 13.830 |
| x86_64 | ext4 | 0.970 | 0.200 | 13.865 |
| x86_64 | tmpfs | 0.870 | 0.090 | 13.380 |
| arm64 | tmpdskfs | 1.240 | 0.150 | 18.550 |
| arm64 | ext4 | 1.535 | 0.455 | 19.595 |
| arm64 | tmpfs | 1.210 | 0.110 | 18.375 |

### Agent workload（median ms）

| arch | FS | read | edit p1 | edit p8 |
|---|---|---:|---:|---:|
| x86_64 | tmpdskfs | 13.6 | 48.7 | 34.2 |
| x86_64 | ext4 | 14.8 | 90.7 | 57.5 |
| x86_64 | tmpfs | 13.3 | 48.1 | 32.3 |
| arm64 | tmpdskfs | 22.3 | 81.3 | 45.7 |
| arm64 | ext4 | 24.3 | 184.6 | 95.6 |
| arm64 | tmpfs | 21.9 | 80.4 | 44.0 |

### メモリ・ディスク・lifecycle

- 128 / 256 / 512 MiB の cgroup 制限で、tmpdskfs は **x86_64 / arm64 とも 2/2 完走**（OOM なし）。4 GiB 制限を含む FS-body 計測の peak は x86 267.9 MB / arm64 269.9 MB で、ext4（295.8 / 296.4 MB）より低く、tmpfs（252.1 / 254.6 MB）よりわずかに高い程度です。
- 論理サイズと backing の実割当・実書き込みを分離すると、small64（50k × 64 B）の allocation は 3,203,072 B（論理の 1.001×）、物理 write は 1.04× で、ext4 の 64.4× allocation より小さい結果です。
- 初期化〜破棄の lifecycle 合計は x86 115.0 ms / arm64 69.0 ms（ext4 198.0 / 116.0 ms）。
- Sparse linear direct mapping 前後の extent trace では、build/test の extent insert・remove・moved bytes を大きく削減しました（詳細は `results/final-eval/README.md`）。

## GitHub Action 導入・CI 性能（FS 本体性能と分離）

ここでは FS 本体の micro/workload 性能とは分けて、GitHub-hosted runner 上で Action を取得・検証・load・mount する固定費と、導入後の通常 CI（checkout / dependency install / build / test）を扱います。Action の導入時間は FS 本体の性能表に混ぜず、同じ runner 上で測った固定費として独立に比較しています。

### Action 導入の固定費（同一 runner 比較）

`action-overhead` run `50914473144`（matrix 50 job）と `50914881115`（isolation 30 job）の分離測定です。空 JS Action / 空 composite Action / 通常 shell / tmpdskfs Action を同一 runner で比較し、Action repository 取得・runner/Node 起動・Action 内部の verify/insmod/mount を分けました。medians、単位 ms（範囲はレポート参照）。

| 項目 | x86_64 | arm64 |
|---|---:|---:|
| Action repository 取得（tmpdskfs Action 単独） | 766.3 | 677.7 |
| runner Set up job（`uses:` なし） | 42.6 | 55.4 |
| 最初の cold Node24 Action 起動（空 JS、group→first） | 172.2 | 31.9 |
| tmpdskfs Action 1 回目 cold（step wall） | 286.7 | 108.0 |
| tmpdskfs Action warm（checkout 後、step wall） | 100.0 | 95.4 |
| 　うち Action 内部 `total_ms`（verify+insmod+mount） | 57.5 | 51.9 |
| 通常 shell / 空 composite / 空 JS Action（warm） | 17.4 / 19.3 / 30.9 | 14.2 / 18.0 / 32.2 |
| tmpdskfs Action の post cleanup | 68.3 | 72.1 |

- Action 内部処理は verify（bundle 展開・hash・modinfo・Sigstore attestation 検証）約 16–36 ms、insmod 約 6–10 ms、mount 約 6–9 ms で、余分な tmpdskfs 固有処理はありません。
- GitHub Actions の固定費（Action 取得 0.4–1.7 s、cold Node 起動、runner の一時停止による 0.6–3.5 s の外れ値）は製品コードでは除去できません。詳細と raw log は **[results/final-eval/action-overhead.md](results/final-eval/action-overhead.md)**。

### 導入後の通常 CI（checkout / dependency install / build / test）

同一 runner 上で A 通常 ext4 / B 手動 tmpdskfs mount / C Action mount を乱順 5 reps 比較しました（`install-eval` run `50910905573`、x86_64 / arm64、全 180 run 成功）。Action の導入固定費は上の表に分離してあり、以下は導入後（checkout + install + build + test）の性能です。

| arch | mode | install ext4 ms | install 手動 ms | install Action ms | post-intro ext4 ms | post-intro Action ms | Action/ext4 |
|---|---|---:|---:|---:|---:|---:|---:|
| x86_64 | local | 169 | 169 | 166 | 519 | 489 | 0.942 |
| x86_64 | registry-offline | 284 | 277 | 272 | 618 | 590 | 0.955 |
| x86_64 | registry-online | 354 | 353 | 349 | 689 | 677 | 0.983 |
| arm64 | local | 248 | 247 | 255 | 696 | 680 | 0.977 |
| arm64 | registry-offline | 450 | 455 | 451 | 884 | 874 | 0.989 |
| arm64 | registry-online | 541 | 545 | 538 | 983 | 957 | 0.974 |

- 小規模 CI を含め、導入後の post-intro は全 6 条件で **Action ≤ ext4**（0.942–0.989）。Action と手動 mount の差も range 内です。
- dependency install の Action/ext4 比は x86_64 0.958–0.986、arm64 0.994–1.028。syscall 分解では network syscall と待ちが online で増えますが、生成 file 数・bytes・symlink/hardlink・fsync・cache 状態は A/B/C で同一でした。詳細は **[results/final-eval/install-eval.md](results/final-eval/install-eval.md)**。
- 前回 `final-action-eval` の job 全体値（別 runner 比較）は固定費と runner 雑音を含む参考値であり、install 劣化の根拠にはしません。

## 検証と prebuilt module

- Core Engine の単体・property・allocation failure・formal (Z3/TLA+)・Miri・
  fuzz と x86_64 / aarch64 bare-target の OS/CPU 非依存チェックは
  `.github/workflows/rust-engine.yml`、Linux kernel module の
  write/read/mmap/truncate/ENOSPC/COW/clone/並行性/sparse 回帰は
  `.github/workflows/rust-kmod.yml` の VFS ジョブで x86_64 を検証します。
  rc4 のモジュールのソース `a0b689b` は `rust-kmod` run `52252823389`、
  `rust-engine` run `52252823363` で検証済みです。x86_64 / arm64 両方の
  VFS 回帰と 20 GiB の loop device での容量超過試験は run `52251465303` で実施しました。
  改名時の回帰（2026-12-22、fsync scope 修正 `6912195` / branch `d3f112b`）は `vfs-probe` run
  `51001617112`（x86_64 / arm64 成功、fsync scope regression 含む）、`rust-engine` run
  `50926005425`（成功、engine crate は不変）、`module-release` run `50999318399`
  （3 kernel/arch の署名付き bundle を再生成）、`tmpdskfs-action` run `51001373241`
  （10/10 成功）で確認済みです。第三者リポジトリ `yoshi-taka/tmpdskfs-action-test` の
  `use.yml` run `51001377973`（15/15 成功）でも、release host 遮断・rustc/headers なしで
  bundled module が動作し、`findmnt` FSTYPE `tmpdskfs` を確認しました。
  改名は識別子・パス・名前の変更で、FS 本体のアルゴリズム（product code `3383750`）は
  変えておらず、調査で確認した fsync の対象 extent 外 flush 修正だけを追加しています。
  sparse 回帰には、zero hole、truncate 後の旧データ非復活、1 GiB offset、
  EFBIG/overflow 拒否、interleaved direct span の非重複、dirty mmap coherence
  を含みます。
- kernel-matched prebuilt module は `.github/workflows/module-release.yml` が
  x86_64 / arm64 でビルドし、SHA-256 と Sigstore attestation を付けて
  `modules` release に公開します。rc4 は `module-release` run `52298458305`
  で署名付き module を再生成し、3 kernel/arch 分の `.bundle` をリポジトリ内の
  `.github/tmpdskfs-action/modules/` にも反映しています。workspace Action は
  attestation をオフライン検証してから、対応 kernel の bundled module を優先し、
  なければ release から取得し、それもなければソースビルドに fallback します。
  詳細は `GITHUB_ACTIONS.md` を参照してください。

## 既知の制約

### 対応環境

- **対象は GitHub-hosted Linux runner の x86_64 / arm64 のみ**です。Windows / macOS adapter は持たず、汎用 POSIX FS の完全互換を目指しません。
- tmpdskfs は kernel module として mount します。同梱 prebuilt module は確認済み kernel release（x86_64: `7.0.0-1018-aws` / `7.0.0-1020-azure`、arm64: `7.0.0-1020-azure`）向けで、kernel release・`vermagic`・module name `tmpdskfs`・`tmpdskfs_fs_rev` が一致する場合だけ使えます。
- 一致しない kernel は、その kernel の headers と Rust bare-metal target がある場合のみソースビルド経路を使えます。headers / `rustc` がない、または module load が禁止された環境では Action が fallback します。backing は host filesystem 上の 1 ファイル、または raw block device です。block device は clone 不可（private COW 用の第 2 device がないため）で、中身が非ゼロの device は明示の `-o overwrite` が必要です。Action の backing 指定はファイル経路です。
- cgroup memory 制限は 128 MiB 以上で確認しています。64 個を超える同時 `Ctx` は作れません。
- 性能は runner の雑音を含みます。GitHub-hosted x86_64 では hardware PMU が取れず、arm64 でも L2/LLC/TLB の完全な PMU は得られません。性能表は同一 runner 内の比較とし、異なる arch / runner の絶対値を比較しません。

### 耐久性・データ保全

- **実験的な短命 workspace 向けで、crash recovery・journaling・世代管理はありません。** namespace / inode metadata は mount 中の kernel `Ctx` にあり、mount を失うと自動復旧しません。データは単一の backing（host filesystem 上のファイル、または raw block device）に書かれ、その耐障害性・永続性は backing に依存します。
- ソース版の raw block device はマウント時の容量（内部の 1 TiB 境界まで）を上限とし、`df` の空きには書き戻し前の予約も反映します。新しい領域を確保できない書き込みは部分成功または `ENOSPC` になります。共有 `mmap` の書き込み時は folio 全体の空きが必要で、不足時は `SIGBUS` になり得ます。書き戻し前に削除して最後の参照を閉じれば予約は戻ります。書き戻し済みの領域は一括解放方式のため、削除してもマウント中は再利用しません。利用中のデバイスの縮小には対応しません。
- 通常ファイルの backing は初期ファイルサイズを超えて拡張します。たとえば `truncate -s 1G` は使用量の上限を設定しません。容量不足の試験には、空き容量や quota を制限したホストファイルシステムを使い、`fsync` または `syncfs` のエラーも確認してください。
- **通常ファイルを backing に使う場合、既定の `fsync` / `fdatasync` は tmpdskfs と保存先の対象範囲の書き戻しを待ちます。** 保存先のジャーナルのコミットやデバイスキャッシュの FLUSH は要求しないため、電源断で同期済みデータが失われる可能性があります。
- `mount -t tmpdskfs -o fsync_full <backing> <mountpoint>` で従来の保存先への同期を要求できます。checkpoint・clone・ブロックデバイスでは従来の同期が既定です。どの設定でもファイルシステム全体のクラッシュ整合性は保証しません。必要な出力は外部に保存してください。
- `tmpdskfs_fsync_noop=1` または `-o fsync_noop` では書き戻しも待たず、記録済みのエラーのみ返します。`-o fsync_full` はモジュール全体の `tmpdskfs_fsync_noop` より優先し、マウントオプション `fsync_noop` / `no_sync` との同時指定はエラーです。旧同梱モジュールの既定は従来の同期のままです。
- clone は共有 checkpoint/base image を読み取り専用で使い、書き込みを private backing に COW で置きます。direct mapping は clone では使わず、base image を変更しません。
- Action は既存の backing file や checkpoint を削除・truncate しません。非空の mount point や、checkpoint / `reuse-backing` 指定のない非空 backing は拒否して fallback します。logical size は kernel の large-file 上限まで扱い、sparse hole は実 allocation を持ちません。data allocation は base/private の 1 TiB 境界が上限で、境界を超える write は EFBIG / ENOSPC として失敗します。
- `-o disposable` は一時作業用です。対応モジュールでは最後のアンマウント時に未同期のデータを書き戻さず、メタデータの保存も省きます。利用中の `fsync` は通常どおりです。checkpoint・clone・ブロックデバイスでは無効です。Action がこの指定を使うのは、`source`・`checkpoint`・`reuse-backing: true` の指定がなく、既定の backing を新規作成する場合だけです。旧同梱モジュールはこの指定を無視します。
- `-o disposable,pipeline` は専用の通常ファイルを backing に使い、展開後に `syncfs` と backing の `fsync` を行う場合の選択肢です。上層の一括書き戻し中に、新たに割り当てた領域が 4 MiB の境界を越えると、別のワーカーが下層の書き戻しを先に始めます。同期の完了条件は変わりません。未同期のまま破棄する作業では不要です。`disposable` が無効なマウントでは働きません。既定は無効で、旧同梱モジュールには含まれません。
- 物理 disk の上限は host filesystem の空き容量・quota です。容量不足時は ENOSPC または部分書き込みを返し、コミット済みデータを壊しません。

### 領域回収

- data offset は `data_next` の単調 bump で、`unlink` や overwrite で backing file の disk block を個別回収しません。extent arena / chunk store は chunk 単位で確保し、**workspace の Clear（mount 破棄）で chunk を一括返却**します。ファイル単位の allocator free-list、GC、TRIM は持ちません。
- 既定 off の `tmpdskfs_punch_hole=1` では、最後の link が消えたファイルに限り、page-aligned な 4 KiB 以上の extent の page cache を破棄して `PUNCH_HOLE` で host block を返します。direct mmap が 1 つでもある間は punch を skip します（backing folio は隣接ファイルにまたがり得て、mapped folio は truncate できないため）。dense packing の小 extent、truncate や上書きで不要になった領域は対象外で、offset 空間は再利用しません。
- backing file 自体の disk 領域は host filesystem に残るため、不要になった backing / checkpoint は呼び出し側が削除する必要があります。Action の post は unmount と module unload だけを行い、backing と checkpoint を残します（GitHub-hosted runner では job 終了後に runner ごと破棄されます）。
- 同一 mount を長時間使うと backing allocation が増え続けます。計測では 5,000 回の 4 KiB create/unlink で **+20.48 MB/cycle**、npm ci 反復で **+83.3 MB/cycle**（live workspace 77.36 MB 一定）でした。8 GiB backing では約 400 cycle（npm は約 96 cycle）で容量に達する目安です。
- 長く生きる Agent workspace は、irreplaceable なデータを外部に保存し、source / lockfile / cache から再生成できる単位で **workspace を destroy/recreate（Clear）して一括回収**してください。GC、CAS、Lazy Restore、独自キャッシュは実装していません。

### 報告・未対応機能

- **`statfs` / `df` は backing file の host filesystem を報告**: size/used/avail は backing file がある host FS の値（block size は PAGE_SIZE に換算）、type は tmpdskfs です。workspace 単体の消費量ではなく host 全体の値なので、`df` の used は workspace の使用量と一致しません。physical disk の上限は host の空き容量・quota です。cache 中の inode は `i_blocks=0` を返すため `st_blocks`/`du` は reload まで 0 になります。計測では backing file の `stat`/`du` を正とし、README のディスク表も backing allocation で評価しています。
- **対応する追加操作**: `O_TMPFILE`（`linkat(AT_EMPTY_PATH)` で link 可能、`O_EXCL` は不可）、`fallocate(FALLOC_FL_PUNCH_HOLE|FALLOC_FL_KEEP_SIZE)`、`O_DIRECT`（4 KiB alignment。offset / length / buffer が揃わない要求は EINVAL）、`user.*` / `trusted.*` / `security.*` xattr（overlayfs の upperdir として mount・copy-up を確認）。punch は論理 hole を常に作り、完全に覆われた page-aligned 範囲だけ backing block を返します。`fallocate` の mode 0（領域確保）は EOPNOTSUPP です。xattr の payload は通常の data path に置き、handle を cold Meta record に保持するため inode eviction / checkpoint / clone でも失われません。
- **未対応操作**: reflink（`FICLONE`）は EOPNOTSUPP、fifo / socket / device node の作成は EPERM。directory の `fsync` は成功しますが no-op です（namespace metadata は mount 中の kernel `Ctx` にあり、unmount 時の checkpoint にのみ書かれるため、fsync(dir) では create/rename を永続化できません）。これらはテスト済み CI workload に必要ないため、汎用 POSIX 互換のための追加はしません。
- 性能差の調査・修正・5 FS（通常 ext4 / ext4_nojrnl / ext4_loop / tmpfs / tmpdskfs）の公式比較は **[results/investigation/2026-12-22-performance-investigation.md](results/investigation/2026-12-22-performance-investigation.md)** にあります（run `50999509217`、`51000629115`、`51001368745` ほか）。

### 性能上の制約

- **single backing の直列化**: 同じ backing inode への高並列 pwrite は host filesystem の inode lock により tail latency が伸びます（T32 の micro では ext4/tmpfs より遅い）。実 Cargo build と Agent 編集（p8）では ext4/tmpfs と同等〜数 % 以内でした。sharded backing や range reservation は追加状態と管理コストに見合う効果がなく不採用です。
- **mmap read は ext4 より遅い**。direct mmap は writable writeback と coherence を優先しており、cold/warm read fault は ext4 より遅い領域があります。
- **GitHub Actions の固定費**: Action 取得 0.4–1.7 s、cold Node 起動、runner の一時停止（0.6–3.5 s の外れ値）は GitHub Actions 側の固定費・制約です。導入固定費と導入後性能は分離して評価しています（`results/final-eval/action-overhead.md`）。
- 数値は runner の雑音を含むため、小さい差は再現性を確認して判断します。最新の生データは `results/hotpath/` と `results/fs-body/`、設計判断と棄却理由は `research/hotpaths.md`、`research/fs-body.md`、`REQUIREMENTS.md` にあります。

## リポジトリ構成

| path | 内容 |
|---|---|
| `experiments/rust-fs/crates/tmpdskfs-engine/` | OS 非依存 Core Engine |
| `experiments/rust-fs/crates/tmpdskfs-engine-kernel/` | kernel 向け Core の bridge / chunk store |
| `experiments/rust-freestanding/vfs_probe/` | OS 固有 C Adapter + Rust module 本体 |
| `experiments/bench/` | micro / workload / disk / memory 計測 |
| `results/` | 計測の raw data と要約 |
| `research/` | 設計、調査、採用・棄却の記録 |
| `.github/workflows/` | 回帰試験・A/B 評価・prebuilt module release |
| `GITHUB_ACTIONS.md` | Action の使い方と prebuilt module 検証 |
