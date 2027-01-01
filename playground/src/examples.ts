// Bundled examples. Each one runs against the demo tables (or the optional
// events table) and is checked against an independent reference in the
// browser tests.
export interface Example {
    id: string;
    title: string;
    group: 'Basics' | 'Aggregates' | 'Joins' | 'Analytics' | 'Exact values' | 'Performance';
    needs: string[];
    sql: string;
}

export const DEFAULT_SQL = `-- Net revenue by store city in 2025, computed locally by Auk-Wasm.
-- Edit the query and press ⌘/Ctrl + Enter.
SELECT st.city,
       st.country,
       COUNT(*) AS order_lines,
       SUM(s.quantity) AS units,
       SUM(s.quantity * s.unit_price * (1 - s.discount)) AS net_revenue
FROM sales s
JOIN stores st ON s.store_id = st.store_id
WHERE s.sale_date >= DATE '2025-01-01'
GROUP BY st.city, st.country
ORDER BY net_revenue DESC
LIMIT 10;
`;

const DEMO = ['sales', 'stores', 'products', 'customers'];

export const EXAMPLES: Example[] = [
    {
        id: 'city-revenue', title: 'Revenue by city', group: 'Joins', needs: ['sales', 'stores'],
        sql: DEFAULT_SQL,
    },
    {
        id: 'largest-orders', title: 'Largest online orders', group: 'Basics', needs: ['sales'],
        sql: `-- Filter, compute an exact DECIMAL expression, then sort with a tie breaker.
SELECT sale_id, sold_at, quantity, unit_price,
       quantity * unit_price AS gross
FROM sales
WHERE channel = 'online' AND quantity >= 2
ORDER BY gross DESC, sale_id
LIMIT 20;
`,
    },
    {
        id: 'category-summary', title: 'Category summary', group: 'Aggregates', needs: ['sales', 'products'],
        sql: `-- SUM, COUNT and AVG per category. SUM of DECIMAL stays exact; AVG is DOUBLE.
SELECT p.category,
       COUNT(*) AS order_lines,
       SUM(s.quantity) AS units,
       SUM(s.quantity * s.unit_price) AS gross_revenue,
       AVG(s.unit_price) AS avg_unit_price
FROM sales s
JOIN products p ON s.product_id = p.product_id
GROUP BY p.category
ORDER BY gross_revenue DESC;
`,
    },
    {
        id: 'monthly-running', title: 'Monthly revenue, running total', group: 'Analytics', needs: ['sales'],
        sql: `-- A CTE groups by month; window functions add a running total and the prior month.
WITH monthly AS (
  SELECT substr(CAST(sale_date AS VARCHAR), 1, 7) AS month,
         SUM(quantity * unit_price) AS revenue
  FROM sales
  GROUP BY month
)
SELECT month,
       revenue,
       SUM(revenue) OVER (ORDER BY month ROWS UNBOUNDED PRECEDING) AS running_total,
       LAG(revenue) OVER (ORDER BY month) AS previous_month
FROM monthly
ORDER BY month;
`,
    },
    {
        id: 'top-products', title: 'Top two products per category', group: 'Analytics', needs: ['sales', 'products'],
        sql: `-- RANK within each category, filtered with QUALIFY.
WITH units AS (
  SELECT p.category, p.name, SUM(s.quantity) AS units
  FROM sales s
  JOIN products p ON s.product_id = p.product_id
  GROUP BY p.category, p.name
)
SELECT category, name, units,
       RANK() OVER (PARTITION BY category ORDER BY units DESC) AS rank_in_category
FROM units
QUALIFY rank_in_category <= 2
ORDER BY category, rank_in_category, name;
`,
    },
    {
        id: 'year-over-year', title: 'Orders by month, 2024 vs 2025', group: 'Analytics', needs: ['sales'],
        sql: `-- Date expressions: YEAR(), a DATE cast to text, and filtered aggregates.
SELECT substr(CAST(sale_date AS VARCHAR), 6, 2) AS month,
       COUNT(*) FILTER (WHERE YEAR(sale_date) = 2024) AS orders_2024,
       COUNT(*) FILTER (WHERE YEAR(sale_date) = 2025) AS orders_2025
FROM sales
GROUP BY month
ORDER BY month;
`,
    },
    {
        id: 'holiday-window', title: 'Black Friday week', group: 'Basics', needs: ['sales'],
        sql: `-- DATE and TIMESTAMP literals in range predicates.
SELECT sale_date,
       COUNT(*) AS order_lines,
       SUM(quantity * unit_price * (1 - discount)) AS net_revenue
FROM sales
WHERE sale_date BETWEEN DATE '2025-11-24' AND DATE '2025-11-30'
  AND sold_at < TIMESTAMP '2025-12-01 00:00:00'
GROUP BY sale_date
ORDER BY sale_date;
`,
    },
    {
        id: 'distinct-reach', title: 'Distinct customers by country', group: 'Aggregates', needs: ['sales', 'stores'],
        sql: `-- COUNT(DISTINCT ...) ignores NULL customers from guest checkouts.
SELECT st.country,
       COUNT(*) AS order_lines,
       COUNT(DISTINCT s.customer_id) AS customers,
       COUNT(DISTINCT s.product_id) AS products
FROM sales s
JOIN stores st ON s.store_id = st.store_id
GROUP BY st.country
ORDER BY customers DESC, st.country;
`,
    },
    {
        id: 'price-tiers', title: 'Price tiers with CASE', group: 'Basics', needs: ['products'],
        sql: `-- Searched CASE, COALESCE for a missing cost, and exact DECIMAL margins.
SELECT name,
       price,
       CASE WHEN price >= 1000 THEN 'premium'
            WHEN price >= 100 THEN 'core'
            ELSE 'accessory' END AS tier,
       COALESCE(cost, 0) AS cost,
       price - cost AS margin
FROM products
ORDER BY price DESC, name;
`,
    },
    {
        id: 'segments', title: 'Customer segments', group: 'Joins', needs: ['sales', 'customers'],
        sql: `-- Inner join drops guest checkouts. Loyalty members are a BOOLEAN column.
SELECT c.segment,
       c.member,
       COUNT(DISTINCT c.customer_id) AS buyers,
       COUNT(*) AS order_lines,
       AVG(s.quantity) AS avg_quantity
FROM sales s
JOIN customers c ON s.customer_id = c.customer_id
GROUP BY c.segment, c.member
ORDER BY c.segment, c.member;
`,
    },
    {
        id: 'never-sold', title: 'Products never sold', group: 'Joins', needs: ['sales', 'products'],
        sql: `-- ANTI JOIN keeps rows with no match on the right.
SELECT p.product_id, p.name, p.launched
FROM products p
ANTI JOIN sales s ON s.product_id = p.product_id
ORDER BY p.product_id;
`,
    },
    {
        id: 'guests', title: 'Guest checkouts and NULL', group: 'Aggregates', needs: ['sales'],
        sql: `-- COUNT(*) counts rows; COUNT(customer_id) skips NULL.
SELECT channel,
       COUNT(*) AS order_lines,
       COUNT(customer_id) AS with_customer,
       COUNT(*) - COUNT(customer_id) AS guest_lines
FROM sales
GROUP BY channel
ORDER BY order_lines DESC;
`,
    },
    {
        id: 'exact', title: 'Exact integers and decimals', group: 'Exact values', needs: [],
        sql: `-- SUM widens to 128 bits internally, so the intermediate overflow is fine.
-- DECIMAL arithmetic is exact; DOUBLE is binary floating point.
SELECT SUM(x) AS exact_bigint_sum,
       MAX(x) AS max_bigint,
       0.1 + 0.2 AS decimal_sum,
       CAST(0.1 AS DOUBLE) + CAST(0.2 AS DOUBLE) AS double_sum
FROM (VALUES (9223372036854775807), (1), (-5)) t(x);
`,
    },
    {
        id: 'series', title: 'Generate 100,000 rows', group: 'Exact values', needs: [],
        sql: `-- A streamed result. The grid shows the preview limit set in Settings.
SELECT i,
       i * i AS square,
       i % 7 = 0 AS divisible_by_7
FROM generate_series(1, 100000) t(i);
`,
    },
    {
        id: 'events-pruning', title: 'Block pruning on events', group: 'Performance', needs: ['events'],
        sql: `-- On a cached table, the range on event_id lets Auk skip whole blocks.
-- Compare "Blocks skipped" in the Execution tab with pruning off in Settings.
SELECT COUNT(*) AS events,
       SUM(amount) AS revenue
FROM events
WHERE event_id >= 200000 AND event_id < 210000;
`,
    },
    {
        id: 'events-funnel', title: 'Event funnel by device', group: 'Performance', needs: ['events'],
        sql: `-- Group a large cached table. Try 4 threads on a cross-origin isolated page.
SELECT device,
       COUNT(*) AS events,
       COUNT(*) FILTER (WHERE event_type = 'purchase') AS purchases,
       SUM(amount) AS revenue,
       AVG(latency_ms) AS avg_latency_ms
FROM events
GROUP BY device
ORDER BY events DESC;
`,
    },
    {
        id: 'events-top', title: 'Top countries by revenue', group: 'Performance', needs: ['events'],
        sql: `SELECT country,
       COUNT(DISTINCT user_id) AS users,
       SUM(amount) AS revenue
FROM events
WHERE event_type = 'purchase'
GROUP BY country
ORDER BY revenue DESC
LIMIT 10;
`,
    },
];

export const DEMO_TABLES = DEMO;
