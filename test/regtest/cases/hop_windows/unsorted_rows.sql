-- Rows out of time order (#1271) come out in the windows that hold them, in time order;
-- rows of equal times keep their order in the batch (6 before 5, 4 before 3).
-- DuckDB: SELECT 2 * n AS window_start, 2 * n + 4 AS window_end, id, t, name FROM read_parquet('u.parquet', file_row_number = true), generate_series(0, 100) g(n) WHERE t >= 2 * n AND t < 2 * n + 4 ORDER BY n, t, file_row_number;
SELECT window_start, window_end, id, t, name FROM HOP(u, t, 2, 4);
