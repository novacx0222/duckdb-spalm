#!/bin/bash
# Checks SET spalm_methods: wrong values fail at SET, and each SPALM operator of a plan
# shows the tables below it and the method that spalm_methods gives them. Compares with
# tests/spalm_methods_test.expected.
# Build: make release
# Run from the repository root: tests/spalm_methods_test.sh [duckdb binary]
set -u

DUCKDB="${1:-build/release/duckdb}"
ACTUAL="$(mktemp)"
trap 'rm -f "$ACTUAL"' EXIT

"$DUCKDB" -c ".read tests/spalm_methods_test.sql" 2>&1 |
	grep -oE '== [^"]*|^\[mpf\] plan [0-9]+ \([0-9]+ matmuls\): .*|"(Relations|Method)": "[^"]*"|.*Error.*' > "$ACTUAL"
if diff -u tests/spalm_methods_test.expected "$ACTUAL"; then
	echo "SPALM methods: $(grep -c 'Error' "$ACTUAL") errors, $(grep -c '"Relations"' "$ACTUAL") SPALM operators, $(grep -c '"Method"' "$ACTUAL") with a method from spalm_methods, as expected"
else
	echo "SPALM methods: unexpected report" >&2
	exit 1
fi
