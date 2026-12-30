'use strict';
const {connect,decimal} = require('tealdb');
const assert = require('node:assert/strict');
(async () => {
  const conn = await connect(process.argv[2]);
  assert.deepEqual((await conn.run("SELECT i, v FROM ledger ORDER BY i")).getRows(), [[1, '1.00'],[2,'2.00']]);
  await conn.transaction(async tx => {
    await tx.run("UPDATE ledger SET v=? WHERE i=1", [decimal("3.45")]);
    await tx.run("DELETE FROM ledger WHERE i=2");
  });
  await conn.begin();
  await conn.run('DELETE FROM ledger');
  await conn.close();
})().catch(error => {console.error(error);process.exitCode=1;});
