# tmpdskfs on GitHub Actions

Status: experimental. Targets GitHub-hosted Linux runners (x86_64 and arm64).
The current minimal implementation (OS-independent Core Engine, OS adapter,
single backing, dense packing, sparse linear direct mapping, inline extent,
bump allocation/bulk reclaim, direct mmap, fast Allocate/Clear) is fixed as
release candidate `v0.1.0-rc3`. The action mounts one tmpdskfs workspace per job.

Renamed from the former product name to **tmpdskfs (Temporary Disk File System)** on
2026-12-22: repository `yoshi-taka/tmpdskfs`, Action `tmpdskfs`, kernel module
`tmpdskfs.ko` (`modinfo` name `tmpdskfs`), and mount type `tmpdskfs`.
Historical evaluation reports under `results/` keep the names used at measurement time.

## Usage

```yaml
jobs:
  build:
    runs-on: ubuntu-24.04
    steps:
      - uses: actions/checkout@v7
      # No Rust toolchain or kernel headers are needed for the prebuilt path.
      - uses: yoshi-taka/tmpdskfs@instant-clone-kernel
        id: ws
        with:
          mount-point: ${{ runner.temp }}/ws
          # Optional: restore a checkpoint image and clone it.
          # checkpoint: /path/to/workspace.ckpt
      - if: steps.ws.outputs.mounted == 'true'
        run: |
          cp -a my-project/. "${{ runner.temp }}/ws/"
          ( cd "${{ runner.temp }}/ws" && make )
```

Inputs: `mount-point` (required), `source`, `checkpoint`
(default 0), `reuse-backing` (default false), `prebuilt-module`,
`prebuilt-sha256`, `fallback` (default true).
Outputs: `mounted`, `fallback`, `module-source` (`prebuilt`, `build`, or
`fallback`), `module-origin` (`bundled`, `release`, `explicit`, `build`, or
`none`), `timings` (`download_ms`, `verify_ms`, `build_ms`, `insmod_ms`,
`mount_ms`, `total_ms` for the steps that ran).

## Module acquisition and verification

The action prefers a kernel-matched prebuilt module and only builds from
source when no verified module is available:

1. `prebuilt-module` + `prebuilt-sha256`: the caller pins the exact bytes.
   The hash, `vermagic` for `uname -r`, module name `tmpdskfs`, and
   embedded FS revision (`tmpdskfs_fs_rev`) are checked. The source-build path
   (headers, `rustc`, rustup target) is not touched. (`module-origin=explicit`.)
2. Bundled module in the action repository: the action ships a single
   `.bundle` file per supported kernel/arch under
   `.github/tmpdskfs-action/modules/` (for the current supported kernels,
   3 files, about 396-403 KB each). The bundle is one gzip-compressed JSON
   object containing the module bytes, its sha256 and the signed
   `.attestation.jsonl` text. The action decodes it, checks the module sha256,
   checks `vermagic`/name/`tmpdskfs_fs_rev` via `modinfo`, and runs the full
   offline Sigstore attestation verification (DSSE, Fulcio chain, workflow
   SAN, `github-hosted`, Rekor SET, subject digest) against the extracted
   module bytes. No release download or other network request is made on this
   path (`module-origin=bundled`, no `download_ms`).
3. Automatic release fetch: when the action itself is from
   `yoshi-taka/tmpdskfs` and the bundled file does not match the running kernel,
   it fetches the single
   `tmpdskfs-<uname -r>-<arch>-r<rev>.bundle` asset from the `modules`
   release (one request; contains module, sha256 and attestation). It runs the
   same verification. If no `.bundle` asset exists (older release), it falls
   back to the legacy three assets (`.ko`, `.sha256`,
   `.attestation.jsonl`) with the same checks. The release `.sha256` is
   consistency checking, not the trust anchor; the attestation signature and
   subject digest bound to the file bytes are verified with Node crypto
   against the pinned Sigstore trusted root shipped in the action. This path
   needs neither kernel headers, `rustc`, nor the `gh` CLI
   (`module-origin=release`).
4. Source build: installs headers if needed, requires `rustc`, adds the
   bare-metal target, and runs `make`. This is the only path that needs the
   Rust toolchain and kernel headers (`module-origin=build`).

If acquisition or verification fails, the action logs the reason and uses the
next path. If the build is unavailable or the module cannot be loaded/mounted,
it falls back as described below. `module-source=fallback` is always used for
a skipped mount so a fallback success is never reported as a prebuilt success.

`timings` measures the action's own steps in milliseconds; `total_ms` runs
from the first line of the action script to the mounted workspace.
`download_ms` is present only when the release-fetch path ran (the bundled
path has no download step), `verify_ms` includes bundle decode + sha256 +
`modinfo` + Sigstore attestation verification on prebuilt paths, `build_ms`
only on the source-build path, and `insmod_ms`/`mount_ms` on any mounted path.

`module-release.yml` builds the kernel-matched modules, attests them, and
publishes both the single `.bundle` distribution asset and legacy `.ko` +
`.sha256` + `.attestation.jsonl` assets (the latter kept for older action
references). `experiments/bench/module_bundle.py` creates the deterministic
gzip JSON bundle.

## Verification vs performance evaluation

Behavioral verification and timing evaluation are separate:

- Behavioral checks (`tmpdskfs-action.yml` and the third-party
  `yoshi-taka/tmpdskfs-action-test` workflow) assert only that the workspace
  mounted with the expected source (`prebuilt` / `build` / `fallback`), that
  `findmnt` reports `tmpdskfs` for real mounts, that fallback preserves existing
  data, and that files can be written/read. They do not fail on timing. The
  bundled jobs block GitHub release hosts after action acquisition, require
  `module-origin=bundled`, no `download_ms`, and check that the module is
  loaded exactly once while later workspace operations do not reload it
  (renamed self-test run `50926010515`, 10/10 jobs success; renamed third-party
  run `50926015192`, 15/15 success). A separate job hides the
  bundled files and verifies the single release `.bundle` path
  (`module-origin=release`, one bundle request, download 349.5 ms / total
  416.4 ms).
- `.github/workflows/action-intro-perf.yml` measures introduction time on
  x86_64 and arm64 GitHub-hosted runners (3 shards per architecture) for both
  the bundled action and the previous release-fetch action ref. It records
  `download_ms`, `verify_ms`, `insmod_ms`, `mount_ms`, `local_intro_ms`
  (verify + insmod + mount) and `total_ms` as CSV artifacts. The target remains
  `< 1000 ms` for end-to-end action time and `< 100 ms` for the
  module-controlled additional introduction cost. Run `50860305736`:
  - bundled: x86_64 local median **56.4 ms** / total **70.9 ms**; arm64 local
    **42.6 ms** / total **56.6 ms**; `download_ms` absent (0 network) on all 6
    samples.
  - previous release-fetch ref: x86_64 download median **338.4 ms** / total
    **393.3 ms**; arm64 download median **414.5 ms** / total **469.9 ms**.
  - Including GitHub runner Action acquisition (parsed from runner logs;
    network-noisy): bundled x86_64 median 584.8 ms acquisition + 70.9 ms =
    **671.6 ms**; arm64 457.8 + 56.6 = **516.3 ms**. Previous fetch ref:
    x86_64 339.7 + 393.3 = **710.9 ms**; arm64 611.4 + 469.9 = **1122.7 ms**.
    The bundled repository archive is 2.04 MB gzip vs 0.83 MB before (the
    three bundle files add 1.2 MB), so Action acquisition itself is still
    platform/network-dominated; the module runtime cost is below 100 ms and
    the extra release-download network is gone. Earlier run `50801125893`
    measured the same old fetch action at local medians 40.6/68.9 ms and
    network-dependent totals 2.5 s when GitHub release downloads were slow.
- FS body performance (`fs-body-eval.yml`) and Action workload comparison
  (`action-compare.yml`) are also performance evaluations, not behavior
  gates.

## What the action does

1. Checks the platform (Linux) and architecture (x86_64/arm64), validates
   the mount point, checkpoint and backing file, and resolves the module by
   the prebuilt/verified-release/source-build order above.
2. Loads the module with `insmod` and mounts the workspace with
   `mount -t tmpdskfs`.
3. Hands the workspace root to the job user.
4. A post step (always) unmounts only the exact path if it is still a
   `tmpdskfs` mount, then unloads the module.

It never deletes or truncates the backing file, the checkpoint, or anything
below the mount point. A non-empty mount point is refused (mounting over it
would hide the data). Backing files are created only when absent.

## Fallback

On an unsupported environment (wrong arch, missing headers, no rustc for the
source-build path, no matching verified prebuilt, module load rejected by
lockdown, mount failure), the action logs a warning and sets
`mounted=false`, `fallback=true`, `module-source=fallback` instead of failing,
when `fallback: true`. The job then runs on the ordinary filesystem. With
`fallback: false` the action fails instead. An unsupported kernel without a
matching release asset and without `rustc`/headers falls back without loading
anything.

## Constraints

- One tmpdskfs workspace per job (the post step tracks one mount).
- `sudo` is required; GitHub-hosted runners provide it without a password.
- Kernel headers and `rustc` are needed only when the source-build path runs.
- All mounts use the one direct dense data path; there is no Rust-side LRU cache.
- Not a complete POSIX filesystem; unsupported operations fail with their
  usual errno. There is no crash recovery, journaling, or generation management.
  Namespace/inode metadata lives in the mounted kernel `Ctx`; only explicit
  checkpoint export/restore preserves it. Data durability depends on the host
  filesystem holding the backing file.
- Disk space is not reclaimed per file. `unlink`/overwrite do not free backing
  blocks, and the data offset is a monotonic bump. Kernel chunks and memory are
  reclaimed in bulk when the workspace is cleared/destroyed; the backing file and
  checkpoints are left untouched by the Action post step and must be removed by
  the caller on a long-lived runner. Long-lived Agent workspaces must be reset by
  destroy/recreate (no GC/CAS/Lazy Restore/own cache). See README constraints.
- Checkpoint creation uses tar ingest (`build=`); the experimental directory-ingest
  option has been removed.
- Lazy Restore is a separate experiment and is not part of this action.
- GitHub-hosted runner fixed costs are recorded separately in
  `results/final-eval/action-overhead.md`: Action repository acquisition is about
  0.4-1.7 s (median 0.68-0.83 s); the first cold Node24 action launch is about
  0.17-0.20 s median on x86_64 / 0.03 s on arm64; and runner stalls can add
  0.6-3.5 s to any step (shell, empty JS action, checkout or tmpdskfs). The
  action's own internal verify+insmod+mount is only 36-83 ms (median 51-75 ms)
  and contains no extra tmpdskfs-specific processing.

## Supported kernels

Tested on the GitHub-hosted `ubuntu-24.04` x86_64 runners (Linux 7.0 Azure
and AWS kernels) and `ubuntu-24.04-arm` arm64 runners (Linux 7.0
`7.0.0-1020-azure`). The action repository bundles attested single-file
`.bundle` modules for these current kernels under
`.github/tmpdskfs-action/modules/` (x86_64 azure/aws and arm64 azure); the
`modules` release also carries the same single `.bundle` distribution plus
legacy `.ko` / `.sha256` / `.attestation.jsonl` assets for older action refs.
Any kernel without a matching bundled/release module uses the source-build
path when headers and `rustc` are available, and falls back otherwise.

Rename verification (2026-12-22, commit `7a1f84d`):
`module-release` run `50925424536` rebuilt and attested the signed modules and
published `tmpdskfs-<kernel>-<arch>-r1.bundle` plus legacy `.ko` assets for
x86_64 `7.0.0-1018-aws` / `7.0.0-1020-azure` and arm64 `7.0.0-1020-azure`.
The repository self-test (`tmpdskfs-action.yml`, run `50926010515`, 10/10 success)
verifies the bundled and explicit prebuilt paths, single release bundle fallback,
fallback data preservation, post cleanup, one module load per job, and actual
`findmnt` fstype `tmpdskfs`.
Third-party verification (`yoshi-taka/tmpdskfs-action-test`, run `50926015192`,
15/15 jobs success) blocks GitHub release hosts after action acquisition and
mounts from the bundled module without `rustc`, kernel headers, or `gh` CLI on
both architectures: `mounted=true fallback=false module-source=prebuilt
module-origin=bundled`, no `download_ms`, actual fstype `tmpdskfs`; fallback and
unsupported-kernel jobs also succeed.
Final regression: `vfs-probe` run `50926000484` (x86_64 / arm64 success),
`rust-engine` run `50926005425` (see results/final-eval/tmpdskfs-rename.md).

Earlier pre-rename checks (`50859868936`, `50859863852`, `50859486212`) remain
in `results/` as historical data.

## Benchmarks

From `results/instant-clone/` and `research/instant-states.md` (GitHub-hosted
runner, 4 vCPU, 16 GiB):

- Workspace generation (10k files): 43 ms tmpdskfs vs 7.4 s ext4 full copy vs
  46 ms EROFS+OverlayFS. 64 workspaces mount in 177 ms.
- Peak memory (10k files, W=16): 226 MiB tmpdskfs, 355 MiB OverlayFS,
  1284 MiB ext4 copy. 64 workspaces complete under a 1 GiB cgroup.
- Extra disk (10k files, W=16): 28 MiB tmpdskfs, 60 MiB OverlayFS, 648 MiB
  ext4 copy.
- Checkpoint image: 1.6 MB at 10k files, 14.6 MiB at 100k, 164 MiB at 1M.
- Module build ~8-10 s, `insmod` 4-11 ms, mount 2-3 ms.
- Prebuilt release acquisition (download + Node Sigstore verification + insmod +
  mount): 0.42-0.60 s in single-run timing and 0.34-0.63 s across 8 runners
  (runs `50621757003`, `50621795535`, `50621832065`, `50621881475`); no rustc,
  kernel headers, or `gh` CLI required.
- Bundled prebuilt introduction (run `50860305736`, x86_64/arm64, 3 shards):
  no release download; module-controlled runtime median 70.9 ms x86_64 /
  56.6 ms arm64 (verify+bundle decode+Sigstore+insmod+mount), below the
  100 ms additional Introduction target. Previous release-fetch action runtime
  was 393.3 / 469.9 ms (download medians 338.4 / 414.5 ms). Including GitHub
  Action acquisition parsed from runner logs, median full time was
  671.6 ms x86_64 / 516.3 ms arm64 bundled vs 710.9 / 1122.7 ms release-fetch;
  Action acquisition itself is platform/network-noisy and the action archive
  grew from 0.83 MB to 2.04 MB gzip with the three bundled modules.
- 100k-file cache restore through the action (same runner, random order, 5
  repeats, run `50621958898`): total p50 3.57 s tmpdskfs vs 12.23 s ext4 (0.29x),
  peak memory 1.29 GiB vs 2.91 GiB, image 15.3 MB vs 1.06 GB. OSS build/test
  is near parity/slightly faster overall; pnpm cold install is slower in its
  install phase (0.58 s vs 0.17 s) and shows no consistent total advantage.

Build-heavy workloads are the weak case: at W=4 with ripgrep, tmpdskfs peaked at
3.5 GiB versus 2.3 GiB for OverlayFS because the private backing's page cache
is charged to the job. The shared image itself is outside the cgroup
(57 KiB for ripgrep, 164 MiB at 1M files).

## Reproducing

- `experiments/rust-freestanding/vfs_probe/run.sh`: VFS integration suite.
- `experiments/bench/clone_matrix.sh`: workspace generation matrix.
- `experiments/bench/module_bundle.py`: packages a `.ko`, `.sha256` and
  `.attestation.jsonl` into one `.bundle`.
- `experiments/bench/action_compare.sh`: one-runner ext4 comparison through the
  action's prebuilt path (pnpm cold install, cache restore, OSS build/test).
- `experiments/bench/lifecycle_sweep.sh` + `lifecycle_refs.sh`: 0/10k/100k/1M
  lifecycle sweep and reference-lifetime tests.
- `.github/workflows/tmpdskfs-action.yml`: action self-test (behavior).
- `.github/workflows/action-intro-perf.yml`: prebuilt introduction timing
  evaluation and <1 s target tracking.
- `.github/workflows/module-release.yml`: multi-kernel attested module release.
- `.github/workflows/lifecycle-sweep.yml`, `.github/workflows/action-compare.yml`:
  CI drivers for the lifecycle and comparison benchmarks.
- `.github/workflows/action-overhead-eval.yml`,
  `.github/workflows/action-overhead-isolation.yml` +
  `experiments/bench/action_overhead_summary.py`: same-runner shell / empty JS /
  empty composite / tmpdskfs Action startup fixed-cost evaluation.
