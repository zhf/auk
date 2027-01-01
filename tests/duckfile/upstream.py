"""Replay pinned DuckDB storage tests and compare native Auk checkpoint reads."""
from collections import Counter
import hashlib
import json
from pathlib import Path
import re
import shutil
import sys
import tempfile
import checkpoints

ROOT = Path(__file__).resolve().parent
sys.path.insert(0, str(ROOT.parent / "conformance"))
import compare
import reference
import slt

# These four upstream SQL expressions use syntax outside Auk's profile.
# Check their expected answers in DuckDB and compare the complete typed
# input tables in Auk. Never classify a failed Auk query as a skip.
REFERENCE_ONLY = {
    ("bitpacking_bool_modes.test", 21),        # BOOL_OR and BOOLEAN to INT
    ("bitpacking_filter_pushdown.test", 52),   # ::INT64
    ("zero_width_lengths.test", 37),           # LENGTH
    ("roaring_bool_first_is_null.test", 36),   # FROM without SELECT
}


def verify_checkpoints():
    """Independently confirm the frozen expectations with the pinned engine."""
    import duckdb
    cases = checkpoints.sources()
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / "input.duckdb"
        for case in cases:
            path.write_bytes(checkpoints.unpack(case["file"]))
            try:
                with reference.connect(path, read_only=True, errors_as_json=True) as db:
                    for table, in db.execute("SHOW TABLES").fetchall():
                        name = '"' + table.replace('"', '""') + '"'
                        db.execute(f"SELECT * FROM {name}")
                        while db.fetchmany(2048):
                            pass
                    if case["expect"] == "ok" and db.execute("SELECT sum(a) IS NOT NULL FROM t").fetchone() != (True,):
                        raise ValueError("empty ALPRD dictionary produced a NULL sum")
            except duckdb.Error as exc:
                if case["expect"] != "corrupt" or json.loads(str(exc)).get("exception_type") != "Data Corruption":
                    raise ValueError(f"{case['file']} unexpected reference error {exc}") from exc
            else:
                if case["expect"] != "ok":
                    raise ValueError(f"{case['file']} unexpectedly readable by DuckDB")
    print(f"DuckDB {slt.VERSION} confirmed {len(cases)} upstream checkpoint expectations")


def compare_read(probe, snapshot, record, answer, *, exact=False):
    for mode in ("prune", "full"):
        result = compare.probe(probe, mode, record.sql, ["--duckdb", "--checkpoint", snapshot], timeout=30)
        verdict = compare.compare(record, answer, result)
        if verdict.status != "match":
            raise ValueError(f"{mode} {record.sql[:120]}: {verdict.status} {verdict.detail}")
        if exact and result.rows != answer.rows:
            raise ValueError(f"{mode} {record.sql} inexact physical values")


def scan_tables(db, probe, snapshot, counts):
    # Check every physical value, including for upstream tests whose only
    # assertions are about DuckDB's chosen compression or an aggregate.
    for table, in db.execute("SHOW TABLES").fetchall():
        name = '"' + table.replace('"', '""') + '"'
        size, = db.execute(f"SELECT count(*) FROM {name}").fetchone()
        for start in range(0, max(size, 1), reference.MAX_ROWS):
            sql = f"SELECT * FROM {name}"
            if size > reference.MAX_ROWS:
                # Let the last batch expose any extra rows, including
                # when the reference size is an exact multiple of the cap.
                limit = reference.MAX_ROWS + (size - start == reference.MAX_ROWS)
                sql += f" LIMIT {limit} OFFSET {start}"
            record = slt.Record(0, "read", sql)
            answer = reference.oracle(db, record)
            compare_read(probe, snapshot, record, answer, exact=True)
            counts["rows"] += len(answer.rows)
        counts["tables"] += 1


def database_settings(records):
    # Keep the scripts unmodified. For versions between the two supported
    # layouts, exercise the requested codecs in DuckDB's 2.0 storage layout.
    legacy = False
    for i, r in enumerate(records):
        if r.kind == "require":
            if r.sql == "require no_latest_storage":
                legacy = True
            elif r.sql not in ("require block_size 262144", "require vector_size 2048"):
                raise ValueError(f"unsupported requirement {r.sql}")
            continue
        if r.kind == "load":
            load = re.fullmatch(r"load \{TEST_DIR\}/[\w.]+"
                                r"(?: readwrite (v1\.0\.0|v1\.2\.0|v1\.3\.0|v1\.4\.2|v1\.5\.0))?", r.sql)
            if not load or (legacy and load[1] != "v1.0.0"):
                raise ValueError(f"unexpected load {r.sql}")
            return ("v1.0.0" if load[1] == "v1.0.0" else "v2.0.0"), 262144, records[i+1:]
        # Run the small FSST symbol-table test in a file-backed main database.
        if (r.sql == "ATTACH '{TEST_DIR}/fsst_small_symbol_table.db' AS db1 "
                     "(BLOCK_SIZE 16384, STORAGE_VERSION 'v1.0.0')" and records[i+1].sql == "USE db1"):
            return "v1.0.0", 16384, records[i+2:]
        break
    raise ValueError("expected a file database")


def replay(probe, directory, name, records):
    version, blocks, records = database_settings(records)
    counts = Counter()
    path = directory / "writer.db"
    snapshot = directory / "snapshot.duckdb"
    labels = {}
    digest = None

    def connect():
        db = reference.connect(path, storage_compatibility_version=version, default_block_size=str(blocks))
        db.execute("SELECT setseed(0.42)")
        if db.execute("SELECT block_size FROM pragma_database_size()").fetchone() != (blocks,):
            db.close()
            raise ValueError("unexpected database block size")
        return db

    def verify():
        if digest is not None and (hashlib.sha256(snapshot.read_bytes()).digest() != digest or
                                   list(directory.glob("snapshot.duckdb.*"))):
            raise ValueError("Auk modified the snapshot or created sidecar files")

    if not records:
        raise ValueError("empty storage script")
    db = connect()
    try:
        for r in records:
            if r.kind == "restart":
                verify()
                digest = None
                db.close()
                db = connect()
                continue
            if r.kind in ("setup", "error") or r.sql.upper().startswith("DELETE "):
                verify()
                digest = None
                reference.oracle(db, r)
                continue
            if r.kind not in ("query", "read"):
                raise ValueError(f"unexpected directive {r.sql}")
            if digest is None:
                # Keep the test's writer settings, but isolate Auk from
                # its advisory lock and any later changes to the database.
                db.execute("CHECKPOINT")
                shutil.copyfile(path, snapshot)
                digest = hashlib.sha256(snapshot.read_bytes()).digest()
                scan_tables(db, probe, snapshot, counts)
                counts["snapshots"] += 1
            answer = reference.oracle(db, r)
            if r.label:
                first = labels.setdefault(r.label, answer)
                if len(answer.types) != r.columns or compare.compare(r, first, answer).status != "match":
                    raise ValueError(f"upstream result label {r.label} differs")
            if "pragma_storage_info(" in r.sql.lower() or "duckdb_memory()" in r.sql.lower():
                counts["metadata"] += 1
            elif (name, r.line) in REFERENCE_ONLY:
                counts["reference_only"] += 1
            else:
                compare_read(probe, snapshot, r, answer)
                counts["queries"] += 1
        verify()
        if not counts["tables"]:
            raise ValueError("no table compared")
        return counts
    except Exception as exc:
        raise ValueError(f"line {r.key} {exc}") from exc
    finally:
        db.close()


def main(probe):
    scripts = slt.sources(ROOT)
    verify_checkpoints()
    counts = Counter()
    failures = []
    for name, script in scripts.items():
        try:
            with tempfile.TemporaryDirectory() as tmp:
                counts.update(replay(probe, Path(tmp), Path(name).name, slt.parse(script, storage=True)))
        except Exception as exc:
            failures.append(name)
            print(f"{name}: {exc}", file=sys.stderr, flush=True)
    if failures:
        raise SystemExit(f"{len(failures)} of {len(scripts)} upstream storage scripts failed")
    print(f"DuckDB {slt.VERSION} storage: {len(scripts)} scripts, {counts['snapshots']} snapshots, "
          f"{counts['queries']} upstream reads, {counts['tables']} table scans ({counts['rows']} rows) "
          f"in both pruning modes, {counts['metadata']} DuckDB metadata assertions, "
          f"{counts['reference_only']} reference-only SQL checks")


if __name__ == "__main__":
    main(sys.argv[1])
