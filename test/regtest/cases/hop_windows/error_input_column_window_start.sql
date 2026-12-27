-- An input column must not be named like the window column window_start.
SELECT v FROM HOP((SELECT ts, v AS window_start FROM e), ts, 5, 10);
