#!/usr/bin/env bash
set -euo pipefail

# Build the self-hosted Quant program separately from the C++ compiler.
# Requires an existing `qu` compiler in PATH (or pass it as QU=...).

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
QU_BIN="${QU:-qu}"
OUT="${OUT:-$ROOT/build-selfhost/out}"

mkdir -p "$(dirname "$OUT")"
"$QU_BIN" "$ROOT/src/self-hosted/main.qu" -o "$OUT" "$@"
echo "Built: $OUT"
