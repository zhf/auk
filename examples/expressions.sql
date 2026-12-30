SELECT event_id, COALESCE(amount, 0) * 2, amount > 0,
       CASE WHEN amount IS NULL THEN 0 ELSE amount / 2 END
FROM events
WHERE event_id >= ? AND event_id < ? AND (amount IS NULL OR amount <> 0);
