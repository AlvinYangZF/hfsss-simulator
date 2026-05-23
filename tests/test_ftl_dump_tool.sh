#!/usr/bin/env bash
set -euo pipefail

BIN="${1:-build/bin/ftl-dump-tool}"
TMP="${TMPDIR:-/tmp}/hfsss-ftl-dump-tool.$$"
mkdir -p "$TMP"
trap 'rm -rf "$TMP"' EXIT

"$BIN" --help > "$TMP/help.txt"
grep -q "inspect" "$TMP/help.txt"
grep -q "rebuild" "$TMP/help.txt"
