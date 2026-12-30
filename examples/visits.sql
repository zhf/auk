SELECT e.event_id, COALESCE(l.amount, 'Unknown'), e.amount
FROM events e LEFT JOIN lookup l ON e.event_id = l.event_id
WHERE e.amount IS NULL OR e.amount >= TIMESTAMP '2024-02-29T00:00:00Z';
