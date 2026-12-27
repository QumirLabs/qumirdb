-- The window columns belong to the HOP relation, not to its input.
SELECT hop.window_end FROM HOP(e, ts, 5, 10) AS h;
