-- The statistics of a millisecond column are in microseconds, as its values: the join builds
-- its hash table on the 30-row side, as for a microsecond column.
SELECT count(*) AS n FROM instants_ms m JOIN instants_us u ON m.t = u.t WHERE m.t = TIMESTAMP '2020-01-01 00:00:00';
