SELECT id, rank() OVER (
    PARTITION BY g
    ORDER BY 'a-prefix-longer-than-seven-bytes-' || s,
        'another-shared-prefix-' || CAST(i AS VARCHAR) DESC
) AS r
FROM big ORDER BY id;
