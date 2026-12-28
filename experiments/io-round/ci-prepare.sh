set -euo pipefail
t=$1
mkdir -p "$t/tools" "$t/pnp" "$t/build/crates"
npm install --prefix "$t/tools" --no-audit --ignore-scripts --no-fund pnpm@10.28.0
export PATH="$t/tools/node_modules/.bin:$PATH"
cp "$t/project/package.json" "$t/pnp"
CI=false pnpm --dir "$t/pnp" install --ignore-scripts --store-dir "$t/store" --reporter=silent
sha256sum "$t/pnp/pnpm-lock.yaml" >> measures/host
for crate in tmpdskfs-engine tmpdskfs-engine-kernel; do
  cp -r "experiments/rust-fs/crates/$crate" "$t/build/crates/"
done
sed -i '/^\[dev-dependencies\]/,+1d' "$t/build/crates/tmpdskfs-engine/Cargo.toml"
cat > "$t/build/Cargo.toml" <<'TOML'
[workspace]
members = ["crates/tmpdskfs-engine", "crates/tmpdskfs-engine-kernel"]
resolver = "2"
TOML
cargo build -q --offline -j4 --lib --manifest-path "$t/build/Cargo.toml"
rm -rf "$t/build/target"
git init -q "$t/project"
git -C "$t/project" add -f node_modules
git -C "$t/project" write-tree >> measures/host
git -C "$t/project" ls-files -z > "$t/index"
rustc -V >> measures/host
pnpm -v >> measures/host
