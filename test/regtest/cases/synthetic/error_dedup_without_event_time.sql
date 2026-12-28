-- Only the scan of an aggregate over HOP has the watermark that evicts the keys.
SELECT part, k FROM repeats WHERE k = 3;
