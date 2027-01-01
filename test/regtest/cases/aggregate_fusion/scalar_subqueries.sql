SELECT (SELECT count(*) FROM facts WHERE q < 5) AS n_low,
       (SELECT count(x) FROM facts WHERE q >= 5 AND q < 12) AS n_mid,
       (SELECT sum(x) FROM facts WHERE q >= 12) AS s_high,
       (SELECT min(f) FROM facts WHERE x > 4) AS min_f,
       (SELECT max(f) FROM facts WHERE x > 4) AS max_f,
       (SELECT avg(x) FROM facts WHERE q < 5) AS avg_low
FROM dim
WHERE d = 1;
