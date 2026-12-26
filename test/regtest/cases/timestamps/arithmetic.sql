SELECT id, ts + INTERVAL '1' SECOND AS plus, INTERVAL '1' DAY + ts AS plus_left, ts - INTERVAL '1' MICROSECOND AS minus,
       ts - ts_ms AS difference, ts_ns - TIMESTAMP '1970-01-01 00:00:00' AS since_epoch,
       (ts - ts_ms) * 1000 AS times, INTERVAL '1' HOUR - INTERVAL '1' MINUTE AS interval_minus,
       d + INTERVAL '2' DAY AS date_plus
FROM stamps ORDER BY id;
