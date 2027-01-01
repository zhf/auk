"""Pinned DuckDB is used only for test setup and independent reference answers."""
from dataclasses import dataclass
from pathlib import Path
import re
from itertools import chain

import slt

MAX_ROWS = 50_000
CSV_TYPES = {
    "TINYINT": "bigint", "SMALLINT": "bigint", "INTEGER": "bigint", "BIGINT": "bigint",
    "FLOAT": "float", "DOUBLE": "double", "BOOLEAN": "boolean", "VARCHAR": "text",
    "DATE": "date", "TIMESTAMP": "timestamp",
}
ERRORS = {
    "BinderException": "binder", "CatalogException": "catalog", "ConversionException": "conversion",
    "ParserException": "parser", "InvalidInputException": "invalid_input", "OutOfRangeException": "range",
}


@dataclass
class Answer:
    types: tuple = ()
    rows: tuple = ()
    category: str = ""
    message: str = ""


def connect(path=":memory:", *, read_only=False, **config):
    import duckdb
    if duckdb.__version__ != slt.VERSION:
        raise ValueError(f"expected DuckDB {slt.VERSION}, got {duckdb.__version__}")
    db = duckdb.connect(str(path), read_only=read_only, config={
        **config,
        "enable_external_access": False, "threads": 1, "memory_limit": "256MB",
    })
    try:
        version, commit, _ = db.execute("PRAGMA version").fetchone()
        if version != "v" + slt.VERSION or commit != slt.COMMIT[:10]:
            raise ValueError(f"unrecognized reference build {version} {commit}")
        db.execute("SET TimeZone='UTC'")
        return db
    except Exception:
        db.close()
        raise


def fetch(db):
    types = tuple(str(c[1]) for c in db.description)
    rows = tuple(db.fetchmany(MAX_ROWS + 1))
    if len(rows) > MAX_ROWS:
        raise ValueError("reference or fixture exceeded the row limit")
    return Answer(types, rows)


def oracle(db, record):
    import duckdb
    try:
        db.execute(record.sql)
        result = fetch(db)
    except duckdb.Error as exc:
        category = ERRORS.get(type(exc).__name__)
        if record.kind != "error" or not category or not slt.pattern_matches(record.expected, str(exc)):
            raise ValueError(f"unexpected reference error {exc}") from exc
        return Answer(category=category, message=str(exc).splitlines()[0])
    if record.kind == "error":
        raise ValueError("reference unexpectedly accepted an error case")
    slt.check_expected(record, result.types, result.rows)
    return result


def fixture_type(name, profile="native"):
    if profile == "duckdb" and name in ("INTEGER", "HUGEINT"):
        return name.lower()
    decimal = re.fullmatch(r"DECIMAL\((\d+),(\d+)\)", name)
    if decimal and int(decimal[1]) <= 18:
        return name.lower()
    return CSV_TYPES.get(name)


def csv_value(value):
    if value is None:
        return ""
    # Quoting every non-NULL value preserves "" even in a one-column table.
    return '"' + str(value).replace('"', '""') + '"'


def export_tables(db, directory, profile="native"):
    """Freeze table state between mutations. Never export a tested SELECT's result."""
    tables = {}
    views = {name for name, in db.execute(
        "SELECT view_name FROM duckdb_views() WHERE NOT internal"
    ).fetchall()}
    for index, (name,) in enumerate(db.execute("SHOW TABLES").fetchall()):
        if name in views:
            # Supplying the view as a table would test precomputed answers.
            tables[name.lower()] = {"name": name, "gap": "a DuckDB view"}
            continue
        quoted = name.replace('"', '""')
        db.execute(f'SELECT * FROM "{quoted}"')
        header = [col[0] for col in db.description]
        data = fetch(db)
        types = [fixture_type(t, profile) for t in data.types]
        meta = {"name": name, "rows": len(data.rows), "fields": header,
                "duckdb": data.types, "auk": types}
        tables[name.lower()] = meta
        if None in types:
            meta["gap"] = ", ".join(sorted({t for t in data.types if not fixture_type(t, profile)}))
            continue
        path = Path(directory) / f"table-{index}.csv"
        with path.open("w", encoding="utf-8", newline="") as dest:
            for row in chain([header], data.rows):
                dest.write(",".join(csv_value(v) for v in row) + "\n")
        meta["file"] = str(path)
    return tables


def bindings(db, tables, sql):
    """Parser-negative cases still need valid tables if Auk reaches binding."""
    import duckdb
    try:
        names = {name.lower() for name in db.get_table_names(sql)}
    except duckdb.Error:
        names = set(tables) if re.search(r"\bFROM\b", sql, re.I) else set()
    for name, meta in tables.items():
        # get_table_names resolves views to their base tables.
        if meta.get("gap") == "a DuckDB view" and re.search(r"\b"+re.escape(name)+r"\b", sql, re.I):
            names.add(name)
    args, fixtures, gaps = [], [], []
    for name, meta in tables.items():
        if name not in names:
            continue
        fixtures.append({k: v for k, v in meta.items() if k != "file"})
        if "gap" in meta:
            gaps.append(f"{name} uses {meta['gap']}")
        else:
            args.extend([meta["name"], ",".join(meta["auk"]), meta["file"]])
    return args, fixtures, "; ".join(gaps)
