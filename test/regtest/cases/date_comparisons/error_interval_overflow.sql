-- Twice the span from 1970 to either end of the range overflows, in the browser runtime too.
SELECT (CAST(s AS TIMESTAMP) - TIMESTAMP '1970-01-01 00:00:00') * 2 AS i FROM timestamp_strings;
