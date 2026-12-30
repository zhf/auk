SELECT CAST(SUM(amount) AS BIGINT)
FROM events
WHERE event_id >= ? AND event_id < ?;
