SELECT event_id % 3, CAST(SUM(amount) AS BIGINT), COUNT(*), COUNT(amount)
FROM events
WHERE event_id >= ? AND event_id < ?
GROUP BY event_id % 3
ORDER BY event_id % 3;
