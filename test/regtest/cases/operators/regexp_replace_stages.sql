SELECT REGEXP_REPLACE(url, '^https?://(?:www\.)?([^/]+)/.*$', '\1') AS domain
FROM t
WHERE REGEXP_REPLACE(url, '^https?://', '') <> 'blocked'
ORDER BY REGEXP_REPLACE(url, '^https?://(?:www\.)?', '');
