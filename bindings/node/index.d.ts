export type Config = Record<string, string | number | boolean>;
export type Value = null | string | number | boolean | bigint;
declare class Typed {
  private constructor();
  private tag;
}
export type Input = Value | Date | Typed;
export type Parameters = readonly Input[] | Record<string, Input>;
export function decimal(value: string): Typed;
export function date(value: string): Typed;
export function timestamp(value: string): Typed;
export function timestampTZ(value: string): Typed;
export class TealError extends Error {
  readonly code: number;
  constructor(message: string, code: number);
}
export class Result {
  private constructor();
  readonly rowCount: number;
  readonly rowsChanged: bigint;
  readonly names: readonly string[];
  readonly types: readonly string[];
  columnNames(): string[];
  columnTypes(): string[];
  getRows(): Value[][];
  batches(size?: number): AsyncGenerator<Value[][]>;
  close(): Promise<void>;
}
export class PreparedStatement {
  private constructor();
  execute(parameters?: Parameters): Promise<Result>;
  close(): Promise<void>;
}
export class Connection {
  private constructor();
  prepare(sql: string): Promise<PreparedStatement>;
  run(sql: string, parameters?: Parameters): Promise<Result>;
  runAndReadAll(sql: string, parameters?: Parameters): Promise<Result>;
  begin(): Promise<void>;
  commit(): Promise<void>;
  rollback(): Promise<void>;
  transaction<T>(fn: (connection: Connection) => Promise<T>): Promise<T>;
  close(): Promise<void>;
}
export class Database {
  private constructor();
  static create(path?: string, config?: Config): Promise<Database>;
  connect(): Promise<Connection>;
  close(): Promise<void>;
}
export function connect(path?: string, config?: Config): Promise<Connection>;
