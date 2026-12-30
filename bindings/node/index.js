'use strict';
const {AsyncLocalStorage} = require('node:async_hooks');
const {setImmediate: yieldTurn} = require('node:timers/promises');
const native = require('./teal.node');
const context = new AsyncLocalStorage();

class TealError extends Error {
  constructor(message, code) {
    super(message);
    this.name = 'TealError';
    this.code = code;
  }
}

async function call(op, handle, text = '', parameters = []) {
  try {
    return await native.request(op, handle, text, parameters);
  } catch (error) {
    if (typeof error.code === 'number') throw new TealError(error.message, error.code);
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
    default: throw new TypeError('unsupported Teal parameter');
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
    if (!this.#handle) throw new TealError('result closed', 21);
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
      if (!this.#handle) throw new TealError('statement closed', 21);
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
    if (local && !scope.active) return Promise.reject(new TealError('transaction scope ended', 10));
    return enqueue(local ? scope : this.#queue, () => {
      if (!this.#handle && !allowClosed) throw new TealError('connection closed', 21);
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
    if (context.getStore()?.connection === this) throw new TealError('nested transaction', 10);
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
    if (context.getStore()?.connection === this) throw new TealError('close after transaction', 10);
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
      if (!this.#handle) throw new TealError('database closed', 21);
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
module.exports = {Database, Connection, Result, PreparedStatement, TealError, connect,
  decimal, date, timestamp, timestampTZ};
