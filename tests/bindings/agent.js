'use strict';
const {Agent} = require('aukdb');
const assert = require('node:assert/strict');

(async () => {
  const [root, session, exportRoot] = process.argv.slice(2);
  const db = new Agent(root, {session, exportRoot, previewRows: 2});
  assert.equal((await db.policy()).preview_rows, 2);
  assert.equal((await db.sql('DROP TABLE sales')).errors[0].code, 'READ_ONLY');
  assert.deepEqual((await db.sql('SELECT record_number FROM sales_rejects')).rows, [['4']]);
  assert.equal((await db.verify('sale.receipt')).verified, true);
  const prices = [];
  for await (const batch of db.batches('purchases', {batchRows: 1})) {
    assert.equal(batch.length, 1);
    const [id, price, day] = batch.columns;
    assert.deepEqual([id.format, price.format, day.format], ['u', 'd:12,2', 'tdD']);
    prices.push([id.buffers[2].toString(), price.buffers[0][0] & 1 ? price.buffers[1].readBigInt64LE() : null]);
  }
  assert.deepEqual(prices, [['001', 120005n], ['002', null]]);
  assert.equal((await db.export('purchases', 'purchases.parquet')).row_count, 2);
  const result = await db.sql('SELECT i FROM range(512) t(i)', {keepAs: 'numbers'});
  assert.equal(result.row_count, 512);
  assert.equal(result.rows_returned, 2);
  assert.equal(result.result, 'numbers');
  assert.equal((await db.assert('SELECT COUNT(*)=512 FROM numbers')).passed, true);
  assert.equal((await db.receipt('numbers', 'numbers.receipt')).assertions, 1);
})().catch(error => { console.error(error); process.exitCode = 1; });
