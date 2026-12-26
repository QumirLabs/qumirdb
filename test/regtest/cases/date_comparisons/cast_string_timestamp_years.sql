-- Both ends of the TIMESTAMP range and years around 0 and 10000: the printed text, ISO 8601
-- expanded years outside 0000..9999, reads back to the same microseconds.
SELECT s, epoch_us(CAST(s AS TIMESTAMP)) AS us, CAST(CAST(s AS TIMESTAMP) AS VARCHAR) AS printed,
       epoch_us(CAST(CAST(CAST(s AS TIMESTAMP) AS VARCHAR) AS TIMESTAMP)) = epoch_us(CAST(s AS TIMESTAMP)) AS same
FROM timestamp_strings ORDER BY us;
