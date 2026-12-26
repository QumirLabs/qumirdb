-- A string column cast to TIMESTAMP per row, read back as integers that every runner prints alike.
SELECT s, epoch_us(CAST(s || 'T12:30:00.25Z' AS TIMESTAMP)) AS us,
       epoch_s(CAST(s || ' 00:00:00' AS TIMESTAMP) - INTERVAL '1' MICROSECOND) AS second_before
FROM date_strings_nullable ORDER BY s;
