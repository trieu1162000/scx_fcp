#!/usr/bin/env bash
# Build scx_fcp inside an existing scx workspace for the self-hosted CI runner.
#
# Environment:
#   SCX_ROOT   scx workspace                  (default: $HOME/workspace/scx)
#   SCX_SUB    scheduler source directory     (default: $SCX_ROOT/scheds/rust/scx_fcp)
#   BUILD_DIR  output binary directory        (default: <repo>/build)
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)
SCX_ROOT=${SCX_ROOT:-$HOME/workspace/scx}
SCX_SUB=${SCX_SUB:-$SCX_ROOT/scheds/rust/scx_fcp}
BUILD_DIR=${BUILD_DIR:-$ROOT/build}

die() { echo "ci_build: $*" >&2; exit 1; }

[ -f "$SCX_ROOT/Cargo.toml" ] || die "SCX_ROOT is not an scx workspace: $SCX_ROOT"
[ -d "$SCX_SUB" ] || die "missing scheduler source: $SCX_SUB"
[ -f "$SCX_SUB/Cargo.toml" ] || die "missing $SCX_SUB/Cargo.toml"

if [ "$ROOT" != "$SCX_SUB" ]; then
    cp -f "$ROOT/build.rs" "$SCX_SUB/build.rs"
    mkdir -p "$SCX_SUB/src"
    cp -a "$ROOT/src/." "$SCX_SUB/src/"
fi

cargo build --locked --release \
    --manifest-path "$SCX_ROOT/Cargo.toml" \
    -p scx_fcp

TARGET_DIR=${CARGO_TARGET_DIR:-$SCX_ROOT/target}
BIN="$TARGET_DIR/release/scx_fcp"
[ -x "$BIN" ] || die "missing built binary: $BIN"

mkdir -p "$BUILD_DIR"
install -m 0755 "$BIN" "$BUILD_DIR/scx_fcp"
echo "ci_build: installed $BUILD_DIR/scx_fcp"
