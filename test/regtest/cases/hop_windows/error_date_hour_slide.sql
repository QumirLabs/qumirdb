-- The windows of a DATE time are whole days.
SELECT dt FROM HOP((SELECT DATE '1970-01-01' + ts AS dt FROM e), dt, INTERVAL '12' HOUR, INTERVAL '1' DAY);
