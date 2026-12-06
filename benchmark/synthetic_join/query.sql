-- Synthetic allocator workload with the engines' usual join optimizations.
-- A warm 10.05 GiB run on 16 EPYC vCPUs used 32 threads per engine. QDB
-- processing medians over three runs were 8.220 s with the extent arena
-- and 8.749 s with malloc. QDB LLVM time is excluded. DuckDB v1.5.5 took
-- 2.184 s in one run, including planning. All runs agreed on 512 rows.
-- Changing the allocator saved 0.53 s on this query. The engines chose
-- different join plans here. See fixed.sql for the controlled execution
-- comparison and the CPU profile of the remaining gap.

SELECT
    o.order_week AS order_week,
    o.sales_channel AS channel_id,
    c.region_id AS region_id,
    c.account_tier AS account_tier,
    p.category_id AS category_id,
    s.market_id AS market_id,
    COUNT(*) AS lines,
    COUNT(sh.carrier_id) AS shipped_lines,
    SUM(l.quantity * l.unit_cents) AS gross_cents,
    SUM(l.quantity * l.unit_cents * l.discount_bps) AS discount_cent_bps,
    SUM(COALESCE(sh.freight_cents, 0)) AS freight_cents,
    SUM(CASE WHEN sh.delivered_day > o.promised_day THEN 1 ELSE 0 END) AS late_lines,
    MIN(sh.warehouse_id) AS min_warehouse_id
FROM lineitem l
JOIN orders o ON o.order_id = l.order_id
JOIN customer c ON c.customer_id = o.customer_id
JOIN product p ON p.product_id = l.product_id
JOIN seller s ON s.seller_id = l.seller_id
LEFT JOIN shipment sh
    ON sh.order_id = o.order_id
    AND sh.shipment_state = 1
    AND sh.delivered_day >= 19025
    AND sh.delivered_day < 19343
    AND sh.delivered_day >= o.ship_not_before_day
WHERE o.order_day >= 19025
    AND o.order_day < 19325
    AND l.returned = 0
    AND c.active = 1
    AND c.segment_id <> 6
    AND p.active = 1
    AND p.brand_id > 100
    AND p.tax_class <> 4
    AND s.active = 1
    AND s.risk_class < 4
GROUP BY
    o.order_week, o.sales_channel, c.region_id, c.account_tier, p.category_id, s.market_id
ORDER BY
    gross_cents DESC, order_week, channel_id, region_id, account_tier, category_id, market_id
LIMIT 512;
