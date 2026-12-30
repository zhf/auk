SELECT event_id % 3, MIN(amount), MAX(amount), COUNT(amount)
FROM events
GROUP BY event_id % 3
HAVING COUNT(*) >= ?
ORDER BY event_id % 3;
