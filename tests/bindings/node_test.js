'use strict';
const assert = require('node:assert/strict');
const workload = require('./workload.json');
const order = process.argv[2];
if (order === 'reference-first') require('@duckdb/node-api');
const teal = require('tealdb');
if (!order) assert.throws(() => require.resolve('@duckdb/node-api'));

async function example(writer, reader) {
  const clients = {writer,reader};
  for (const [name, sql, args, want] of workload) {
    if (want === undefined) await clients[name].run(sql, args);
    else {
      const result = await clients[name].runAndReadAll(sql,args);
      const rows = result.getRows().map(row => row.map(v => typeof v === 'bigint' ? Number(v) : v));
      assert.deepEqual(rows,want,sql);
    }
  }
}

async function main() {
  if (order) {
    const {DuckDBInstance} = require('@duckdb/node-api');
    const ref = await DuckDBInstance.create(':memory:');
    const a = await ref.connect(), b = await ref.connect();
    assert.equal((await a.runAndReadAll('PRAGMA version')).getRows()[0][0],'v2.0.1');
    await example(a,b);
    a.closeSync(); b.closeSync(); ref.closeSync();
  }
  const db = await teal.Database.create();
  const a = await db.connect(), b = await db.connect();
  await example(a, b);
  const p = await a.prepare('UPDATE accounts SET balance=balance+$delta WHERE id=$id RETURNING balance');
  await assert.rejects(a.transaction(async tx => {
    assert.deepEqual((await p.execute({id:1,delta:1})).getRows(),[[84n]]);
    assert.deepEqual((await b.run('SELECT balance FROM accounts WHERE id=1')).getRows(), [[83n]]);
    throw new Error('cancel');
  }), /cancel/);
  assert.deepEqual((await p.execute([0,1])).getRows(), [[83n]]);
  await assert.rejects(p.execute({id:1,other:2}), {code:32});
  await p.close();
  await assert.rejects(p.execute([1,2]), {code:21});
  const within = a.transaction(async tx => {
    await tx.run('UPDATE accounts SET balance=balance+1');
    await new Promise(resolve => setTimeout(resolve,10));
    throw new Error('undo');
  });
  const outside = a.run('SELECT balance FROM accounts WHERE id=1');
  await assert.rejects(within,/undo/);
  assert.deepEqual((await outside).getRows(), [[83n]]);
  const vals = [null,true,0,2.5,0n,2n**53n+1n,-(2n**127n),2n**127n-1n,'😀',''];
  for (const v of vals) assert.deepEqual((await a.run('SELECT ? AS x',[v])).getRows(),[[v]]);
  const typed = await a.run('SELECT ? AS x, ? AS x, ? AS d, ? AS z', [
    teal.decimal('9999999999999999999999999999.0000000001'), teal.timestamp('1969-12-31 23:59:59.999999'),
    teal.date('2000-02-29'), teal.timestampTZ('1970-01-01 00:45:00.000001+00:45')]);
  assert.deepEqual(typed.columnNames(), ['x','x','d','z']);
  assert.deepEqual(typed.getRows(), [['9999999999999999999999999999.0000000001','1969-12-31 23:59:59.999999',
    '2000-02-29','1970-01-01 00:00:00.000001+00']]);
  await typed.close();
  await assert.rejects(a.run('SELECT ?', [2**54]),RangeError);
  await assert.rejects(a.run('SELECT ?', [2n**127n]),{code:2});
  await assert.rejects(a.run('SELECT ?', ['x\0y']),TypeError);
  await assert.rejects(a.run('SELECT missing FROM accounts'), {code:24});
  const series = await a.run('SELECT i FROM range(4105) r(i)');
  const sizes = [];
  for await (const batch of series.batches()) sizes.push(batch.length);
  assert.deepEqual(sizes,[2048,2048,9]);
  const count = await a.run('UPDATE accounts SET balance=balance');
  assert.equal(count.rowsChanged,2n);
  const work = Array.from({length:12}, (_,i) => a.run('SELECT ? AS v',[i]));
  const close = a.close();
  if (global.gc) global.gc();
  for (const [i, result] of (await Promise.all(work)).entries()) assert.deepEqual(result.getRows(),[[i]]);
  await close; await a.close();
  await assert.rejects(a.run('SELECT 1'), {code:21});
  await b.begin();
  await b.run('DELETE FROM accounts');
  await b.close();
  const c = await db.connect();
  assert.deepEqual((await c.run("SELECT count(*) FROM accounts")).getRows(), [[2n]]);
  await c.close(); await db.close(); await db.close();
  console.log('Node.js binding checks passed', order || 'standalone');
}
main().catch(err => {console.error(err); process.exitCode = 1;});
