-- A row must not fall into too many windows.
SELECT v FROM HOP(e, ts, 1, 5000);
