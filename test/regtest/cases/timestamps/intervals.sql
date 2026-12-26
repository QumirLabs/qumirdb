-- An INTERVAL is exact microseconds, a day 86400 s; its text is xs:dayTimeDuration with
-- every field and six fraction digits.
SELECT INTERVAL '1' MICROSECOND AS a, INTERVAL '1.5' MILLISECOND AS b, INTERVAL '90.25' SECOND AS c,
       INTERVAL '90' MINUTE AS d, INTERVAL '25' HOUR AS e, INTERVAL '-1.5' DAY AS f, INTERVAL '0' SECOND AS g,
       CAST(INTERVAL '2' HOURS AS VARCHAR) AS h
FROM stamps WHERE id = 1;
