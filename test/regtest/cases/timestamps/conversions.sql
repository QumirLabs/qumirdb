-- epoch_s/ms round toward minus infinity, as TIMESTAMP -> DATE does; DATE -> TIMESTAMP is
-- midnight UTC.
SELECT id, epoch_s(ts) AS s, epoch_ms(ts) AS ms, epoch_us(ts) AS us, timestamp_s(epoch_s(ts)) AS from_s,
       timestamp_ms(epoch_ms(ts)) AS from_ms, timestamp_us(epoch_us(ts)) AS from_us,
       CAST(ts AS DATE) AS day, CAST(d AS TIMESTAMP) AS midnight, CAST(ts AS VARCHAR) AS text
FROM stamps ORDER BY id;
