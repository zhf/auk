WITH orders AS (
  SELECT s.city, o.price * o.units AS revenue
  FROM sales AS o JOIN stores AS s ON o.store = s.id
  WHERE o.placed >= ?
)
SELECT city, SUM(revenue) AS total, COUNT(*) AS orders
FROM orders
GROUP BY city
ORDER BY total DESC, city;
