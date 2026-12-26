-- The last instant plus one microsecond overflows, in the browser runtime too.
SELECT CAST(s AS TIMESTAMP) + INTERVAL '1' MICROSECOND AS t FROM timestamp_strings;
