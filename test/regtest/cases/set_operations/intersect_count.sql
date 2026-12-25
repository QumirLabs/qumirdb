SELECT count(*) AS c, sum(a) AS s FROM (SELECT a FROM l INTERSECT SELECT a FROM r) u;
