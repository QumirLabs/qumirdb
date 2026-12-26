-- A quoted literal beside a TIMESTAMP is a timestamp; a DATE compares as its midnight UTC.
SELECT id, ts >= '1970-01-01 00:00:00' AS after_epoch, ts < d AS before_day, d = ts_ms AS midnight,
       ts BETWEEN TIMESTAMP '1969-12-31 23:59:59' AND TIMESTAMP '1970-01-01 00:00:00' AS around_epoch,
       ts_ns IN (TIMESTAMP '1970-01-01 00:00:00', DATE '2026-12-26') AS listed,
       ts - ts_ms > INTERVAL '0.5' MILLISECOND AS long_gap
FROM stamps ORDER BY id;
