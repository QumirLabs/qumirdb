-- The window columns belong to the HOP relation, not to its input.
SELECT e.window_start FROM HOP(e, ts, 5, 10);
