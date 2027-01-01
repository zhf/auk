export type Value = bigint | string | number | boolean | null;
export type Input = Blob | Uint8Array | ArrayBuffer;
export interface OpenOptions {
    threads?: 1 | 2 | 3 | 4;
    cacheBytes?: number;
    scratch?: 'memory' | 'opfs';
}
export interface QueryOptions {
    batchRows?: number;
    maxBytes?: number;
    prune?: boolean;
    spill?: boolean;
}
export interface Field {
    name: string;
    type: string;
    format: string;
}
export interface Stats {
    scanned: number;
    skipped: number;
    runs: number;
    written: number;
    joinBytes: number;
    peakBytes: number;
    cachedBytes: number;
    partitions: number;
}
export interface Result {
    fields: Field[];
    rows: Value[][];
    stats: Stats;
}
export interface Batch {
    fields: Field[];
    stats: Stats;
    length: number;
    columns: {
        validity: Uint8Array;
        nullCount: number;
        offsets?: Int32Array;
        data: Uint8Array | Int16Array | Int32Array | Uint32Array | BigInt64Array | Float32Array | Float64Array;
    }[];
}
export interface Statement {
    query(values?: readonly Value[], options?: QueryOptions): Promise<Result>;
    stream(values?: readonly Value[], options?: QueryOptions): AsyncGenerator<Batch>;
    close(): Promise<void>;
}
export interface Database {
    registerCSV(name: string, input: Input | string, types: string | readonly string[]): Promise<void>;
    registerParquet(name: string, input: Input): Promise<void>;
    attachDuckDB(alias: string, snapshot: Input): Promise<string[]>;
    registerURL(name: string, url: string | URL): Promise<void>;
    cache(name: string): Promise<void>;
    save(name: string): Promise<void>;
    restore(name: string): Promise<void>;
    removeSaved(name: string): Promise<void>;
    prepare(sql: string, types?: readonly string[]): Promise<Statement>;
    query(sql: string, options?: QueryOptions): Promise<Result>;
    stream(sql: string, options?: QueryOptions): AsyncGenerator<Batch>;
    close(): Promise<void>;
    terminate(): void;
}
export class AukError extends Error {
    code?: number;
    category?: string;
    offset?: number;
    row?: number;
    field?: number;
}
export function open(options?: OpenOptions): Promise<Database>;
export function rows(batch: Batch): Generator<Value[]>;
export function toArrow<T>(batch: Batch, arrow: { RecordBatch: { prototype: T } }): T;
