"""Replay pinned multi-connection scripts through the same C ABI in separate processes."""

import ctypes as c
import json
from pathlib import Path
import re
import random
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parent
sys.path.insert(0, str(ROOT.parent / "conformance"))
import slt


class Result(c.Structure):
    _fields_ = [(x, c.c_uint64) for x in ("cols", "rows", "changed")] + [
        (x, c.c_void_p) for x in ("columns", "error", "data")
    ]


class String(c.Structure):
    _fields_ = [("data", c.c_void_p), ("length", c.c_uint64)]


def library(path):
    if path == "reference":
        import duckdb
        import _duckdb

        version, commit = duckdb.sql("pragma version").fetchall()[0][:2]
        if version != "v" + slt.VERSION or not slt.COMMIT.startswith(commit):
            raise ValueError(f"wrong DuckDB version {version} {commit}")
        path = _duckdb.__file__
    lib = c.CDLL(path)
    p, i, s, n = c.c_void_p, c.c_int, c.c_char_p, c.c_uint64
    pp, r = c.POINTER(p), c.POINTER(Result)
    signatures = dict(
        open=(i, s, pp),
        close=(None, pp),
        connect=(i, p, pp),
        disconnect=(None, pp),
        query=(i, p, s, r),
        destroy_result=(None, r),
        result_error=(s, r),
        prepare=(i, p, s, pp),
        destroy_prepare=(None, pp),
        bind_int32=(i, p, n, c.c_int32),
        bind_parameter_index=(i, p, c.POINTER(n), s),
        execute_prepared=(i, p, r),
        result_error_type=(i, r),
        column_count=(n, r),
        row_count=(n, r),
        rows_changed=(n, r),
        column_type=(i, r, n),
        value_is_null=(c.c_bool, r, n, n),
        value_string=(String, r, n, n),
        free=(None, p),
        result_return_type=(i, Result),
    )
    for name, (ret, *args) in signatures.items():
        function = getattr(lib, "duckdb_" + name)
        function.restype, function.argtypes = ret, args
        setattr(lib, name, function)
    return lib


def execute(lib, conn, sql, params=None):
    res = Result()
    stmt = c.c_void_p()
    try:
        if params:
            if lib.prepare(conn, sql.encode(), stmt):
                raise AssertionError(f"prepare failed for {sql}")
            for name, value in params.items() if isinstance(params, dict) else enumerate(params, 1):
                if isinstance(name, str):
                    index = c.c_uint64()
                    if lib.bind_parameter_index(stmt, index, name.encode()):
                        raise AssertionError(f"unknown parameter {name}")
                    name = index.value
                if lib.bind_int32(stmt, name, value):
                    raise AssertionError(f"failed binding parameter {name}")
            error = lib.execute_prepared(stmt, res)
        else:
            error = lib.query(conn, sql.encode(), res)
        if error:
            return dict(error=lib.result_error_type(res), message=lib.result_error(res).decode())
        types = [lib.column_type(res, j) for j in range(lib.column_count(res))]
        rows = []
        for i in range(lib.row_count(res)):
            row = []
            for j in range(len(types)):
                if lib.value_is_null(res, j, i):
                    row.append(None)
                else:
                    value = lib.value_string(res, j, i)
                    if not value.data:
                        raise ValueError(f"missing value at {i},{j} in {sql}")
                    try:
                        row.append(c.string_at(value.data, value.length).decode())
                    finally:
                        lib.free(value.data)
            rows.append(row)
        return dict(
            types=types, rows=rows, changed=lib.rows_changed(res), kind=lib.result_return_type(res)
        )
    finally:
        lib.destroy_result(res)
        if stmt:
            lib.destroy_prepare(stmt)


def parse(text):
    lines = text.splitlines()
    i = 0
    while i < len(lines):
        line, head = i + 1, lines[i].strip()
        i += 1
        if not head or head.startswith("#"):
            continue
        if head.startswith("load {TEST_DIR}/") and line < 7:
            yield "", slt.Record(line, "load", head)
            continue
        match = re.fullmatch(r"(statement (?:ok|error)|query ([ITR]+))(?: (con\d+))?", head)
        if not match:
            raise ValueError(f"unsupported directive {head} at {line}")
        body = []
        while i < len(lines) and lines[i].strip():
            body.append(lines[i])
            i += 1
        sep = body.index("----") if "----" in body else len(body)
        kind = "query" if match[2] else head.split()[1]
        yield (
            match[3] or "default",
            slt.Record(
                line, kind, "\n".join(body[:sep]), "\n".join(body[sep + 1 :]), len(match[2] or "")
            ),
        )


def generated():
    """Independent row model. Every writer and observer read is checked by the oracle."""
    rng = random.Random(36017)
    rows = {}
    events = []

    def add(sql, name="con1", snapshot=None, changed=None):
        expected = ""
        if snapshot is not None:
            expected = "\n".join(
                f"{i}\t{v if v is not None else 'NULL'}" for i, v in sorted(snapshot.items())
            )
        elif changed is not None:
            expected = str(changed)
        cols = 2 if snapshot is not None else int(changed is not None)
        events.append(
            (name, slt.Record(len(events) + 1, "query" if cols else "ok", sql, expected, cols))
        )

    add("CREATE TABLE model(k INTEGER, v INTEGER)")
    for cycle in range(24):
        before = rows.copy()
        if cycle % 3:
            add("BEGIN")
        for step in range(8):
            i = cycle * 8 + step
            lo = rng.randrange(i + 1)
            hi = lo + rng.randrange(1, 15)
            selected = [k for k in rows if lo <= k < hi]
            where = f"WHERE k >= {lo} AND k < {hi}"
            op = rng.randrange(5)
            if op < 2:
                rows[i] = rng.choice([None, rng.randint(-100, 100)])
                literal = "NULL" if rows[i] is None else str(rows[i])
                add(f"INSERT INTO model VALUES ({i}, {literal})", changed=1)
            elif op == 2:
                for k in selected:
                    del rows[k]
                add("DELETE FROM model " + where, changed=len(selected))
            else:
                for k in selected:
                    rows[k] = (rows[k] or 0) + k if op == 3 else None
                expr = "coalesce(v, 0)+k" if op == 3 else "NULL"
                add(f"UPDATE model SET v={expr} {where}", changed=len(selected))
        read = "SELECT k,v FROM model ORDER BY k"
        add(read, snapshot=rows)
        add(read, "con2", before if cycle % 3 else rows)
        if cycle % 3:
            rollback = cycle % 3 == 1
            add("ROLLBACK" if rollback else "COMMIT")
            if rollback:
                rows = before
        add(read, "con2", rows)
    return events


def scripts():
    files = slt.sources(ROOT)
    files.update({f.name: f.read_text() for f in sorted(ROOT.glob("*.test"))})
    result = {name: list(parse(text)) for name, text in files.items()}
    result["seed-36017"] = generated()
    return result


def validate(rec, result):
    if (rec.kind == "error") != ("error" in result):
        raise AssertionError((rec, result))
    if rec.kind == "error":
        if not slt.pattern_matches(rec.expected, result["message"]):
            raise AssertionError((rec, result))
    elif rec.kind == "query":
        rows = [
            [
                int(v) if v is not None and t in (2, 3, 4, 5, 6, 7, 8, 9, 16) else v
                for v, t in zip(row, result["types"])
            ]
            for row in result["rows"]
        ]
        slt.check_expected(rec, result["types"], rows)


def replay(lib, cases, path, reference):
    db, conns, events = c.c_void_p(), {}, []
    if lib.open(path, db):
        raise RuntimeError(f"cannot open {path}")
    try:
        for name, rec in cases:
            if rec.kind == "load":
                continue
            if name not in conns:
                conns[name] = c.c_void_p()
                if lib.connect(db, conns[name]):
                    raise RuntimeError("connect failed")
            result = execute(lib, conns[name], rec.sql)
            if reference:
                validate(rec, result)
            events.append(result)
    finally:
        for conn in conns.values():
            lib.disconnect(conn)
        lib.close(db)
    return events


def clients(lib):
    db = c.c_void_p()
    conns = {name: c.c_void_p() for name in ("writer", "reader")}
    if lib.open(None, db):
        raise RuntimeError("could not open database")
    try:
        for handle in conns.values():
            if lib.connect(db, handle):
                raise RuntimeError("could not connect")
        events = []
        data = json.loads((ROOT.parent / "bindings/workload.json").read_text())
        for name, sql, *args in data:
            result = execute(lib, conns[name], sql, args[0] if args else None)
            if "error" in result:
                raise AssertionError((sql, result))
            if len(args) == 2:
                rows = [[None if v is None else str(v) for v in row] for row in args[1]]
                if rows != result["rows"]:
                    raise AssertionError((sql, rows, result))
            events.append(result)
        return events
    finally:
        for handle in conns.values():
            lib.disconnect(handle)
        lib.close(db)


def worker(provider):
    lib = library(provider)
    with tempfile.TemporaryDirectory() as d:
        out = {}
        for name, cases in scripts().items():
            path = None
            if cases[0][1].kind == "load":
                path = (d + "/catalog.tdb").encode()
            out[name] = replay(lib, cases, path, provider == "reference")
        out["binding-example"] = clients(lib)
        print(json.dumps(out))


def compare(want, got):
    # Human-readable diagnostics differ. The C error class must agree.
    return want["error"] == got.get("error") if "error" in want else want == got


def check_runner():
    rollback = dict(types=[4], rows=[["7"]], changed=0, kind=3)
    conflict = dict(error=10, message="write conflict")
    for a, b in [
        (rollback, dict(rollback, rows=[["9"]])),
        (conflict, rollback),
        (conflict, dict(error=14)),
        (rollback, dict(rollback, changed=1)),
        (rollback, dict(rollback, types=[5])),
    ]:
        if compare(a, b):
            raise AssertionError(f"undetected difference {a} {b}")


def main(provider):
    check_runner()

    def run(name):
        return json.loads(
            subprocess.check_output([sys.executable, "-B", __file__, "--worker", name], timeout=120)
        )

    ref, teal = run("reference"), run(provider)
    if ref["binding-example"] != teal["binding-example"]:
        raise AssertionError("binding-example result metadata differs")
    failures = 0
    passed = len(ref["binding-example"])
    for name, cases in scripts().items():
        cases = [rec for _, rec in cases if rec.kind != "load"]
        if len(ref[name]) != len(cases) or len(teal[name]) != len(cases):
            raise AssertionError(f"incomplete script {name}")
        for rec, want, got in zip(cases, ref[name], teal[name]):
            if not compare(want, got):
                failures += 1
                print(
                    f"{name}:{rec.line} {rec.sql}\n  DuckDB {str(want)[:240]}\n  Teal   {str(got)[:240]}"
                )
                break
            passed += 1
    print(f"{len(ref)} scripts, {passed} matched statements, {failures} failing scripts")
    return int(bool(failures))


if __name__ == "__main__":
    if sys.argv[1] == "--worker":
        worker(sys.argv[2])
    else:
        sys.exit(main(sys.argv[1]))
