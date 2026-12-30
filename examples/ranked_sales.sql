SELECT COALESCE(city, 'Unknown') AS location,
       COUNT(DISTINCT placed) AS sale_days,
       SUM(revenue) AS total,
       DENSE_RANK() OVER (ORDER BY SUM(revenue) DESC NULLS LAST) AS position
FROM (
    SELECT s.city, o.placed, o.price * o.units AS revenue
    FROM sales AS o LEFT JOIN stores AS s ON o.store = s.id
    WHERE o.placed >= ? AND o.price IS NOT NULL
) AS orders
GROUP BY location
QUALIFY position <= ?
ORDER BY position, location;
