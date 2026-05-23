#!/usr/bin/env bash
set -euo pipefail

BIN="${1:-build/bin/ftl-dump-tool}"
TMP="${TMPDIR:-/tmp}/hfsss-ftl-dump-tool.$$"
mkdir -p "$TMP"
trap 'rm -rf "$TMP"' EXIT

"$BIN" --help > "$TMP/help.txt"
grep -q "inspect" "$TMP/help.txt"
grep -q "rebuild" "$TMP/help.txt"

BINDIR="$(dirname "$BIN")"
HELPER="$BINDIR/test_ftl_dump_live"

HFSSS_FTL_DUMP_OUT="$TMP/sample.ftld" "$HELPER"
"$BIN" inspect "$TMP/sample.ftld" > "$TMP/inspect.txt"
grep -q "section_count" "$TMP/inspect.txt"
grep -q "section\\[0\\].type" "$TMP/inspect.txt"

"$BIN" rebuild "$TMP/sample.ftld" --summary "$TMP/rebuild.json"
grep -q '"l2p_valid"' "$TMP/rebuild.json"
grep -q '"p2l_debug_mismatches"' "$TMP/rebuild.json"
grep -q '"crc_failures"' "$TMP/rebuild.json"

if "$BIN" rebuild "$TMP/sample.ftld" --summary >/dev/null 2>&1; then
    echo "expected missing --summary value to fail" >&2
    exit 1
fi

if "$BIN" rebuild "$TMP/sample.ftld" --summary "$TMP/a.json" \
       --summary "$TMP/b.json" >/dev/null 2>&1; then
    echo "expected duplicate --summary to fail" >&2
    exit 1
fi

if "$BIN" rebuild "$TMP/sample.ftld" --summary "$TMP/a.json" \
       --extra >/dev/null 2>&1; then
    echo "expected extra rebuild argument to fail" >&2
    exit 1
fi
