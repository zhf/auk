SELECT l.amount, CAST(SUM(e.amount) AS BIGINT), COUNT(*), COUNT(e.amount)
FROM events AS e LEFT JOIN lookup AS l ON e.event_id = l.event_id
WHERE e.event_id >= ? AND e.event_id < ?
GROUP BY l.amount ORDER BY l.amount;
