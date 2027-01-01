SELECT (SELECT count(*) FROM facts WHERE d < 3) AS n_facts,
       (SELECT count(*) FROM dim WHERE d < 3) AS n_dim;
