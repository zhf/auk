"""Embedded Auk database. SQL runs in the bundled C engine."""

from __future__ import annotations
from collections.abc import Mapping
from contextlib import contextmanager
from datetime import date, datetime, time, timezone
from decimal import Decimal
from math import isfinite
from os import fspath
from threading import RLock
from . import _native

__all__ = [
    "Agent",
    "KeptResult",
    "ToolResult",
    "Database",
    "Connection",
    "Cursor",
    "PreparedStatement",
    "connect",
    "Error",
    "DataError",
    "ProgrammingError",
    "OperationalError",
    "TransactionError",
]


class Error(Exception):
    def __init__(self, code, message):
        super().__init__(message)
        self.code = code


class ProgrammingError(Error):
    pass


class DataError(Error):
    pass


class OperationalError(Error):
    pass


class TransactionError(OperationalError):
    pass


def _call(op, handle=None, text="", args=()):
    try:
        return _native.request(op, handle, text, args)
    except RuntimeError as exc:
        code, message = exc.args
        cls = (
            TransactionError
            if code == 10
            else DataError
            if code in (1, 2, 4, 6)
            else ProgrammingError
            if code in (13, 14, 22, 23, 24, 32)
            else OperationalError
        )
        raise cls(code, message) from None


def _encode(value):
    if value is None:
        return "n", ""
    if isinstance(value, bool):
        return "b", str(int(value))
    if isinstance(value, int):
        return "i", str(value)
    if isinstance(value, float):
        if not isfinite(value):
            raise DataError(2, "non-finite float")
        return "f", repr(value)
    if isinstance(value, str):
        return "s", value
    if isinstance(value, Decimal):
        if not value.is_finite() or value.adjusted() >= 38 or value.as_tuple().exponent < -38:
            raise DataError(2, "decimal outside supported range")
        return "d", format(value, "f")
    if isinstance(value, datetime):
        if value.utcoffset() is None:
            return "t", value.isoformat(" ")
        return "z", value.astimezone(timezone.utc).isoformat(" ")
    if isinstance(value, date):
        return "D", value.isoformat()
    raise TypeError(f"unsupported parameter type {type(value).__name__}")


def _args(params):
    if params is None:
        return ()
    if isinstance(params, Mapping):
        if any(not isinstance(k, str) or not k for k in params):
            raise TypeError("expected non-empty string keys")
        return tuple((name, *_encode(value)) for name, value in params.items())
    if isinstance(params, (str, bytes, bytearray)):
        raise TypeError("expected a sequence of parameters or a mapping")
    return tuple(("", *_encode(value)) for value in params)


def _stamp(value):
    # Python datetime cannot preserve nonzero sub-microsecond digits.
    if "." in value and len(value.partition(".")[2].partition("+")[0]) > 6:
        raise DataError(2, "timestamp exceeds Python datetime precision")
    try:
        return datetime.fromisoformat(
            value.removesuffix("+00") + ("+00:00" if value.endswith("+00") else "")
        )
    except ValueError as exc:
        raise DataError(2, "timestamp outside Python datetime range") from exc


def _converter(kind):
    if kind.startswith("DECIMAL"):
        return Decimal
    if kind.startswith("TIMESTAMP"):
        return _stamp
    return {"HUGEINT": int, "DATE": date.fromisoformat, "TIME": time.fromisoformat}.get(kind)


class _Resource:
    _handle = None

    def _require(self):
        if self._handle is None:
            raise OperationalError(21, f"{type(self).__name__} closed")
        return self._handle

    def close(self):
        with self._lock:
            if self._handle is not None:
                _call("close", self._handle)
                self._handle = None

    def __enter__(self):
        self._require()
        return self

    def __exit__(self, *_):
        self.close()


class Database(_Resource):
    """Multiple connections created here share one catalog."""

    def __init__(self, path=":memory:", *, config=None, read_only=False):
        self._lock = RLock()
        options = dict(config or {})
        if read_only:
            options["access_mode"] = "read_only"
        args = tuple((key, "s", str(value)) for key, value in options.items())
        self._handle = _call("open", text=fspath(path) if path is not None else ":memory:", args=args)

    def connect(self):
        with self._lock:
            return Connection(_call("connect", self._require()))


class Cursor:
    arraysize = 1
    rowcount = -1
    description = None
    _result = None
    _closed = False

    def __init__(self, connection):
        self._owner = connection
        self._lock = connection._lock

    @property
    def connection(self):
        return self._owner

    def _check(self):
        if self._closed:
            raise OperationalError(21, "cursor closed")
        return self.connection._require()

    def _reset(self):
        self._result = self.description = None
        self.rowcount = -1
        self._offset = 0

    def _receive(self, result):
        columns, self.rowcount = _native.describe(result)
        self.description = [(name, kind, None, None, None, None, None) for name, kind in columns]
        self._convert = [(j, f) for j, (_, kind) in enumerate(columns) if (f := _converter(kind))]
        self._result = result
        self._offset = 0
        return self

    def execute(self, sql, parameters=None):
        args = _args(parameters)
        with self._lock:
            self._reset()
            return self._receive(_call("query", self._check(), sql, args))

    def executemany(self, sql, parameters):
        with self._lock:
            self._reset()
            self._check()
            changed = 0
            with self.connection.prepare(sql) as statement:
                for values in parameters:
                    self._receive(_call("execute", statement._require(), args=_args(values)))
                    changed += max(0, self.rowcount)
            self.rowcount = changed
            return self

    def fetchmany(self, size=None):
        with self._lock:
            self._check()
            if self._result is None:
                raise ProgrammingError(32, "no current result")
            rows = _native.fetch(self._result, self._offset, self.arraysize if size is None else size)
            if self._convert:
                for i, row in enumerate(rows):
                    values = list(row)
                    for j, convert in self._convert:
                        if values[j] is not None:
                            values[j] = convert(values[j])
                    rows[i] = tuple(values)
            self._offset += len(rows)
            return rows

    def fetchone(self):
        rows = self.fetchmany(1)
        return rows[0] if rows else None

    def fetchall(self):
        with self._lock:
            result = []
            while rows := self.fetchmany(2048):
                result.extend(rows)
            return result

    def __iter__(self):
        return self

    def __next__(self):
        row = self.fetchone()
        if row is None:
            raise StopIteration
        return row

    def close(self):
        with self._lock:
            self._reset()
            self._closed = True

    def __enter__(self):
        self._check()
        return self

    def __exit__(self, *_):
        self.close()


class PreparedStatement(_Resource):
    def __init__(self, connection, sql):
        self._owner = connection
        self._lock = connection._lock
        self._handle = _call("prepare", connection._require(), sql)

    def execute(self, parameters=None):
        args = _args(parameters)
        with self._lock:
            cursor = self._owner.cursor()
            return cursor._receive(_call("execute", self._require(), args=args))


class Connection(Cursor, _Resource):
    def __init__(self, handle):
        self._handle = handle
        self._lock = RLock()

    @property
    def connection(self):
        return self

    def cursor(self):
        with self._lock:
            self._require()
            return Cursor(self)

    def prepare(self, sql):
        with self._lock:
            return PreparedStatement(self, sql)

    def close(self):
        with self._lock:
            Cursor.close(self)
            _Resource.close(self)

    def begin(self):
        return self.execute("BEGIN")

    def commit(self):
        return self.execute("COMMIT")

    def rollback(self):
        return self.execute("ROLLBACK")

    @contextmanager
    def transaction(self):
        with self._lock:
            self.begin()
            try:
                yield self
            except BaseException:
                if self._handle is not None:
                    try:
                        self.rollback()
                    except Error:
                        pass
                raise
            else:
                self.commit()


def connect(database=":memory:", *, read_only=False, config=None):
    with Database(database, read_only=read_only, config=config) as db:
        return db.connect()


class ToolResult(dict):
    """A bounded JSON response, including ordinary SQL and policy errors."""

    def tool_result(self):
        return self


class KeptResult:
    def __init__(self, agent, name, batch_rows):
        self._agent, self.name, self.batch_rows = agent, name, batch_rows

    def __arrow_c_stream__(self, requested_schema=None):
        if requested_schema is not None:
            raise NotImplementedError("result schema is fixed")
        return self._agent._request("stream", self.name, batch=self.batch_rows)

    def batches(self):
        """Open an independent Arrow reader. Requires PyArrow."""
        import pyarrow
        return pyarrow.RecordBatchReader.from_stream(self)

    def arrow(self):
        with self.batches() as reader:
            return reader.read_all()


class Agent:
    """Read-only SQL on host-granted files, with optional private retention."""

    def __init__(self, root=".", *, session=None, export_root=None, memory_bytes=None, output_bytes=None,
                 cell_bytes=None, preview_rows=None, work_units=None, time_ms=None, scratch_bytes=None,
                 session_bytes=None, export_bytes=None):
        policy = dict(root=fspath(root), session=None if session is None else fspath(session),
                      export_root=None if export_root is None else fspath(export_root),
                      memory_bytes=memory_bytes, output_bytes=output_bytes, cell_bytes=cell_bytes,
                      preview_rows=preview_rows, work_units=work_units, time_ms=time_ms,
                      scratch_bytes=scratch_bytes, session_bytes=session_bytes, export_bytes=export_bytes)
        self._policy = tuple((k, "s", str(v)) for k, v in policy.items() if v is not None)

    def _request(self, op, text="", *, types=None, schemas=None, **options):
        import json
        args = list(self._policy)
        args.extend(("assertion", "s", sql) for sql in options.pop("assertions", ()))
        for key, values in (("type", types), ("schema", schemas)):
            if values:
                args.extend((key, "s", f"{k}={v}") for k, v in values.items())
        args.extend((k, "s", str(v)) for k, v in options.items() if v is not None)
        response = _call("agent." + op, None, text, tuple(args))
        return response if op == "stream" else ToolResult(json.loads(response))

    def policy(self):
        return self._request("policy")

    def inspect(self, file="", *, offset=0, schemas=None):
        return self._request("inspect", file, offset=offset, schemas=schemas)

    def sql(self, query, *, keep_as=None, schemas=None, plan=False, no_prune=False):
        return self._request("sql", query, name=keep_as, schemas=schemas, plan=int(plan), no_prune=int(no_prune))

    run = sql

    def table(self, name, *, types, thousands=None, null_token=None):
        return self._request("table", name, types=types, thousands=thousands, null_token=null_token)

    def result(self, name, *, batch_rows=2048):
        return KeptResult(self, name, batch_rows)

    def export(self, name, destination):
        return self._request("export", name, destination=fspath(destination))

    def assert_sql(self, *queries):
        return self._request("assert", assertions=queries)

    def receipt(self, name, destination):
        return self._request("receipt", name, destination=fspath(destination))

    def verify(self, file):
        return self._request("verify", fspath(file))

    def forget(self, name):
        return self._request("forget", name)
