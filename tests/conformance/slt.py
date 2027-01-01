"""The SQLLogicTest records used by the pinned DuckDB corpus. No SQL rewriting."""
from dataclasses import dataclass
from decimal import Decimal, InvalidOperation
from datetime import datetime, time, timedelta
import hashlib
import math
from pathlib import Path
import re

ROOT = Path(__file__).resolve().parent
VERSION = "2.0.1"
COMMIT = "8d78114e90a53823803660bf821f6073ac87da8c"


def sources(root=ROOT):
    """Check the entire fixture inventory before executing any setup SQL."""
    manifest = (root / "sources.sha256").read_text(encoding="utf-8").splitlines()
    base = root / "duckdb"
    files = {}
    for entry in manifest:
        digest, name = entry.split("  ")
        if name in files or Path(name).as_posix() != name or ".." in Path(name).parts or not (
            name == "LICENSE" or re.fullmatch(r"test/(?:sql|optimizer)/[\w./-]+\.test", name)
        ):
            raise ValueError(f"invalid manifest entry {name}")
        raw = (base / name).read_bytes()
        if hashlib.sha256(raw).hexdigest() != digest:
            raise ValueError(f"source checksum mismatch for {name}")
        files[name] = raw.decode("utf-8")
    actual = {f.relative_to(base).as_posix() for f in base.rglob("*.test")}
    if not actual or set(files) != actual | {"LICENSE"}:
        raise ValueError("source inventory differs from manifest")
    del files["LICENSE"]
    return files


@dataclass(frozen=True)
class Record:
    line: int
    kind: str
    sql: str
    expected: str = ""
    columns: int = 0
    sort: str = "nosort"
    iteration: str = ""
    label: str = ""

    @property
    def key(self):
        return str(self.line) + self.iteration


def parse(text, *, storage=False):
    lines = text.splitlines()
    records = []
    loops = []
    i = 0
    while i < len(lines):
        line, header = i + 1, lines[i].strip()
        i += 1
        if not header or header.startswith("#"):
            continue
        # This runner performs only the ordinary execution path in DuckDB.
        if header == "require no_alternative_verify":
            continue
        if storage and (header == "restart" or header.startswith(("load ", "require "))):
            records.append(Record(line, header.split()[0], header))
            continue
        if storage and re.fullmatch(r"loop \w+ \d+ \d+", header):
            _, var, lo, hi = header.split()
            loops.append((len(records), var, map(str, range(int(lo), int(hi)))))
            continue
        if header.startswith("foreach "):
            fields = header.split()
            if (loops and not storage) or len(fields) < 3:
                raise ValueError(f"line {line} invalid foreach")
            loops.append((len(records), fields[1], fields[2:]))
            continue
        if header == "endloop":
            if not loops:
                raise ValueError(f"line {line} unmatched endloop")
            start, var, values = loops.pop()
            body, records = records[start:], records[:start]
            for j, value in enumerate(values, 1):
                for r in body:
                    records.append(Record(r.line, r.kind, r.sql.replace("{"+var+"}", value),
                                          r.expected.replace("{"+var+"}", value), r.columns,
                                          r.sort, f".{j}" + r.iteration, r.label))
            continue
        query = re.fullmatch(r"query\s+([IRT]+)(?:\s+(nosort|rowsort|valuesort))?", header)
        if storage and not query:
            query = re.fullmatch(r"query\s+([IRT]+)\s+(sort)\s+(\w+)", header)
        if not query and header not in ("statement ok", "statement error"):
            raise ValueError(f"line {line} unknown SQLLogicTest directive {header!r}")
        body = []
        while i < len(lines) and lines[i].strip() and not lines[i].startswith("#"):
            body.append(lines[i])
            i += 1
        if not body or body[0] == "----":
            raise ValueError(f"line {line} missing SQL")
        sep = body.index("----") if "----" in body else len(body)
        if query and sep == len(body):
            raise ValueError(f"line {line} missing query result separator")
        sql = "\n".join(body[:sep])
        expected = "\n".join(body[sep+1:])
        if query and query[2] == "sort":
            if expected:
                raise ValueError(f"line {line} unexpected result for labeled query")
            records.append(Record(line, "read", sql, columns=len(query[1]), sort="rowsort", label=query[3]))
        elif query:
            if storage:
                expected = re.sub(r"(?m)^null$", "NULL", expected)
            records.append(Record(line, "query", sql, expected, len(query[1]), query[2] or "nosort"))
        elif header == "statement error":
            records.append(Record(line, "error", sql, expected))
        elif storage and re.match(r"\s*(BEGIN|COMMIT|CHECKPOINT|TRUNCATE|UPDATE|DELETE|ALTER|ATTACH|USE|WITH)\b", sql, re.I):
            records.append(Record(line, "setup", sql))
        elif re.match(r"\s*(SELECT|WITH|EXPLAIN|EXECUTE|VALUES)\b", sql, re.I):
            # Success-only reads get a live typed oracle too.
            records.append(Record(line, "read", sql))
        elif re.match(r"\s*(CREATE|DROP|INSERT|SET|PRAGMA|PREPARE)\b", sql, re.I):
            records.append(Record(line, "setup", sql))
        else:
            raise ValueError(f"line {line} unsupported setup SQL")
    if loops:
        raise ValueError("unclosed foreach")
    return records


def expected_rows(record):
    lines = record.expected.splitlines()
    rows = [line.split("\t") for line in lines]
    if all(len(row) == record.columns for row in rows):
        return rows
    if all(len(row) == 1 for row in rows) and len(lines) % record.columns == 0:
        return [lines[i:i+record.columns] for i in range(0, len(lines), record.columns)]
    raise ValueError(f"line {record.line} invalid result width")


def pattern_matches(pattern, text):
    if pattern.startswith("<!REGEX>:"):
        return re.fullmatch(pattern[9:], text, flags=re.S) is None
    if pattern.startswith("<REGEX>:"):
        return re.fullmatch(pattern[8:], text, flags=re.S) is not None
    return pattern in text


def expected_value(token, value):
    """Validate the live oracle against the script's display convention."""
    if token.startswith(("<REGEX>:", "<!REGEX>:")):
        return pattern_matches(token, str(value))
    if value is None:
        return token == "NULL"
    if isinstance(value, bool):
        return token.lower() in (str(int(value)), str(value).lower())
    if isinstance(value, (int, float, Decimal)):
        try:
            if isinstance(value, float):
                return math.isclose(float(token), value, rel_tol=1e-6, abs_tol=1e-6)
            return Decimal(token) == value
        except (InvalidOperation, ValueError):
            return False
    if isinstance(value, (time, datetime)) and value.tzinfo:
        return str(value).removesuffix("+00:00") + "+00" == token
    if isinstance(value, timedelta):
        # DuckDB exposes an INTERVAL as days in Python, using 30 days per month.
        parts = re.fullmatch(r"(?:(\d+) years? )?(?:(\d+) months? )?(?:(\d+) days? )?"
                             r"(\d+):(\d+):(\d+)", token)
        if not parts:
            return False
        years, months, days, h, m, s = map(int, parts.groups("0"))
        return value == timedelta(days=(12*years + months)*30 + days, hours=h, minutes=m, seconds=s)
    if isinstance(value, list):
        return token == "[" + ", ".join(str(x) for x in value) + "]"
    if isinstance(value, str) and not value:
        return token == "(empty)"
    return str(value) == token


def check_expected(record, types, rows):
    if record.kind != "query":
        return
    expected = expected_rows(record)
    if len(types) != record.columns or len(expected) != len(rows):
        raise ValueError(f"reference shape differs from test at line {record.line}")
    if record.sort == "rowsort":
        expected.sort()
        rows = sorted(rows, key=lambda r: tuple("NULL" if x is None else str(x) for x in r))
    elif record.sort == "valuesort":
        expected = [sorted(x for row in expected for x in row)]
        rows = [sorted((x for row in rows for x in row), key=str)]
    for i, (want, got) in enumerate(zip(expected, rows)):
        for j, (token, value) in enumerate(zip(want, got)):
            if not expected_value(token, value):
                raise ValueError(f"reference row {i+1} column {j+1} expected {token!r}, got {value!r}")
