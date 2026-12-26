-- An amount may lack the whole or the fraction digits; the most negative i64 is an amount.
SELECT INTERVAL '.5' SECOND AS a, INTERVAL '5.' SECOND AS b, INTERVAL '-.5' SECOND AS c,
       INTERVAL '-9223372036854775808' MICROSECOND AS d, INTERVAL '9223372036854775807' MICROSECOND AS e
FROM stamps WHERE id = 1;
