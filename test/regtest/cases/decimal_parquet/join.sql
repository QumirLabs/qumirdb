-- The join keeps dim and pos in the rows of its table, 16 bytes and one byte wide. Ids 2, 5, 6 and 9 have no match.
SELECT w.id, w.d2, m.name, m.d2 AS dim, m.pos FROM w LEFT JOIN (SELECT d2, name, d2 > 0 AS pos FROM m) m ON w.d2 = m.d2 ORDER BY w.id;
