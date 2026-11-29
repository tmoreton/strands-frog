#!/usr/bin/env bash
set -euo pipefail

cloud_dir=$(cd -- "$(dirname -- "$0")" && pwd)
output=${1:-"$cloud_dir/function.zip"}
output_dir=$(cd -- "$(dirname -- "$output")" && pwd)
output="$output_dir/$(basename -- "$output")"
command -v cargo >/dev/null || { echo "Install Rust with rustup first." >&2; exit 1; }
command -v zig >/dev/null || { echo "Install Zig for the Linux ARM64 cross-build." >&2; exit 1; }
cargo lambda --version >/dev/null
(
    cd -- "$cloud_dir"
    cargo lambda build --release --arm64 --output-format zip --locked
)
cp -- "$cloud_dir/target/lambda/frog-voice/bootstrap.zip" "$output"
printf 'Built %s\n' "$output"
