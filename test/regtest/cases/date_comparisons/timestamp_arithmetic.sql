-- Checked TIMESTAMP and INTERVAL arithmetic per row, in the browser runtime too: a sum, a
-- product and a negation, read back as integers that every runner prints alike.
SELECT s, epoch_us(CAST(s || ' 00:00:00' AS TIMESTAMP) + INTERVAL '1' DAY * 2) AS plus,
       epoch_us(TIMESTAMP '1970-01-01 00:00:00' + (CAST(s || ' 00:00:00' AS TIMESTAMP) - TIMESTAMP '1970-01-01 00:00:00') * 3) AS times,
       epoch_us(TIMESTAMP '1970-01-01 00:00:00' + -(CAST(s || ' 00:00:00' AS TIMESTAMP) - TIMESTAMP '1970-01-01 00:00:00')) AS negated
FROM date_strings_nullable ORDER BY s;
