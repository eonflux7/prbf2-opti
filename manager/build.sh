#!/usr/bin/env bash
set -euo pipefail

MANAGER_DIR="$(cd "$(dirname "$0")" && pwd)"
DIST_DIR="$MANAGER_DIR/dist"
mkdir -p "$DIST_DIR"

TARGET="${1:-all}"

build_linux() {
  echo "==> Building PR Opti Manager (Linux x86_64)..."
  cargo build --manifest-path "$MANAGER_DIR/Cargo.toml" --release
  cp "$MANAGER_DIR/target/release/pr-opti-manager" "$DIST_DIR/pr-opti-manager-linux-x64.tmp"
  chmod +x "$DIST_DIR/pr-opti-manager-linux-x64.tmp"
  mv -f "$DIST_DIR/pr-opti-manager-linux-x64.tmp" "$DIST_DIR/pr-opti-manager-linux-x64"
  ls -lh "$DIST_DIR/pr-opti-manager-linux-x64"
}

build_windows() {
  echo "==> Building PR Opti Manager (Windows x86_64 GNU)..."
  cargo build --manifest-path "$MANAGER_DIR/Cargo.toml" --release --target x86_64-pc-windows-gnu
  cp "$MANAGER_DIR/target/x86_64-pc-windows-gnu/release/pr-opti-manager.exe" \
     "$DIST_DIR/pr-opti-manager-windows-x64.exe.tmp"
  mv -f "$DIST_DIR/pr-opti-manager-windows-x64.exe.tmp" \
     "$DIST_DIR/pr-opti-manager-windows-x64.exe"
  ls -lh "$DIST_DIR/pr-opti-manager-windows-x64.exe"
}

case "$TARGET" in
  linux)   build_linux ;;
  windows) build_windows ;;
  all)     build_linux; build_windows ;;
  *)
    echo "Usage: $0 [linux|windows|all]" >&2
    exit 2
    ;;
esac
