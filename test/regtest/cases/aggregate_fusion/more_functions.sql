SELECT (SELECT stddev_samp(f) FROM facts WHERE q < 9) AS sd_low,
       (SELECT stddev_samp(f) FROM facts WHERE q = 16) AS sd_one,
       (SELECT bool_and(t) FROM facts WHERE q < 3) AS all_low,
       (SELECT bool_or(t) FROM facts WHERE k = 2) AS any_two,
       (SELECT bool_and(t) FROM facts WHERE q = 10) AS all_none,
       (SELECT sum(x * a) FROM facts WHERE k = 2) AS s_two;
