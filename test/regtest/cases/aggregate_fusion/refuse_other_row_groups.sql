-- `facts` has four row groups by `id`. The last two members read the same one and fuse;
-- a read for the first too would compute every mask on the rows of both row groups.
SELECT (SELECT sum(x) FROM facts WHERE id < 4) AS s_first,
       (SELECT sum(x) FROM facts WHERE id >= 12) AS s_last,
       (SELECT max(x) FROM facts WHERE id >= 13) AS m_last;
