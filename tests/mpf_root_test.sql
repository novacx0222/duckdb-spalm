-- SET mpf_root_aggregate. Run by tests/mpf_root_test.sh.
-- With 'omit', a plan whose aggregates below already give one row per group ends
-- without the aggregate of the query: its plan line starts with O, and its EXPLAIN
-- has one HASH_GROUP_BY less. Every plan must still return the result of the query.
.bail off
.mode csv
.headers off
SET threads = 2;
SET disabled_optimizers = 'compressed_materialization, statistics_propagation, extension';

-- The RST example of matmul-java: R(i, k; u), S(k, j; v), and T(j), whose j repeats
CREATE TABLE R (i INTEGER, k INTEGER, u DOUBLE);
CREATE TABLE S (k INTEGER, j INTEGER, v DOUBLE);
CREATE TABLE T (j INTEGER);
INSERT INTO R VALUES (1, 1, 2), (1, 2, 3), (2, 1, 4), (3, 3, 5);
INSERT INTO S VALUES (1, 1, 10), (1, 2, 20), (2, 2, 30), (3, 3, 40);
INSERT INTO T VALUES (1), (1), (2), (3);
-- W(j, l; w) and U(l; x): A[j](W U) sums l out without hints. Both repeat their keys.
CREATE TABLE W (j INTEGER, l INTEGER, w DOUBLE);
CREATE TABLE U (l INTEGER, x DOUBLE);
INSERT INTO W VALUES (1, 1, 2), (1, 1, 3), (1, 2, 5), (2, 1, 7), (3, 2, 11), (4, 1, 13);
INSERT INTO U VALUES (1, 2), (1, 3), (2, 5), (3, 7);
-- Names of j, for a join above the aggregate
CREATE TABLE names (j INTEGER, name VARCHAR);
INSERT INTO names VALUES (1, 'one'), (2, 'two'), (3, 'three');

.print == wrong: an unknown mode
SET mpf_root_aggregate = 'drop';
.print == the default omits it
SELECT 'mode', current_setting('mpf_root_aggregate');

-- With hints, T can repeat rows, so A[j](T) sums its row numbers out. In plan 0 both
-- sides of the last join are aggregates on j or on (i, j): one row per (i, j).
SET mpf_hints = 'R(i, k), S(k, j)';
SET mpf_planner = 'off';
RESET mpf_force_plan;
CREATE OR REPLACE TEMP TABLE expected AS SELECT R.i, S.j, SUM(R.u * S.v) AS total FROM R, S, T WHERE R.k = S.k AND S.j = T.j GROUP BY R.i, S.j;
SELECT 'rows', count(*) FROM expected;
SET mpf_planner = 'cs_plus';
.print == RST with hints, keep: all plans
SET mpf_root_aggregate = 'keep';
EXPLAIN SELECT R.i, S.j, SUM(R.u * S.v) AS total FROM R, S, T WHERE R.k = S.k AND S.j = T.j GROUP BY R.i, S.j;
.print == RST with hints, omit: all plans, with the same numbers
SET mpf_root_aggregate = 'omit';
EXPLAIN SELECT R.i, S.j, SUM(R.u * S.v) AS total FROM R, S, T WHERE R.k = S.k AND S.j = T.j GROUP BY R.i, S.j;
.print == RST with hints, keep, plan 0: three aggregates
SET mpf_root_aggregate = 'keep';
SET mpf_force_plan = 0;
EXPLAIN SELECT R.i, S.j, SUM(R.u * S.v) AS total FROM R, S, T WHERE R.k = S.k AND S.j = T.j GROUP BY R.i, S.j;
.print == RST with hints, omit, plan 0: two aggregates
SET mpf_root_aggregate = 'omit';
EXPLAIN SELECT R.i, S.j, SUM(R.u * S.v) AS total FROM R, S, T WHERE R.k = S.k AND S.j = T.j GROUP BY R.i, S.j;
.print == RST with hints, omit, plan 0 with SPALM: the MatMul stays
SET disabled_optimizers = 'compressed_materialization, statistics_propagation';
EXPLAIN SELECT R.i, S.j, SUM(R.u * S.v) AS total FROM R, S, T WHERE R.k = S.k AND S.j = T.j GROUP BY R.i, S.j;
SET disabled_optimizers = 'compressed_materialization, statistics_propagation, extension';
.print == RST with hints, omit: every plan
SET mpf_force_plan = 0;
CREATE OR REPLACE TEMP TABLE result AS SELECT R.i, S.j, SUM(R.u * S.v) AS total FROM R, S, T WHERE R.k = S.k AND S.j = T.j GROUP BY R.i, S.j;
SELECT 'differences', count(*) FROM (SELECT * FROM (SELECT * FROM result EXCEPT ALL SELECT * FROM expected) UNION ALL SELECT * FROM (SELECT * FROM expected EXCEPT ALL SELECT * FROM result));
SET mpf_force_plan = 1;
CREATE OR REPLACE TEMP TABLE result AS SELECT R.i, S.j, SUM(R.u * S.v) AS total FROM R, S, T WHERE R.k = S.k AND S.j = T.j GROUP BY R.i, S.j;
SELECT 'differences', count(*) FROM (SELECT * FROM (SELECT * FROM result EXCEPT ALL SELECT * FROM expected) UNION ALL SELECT * FROM (SELECT * FROM expected EXCEPT ALL SELECT * FROM result));
SET mpf_force_plan = 2;
CREATE OR REPLACE TEMP TABLE result AS SELECT R.i, S.j, SUM(R.u * S.v) AS total FROM R, S, T WHERE R.k = S.k AND S.j = T.j GROUP BY R.i, S.j;
SELECT 'differences', count(*) FROM (SELECT * FROM (SELECT * FROM result EXCEPT ALL SELECT * FROM expected) UNION ALL SELECT * FROM (SELECT * FROM expected EXCEPT ALL SELECT * FROM result));
SET mpf_force_plan = 3;
CREATE OR REPLACE TEMP TABLE result AS SELECT R.i, S.j, SUM(R.u * S.v) AS total FROM R, S, T WHERE R.k = S.k AND S.j = T.j GROUP BY R.i, S.j;
SELECT 'differences', count(*) FROM (SELECT * FROM (SELECT * FROM result EXCEPT ALL SELECT * FROM expected) UNION ALL SELECT * FROM (SELECT * FROM expected EXCEPT ALL SELECT * FROM result));
SET mpf_force_plan = 4;
CREATE OR REPLACE TEMP TABLE result AS SELECT R.i, S.j, SUM(R.u * S.v) AS total FROM R, S, T WHERE R.k = S.k AND S.j = T.j GROUP BY R.i, S.j;
SELECT 'differences', count(*) FROM (SELECT * FROM (SELECT * FROM result EXCEPT ALL SELECT * FROM expected) UNION ALL SELECT * FROM (SELECT * FROM expected EXCEPT ALL SELECT * FROM result));
SET mpf_force_plan = 5;
CREATE OR REPLACE TEMP TABLE result AS SELECT R.i, S.j, SUM(R.u * S.v) AS total FROM R, S, T WHERE R.k = S.k AND S.j = T.j GROUP BY R.i, S.j;
SELECT 'differences', count(*) FROM (SELECT * FROM (SELECT * FROM result EXCEPT ALL SELECT * FROM expected) UNION ALL SELECT * FROM (SELECT * FROM expected EXCEPT ALL SELECT * FROM result));
SET mpf_force_plan = 6;
CREATE OR REPLACE TEMP TABLE result AS SELECT R.i, S.j, SUM(R.u * S.v) AS total FROM R, S, T WHERE R.k = S.k AND S.j = T.j GROUP BY R.i, S.j;
SELECT 'differences', count(*) FROM (SELECT * FROM (SELECT * FROM result EXCEPT ALL SELECT * FROM expected) UNION ALL SELECT * FROM (SELECT * FROM expected EXCEPT ALL SELECT * FROM result));

-- A wrong key: T repeats j. The plan that joins T as it is must keep the aggregate,
-- since only a hint says that its rows differ on (i, j).
.print == RST with a wrong key on T, omit: all plans
SET mpf_hints = 'R(i, k), S(k, j), T(j)';
RESET mpf_force_plan;
EXPLAIN SELECT R.i, S.j, SUM(R.u * S.v) AS total FROM R, S, T WHERE R.k = S.k AND S.j = T.j GROUP BY R.i, S.j;
.print == RST with a wrong key on T, omit: every plan
SET mpf_force_plan = 0;
CREATE OR REPLACE TEMP TABLE result AS SELECT R.i, S.j, SUM(R.u * S.v) AS total FROM R, S, T WHERE R.k = S.k AND S.j = T.j GROUP BY R.i, S.j;
SELECT 'differences', count(*) FROM (SELECT * FROM (SELECT * FROM result EXCEPT ALL SELECT * FROM expected) UNION ALL SELECT * FROM (SELECT * FROM expected EXCEPT ALL SELECT * FROM result));
SET mpf_force_plan = 1;
CREATE OR REPLACE TEMP TABLE result AS SELECT R.i, S.j, SUM(R.u * S.v) AS total FROM R, S, T WHERE R.k = S.k AND S.j = T.j GROUP BY R.i, S.j;
SELECT 'differences', count(*) FROM (SELECT * FROM (SELECT * FROM result EXCEPT ALL SELECT * FROM expected) UNION ALL SELECT * FROM (SELECT * FROM expected EXCEPT ALL SELECT * FROM result));
SET mpf_force_plan = 2;
CREATE OR REPLACE TEMP TABLE result AS SELECT R.i, S.j, SUM(R.u * S.v) AS total FROM R, S, T WHERE R.k = S.k AND S.j = T.j GROUP BY R.i, S.j;
SELECT 'differences', count(*) FROM (SELECT * FROM (SELECT * FROM result EXCEPT ALL SELECT * FROM expected) UNION ALL SELECT * FROM (SELECT * FROM expected EXCEPT ALL SELECT * FROM result));

-- Without hints: R·S·W·U summed over k and l. In plan 5, A[j](U W) sums l out, so
-- the last join of A[i,j](R S) and A[j](U W) gives one row per (i, j).
SET mpf_hints = '';
SET mpf_planner = 'off';
RESET mpf_force_plan;
CREATE OR REPLACE TEMP TABLE expected AS SELECT R.i, S.j, SUM(R.u * S.v * W.w * U.x) AS total FROM R, S, W, U WHERE R.k = S.k AND S.j = W.j AND W.l = U.l GROUP BY R.i, S.j;
SELECT 'rows', count(*) FROM expected;
SET mpf_planner = 'cs_plus';
.print == RSWU without hints, keep: all plans
SET mpf_root_aggregate = 'keep';
EXPLAIN SELECT R.i, S.j, SUM(R.u * S.v * W.w * U.x) AS total FROM R, S, W, U WHERE R.k = S.k AND S.j = W.j AND W.l = U.l GROUP BY R.i, S.j;
.print == RSWU without hints, omit: all plans, with the same numbers
SET mpf_root_aggregate = 'omit';
EXPLAIN SELECT R.i, S.j, SUM(R.u * S.v * W.w * U.x) AS total FROM R, S, W, U WHERE R.k = S.k AND S.j = W.j AND W.l = U.l GROUP BY R.i, S.j;
.print == RSWU without hints, keep, plan 5: four aggregates
SET mpf_root_aggregate = 'keep';
SET mpf_force_plan = 5;
EXPLAIN SELECT R.i, S.j, SUM(R.u * S.v * W.w * U.x) AS total FROM R, S, W, U WHERE R.k = S.k AND S.j = W.j AND W.l = U.l GROUP BY R.i, S.j;
.print == RSWU without hints, omit, plan 5: three aggregates
SET mpf_root_aggregate = 'omit';
EXPLAIN SELECT R.i, S.j, SUM(R.u * S.v * W.w * U.x) AS total FROM R, S, W, U WHERE R.k = S.k AND S.j = W.j AND W.l = U.l GROUP BY R.i, S.j;
.print == RSWU without hints, omit: every plan
SET mpf_force_plan = 0;
CREATE OR REPLACE TEMP TABLE result AS SELECT R.i, S.j, SUM(R.u * S.v * W.w * U.x) AS total FROM R, S, W, U WHERE R.k = S.k AND S.j = W.j AND W.l = U.l GROUP BY R.i, S.j;
SELECT 'differences', count(*) FROM (SELECT * FROM (SELECT * FROM result EXCEPT ALL SELECT * FROM expected) UNION ALL SELECT * FROM (SELECT * FROM expected EXCEPT ALL SELECT * FROM result));
SET mpf_force_plan = 1;
CREATE OR REPLACE TEMP TABLE result AS SELECT R.i, S.j, SUM(R.u * S.v * W.w * U.x) AS total FROM R, S, W, U WHERE R.k = S.k AND S.j = W.j AND W.l = U.l GROUP BY R.i, S.j;
SELECT 'differences', count(*) FROM (SELECT * FROM (SELECT * FROM result EXCEPT ALL SELECT * FROM expected) UNION ALL SELECT * FROM (SELECT * FROM expected EXCEPT ALL SELECT * FROM result));
SET mpf_force_plan = 2;
CREATE OR REPLACE TEMP TABLE result AS SELECT R.i, S.j, SUM(R.u * S.v * W.w * U.x) AS total FROM R, S, W, U WHERE R.k = S.k AND S.j = W.j AND W.l = U.l GROUP BY R.i, S.j;
SELECT 'differences', count(*) FROM (SELECT * FROM (SELECT * FROM result EXCEPT ALL SELECT * FROM expected) UNION ALL SELECT * FROM (SELECT * FROM expected EXCEPT ALL SELECT * FROM result));
SET mpf_force_plan = 3;
CREATE OR REPLACE TEMP TABLE result AS SELECT R.i, S.j, SUM(R.u * S.v * W.w * U.x) AS total FROM R, S, W, U WHERE R.k = S.k AND S.j = W.j AND W.l = U.l GROUP BY R.i, S.j;
SELECT 'differences', count(*) FROM (SELECT * FROM (SELECT * FROM result EXCEPT ALL SELECT * FROM expected) UNION ALL SELECT * FROM (SELECT * FROM expected EXCEPT ALL SELECT * FROM result));
SET mpf_force_plan = 4;
CREATE OR REPLACE TEMP TABLE result AS SELECT R.i, S.j, SUM(R.u * S.v * W.w * U.x) AS total FROM R, S, W, U WHERE R.k = S.k AND S.j = W.j AND W.l = U.l GROUP BY R.i, S.j;
SELECT 'differences', count(*) FROM (SELECT * FROM (SELECT * FROM result EXCEPT ALL SELECT * FROM expected) UNION ALL SELECT * FROM (SELECT * FROM expected EXCEPT ALL SELECT * FROM result));
SET mpf_force_plan = 5;
CREATE OR REPLACE TEMP TABLE result AS SELECT R.i, S.j, SUM(R.u * S.v * W.w * U.x) AS total FROM R, S, W, U WHERE R.k = S.k AND S.j = W.j AND W.l = U.l GROUP BY R.i, S.j;
SELECT 'differences', count(*) FROM (SELECT * FROM (SELECT * FROM result EXCEPT ALL SELECT * FROM expected) UNION ALL SELECT * FROM (SELECT * FROM expected EXCEPT ALL SELECT * FROM result));
SET mpf_force_plan = 6;
CREATE OR REPLACE TEMP TABLE result AS SELECT R.i, S.j, SUM(R.u * S.v * W.w * U.x) AS total FROM R, S, W, U WHERE R.k = S.k AND S.j = W.j AND W.l = U.l GROUP BY R.i, S.j;
SELECT 'differences', count(*) FROM (SELECT * FROM (SELECT * FROM result EXCEPT ALL SELECT * FROM expected) UNION ALL SELECT * FROM (SELECT * FROM expected EXCEPT ALL SELECT * FROM result));
SET mpf_force_plan = 7;
CREATE OR REPLACE TEMP TABLE result AS SELECT R.i, S.j, SUM(R.u * S.v * W.w * U.x) AS total FROM R, S, W, U WHERE R.k = S.k AND S.j = W.j AND W.l = U.l GROUP BY R.i, S.j;
SELECT 'differences', count(*) FROM (SELECT * FROM (SELECT * FROM result EXCEPT ALL SELECT * FROM expected) UNION ALL SELECT * FROM (SELECT * FROM expected EXCEPT ALL SELECT * FROM result));
SET mpf_force_plan = 8;
CREATE OR REPLACE TEMP TABLE result AS SELECT R.i, S.j, SUM(R.u * S.v * W.w * U.x) AS total FROM R, S, W, U WHERE R.k = S.k AND S.j = W.j AND W.l = U.l GROUP BY R.i, S.j;
SELECT 'differences', count(*) FROM (SELECT * FROM (SELECT * FROM result EXCEPT ALL SELECT * FROM expected) UNION ALL SELECT * FROM (SELECT * FROM expected EXCEPT ALL SELECT * FROM result));
SET mpf_force_plan = 9;
CREATE OR REPLACE TEMP TABLE result AS SELECT R.i, S.j, SUM(R.u * S.v * W.w * U.x) AS total FROM R, S, W, U WHERE R.k = S.k AND S.j = W.j AND W.l = U.l GROUP BY R.i, S.j;
SELECT 'differences', count(*) FROM (SELECT * FROM (SELECT * FROM result EXCEPT ALL SELECT * FROM expected) UNION ALL SELECT * FROM (SELECT * FROM expected EXCEPT ALL SELECT * FROM result));
SET mpf_force_plan = 10;
CREATE OR REPLACE TEMP TABLE result AS SELECT R.i, S.j, SUM(R.u * S.v * W.w * U.x) AS total FROM R, S, W, U WHERE R.k = S.k AND S.j = W.j AND W.l = U.l GROUP BY R.i, S.j;
SELECT 'differences', count(*) FROM (SELECT * FROM (SELECT * FROM result EXCEPT ALL SELECT * FROM expected) UNION ALL SELECT * FROM (SELECT * FROM expected EXCEPT ALL SELECT * FROM result));
SET mpf_force_plan = 11;
CREATE OR REPLACE TEMP TABLE result AS SELECT R.i, S.j, SUM(R.u * S.v * W.w * U.x) AS total FROM R, S, W, U WHERE R.k = S.k AND S.j = W.j AND W.l = U.l GROUP BY R.i, S.j;
SELECT 'differences', count(*) FROM (SELECT * FROM (SELECT * FROM result EXCEPT ALL SELECT * FROM expected) UNION ALL SELECT * FROM (SELECT * FROM expected EXCEPT ALL SELECT * FROM result));
SET mpf_force_plan = 12;
CREATE OR REPLACE TEMP TABLE result AS SELECT R.i, S.j, SUM(R.u * S.v * W.w * U.x) AS total FROM R, S, W, U WHERE R.k = S.k AND S.j = W.j AND W.l = U.l GROUP BY R.i, S.j;
SELECT 'differences', count(*) FROM (SELECT * FROM (SELECT * FROM result EXCEPT ALL SELECT * FROM expected) UNION ALL SELECT * FROM (SELECT * FROM expected EXCEPT ALL SELECT * FROM result));
SET mpf_force_plan = 13;
CREATE OR REPLACE TEMP TABLE result AS SELECT R.i, S.j, SUM(R.u * S.v * W.w * U.x) AS total FROM R, S, W, U WHERE R.k = S.k AND S.j = W.j AND W.l = U.l GROUP BY R.i, S.j;
SELECT 'differences', count(*) FROM (SELECT * FROM (SELECT * FROM result EXCEPT ALL SELECT * FROM expected) UNION ALL SELECT * FROM (SELECT * FROM expected EXCEPT ALL SELECT * FROM result));

-- Operators above the aggregate read its columns, which now come from the projection
-- below: a filter on the sum, expressions, other column order, a join, HAVING, two
-- MPF queries in one statement.
SET mpf_planner = 'off';
RESET mpf_force_plan;
.print == read above: filter, expression, other order, join with another table
CREATE OR REPLACE TEMP TABLE expected AS SELECT q.j, q.i, q.total * 2 AS twice, names.name FROM (SELECT R.i, S.j, SUM(R.u * S.v * W.w * U.x) AS total FROM R, S, W, U WHERE R.k = S.k AND S.j = W.j AND W.l = U.l GROUP BY R.i, S.j) q JOIN names ON q.j = names.j WHERE q.total > 1500;
SELECT 'rows', count(*) FROM expected;
SET mpf_planner = 'cs_plus';
SET mpf_force_plan = 5;
CREATE OR REPLACE TEMP TABLE result AS SELECT q.j, q.i, q.total * 2 AS twice, names.name FROM (SELECT R.i, S.j, SUM(R.u * S.v * W.w * U.x) AS total FROM R, S, W, U WHERE R.k = S.k AND S.j = W.j AND W.l = U.l GROUP BY R.i, S.j) q JOIN names ON q.j = names.j WHERE q.total > 1500;
SELECT 'differences', count(*) FROM (SELECT * FROM (SELECT * FROM result EXCEPT ALL SELECT * FROM expected) UNION ALL SELECT * FROM (SELECT * FROM expected EXCEPT ALL SELECT * FROM result));

SET mpf_planner = 'off';
RESET mpf_force_plan;
.print == read above: HAVING and ORDER BY on the sum
CREATE OR REPLACE TEMP TABLE expected AS SELECT S.j, R.i, SUM(R.u * S.v * W.w * U.x) AS total FROM R, S, W, U WHERE R.k = S.k AND S.j = W.j AND W.l = U.l GROUP BY R.i, S.j HAVING SUM(R.u * S.v * W.w * U.x) < 5000 ORDER BY total DESC;
SELECT 'rows', count(*) FROM expected;
SET mpf_planner = 'cs_plus';
SET mpf_force_plan = 5;
CREATE OR REPLACE TEMP TABLE result AS SELECT S.j, R.i, SUM(R.u * S.v * W.w * U.x) AS total FROM R, S, W, U WHERE R.k = S.k AND S.j = W.j AND W.l = U.l GROUP BY R.i, S.j HAVING SUM(R.u * S.v * W.w * U.x) < 5000 ORDER BY total DESC;
SELECT 'differences', count(*) FROM (SELECT * FROM (SELECT * FROM result EXCEPT ALL SELECT * FROM expected) UNION ALL SELECT * FROM (SELECT * FROM expected EXCEPT ALL SELECT * FROM result));

SET mpf_planner = 'off';
RESET mpf_force_plan;
.print == read above: two queries, two omitted aggregates
CREATE OR REPLACE TEMP TABLE expected AS SELECT 'a' AS part, R.i, S.j, SUM(R.u * S.v * W.w * U.x) AS total FROM R, S, W, U WHERE R.k = S.k AND S.j = W.j AND W.l = U.l GROUP BY R.i, S.j UNION ALL SELECT 'b' AS part, R.i, S.j, SUM(R.u * S.v * W.w * U.x) AS total FROM R, S, W, U WHERE R.k = S.k AND S.j = W.j AND W.l = U.l AND R.i < 3 GROUP BY R.i, S.j;
SELECT 'rows', count(*) FROM expected;
SET mpf_planner = 'cs_plus';
SET mpf_force_plan = 5;
CREATE OR REPLACE TEMP TABLE result AS SELECT 'a' AS part, R.i, S.j, SUM(R.u * S.v * W.w * U.x) AS total FROM R, S, W, U WHERE R.k = S.k AND S.j = W.j AND W.l = U.l GROUP BY R.i, S.j UNION ALL SELECT 'b' AS part, R.i, S.j, SUM(R.u * S.v * W.w * U.x) AS total FROM R, S, W, U WHERE R.k = S.k AND S.j = W.j AND W.l = U.l AND R.i < 3 GROUP BY R.i, S.j;
SELECT 'differences', count(*) FROM (SELECT * FROM (SELECT * FROM result EXCEPT ALL SELECT * FROM expected) UNION ALL SELECT * FROM (SELECT * FROM expected EXCEPT ALL SELECT * FROM result));
.print == read above: two queries, EXPLAIN
EXPLAIN SELECT 'a' AS part, R.i, S.j, SUM(R.u * S.v * W.w * U.x) AS total FROM R, S, W, U WHERE R.k = S.k AND S.j = W.j AND W.l = U.l GROUP BY R.i, S.j UNION ALL SELECT 'b' AS part, R.i, S.j, SUM(R.u * S.v * W.w * U.x) AS total FROM R, S, W, U WHERE R.k = S.k AND S.j = W.j AND W.l = U.l AND R.i < 3 GROUP BY R.i, S.j;

-- The cost model sees the cheaper root
SET mpf_planner = 'off';
RESET mpf_force_plan;
CREATE OR REPLACE TEMP TABLE expected AS SELECT R.i, S.j, SUM(R.u * S.v * W.w * U.x) AS total FROM R, S, W, U WHERE R.k = S.k AND S.j = W.j AND W.l = U.l GROUP BY R.i, S.j;
SET mpf_planner = 'cs_plus';
SET mpf_cost = 'report';
.print == RSWU without hints, cost of plan 5: keep, then omit
SET mpf_root_aggregate = 'keep';
SET mpf_force_plan = 5;
EXPLAIN SELECT R.i, S.j, SUM(R.u * S.v * W.w * U.x) AS total FROM R, S, W, U WHERE R.k = S.k AND S.j = W.j AND W.l = U.l GROUP BY R.i, S.j;
SET mpf_root_aggregate = 'omit';
EXPLAIN SELECT R.i, S.j, SUM(R.u * S.v * W.w * U.x) AS total FROM R, S, W, U WHERE R.k = S.k AND S.j = W.j AND W.l = U.l GROUP BY R.i, S.j;
SET mpf_cost = 'choose';
RESET mpf_force_plan;
.print == RSWU without hints, omit, chosen by cost
CREATE OR REPLACE TEMP TABLE result AS SELECT R.i, S.j, SUM(R.u * S.v * W.w * U.x) AS total FROM R, S, W, U WHERE R.k = S.k AND S.j = W.j AND W.l = U.l GROUP BY R.i, S.j;
SELECT 'differences', count(*) FROM (SELECT * FROM (SELECT * FROM result EXCEPT ALL SELECT * FROM expected) UNION ALL SELECT * FROM (SELECT * FROM expected EXCEPT ALL SELECT * FROM result));
