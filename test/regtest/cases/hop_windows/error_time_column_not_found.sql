-- The time column must exist in the HOP input.
SELECT v FROM HOP(e, nope, 5, 10);
