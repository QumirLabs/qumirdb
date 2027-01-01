SELECT id FROM r WHERE NOT EXISTS (SELECT 1 FROM ts WHERE ts.k = r.name) AND NOT EXISTS (SELECT 1 FROM u WHERE u.id = r.id AND ((u.id < 4 AND r.name > 'n01') OR (u.id > 6 AND r.name > 'n02')));
