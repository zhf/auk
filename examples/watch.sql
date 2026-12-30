SELECT store, COUNT(*) AS n
FROM sales
WHERE placed >= ?
GROUP BY store
HAVING COUNT(*) > ?
ORDER BY store
