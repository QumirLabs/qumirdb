-- Same result as query.sql. Generate with --ndv and run with --fixed-plan.
-- With join reordering and runtime join filters disabled, the measured
-- plans had matching build and probe row counts and output row counts at
-- all five joins on the full 10.05 GiB dataset.
--
-- Warm cache, 16 EPYC vCPUs, 32 threads, three-run medians, 512 matching rows.
-- QDB extent arena  6.980 s processing   92.70 CPU s   13.85 GiB peak RSS
-- DuckDB v1.5.5     1.985 s query        26.98 CPU s    4.22 GiB peak RSS
-- QDB times exclude LLVM compilation. DuckDB's query timer includes planning.
--
-- In a separate QDB CPU sample, hash shuffle accounted for about 34% and
-- join output materialization for about 23% of samples. VM syscalls were
-- about 0.12%. ScatterBuffered copies selected values into each partition's
-- batches, and the join writes matched columns to new output batches.
-- DuckDB's NextInnerJoin slices the probe chunk with a selection vector
-- inside the pipeline and gathers build columns. The slice reuses probe
-- column storage. The CPU profile points to data movement as QDB's largest
-- measured cost on this workload.

SELECT
    f.order_week AS order_week,
    f.sales_channel AS channel_id,
    f.region_id AS region_id,
    f.account_tier AS account_tier,
    f.category_id AS category_id,
    f.market_id AS market_id,
    COUNT(*) AS lines,
    COUNT(sh.carrier_id) AS shipped_lines,
    SUM(f.quantity * f.unit_cents) AS gross_cents,
    SUM(f.quantity * f.unit_cents * f.discount_bps) AS discount_cent_bps,
    SUM(COALESCE(sh.freight_cents, 0)) AS freight_cents,
    SUM(CASE WHEN sh.delivered_day > f.promised_day THEN 1 ELSE 0 END) AS late_lines,
    MIN(sh.warehouse_id) AS min_warehouse_id
FROM (
    SELECT order_id, carrier_id, delivered_day, freight_cents, warehouse_id
    FROM shipment
    WHERE shipment_state = 1
        AND delivered_day >= 19025
        AND delivered_day < 19343
) sh
RIGHT JOIN (
    SELECT
        oc.order_id, oc.order_week, oc.sales_channel, oc.region_id, oc.account_tier,
        oc.promised_day, oc.ship_not_before_day, l.quantity, l.unit_cents, l.discount_bps,
        p.category_id, s.market_id
    FROM lineitem l
    JOIN (
        SELECT o.order_id, o.order_week, o.sales_channel, o.promised_day,
            o.ship_not_before_day, c.region_id, c.account_tier
        FROM orders o
        JOIN customer c ON c.customer_id = o.customer_id
        WHERE o.order_day >= 19025
            AND o.order_day < 19325
            AND c.active = 1
            AND c.segment_id <> 6
    ) oc ON l.order_id = oc.order_id
    JOIN product p ON p.product_id = l.product_id
    JOIN seller s ON s.seller_id = l.seller_id
    WHERE l.returned = 0
        AND p.active = 1
        AND p.brand_id > 100
        AND p.tax_class <> 4
        AND s.active = 1
        AND s.risk_class < 4
) f
    ON sh.order_id = f.order_id
    AND sh.delivered_day >= f.ship_not_before_day
GROUP BY f.order_week, f.sales_channel, f.region_id, f.account_tier, f.category_id, f.market_id
ORDER BY
    gross_cents DESC, order_week, channel_id, region_id, account_tier, category_id, market_id
LIMIT 512;
