WITH w AS (SELECT k FROM events) SELECT a.k FROM w a JOIN w b ON a.k = b.k;
