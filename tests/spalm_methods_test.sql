-- SET spalm_methods. Run by tests/spalm_methods_test.sh. EXPLAIN only plans the
-- queries, so the library is not needed: each SPALM operator shows the tables below it
-- ("Relations") and, if spalm_methods names them, its init_method ("Method").
.bail off
.mode csv
.headers off
SET disabled_optimizers = 'compressed_materialization, statistics_propagation, common_subplan';

CREATE TABLE R (i INTEGER, j INTEGER, v DOUBLE);
CREATE TABLE S (i INTEGER, j INTEGER, v DOUBLE);
CREATE TABLE T (i INTEGER, j INTEGER, v DOUBLE);
CREATE TABLE U (i INTEGER, j INTEGER, v DOUBLE);

SELECT '== wrong values';
SET spalm_methods = 'R+S=DD';
SET spalm_methods = 'R+S';
SET spalm_methods = 'R++S=sparse';
SET spalm_methods = '=sparse';
SET spalm_methods = 'R+S=sparse, s+r=auto';

SELECT '== no setting: only the tables';
EXPLAIN (FORMAT json) SELECT R.i, S.j, SUM(R.v * S.v) FROM R, S WHERE R.j = S.i GROUP BY R.i, S.j;

SELECT '== names in any case and order, with spaces';
SET spalm_methods = ' S + r = FORCE_MKL_DENSE ';
EXPLAIN (FORMAT json) SELECT R.i, S.j, SUM(R.v * S.v) FROM R, S WHERE R.j = S.i GROUP BY R.i, S.j;

SELECT '== tables that no operator has: nothing changes';
SET spalm_methods = 'R+T=sparse';
EXPLAIN (FORMAT json) SELECT R.i, S.j, SUM(R.v * S.v) FROM R, S WHERE R.j = S.i GROUP BY R.i, S.j;

SELECT '== a table read twice is named twice';
SET spalm_methods = 'r+r=dense_left_spmm_inner_kernel';
EXPLAIN (FORMAT json) SELECT a.i, b.j, SUM(a.v * b.v) FROM R a, R b WHERE a.j = b.i GROUP BY a.i, b.j;

SET mpf_planner = 'cs_plus';

SELECT '== R S T U, plan 8: two MatMuls side by side under a third, each its own method';
SET mpf_force_plan = 8;
SET spalm_methods = 'R+S=dense_bm_inner_kernel; T+U=sparse_sparse_output; R+S+T+U=auto';
EXPLAIN (FORMAT json) SELECT R.i, U.j, SUM(R.v * S.v * T.v * U.v) FROM R, S, T, U WHERE R.j = S.i AND S.j = T.i AND T.j = U.i GROUP BY R.i, U.j;

SELECT '== R S T U, plan 0: one of three named';
SET mpf_force_plan = 0;
SET spalm_methods = 'R+S+T=no_fallback_sparse_output';
EXPLAIN (FORMAT json) SELECT R.i, U.j, SUM(R.v * S.v * T.v * U.v) FROM R, S, T, U WHERE R.j = S.i AND S.j = T.i AND T.j = U.i GROUP BY R.i, U.j;
