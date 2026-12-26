-- A DATE key equals a TIMESTAMP key at the day's midnight UTC.
SELECT s.id, t.id AS tid FROM stamps s JOIN stamps t ON s.d = t.ts_ms;
