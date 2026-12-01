#!/bin/bash
# Checks the statistics from the data of the MPF cost model (SET mpf_stats): wrong settings
# must fail, a query that is not a chain of tables must keep the statistics of the optimizer
# (with the reason), the statistics of each table must be the exact ones, and the chosen plans
# must return the result of the query.
# Compares with tests/mpf_stats_test.expected, without the costs and the times.
# Build: make release
# Run from the repository root: tests/mpf_stats_test.sh [duckdb binary]
set -u

DUCKDB="${1:-build/release/duckdb}"
ACTUAL="$(mktemp)"
trap 'rm -f "$ACTUAL"' EXIT

"$DUCKDB" -c ".read tests/mpf_stats_test.sql" 2>&1 |
	grep -E '^== |^\[mpf\] (plans|cheapest|chosen|data statistics: |data of )|^(differences|setting),|Error' |
	sed -E -e 's/^(\[mpf\] cheapest: plan [0-9]+) \(.*\)$/\1/' \
		-e 's/^(\[mpf\] data statistics: auto -> [a-z]+) \(.*\)$/\1/' > "$ACTUAL"
if diff -u tests/mpf_stats_test.expected "$ACTUAL"; then
	echo "MPF data statistics: $(grep -c 'Error' "$ACTUAL") errors, $(grep -c '^\[mpf\] data statistics: off' "$ACTUAL")" \
		"queries without them, $(grep -c '^differences,0' "$ACTUAL") plans run that return the result of the query," \
		"as expected"
else
	echo "MPF data statistics: unexpected report" >&2
	exit 1
fi
