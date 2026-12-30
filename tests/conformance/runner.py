"""Run the pinned, reviewed DuckDB subset against Teal's public catalog API."""
import argparse
from collections import Counter, defaultdict
import json
from pathlib import Path
import re
import sys
from tempfile import TemporaryDirectory

from compare import BLOCKING, MODES, Verdict, compare, judge, probe
from reference import bindings, connect, export_tables, fetch, oracle
import slt


def unsupported_context(record):
    command = record.sql.split()[0].upper()
    if command in ("PRAGMA", "EXECUTE", "EXPLAIN", "INSERT"):
        return f"DuckDB-specific {command} context"
    if re.search(r"\b(?:random|nextval)\s*\(", record.sql, re.I):
        return "volatile or sequence-dependent input"
    return ""


def order_check(db, record, actual, verdict):
    # Keep the original verdict. A second reference run explains session
    # differences without changing the SQL or the upstream expectation.
    previous = db.execute("SELECT current_setting('default_null_order')").fetchone()[0]
    if previous == "NULLS_FIRST":
        try:
            db.execute("SET default_null_order='nulls_last'")
            db.execute(record.sql)
            if compare(record, fetch(db), actual).status in ("match", "type_difference"):
                return Verdict("order_difference", "matches only with DuckDB NULLS LAST", "nulls_first")
        finally:
            db.execute("SET default_null_order='nulls_first'")
    return Verdict("order_difference", verdict.detail, "other")


def profile_flags(db, profile):
    if profile == "native":
        return []
    order, constants, error, ieee, multiple_error = db.execute(
        "SELECT current_setting('default_null_order'), current_setting('order_by_non_integer_literal'), "
        "current_setting('error_on_division_by_zero'), current_setting('ieee_floating_point_ops'), "
        "current_setting('scalar_subquery_error_on_multiple_rows')"
    ).fetchone()
    flags = ["--duckdb"]
    if order == "NULLS_FIRST":
        flags.append("--nulls-first")
    if not multiple_error:
        flags.append("--scalar-first")
    if constants:
        flags.append("--constant-order")
    if not error and not ieee:
        flags.append("--null-on-zero")
    return flags


def run_file(path, text, exe, profile):
    results, setup, macros = [], [], []
    dirty = True
    tables = {}
    with connect() as db, TemporaryDirectory(prefix="teal-slt-") as directory:
        for record in slt.parse(text):
            try:
                answer = oracle(db, record)
            except Exception as exc:
                raise ValueError(f"{path}:{record.key} {exc}") from exc
            if record.kind == "setup":
                setup.append({"line": record.line, "sql": record.sql})
                if profile == "duckdb" and re.match(r"CREATE\s+MACRO\b", record.sql, re.I):
                    macros.extend(["--macro", record.sql])
                dirty = True
                continue
            gap = unsupported_context(record)
            if record.sql.split()[0].upper() == "INSERT":
                dirty = True  # A query can assert an affected row count.
            if dirty and not gap:
                tables = export_tables(db, directory, profile)
                dirty = False
            args, fixtures, reason = ([], [], gap) if gap else bindings(db, tables, record.sql)
            row = {"file": path, "case": record.key, "kind": record.kind, "sql": record.sql,
                   "sort": record.sort, "fixtures": fixtures, "reference_types": answer.types,
                   "reference_error": answer.category, "reference_rows": len(answer.rows),
                   "reference_message": answer.message}
            if reason:
                verdict = Verdict("fixture_gap", reason, "context" if gap else "type")
            else:
                row["settings"] = profile_flags(db, profile) + macros
                modes = {m: probe(exe, m, record.sql, row["settings"] + args) for m in MODES}
                verdict = judge(record, answer, modes)
                if verdict.status == "order_difference":
                    verdict = order_check(db, record, modes[MODES[0]], verdict)
                row["modes"] = {
                    name: ({"status": obj.status, "detail": obj.detail} if isinstance(obj, Verdict)
                           else {"types": obj.types, "rows": len(obj.rows), "error": obj.category,
                                 "message": obj.message})
                    for name, obj in modes.items()
                }
            row.update(status=verdict.status, detail=verdict.detail, signature=verdict.signature())
            results.append(row)
    return setup, results


def inventory(rows):
    groups = defaultdict(lambda: defaultdict(list))
    for row in rows:
        groups[row["file"]][row["signature"]].append(row["case"])
    return {name: {status: " ".join(lines) for status, lines in sorted(statuses.items())}
            for name, statuses in sorted(groups.items())}


def expand(groups):
    cases = {}
    for path, results in groups.items():
        for status, lines in results.items():
            for line in lines.split():
                key = f"{path}:{line}"
                if key in cases:
                    raise ValueError(f"duplicate case {key}")
                cases[key] = status
    return cases


def differences(expected, current):
    before, after = expand(expected), expand(current)
    changes = []
    for key in sorted(before.keys() | after.keys()):
        old, new = before.get(key), after.get(key)
        if old != new or new == "order_difference/other" or (new and new.split("/")[0] in BLOCKING):
            changes.append(f"{key} {old or 'new'} -> {new or 'missing'}")
    return changes


def markdown(rows, setup, changes, profile):
    topics = defaultdict(Counter)
    for row in rows:
        topic = row["file"].split("/")[2] if row["file"].startswith("test/sql/") else "optimizer"
        topics[topic][row["status"]] += 1
    total = Counter(row["status"] for row in rows)
    cols = ["match", "type_difference", "error_match", "unsupported", "execution_error",
            "order_difference", "error_mismatch", "unexpected_success", "fixture_gap", "wrong_result",
            "crash", "timeout", "mode_mismatch", "probe_error"]
    cols.extend(sorted(total.keys() - set(cols)))
    # Keep the table readable. Empty safety counters are shown in the text.
    cols = [k for k in cols if total[k] or k not in BLOCKING]
    lines = [
        f"# Teal catalog conformance ({profile})",
        "",
        f"[DuckDB {slt.VERSION}](https://github.com/duckdb/duckdb/tree/{slt.COMMIT}/test) "
        f"supplied {len(setup)} files with {len(rows)} checks and {sum(map(len, setup.values()))} "
        "reference setup statements. Each eligible SQL statement is evaluated unchanged in "
        f"{len(MODES)} execution modes. Counts below are per case.",
        "",
        "| Area | Cases | " + " | ".join(k.replace("_", " ") for k in cols) + " |",
        "| --- | ---: |" + " ---: |" * len(cols),
    ]
    for area, counts in [*sorted(topics.items()), ("Total", total)]:
        lines.append(f"| {area} | {sum(counts.values())} | " +
                     " | ".join(str(counts[k]) for k in cols) + " |")
    lines.extend(["", " · ".join(f"{k.replace('_', ' ')} {total[k]}" for k in sorted(BLOCKING)),
                  "", "A type difference means the values agreed. Error matches are separate "
                  "from successful results. Fixture gaps never count as passes.", "", "## Baseline", ""])
    lines.extend([f"- {v}" for v in changes] or ["No changes detected."])
    lines.extend(["", "## Differences by source line", ""])
    for row in rows:
        if row["status"] in ("match", "error_match"):
            continue
        path, case = row["file"], row["case"]
        href = f"https://github.com/duckdb/duckdb/blob/{slt.COMMIT}/{path}#L{case.split('.')[0]}"
        detail = row["detail"].replace("\n", " ").replace('`', "'")
        lines.append(f"- [{path}:{case}]({href}) {row['status']} " + '`' + detail + '`')
    return "\n".join(lines) + "\n"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--probe", required=True, type=Path)
    parser.add_argument("--out", required=True, type=Path)
    parser.add_argument("--profile", choices=("native", "duckdb"), default="native")
    opts = parser.parse_args()
    opts.out.mkdir(parents=True, exist_ok=True)
    # A failed checksum or reference query must never leave a stale green report.
    for filename in ("matrix.md", "results.json", "observed.json"):
        (opts.out / filename).unlink(missing_ok=True)
    exe = opts.probe.resolve(strict=True)
    sources = slt.sources()
    rows, setup = [], {}
    for path, text in sources.items():
        statements, checks = run_file(path, text, exe, opts.profile)
        setup[path] = statements
        rows.extend(checks)
    current = inventory(rows)
    baseline = slt.ROOT / ("baseline.json" if opts.profile == "native" else "duckdb-baseline.json")
    expected = json.loads(baseline.read_text(encoding="utf-8")) if baseline.exists() else {}
    changes = differences(expected, current)
    summary = Counter(r["status"] for r in rows)
    for status in BLOCKING:
        summary.setdefault(status, 0)
    report = {"profile": opts.profile, "version": slt.VERSION, "commit": slt.COMMIT, "modes": MODES, "setup": setup,
              "summary": summary, "cases": rows, "changes": changes}
    for name, data in (("results.json", report), ("observed.json", current)):
        (opts.out / name).write_text(json.dumps(data, indent=2, ensure_ascii=False)+"\n", encoding="utf-8")
    (opts.out / "matrix.md").write_text(markdown(rows, setup, changes, opts.profile), encoding="utf-8")
    print(f"{opts.profile} vs DuckDB {slt.VERSION} | {len(sources)} files | {len(rows)} cases | "
          f"{sum('modes' in row for row in rows) * len(MODES)} Teal executions")
    print(" ".join(f"{k}={v}" for k, v in sorted(report["summary"].items())))
    print(f"Details in {opts.out / 'matrix.md'} and {opts.out / 'results.json'}")
    if changes:
        print(f"{len(changes)} unreviewed changes or blocking results", file=sys.stderr)
        for line in changes[:20]:
            print(line, file=sys.stderr)
        return 1
    print("All cases match the reviewed baseline.")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (OSError, ValueError, ImportError) as e:
        sys.exit(f"conformance setup failed — {e}")
