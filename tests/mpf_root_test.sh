#!/bin/bash
# Checks SET mpf_root_aggregate: with 'omit', the plans whose aggregates below give one
# row per group end without the aggregate of the query, keep their numbers, and return
# the result of the query. Compares with tests/mpf_root_test.expected.
# Build: make release
# Run from the repository root: tests/mpf_root_test.sh [duckdb binary]
set -u

DUCKDB="${1:-build/release/duckdb}"
ACTUAL="$(mktemp)"
trap 'rm -f "$ACTUAL"' EXIT

"$DUCKDB" -c ".read tests/mpf_root_test.sql" 2>&1 |
	grep -oE '^== .*|^\[mpf\] plan [0-9]+ \([0-9]+ matmuls\): .*|^\[mpf\] (not enumerated|chosen by cost).*|^\[mpf\] cost of plan [0-9]+: [^;]*; scan=[^ ]* proj=[^ ]* gb_in=[^ ]* gb_out=[^ ]*|^(differences|rows|mode),.*|HASH_GROUP_BY|PHYSICAL_SPALM|.*Error.*' > "$ACTUAL"
if diff -u tests/mpf_root_test.expected "$ACTUAL"; then
	echo "MPF root aggregate: $(grep -c '^\[mpf\] plan [0-9]* ([0-9]* matmuls): O' "$ACTUAL") plan lines with an O root, $(grep -c '^differences,0' "$ACTUAL") plans return the result of the query, as expected"
else
	echo "MPF root aggregate: unexpected report" >&2
	exit 1
fi
