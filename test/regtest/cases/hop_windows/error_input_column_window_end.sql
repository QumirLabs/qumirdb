-- An input column must not be named like the window column window_end.
SELECT v FROM HOP((SELECT ts, v AS window_end FROM e), ts, 5, 10);
