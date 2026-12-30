SELECT event_id, amount
FROM events
WHERE event_id >= ? AND event_id < ?
ORDER BY amount DESC NULLS LAST, event_id ASC
LIMIT ?;
