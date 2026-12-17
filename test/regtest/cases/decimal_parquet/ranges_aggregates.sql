SELECT SUM(p * q) AS spq, SUM(e * e) AS see, SUM(f * e) AS sfe, MIN(p * w) AS lo, MAX(p * w) AS hi, SUM(p * (1 - q)) AS disc, COUNT(*) AS n FROM r;
