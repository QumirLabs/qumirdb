-- A shared condition, wherever a member has it, still guards a division in both.
SELECT (SELECT sum(a / b) FROM facts WHERE b <> 0 AND q < 6) AS lo,
       (SELECT sum(a / b) FROM facts WHERE q >= 6 AND b <> 0) AS hi;
