-- The statistics from the data for the MPF cost model: SET mpf_stats and mpf_stats_options.
-- Run by tests/mpf_stats_test.sh, which leaves out the costs and the times, and keeps the
-- statistics of each table, why a query keeps the statistics of the optimizer, and which
-- plan is cheapest. notes/kernel-cost-1129/v42_check.py compares the estimates of every plan
-- with planstats.py.
.bail off
.mode csv
.headers off
-- One thread while the tables are made, so that they are always the same
SET threads = 1;
-- 'extension' keeps SPALM out, so that the chosen plans run without its library
SET disabled_optimizers = 'compressed_materialization, statistics_propagation, common_subplan, extension';

-- A chain of three sparse matrices R (300 x 200), S (200 x 250, a few dense rows and
-- columns) and T (250 x 150); (row, col) is a key of each
CREATE TABLE R AS SELECT row, col, min(val) AS val FROM (SELECT (hash(x, 1) % 300)::INTEGER AS row,
    (hash(x, 2) % 200)::INTEGER AS col, (1 + x % 10)::DOUBLE AS val FROM range(3000) t(x)) GROUP BY row, col;
CREATE TABLE S AS SELECT row, col, min(val) AS val FROM (SELECT (200 * ((hash(x, 3) % 1000) / 1000.0) ^ 3)::INTEGER
    AS row, (250 * ((hash(x, 4) % 1000) / 1000.0) ^ 3)::INTEGER AS col, (1 + x % 7)::DOUBLE AS val
    FROM range(3000) t(x)) GROUP BY row, col;
CREATE TABLE T AS SELECT row, col, min(val) AS val FROM (SELECT (hash(x, 5) % 250)::INTEGER AS row,
    (hash(x, 6) % 150)::INTEGER AS col, (1 + x % 5)::DOUBLE AS val FROM range(2000) t(x)) GROUP BY row, col;
-- R with a NULL key, and with a negative one
CREATE TABLE RN AS SELECT * FROM R UNION ALL SELECT NULL, 1, 1.0;
CREATE TABLE RM AS SELECT * FROM R UNION ALL SELECT -1, 1, 1.0;
-- One column: not a matrix
CREATE TABLE V AS SELECT j::INTEGER AS j FROM range(250) t(j);
-- Sorted by (row, col), by col, and by (row, col) with three repeated pairs
CREATE TABLE R2 AS SELECT * FROM R ORDER BY row, col;
CREATE TABLE S2 AS SELECT * FROM S ORDER BY col;
CREATE TABLE T2 AS SELECT * FROM T ORDER BY row, col;
CREATE TABLE RD AS SELECT * FROM (SELECT * FROM R UNION ALL (SELECT * FROM R ORDER BY row, col LIMIT 3))
    ORDER BY row, col;
SET threads = 2;
CREATE TABLE expected AS SELECT R.row AS i, T.col AS l, SUM(R.val * S.val * T.val) AS total FROM R, S, T
    WHERE R.col = S.row AND S.col = T.row GROUP BY R.row, T.col;
CREATE TABLE expected_self AS SELECT a.row AS i, b.col AS l, SUM(a.val * b.val) AS total FROM S a, S b
    WHERE a.col = b.row GROUP BY a.row, b.col;

.print == defaults: off, and the options of planstats s64
SELECT 'setting', current_setting('mpf_stats'), current_setting('mpf_stats_options');
.print == wrong: mpf_stats
SET mpf_stats = 'exact';
.print == wrong: an unknown option
SET mpf_stats_options = 'sample=64, nope=1';
.print == wrong: an option without a value
SET mpf_stats_options = 'sample';
.print == wrong: a budget of 0
SET mpf_stats_options = 'budget=0';
.print == wrong: a sample that is not a whole number
SET mpf_stats_options = 'sample=1.5';
.print == wrong: ns 0
SET mpf_stats_options = 'ns=0';
.print == wrong: a negative gate
SET mpf_stats_options = 'gate=-1';
.print == wrong: a negative max_ms
SET mpf_stats_options = 'max_ms=-1';
.print == wrong: threads that are not a whole number
SET mpf_stats_options = 'threads=1.5';
.print == wrong: exact_distinct 2
SET mpf_stats_options = 'exact_distinct=2';

SET mpf_planner = 'cs_plus';
SET mpf_hints = 'R(row, col), S(row, col), T(row, col), RN(row, col), RM(row, col), R2(row, col), S2(row, col), T2(row, col), RD(row, col)';
SET mpf_cost = 'report';
SET mpf_kernel_cost = 'min';
.print == off: the statistics of the optimizer, no data statistics
EXPLAIN SELECT R.row AS i, T.col AS l, SUM(R.val * S.val * T.val) AS total FROM R, S, T
    WHERE R.col = S.row AND S.col = T.row GROUP BY R.row, T.col;
.print == pairs: the statistics of each table
SET mpf_stats = 'pairs';
EXPLAIN SELECT R.row AS i, T.col AS l, SUM(R.val * S.val * T.val) AS total FROM R, S, T
    WHERE R.col = S.row AND S.col = T.row GROUP BY R.row, T.col;
.print == full: the same per table, and the chain from its paths and samples
SET mpf_stats = 'full';
EXPLAIN SELECT R.row AS i, T.col AS l, SUM(R.val * S.val * T.val) AS total FROM R, S, T
    WHERE R.col = S.row AND S.col = T.row GROUP BY R.row, T.col;
.print == full, every row expanded
SET mpf_stats_options = 'sample=1000000, budget=1000000000';
EXPLAIN SELECT R.row AS i, T.col AS l, SUM(R.val * S.val * T.val) AS total FROM R, S, T
    WHERE R.col = S.row AND S.col = T.row GROUP BY R.row, T.col;
.print == full, 4 threads: the same
SET mpf_stats_options = 'threads=4';
EXPLAIN SELECT R.row AS i, T.col AS l, SUM(R.val * S.val * T.val) AS total FROM R, S, T
    WHERE R.col = S.row AND S.col = T.row GROUP BY R.row, T.col;
RESET mpf_stats_options;
.print == full, sorted tables: the same, the distinct pairs of R2 and T2 from their order
EXPLAIN SELECT R2.row AS i, T2.col AS l, SUM(R2.val * S2.val * T2.val) AS total FROM R2, S2, T2
    WHERE R2.col = S2.row AND S2.col = T2.row GROUP BY R2.row, T2.col;
.print == full, sorted with three repeated pairs: exact from the order
EXPLAIN SELECT RD.row AS i, T.col AS l, SUM(RD.val * S.val * T.val) AS total FROM RD, S, T
    WHERE RD.col = S.row AND S.col = T.row GROUP BY RD.row, T.col;
.print == auto, the default max_ms (50 ms): full
SET mpf_stats = 'auto';
EXPLAIN SELECT R.row AS i, T.col AS l, SUM(R.val * S.val * T.val) AS total FROM R, S, T
    WHERE R.col = S.row AND S.col = T.row GROUP BY R.row, T.col;
.print == auto, max_ms 0: off, with no plans by off (no gate)
SET mpf_stats_options = 'max_ms=0';
EXPLAIN SELECT R.row AS i, T.col AS l, SUM(R.val * S.val * T.val) AS total FROM R, S, T
    WHERE R.col = S.row AND S.col = T.row GROUP BY R.row, T.col;
.print == auto, max_ms 0, gate 1000: full by the cheapest plan of off
SET mpf_stats_options = 'max_ms=0, gate=1000';
EXPLAIN SELECT R.row AS i, T.col AS l, SUM(R.val * S.val * T.val) AS total FROM R, S, T
    WHERE R.col = S.row AND S.col = T.row GROUP BY R.row, T.col;
RESET mpf_stats_options;

SET mpf_stats = 'full';
.print == not a chain: a relation with one variable
EXPLAIN SELECT R.row AS i, S.row AS j, SUM(R.val * S.val) AS total FROM R, S, V
    WHERE R.col = S.col AND S.row = V.j GROUP BY R.row, S.row;
.print == not a chain: a filter
EXPLAIN SELECT R.row AS i, T.col AS l, SUM(R.val * S.val * T.val) AS total FROM R, S, T
    WHERE R.col = S.row AND S.col = T.row AND R.val > 2 GROUP BY R.row, T.col;
.print == not a chain: GROUP BY a variable inside it
EXPLAIN SELECT R.row AS i, S.col AS k, T.col AS l, SUM(R.val * S.val * T.val) AS total FROM R, S, T
    WHERE R.col = S.row AND S.col = T.row GROUP BY R.row, S.col, T.col;
.print == not a chain: a cycle
EXPLAIN SELECT R.row AS i, SUM(R.val * S.val * T.val) AS total FROM R, S, T
    WHERE R.col = S.row AND S.col = T.row AND T.col = R.row GROUP BY R.row;
.print == a NULL key
EXPLAIN SELECT RN.row AS i, T.col AS l, SUM(RN.val * S.val * T.val) AS total FROM RN, S, T
    WHERE RN.col = S.row AND S.col = T.row GROUP BY RN.row, T.col;
.print == a negative key
EXPLAIN SELECT RM.row AS i, T.col AS l, SUM(RM.val * S.val * T.val) AS total FROM RM, S, T
    WHERE RM.col = S.row AND S.col = T.row GROUP BY RM.row, T.col;
.print == the rows that the transaction sees: R with a pair twice, S without its first rows
BEGIN;
INSERT INTO R VALUES (299, 199, 1.0), (299, 199, 1.0);
DELETE FROM S WHERE row = 0;
EXPLAIN SELECT R.row AS i, T.col AS l, SUM(R.val * S.val * T.val) AS total FROM R, S, T
    WHERE R.col = S.row AND S.col = T.row GROUP BY R.row, T.col;
.print == the same, exact distinct pairs, 4 threads
SET mpf_stats_options = 'exact_distinct=1, threads=4';
EXPLAIN SELECT R.row AS i, T.col AS l, SUM(R.val * S.val * T.val) AS total FROM R, S, T
    WHERE R.col = S.row AND S.col = T.row GROUP BY R.row, T.col;
RESET mpf_stats_options;
ROLLBACK;

.print == choose, full: runs the cheapest plan, which returns the result of the query
SET mpf_cost = 'choose';
CREATE OR REPLACE TABLE result AS SELECT R.row AS i, T.col AS l, SUM(R.val * S.val * T.val) AS total FROM R, S, T
    WHERE R.col = S.row AND S.col = T.row GROUP BY R.row, T.col;
SELECT 'differences', count(*) FROM (SELECT * FROM (SELECT * FROM result EXCEPT ALL SELECT * FROM expected)
    UNION ALL SELECT * FROM (SELECT * FROM expected EXCEPT ALL SELECT * FROM result));
.print == choose, pairs
SET mpf_stats = 'pairs';
CREATE OR REPLACE TABLE result AS SELECT R.row AS i, T.col AS l, SUM(R.val * S.val * T.val) AS total FROM R, S, T
    WHERE R.col = S.row AND S.col = T.row GROUP BY R.row, T.col;
SELECT 'differences', count(*) FROM (SELECT * FROM (SELECT * FROM result EXCEPT ALL SELECT * FROM expected)
    UNION ALL SELECT * FROM (SELECT * FROM expected EXCEPT ALL SELECT * FROM result));
.print == choose, full, no fixed cost per call: a MatMul plan
SET mpf_stats = 'full';
SET mpf_cost_weights = 'n_spalm=0, d_call=0, s_call=0';
CREATE OR REPLACE TABLE result AS SELECT R.row AS i, T.col AS l, SUM(R.val * S.val * T.val) AS total FROM R, S, T
    WHERE R.col = S.row AND S.col = T.row GROUP BY R.row, T.col;
SELECT 'differences', count(*) FROM (SELECT * FROM (SELECT * FROM result EXCEPT ALL SELECT * FROM expected)
    UNION ALL SELECT * FROM (SELECT * FROM expected EXCEPT ALL SELECT * FROM result));
.print == choose, full: a self join, S times S
SET mpf_hints = 'S(row, col)';
CREATE OR REPLACE TABLE result AS SELECT a.row AS i, b.col AS l, SUM(a.val * b.val) AS total FROM S a, S b
    WHERE a.col = b.row GROUP BY a.row, b.col;
SELECT 'differences', count(*) FROM (SELECT * FROM (SELECT * FROM result EXCEPT ALL SELECT * FROM expected_self)
    UNION ALL SELECT * FROM (SELECT * FROM expected_self EXCEPT ALL SELECT * FROM result));
.print == without hints: no row numbers, since every table has two variables
RESET mpf_hints;
CREATE OR REPLACE TABLE result AS SELECT R.row AS i, T.col AS l, SUM(R.val * S.val * T.val) AS total FROM R, S, T
    WHERE R.col = S.row AND S.col = T.row GROUP BY R.row, T.col;
SELECT 'differences', count(*) FROM (SELECT * FROM (SELECT * FROM result EXCEPT ALL SELECT * FROM expected)
    UNION ALL SELECT * FROM (SELECT * FROM expected EXCEPT ALL SELECT * FROM result));
RESET mpf_cost_weights;
RESET mpf_cost;
RESET mpf_kernel_cost;
RESET mpf_stats;
