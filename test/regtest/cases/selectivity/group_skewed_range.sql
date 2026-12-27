SELECT count(*) AS groups FROM (SELECT DISTINCT u FROM skewed WHERE u > 0) AS q;
