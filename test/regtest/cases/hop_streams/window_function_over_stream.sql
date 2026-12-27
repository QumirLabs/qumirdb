SELECT k, rank() OVER (ORDER BY ts) FROM events;
