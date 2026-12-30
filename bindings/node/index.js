'use strict';
const {AsyncLocalStorage} = require('node:async_hooks');
const {setImmediate: yieldTurn} = require('node:timers/promises');
const native = require('./auk.node');
const context = new AsyncLocalStorage();

class AukError extends Error {
  constructor(message, code) {
    super(message);
    this.name = 'AukError';
    this.code = code;
  }
}

async function call(op, handle, text = '', parameters = []) {
  try {
    return await native.request(op, handle, text, parameters);
  } catch (error) {
    if (typeof error.code === 'number') throw new AukError(error.message, error.code);
    throw error;
  }
}

class Typed {
  constructor(tag, text) {
    if (typeof text !== 'string') throw new TypeError('expected a string');
    this.tag = tag;
    this.text = text;
    Object.freeze(this);
  }
}
const decimal = s => new Typed('d', s);
const date = s => new Typed('D', s);
const timestamp = s => new Typed('t', s);
const timestampTZ = s => new Typed('z', s);

function encode(value) {
  if (value === null) return ['n', ''];
  if (value instanceof Typed) return [value.tag, value.text];
  if (value instanceof Date) return ['z', value.toISOString()];
  switch (typeof value) {
    case 'boolean': return ['b', value ? '1' : '0'];
    case 'bigint': return ['I', String(value)];
    case 'number':
      if (!Number.isFinite(value)) throw new RangeError('expected a finite number');
      if (Number.isInteger(value) && !Number.isSafeInteger(value))
        throw new RangeError('use bigint for integers outside the safe range');
      return [Number.isInteger(value) ? 'i' : 'f', String(value)];
    case 'string': return ['s', value];
    default: throw new TypeError('unsupported Auk parameter');
  }
}
function bind(values = []) {
  if (Array.isArray(values)) return Array.from(values, v => ['', ...encode(v)]);
  if (!values || typeof values !== 'object') throw new TypeError('expected an array or object');
  return Object.entries(values).map(([k,v]) => {
    if (!k) throw new TypeError('empty parameter name');
    return [k, ...encode(v)];
  });
}

class Result {
  #handle;
  constructor(handle) {
    this.#handle = handle;
    Object.assign(this, native.read(handle));
  }
  columnNames() { return this.names.slice(); }
  columnTypes() { return this.types.slice(); }
  #read(start, count) {
    if (!this.#handle) throw new AukError('result closed', 21);
    return native.read(this.#handle, start, count);
  }
  getRows() {
    const rows = [];
    for (let i = 0; i < this.rowCount; i += 2048) rows.push(...this.#read(i, 2048));
    return rows;
  }
  async *batches(size = 2048) {
    if (!Number.isInteger(size) || size < 1 || size > 65536) throw new RangeError('invalid batch size');
    for (let i = 0; i < this.rowCount; i += size) {
      if (i) await yieldTurn();
      yield this.#read(i, size);
    }
  }
  async close() {
    const handle = this.#handle;
    this.#handle = null;
    if (handle) await call('close', handle);
  }
}

function enqueue(queue, work) {
  const pending = queue.tail.then(work);
  queue.tail = pending.then(() => {}, () => {});
  return pending;
}

class PreparedStatement {
  #handle;
  #invoke;
  constructor(handle, invoke) {
    this.#handle = handle;
    this.#invoke = invoke;
  }
  async execute(values) {
    const args = bind(values);
    return this.#invoke(async () => {
      if (!this.#handle) throw new AukError('statement closed', 21);
      return new Result(await call('execute', this.#handle, '', args));
    });
  }
  async close() {
    return this.#invoke(async () => {
      const handle = this.#handle;
      this.#handle = null;
      if (handle) await call('close', handle);
    }, true);
  }
}

class Connection {
  #handle;
  #queue = {tail:Promise.resolve()};
  constructor(handle) { this.#handle = handle; }
  #invoke(work, allowClosed = false) {
    const scope = context.getStore();
    const local = scope?.connection === this;
    if (local && !scope.active) return Promise.reject(new AukError('transaction scope ended', 10));
    return enqueue(local ? scope : this.#queue, () => {
      if (!this.#handle && !allowClosed) throw new AukError('connection closed', 21);
      return work();
    });
  }
  async run(sql, values) {
    const args = bind(values);
    return this.#invoke(async () => new Result(await call('query', this.#handle, sql, args)));
  }
  runAndReadAll(sql, values) { return this.run(sql, values); }
  async prepare(sql) {
    return this.#invoke(async () => new PreparedStatement(await call('prepare', this.#handle, sql),
      (work, closing) => this.#invoke(work, closing)));
  }
  async #control(sql) {
    const handle = await call('query', this.#handle, sql);
    await call('close', handle);
  }
  begin() { return this.#invoke(() => this.#control('BEGIN')); }
  commit() { return this.#invoke(() => this.#control('COMMIT')); }
  rollback() { return this.#invoke(() => this.#control('ROLLBACK')); }
  async transaction(fn) {
    if (context.getStore()?.connection === this) throw new AukError('nested transaction', 10);
    return this.#invoke(async () => {
      await this.#control('BEGIN');
      const scope = {connection:this, tail:Promise.resolve(), active:true};
      try {
        const result = await context.run(scope, fn, this);
        scope.active = false;
        await scope.tail;
        await this.#control('COMMIT');
        return result;
      } catch (error) {
        scope.active = false;
        await scope.tail;
        await this.#control('ROLLBACK').catch(() => {});
        throw error;
      }
    });
  }
  async close() {
    if (context.getStore()?.connection === this) throw new AukError('close after transaction', 10);
    return this.#invoke(async () => {
      const handle = this.#handle;
      this.#handle = null;
      if (handle) await call('close', handle);
    }, true);
  }
}

class Database {
  #handle;
  #queue = {tail:Promise.resolve()};
  constructor(handle) { this.#handle = handle; }
  static async create(path = ':memory:', config = {}) {
    const args = Object.entries(config).map(([k,v]) => [k,'s',String(v)]);
    return new Database(await call('open', null, path, args));
  }
  connect() {
    return enqueue(this.#queue, async () => {
      if (!this.#handle) throw new AukError('database closed', 21);
      return new Connection(await call('connect', this.#handle));
    });
  }
  close() {
    return enqueue(this.#queue, async () => {
      const handle = this.#handle;
      this.#handle = null;
      if (handle) await call('close', handle);
    });
  }
}
async function connect(path, config) {
  const db = await Database.create(path, config);
  try { return await db.connect(); } finally { await db.close(); }
}
module.exports = {Database, Connection, Result, PreparedStatement, AukError, connect,
  decimal, date, timestamp, timestampTZ};

class Agent {
  #policy;
  constructor(root = '.', {session, exportRoot, memoryBytes, outputBytes, cellBytes, previewRows,
                           workUnits, timeMs, scratchBytes, sessionBytes, exportBytes} = {}) {
    this.#policy = {root, session, export_root: exportRoot, memory_bytes: memoryBytes, output_bytes: outputBytes,
      cell_bytes: cellBytes, preview_rows: previewRows, work_units: workUnits, time_ms: timeMs,
      scratch_bytes: scratchBytes, session_bytes: sessionBytes, export_bytes: exportBytes};
  }
  async #request(op, text = '', {types, schemas, assertions = [], ...options} = {}) {
    const args = Object.entries({...this.#policy, ...options}).filter(([,v]) => v != null)
      .map(([k,v]) => [k, 's', String(v)]);
    for (const [key, values] of [['type', types], ['schema', schemas]]) {
      for (const [k,v] of Object.entries(values || {})) args.push([key, 's', k + '=' + v]);
    }
    for (const sql of assertions) args.push(['assertion', 's', sql]);
    const response = await call('agent.' + op, null, text, args);
    return op === 'stream' ? response : JSON.parse(response);
  }
  policy() { return this.#request('policy'); }
  inspect(file = '', {offset = 0, schemas} = {}) { return this.#request('inspect', file, {offset, schemas}); }
  sql(query, {keepAs, schemas, plan = false, noPrune = false} = {}) {
    return this.#request('sql', query, {name: keepAs, schemas, plan: +plan, no_prune: +noPrune});
  }
  table(name, {types, thousands, nullToken}) {
    return this.#request('table', name, {types, thousands, null_token: nullToken});
  }
  export(name, destination) { return this.#request('export', name, {destination}); }
  assert(...assertions) { return this.#request('assert', '', {assertions}); }
  receipt(name, destination) { return this.#request('receipt', name, {destination}); }
  verify(file) { return this.#request('verify', file); }
  forget(name) { return this.#request('forget', name); }
  async *batches(name, {batchRows = 2048} = {}) {
    const stream = await this.#request('stream', name, {batch: batchRows});
    try {
      for (;;) {
        const batch = await call('batch', stream);
        if (!batch) break;
        yield batch;
      }
    } finally {
      await call('close', stream);
    }
  }
}
module.exports.Agent = Agent;
