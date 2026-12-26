-- An aggregate of a column plus a DATE, TIMESTAMP or INTERVAL constant is not the affine
-- form of an integer constant.
SELECT max(d + INTERVAL '1' DAY) AS next_day, max(ts + INTERVAL '1' HOUR) AS hour_later,
       min(ts - INTERVAL '1' SECOND) AS second_before, max(d - DATE '2020-01-01') AS days
FROM stamps;
