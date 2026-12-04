# spalm-duckdb

This repository contains code for the DuckDB extension used in the paper 'SPALM: A Sparsity-Pattern-Adaptive Library for Matrices'.

This is a DuckDB extension that enables matrix multiplication using [spalm](https://github.com/novacx0222/spalm-internal). Sparse matrix operations are offloaded to spalm, allowing large-scale matrix multiplications to be expressed as simple SQL queries.

## Cloning

Clone this repository with submodules:

```sh
git clone --recurse-submodules git@github.com:novacx0222/duckdb-spalm.git
```

The spalm library is checked out as the `spalm-release` submodule, from
[novacx0222/spalm-internal](https://github.com/novacx0222/spalm-internal).

## Prerequisites

Before building this extension, you must first build and set up the **spalm-release** submodule along with its Dockerfile.

## Building

```sh
make
```

The main binaries that will be built are:

```sh
./build/release/duckdb
./build/release/extension/spalm/spalm.duckdb_extension
```

## Running

Start the DuckDB shell with the extension loaded, using spalm-release's Docker image:

```sh
./run_duckdb.sh
```

## Example

Matrix multiplication is expressed as a join-aggregate query over sparse matrix tables. Each matrix is stored in coordinate format `(row, col, val)`.

```sql
CREATE TABLE matrix_a (ai INTEGER, ak INTEGER, av DOUBLE);
INSERT INTO matrix_a VALUES (0, 1, 3), (1, 8, 2), (2, 3, 1);
CREATE TABLE matrix_b (bj INTEGER, bk INTEGER, bv DOUBLE);
INSERT INTO matrix_b VALUES (0, 3, 8), (1, 1, 4), (2, 8, 5);

SET preserve_insertion_order = false;
SET disabled_optimizers = 'compressed_materialization, statistics_propagation';
SET threads = 20;

SELECT ai, bj, SUM(av * bv)
FROM matrix_a, matrix_b WHERE matrix_a.ak = matrix_b.bk
GROUP BY ai, bj;
```

This computes `C = A * B` where the shared dimension `k` is matched via the join predicate `ak = bk`, and the result is grouped by output row `ai` and column `bj`.

### Repeated entries

Neither input needs to be unique on its (row, join key) pair. `spalm_duplicates` says what happens to the entries that repeat a pair:

| Value | Behaviour |
|-------|-----------|
| `merge` (default) | sums them while building the CSR, which gives the result of the join |
| `error` | fails the query |
| `ignore` | no check; the kernels must not see repeated entries, so any of them gives a wrong result without an error |

### A method per operator

`init_method` in `spalm.conf` applies to every SPALM operator of a query. `spalm_methods` sets it for single operators, named by the tables below them (in any order and case; a table read twice is named twice):

```sql
SET spalm_methods = 'R+S=dense_bm_inner_kernel, R+S+T=sparse_sparse_output, R+S+T+U=auto';
```

`auto` stands for no `init_method`. Operators that are not named use `spalm.conf`; names that match no operator change nothing. A wrong method or a repeated name fails at `SET`. `EXPLAIN` shows the tables of each operator (`Relations`) and the method that `spalm_methods` gives it (`Method`).

### MPF planning

`SET mpf_planner = 'cs'` or `'cs_plus'` makes the join order optimizer check whether each aggregate above a join graph is an MPF query: one `SUM` of a product of `DOUBLE` columns, plain `GROUP BY` columns, and inner equi-joins of tables or subqueries, with predicates on one relation only. It prints the outcome to stderr (`[mpf] accepted: ...` or `[mpf] rejected: ...`). The default is `off`.

For an accepted query it also prints the candidate plans (`[mpf] plans: N`, then `[mpf] plan i (k matmuls): ...`), sorted by description so that a query always gets the same numbers. `k` counts the aggregates that SPALM replaces, which need two `INTEGER` groups, one from each side of a join on one `INTEGER` variable, and no operator below that can add NULL groups, such as an outer join. `cs` adds an aggregate only where a node has all factors of the product; `cs_plus` adds one wherever it removes a variable. `S(r)` is a table, `J[v](x y)` a join on `v`, `P[v](x)` a projection that multiplies the values of `x`, and `A[v](x)` an aggregate that groups by `v`. A query with more than 12 relations or more than a million plan nodes is reported as `[mpf] not enumerated: ...`.

`SET mpf_hints = 'R(i, k), S(k, j)'` declares unique keys of tables, which DuckDB does not know: the columns of a key have different values in all rows. Without hints, the planners add no aggregate that only merges repeated rows. With hints, a table without a key can repeat rows, so it gets those aggregates, and a key goes up the plan: a join keeps the keys of its sides where it can, and an aggregate has its groups as a key. An aggregate that then merges nothing becomes a projection, `O[v](x)`. A key only counts if the query joins or groups by all of its columns.

A hint on a table or a column that does not exist fails at `SET`, as anything else that does not have this form. The optimizer checks hints again whenever `mpf_planner` is on, so a query fails if a table was dropped since. Nothing checks that a key is true: a false key can only change the candidates, and all of them return the same result.

`SET mpf_force_plan = i` prints plan `i` and runs it, and the default `-1` prints all of them and runs DuckDB's own plan. The setting applies to every aggregate of a query, which can have different plans each: where there is no plan `i`, as reported by `[mpf] plans: N, no plan i`, DuckDB's own plan runs. All plans return the same result, up to the order of additions of floating point numbers.

A plan whose aggregates below already give one row per group ends without the aggregate of the query (`mpf_root_aggregate = 'omit'`, the default): the plan line starts with `O[v](x)` instead of `A[v](x)`, and the query reads the groups and the product of the last join through a projection, one hash aggregate less. This happens when all variables outside the `GROUP BY` are summed out below, and each side of the last joins is an aggregate, or matches at most one row of the other side because it is an aggregate on the join variables: in the RST example with hints, `A[i,j](R S)` joined with `A[j](T)`. Only aggregates count here, never keys of `mpf_hints`, since a false key would then return several rows of a group instead of their sum. A plan keeps its number: it sorts as if its root were `A`. With pruning, whether the aggregates below give one row per group is part of the class. `SET mpf_root_aggregate = 'keep'` ends every plan with the aggregate of the query, as up to v43.

#### Cost model

Every plan node gets estimated rows and an estimated cost in ms, from the statistics of the join order optimizer (rows of each relation after its filters, distinct values of each column). Rows of a join are `|L| |R| / max(d_L(v), d_R(v))` over its join variables; an aggregate has the distinct tuples of its input on its groups; a variable keeps the smallest distinct count of the relations that have it. The cost of a node is the sum over its operator of weight times feature, plus the cost of its children; a MatMul replaces the hash join below it, so it counts only the sides of that join:

| Feature | Operator, in millions of rows |
|---------|-------------------------------|
| `scan` | rows out of a table |
| `proj` | rows into a projection (`P`, `O`) |
| `gb_in`, `gb_out` | rows into and groups out of a hash aggregate |
| `probe`, `build`, `join_out` | a hash join: rows of the larger side, of the smaller side, and out |
| `spalm_in`, `dups`, `dense_out`, `spalm_out`, `n_spalm` | SPALM: rows of both inputs, repeated (row, join key) coordinates that it merges, M * N of a dense result, rows out, calls (not in millions) |
| `lib_products`, `lib_mn` | the kernel, roughly: rows of the join that SPALM replaces, and M * N |

| Setting | Default | Effect |
|---------|---------|--------|
| `mpf_cost` | `off` | `report` prints `[mpf] cost of plan i: <ms> ms, rows <n>; <feature>=<value> ...` after each plan, the weights, the statistics of each relation and `[mpf] cheapest: plan i`; `choose` also runs the cheapest plan when `mpf_force_plan` is `-1` (`[mpf] chosen by cost: plan i`) |
| `mpf_top_k` | `0` | keeps at most this many subplans per class, by rank; `0` keeps all |
| `mpf_cost_ratio` | `0` | drops the subplans of a class that rank above this times the best one; `0` keeps all, otherwise at least 1 |
| `mpf_cost_weights` | `''` | `'name=value, ...'` in ms per million rows (per call for `n_spalm`); names not given keep their defaults, which are placeholders until a calibration |
| `mpf_kernel_cost` | `v40` | what the cost of a MatMul assumes about its kernel, see below: `v40`, `dense`, `sparse` or `min` |
| `mpf_stats` | `off` | where the sizes in the cost come from, see below: `off`, `pairs`, `full` or `auto` |
| `mpf_stats_options` | `''` | `'name=value, ...'` for `mpf_stats`: `sample` (64), `heavy` (16), `budget` (65536), `max_ms` (50), `gate` (0), `ns` (2), `threads` (0), `exact_distinct` (0), `seed` (0) |

A class is the subplans of one relation set with the same output variables and the same unique keys: a parent can use any of them in the same way, since the same joins and MatMuls are possible above them, and an aggregate above can be omitted for all of them or for none. Whether a subplan has aggregated is part of its class, because an aggregate drops variables (with hints, also row numbers) and makes its groups a key. Within a class, the rank is the cost plus `carry` (a weight, default 2) times the rows out, since the parent reads them; the complete plans are ranked by cost. Pruning starts at relation sets of two, and the joins of all relations are compared only once the aggregate above them is known, as that decides whether it is a MatMul. With pruning, `[mpf] plans: N` counts what is kept, `mpf_force_plan` numbers those plans, and `[mpf] pruned with ...` says how many subplans and plans were kept. Pruning also makes larger queries possible: CS+ over a chain of 10 relations is over a million plan nodes, but keeps about 3000 subplans with `mpf_top_k = 2`.

With `mpf_kernel_cost = 'v40'`, `dense_out`, `spalm_out`, `lib_products` and `lib_mn` stand for the kernel, whichever runs. The other values replace these four terms of a MatMul by a model of the kernel: its time, with the allocation of its result and the output of its rows, is `products * w_products + mn * w_mn + nnz * w_nnz + input * w_input + w_call`, from the estimated rows of the join that SPALM replaces, M * N, the rows out, the rows of both inputs (in millions) and 1 per call. `d_*` are the weights of the kernel with a dense result (spalm-dense-output-only), `s_*` those of the kernel with a sparse result (spalm-only), set with `mpf_cost_weights` like the others; the defaults are placeholders fitted on SuiteSparse chains (A Aᵀ A and A Aᵀ A Aᵀ, 30 threads on an 8488C), where the sparse result is often faster, while on the synthetic tables both take about as long. `dense` and `sparse` cost every MatMul with that kernel; `min` takes the cheaper one per MatMul, which also decides which plans are cheapest. With `mpf_cost = 'report'`, each plan then has a line per MatMul, from the root down: `[mpf] kernel of plan i, matmul m A[...]: dense <ms> ms, sparse <ms> ms -> <kernel>; products=... mn=... nnz=... input=... call=1`. The kernel is only what the cost assumes: it is not passed on, and the library still chooses the kernel that runs from `spalm.conf`.

With `mpf_stats = 'off'` the sizes come from the statistics of the join order optimizer, as above. The other values read the tables of the query instead, when it is a chain of tables: every relation a table with two INTEGER columns, each a variable, consecutive ones sharing a variable, no filter, and only the two ends in the result (otherwise `[mpf] data statistics: off (<reason>)`, and the query keeps `off`). `pairs` uses each table alone: the exact rows of a join of two tables (from the degree vectors of their shared column), the exact distinct values of each column and the distinct (row, col) pairs of each table, with the formulas of `off` above that. The distinct pairs are exact for free when a table is sorted by (row, col) or (col, row), and are otherwise taken to be its rows, since SPALM needs tables without repeated pairs (`exact_distinct=1` counts them: one more pass). `full` follows a piece of the chain (the relations under a node) through the data: the rows of its join without an aggregate (paths) and M, N of a MatMul exactly, and the distinct (first, last) pairs, which are the rows of an aggregate or MatMul over it, from the `heavy` rows with the most paths plus `sample` rows drawn at random (seeded by `seed`), touching at most `budget` elements per piece; a join over aggregated children gets their rows times the paths of the node over the paths of both. `full` computes the paths of every piece up front, by piece length, each a pass over an end table along its index on the end column (a sparse matrix times a vector, which sums in registers), and the degree vectors while it reads the tables; an index on a column by which the table is sorted is the table itself. It reads the tables, builds the indexes and computes the paths in parallel: `threads` 0 uses the threads of DuckDB once the tables have 50000 rows together (one thread below), and at most one per task. The estimates do not depend on the threads or on the order of the rows. `auto` predicts the elements that `full` touches from the rows of the optimizer (4 per row of each table, plus, per piece of two or more tables, the rows of its two end tables and `budget`), and uses `full` when they take at most `max_ms` at `ns` nanoseconds each; with a `gate` above 0, also when they take at most `gate` times the cheapest plan by `off` (which then plans once more), and `off` otherwise (`[mpf] data statistics: auto -> full|off (...)`). The prediction needs only the rows, so it does not depend on how well `off` estimates the plans. A NULL or negative key, or keys too sparse for arrays of their values, also keeps `off`. `mpf_cost = 'report'` prints the level and the chain, the statistics of each table (with where its distinct pairs come from, `sorted`, `exact` or `rows`, and the columns it is sorted by), and the time of each part: reading the tables (with the degree vectors), the rest of the per-table part (which does not depend on the query), the paths and the samples, and the threads. Nothing is kept between queries, and nothing runs at execution: the plan that runs is the one chosen. Use it with `mpf_kernel_cost = 'min'`, since the sizes of a MatMul then decide its kernel as well.

The estimates are only as good as DuckDB's distinct counts, which come from a sample and can be far off: for the RST table T (7944 rows, 5357 distinct `j`) it reports 3121. Repeated coordinates are the difference between rows and distinct tuples, so they inherit that error.

## Timing output

Each query prints one line per stage, `[stage-name] <milliseconds> ms`, in the same format as the spalm library
(see its README for the native stages between `SPALM MATMUL` and `[spalm-total]`). Phase `1` is the build side
(first matrix), phase `2` the probe side. Nested totals overlap; do not add them together.

| Label | Covers |
|-------|--------|
| `[1-collect-input]`, `[2-collect-input]` | scanning a side into the operator, until its preparation starts |
| `[1-combine-input]`, `[2-combine-input]` | merging thread-local inputs (summed over threads) |
| `[N-dimension-scan]`, `[N-csr-allocate]`, `[N-scan-chunks-prepare]` | input validation and dimensions, CSR arrays, scan buffers |
| `[N-csr-histogram-allocate]`, `[N-csr-row-count]`, `[N-csr-prefix-offset]`, `[N-csr-count-total]`, `[N-csr-write]`, `[N-csr-sort]` | CSR construction |
| `[N-csr-merge]` | summing repeated entries (only if there are any, see `duplicates=` in `[N-csr-sort-stats]`) |
| `[N-prepare-total]` | all preparation of one side (phase 2 includes the result buffer) |
| `[1-input-deallocate]` | releasing the collected build-side input |
| `[result-allocate]`, `[result-zero]`, `[result-allocate-zero-total]` | the dense M x N result buffer |
| `[library-load]`, `[library-config-setup]` | configuration, library lookup and options |
| `[prepare-total]` | wrapper work before the native call (both sides, result buffer, library, options) |
| `[library-call-total]` | the native `spalm()` call (`init_method = no_fallback_sparse_output`: also the result buffer stages when the library asks for the dense result; `[result-format-final] sparse\|dense` says which result it returned) |
| `[output-total]` | emitting the non-zero result entries |
| `[wrapper-deallocate]` | releasing the CSR arrays and the result |

At the end of its output each operator also prints one line with its own wall time, which lines of operators running at the same time cannot split:
`[spalm-operator] relations=<tables> method=<init_method> source=spalm_methods|spalm.conf finalize_ms=... multiply_ms=... output_ms=... total_ms=...`.
`finalize_ms` is the preparation of the first input, `multiply_ms` the second input, the result buffer and the native call (about `[2-prepare-total]` + `[library-load]` + `[library-config-setup]` + `[library-call-total]`), and `output_ms` is `[output-total]`.

## Acknowledgments

This repository is a fork of
[junyoungkim22/duckdb-spalm-release](https://github.com/junyoungkim22/duckdb-spalm-release),
and its spalm library is a fork of
[junyoungkim22/spalm-release](https://github.com/junyoungkim22/spalm-release),
both by Junyoung Kim, accompanying:

> Junyoung Kim and Kenneth A. Ross. 2026. SPALM: A Sparsity-Pattern-Adaptive
> Library for Matrices. *Proc. ACM Manag. Data* 4, 3 (SIGMOD), Article 236.
> https://doi.org/10.1145/3802113
