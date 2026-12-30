"""Isolated Teal probe and typed comparisons for SQLLogicTest."""
from collections import Counter
from dataclasses import dataclass
from datetime import date, datetime, timedelta, timezone
from decimal import Decimal
import math
import re
import subprocess

from reference import Answer
import slt

MODES = ("prune", "full", "spill")
# Never record these as known limitations, even with an updated baseline.
BLOCKING = {"wrong_result", "crash", "timeout", "mode_mismatch", "probe_error"}


@dataclass(frozen=True)
class Verdict:
    status: str
    detail: str = ""
    reason: str = ""

    def signature(self):
        return self.status + ("/" + self.reason if self.reason else "")


def decode(token, kind):
    if token == "NULL":
        return None
    if kind == "VARCHAR":
        if not token.startswith("x"):
            raise ValueError("bad text")
        return bytes.fromhex(token[1:]).decode("utf-8")
    if kind == "BOOLEAN":
        return {"0": False, "1": True}[token]
    if kind in ("SMALLINT", "INTEGER", "BIGINT", "HUGEINT"):
        return int(token)
    if kind in ("FLOAT", "DOUBLE"):
        return float(token)
    if kind == "DATE":
        return date(1970, 1, 1) + timedelta(days=int(token))
    if kind == "TIMESTAMP WITH TIME ZONE":
        return datetime(1970, 1, 1, tzinfo=timezone.utc) + timedelta(microseconds=int(token))
    if kind == "TIME":
        return (datetime(1970, 1, 1) + timedelta(microseconds=int(token))).time()
    if kind == "TIMESTAMP_NS":
        micros, nanos = divmod(int(token), 1000)
        if nanos:
            raise ValueError("nanoseconds exceed reference datetime precision")
        return datetime(1970, 1, 1) + timedelta(microseconds=micros)
    if kind == "TIMESTAMP":
        return datetime(1970, 1, 1) + timedelta(microseconds=int(token))
    match = re.fullmatch(r"DECIMAL\(\d+,(\d+)\)", kind)
    if not match:
        raise ValueError(f"unknown type {kind}")
    return Decimal(token).scaleb(-int(match[1]))


def parse_output(data):
    header, *body = data.decode("ascii").splitlines()
    types = tuple("VARCHAR" if t == "text" else t.upper() for t in header.split("\t"))
    if any(not re.fullmatch(r"\"NULL\"|TIME|TIMESTAMP_NS|SMALLINT|INTEGER|BIGINT|HUGEINT|FLOAT|DOUBLE|BOOLEAN|VARCHAR|DATE|TIMESTAMP|TIMESTAMP WITH TIME ZONE|DECIMAL\(\d+,\d+\)", t)
           for t in types):
        raise ValueError("invalid probe schema")
    rows = []
    for row in body:
        parts = row.split("\t")
        if len(parts) != len(types):
            raise ValueError("invalid probe row width")
        rows.append(tuple(decode(value, t) for value, t in zip(parts, types)))
    return Answer(types, tuple(rows))


def probe(exe, mode, sql, args, timeout=10):
    try:
        proc = subprocess.run([exe, mode, sql, *args], capture_output=True, timeout=timeout)
    except subprocess.TimeoutExpired:
        return Verdict("timeout", f"exceeded {timeout}s")
    error = proc.stderr.decode("utf-8", errors="replace").strip()
    if proc.returncode < 0:
        return Verdict("crash", f"signal {-proc.returncode} {error[:180]}")
    if proc.returncode == 1 and not proc.stdout:
        parts = error.split("\t", 3)
        if len(parts) == 4 and parts[:2] == ["compile", "input"]:
            return Answer(category="input", message=f"compile at byte {parts[2]} {parts[3]}")
        if len(parts) == 4 and parts[0] in ("compile", "execute") and parts[1] in (
            "parser", "binder", "range", "division", "parameters", "resource", "conversion", "catalog", "invalid_input"
        ):
            kind = "invalid_input" if parts[1] == "division" else parts[1]
            return Answer(category=kind, message=f"{parts[3]} ({parts[0]}, byte {parts[2]})")
    if proc.returncode or error:
        return Verdict("probe_error", f"exit {proc.returncode} {error[:200]}")
    try:
        return parse_output(proc.stdout)
    except (ValueError, KeyError, OverflowError) as exc:
        return Verdict("probe_error", f"invalid probe output {exc}")


def comparable(value):
    # Python treats True and 1 as equal. Keep booleans in their own domain.
    if isinstance(value, bool):
        return ("bool", value)
    return value


def multiset(rows, flatten=False):
    if flatten:
        return Counter(comparable(v) for row in rows for v in row)
    return Counter(tuple(comparable(v) for v in row) for row in rows)


def equal_value(a, b):
    if isinstance(a, float) and isinstance(b, float):
        return math.isclose(a, b, rel_tol=1e-12, abs_tol=1e-12)
    return comparable(a) == comparable(b)


def same_error(record, ref, got):
    if ref.category != got.category:
        return False
    if record.expected:
        return slt.pattern_matches(record.expected, got.message)
    # Accept the identical primary diagnostic, excluding only location details.
    # The reference's optional source excerpt starts on the next line.
    primary = ref.message.partition("\n")[0]
    if " Error: " in primary and primary == re.sub(r" \((?:compile|execute), byte \d+\)$", "", got.message):
        return True
    # With no upstream message assertion a broad error class alone can
    # accept unrelated failures. Recognize only reasons we can substantiate.
    if ref.category == "conversion":
        reasons = ("invalid timestamp field format", "invalid date field format", "Could not convert string")
        return any(reason in ref.message and reason in got.message for reason in reasons)
    if ref.category == "binder":
        if "aggregate function calls cannot be nested" in ref.message:
            return "aggregate function calls cannot be nested" in got.message
        if "No function matches" in ref.message:
            if "invalid operand or parameter type" in got.message:
                return True
            call = re.search(r"'(?:avg|min|max|sum|count)\(([^)]*)\)'", ref.message, re.I)
            return bool(call and ((not call[1] and "aggregate requires an argument" in got.message)
                                  or ("," in call[1] and "aggregate takes one argument" in got.message)))
        if "must appear in the GROUP BY" in ref.message:
            return "grouping or sort keys" in got.message
    return False


def compare(record, ref, got):
    if isinstance(got, Verdict):
        return got
    if ref.category:
        if not got.category:
            return Verdict("unexpected_success", ref.message, ref.category)
        if not same_error(record, ref, got):
            return Verdict("error_mismatch", f"expected {ref.message[:150]}, received {got.message}",
                           f"{ref.category}-{got.category}")
        return Verdict("error_match", got.message, got.category)
    if got.category:
        status = "unsupported" if got.category in ("parser", "binder", "parameters", "input", "catalog") else "execution_error"
        return Verdict(status, got.message, got.category)
    if len(got.types) != len(ref.types) or len(got.rows) != len(ref.rows):
        return Verdict("wrong_result", f"expected {len(ref.rows)}x{len(ref.types)}, "
                       f"received {len(got.rows)}x{len(got.types)}")
    if record.sort != "nosort":
        flat = record.sort == "valuesort"
        if multiset(got.rows, flat) != multiset(ref.rows, flat):
            return Verdict("wrong_result", f"{record.sort} multiset differs")
    else:
        for i, (expected, actual) in enumerate(zip(ref.rows, got.rows)):
            for j, (want, value) in enumerate(zip(expected, actual)):
                if not equal_value(want, value):
                    if multiset(ref.rows) == multiset(got.rows):
                        return Verdict("order_difference", f"same rows, different order at row {i + 1}")
                    return Verdict("wrong_result", f"row {i + 1}, column {j + 1} "
                                   f"expected {want!r}, received {value!r}"[:240])
    if got.types != ref.types:
        return Verdict("type_difference", f"expected {ref.types}, received {got.types}", ",".join(got.types))
    return Verdict("match")


def judge(record, ref, modes):
    """A common unsupported status cannot hide different results across scans."""
    for result in modes.values():
        if isinstance(result, Verdict) and result.status in BLOCKING:
            return result
    first = modes[MODES[0]]
    for mode in MODES[1:]:
        other = modes[mode]
        if first != other and (first.category or other.category or
                               compare(record, first, other).status != "match"):
            return Verdict("mode_mismatch", f"{MODES[0]} and {mode} disagree")
    return compare(record, ref, first)
