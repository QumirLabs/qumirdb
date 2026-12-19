// NYC yellow taxi trips, one parquet file per month. They run on the table
// "yellow_tripdata_2024-01" from the `remote` line in service/datasets.map.example
// (download that file from the dataset's file list first).
export const nycTaxiQueries = [
  {
    id: 'nyc-taxi-overview',
    name: 'NYC Taxi: trips and fares',
    sql: `-- Trips, average distance and average fare for the month.
SELECT
    COUNT(*) AS trips,
    ROUND(AVG(trip_distance), 2) AS avg_miles,
    ROUND(AVG(total_amount), 2) AS avg_fare
FROM "yellow_tripdata_2024-01";`
  },
  {
    id: 'nyc-taxi-payments',
    name: 'NYC Taxi: tips by payment type',
    sql: `-- 1 = card, 2 = cash. Cash tips are not recorded.
SELECT
    payment_type,
    COUNT(*) AS trips,
    ROUND(AVG(tip_amount), 2) AS avg_tip
FROM "yellow_tripdata_2024-01"
GROUP BY payment_type
ORDER BY trips DESC;`
  },
  {
    id: 'nyc-taxi-tip-percent',
    name: 'NYC Taxi: tip percent (NULLIF)',
    sql: `-- NULLIF turns a zero fare into NULL instead of dividing by zero.
SELECT
    ROUND(AVG(tip_amount / NULLIF(fare_amount, 0)) * 100, 1) AS avg_tip_percent
FROM "yellow_tripdata_2024-01"
WHERE payment_type = 1;`
  },
  {
    id: 'nyc-taxi-distance',
    name: 'NYC Taxi: fare by distance (CASE)',
    sql: `SELECT
    CASE
        WHEN trip_distance < 1 THEN 'under 1 mi'
        WHEN trip_distance < 3 THEN '1-3 mi'
        WHEN trip_distance < 10 THEN '3-10 mi'
        ELSE '10+ mi'
    END AS distance,
    COUNT(*) AS trips,
    ROUND(AVG(total_amount), 2) AS avg_fare
FROM "yellow_tripdata_2024-01"
GROUP BY 1
ORDER BY trips DESC;`
  },
  {
    id: 'nyc-taxi-zones',
    name: 'NYC Taxi: busiest pickup zones',
    sql: `-- Mixed-case column names need double quotes. Zone 132 is JFK airport.
SELECT
    "PULocationID" AS zone,
    COUNT(*) AS trips,
    ROUND(AVG(total_amount), 2) AS avg_fare
FROM "yellow_tripdata_2024-01"
GROUP BY 1
ORDER BY trips DESC
LIMIT 10;`
  }
];
