-- Instants within a day of the minimum i64 microsecond print and parse back exactly.
SELECT timestamp_us(-9223372036854775807 - 1) AS min, timestamp_us(-9223372036854775806) AS min2,
       timestamp_us(-9223372036854775807 + 72000000000) AS min20h,
       CAST(CAST(timestamp_us(-9223372036854775807 - 1) AS VARCHAR) AS TIMESTAMP) = timestamp_us(-9223372036854775807 - 1) AS round_trip,
       epoch_us(TIMESTAMP '-290308-12-21 19:59:05.224193') AS parsed
FROM stamps WHERE id = 1;
