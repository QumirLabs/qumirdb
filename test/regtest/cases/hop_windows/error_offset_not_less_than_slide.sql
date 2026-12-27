-- The offset must be less than the slide.
SELECT v FROM HOP(e, ts, 5, 10, 5);
