"""Additional M1 checks for the CLI option parser, diagnostics and file validation."""
import subprocess
import sys
import tempfile
from pathlib import Path

from sql_contract import AGGS, QUERY, encode, reference


def main():
    exe = str(Path(sys.argv[1]).resolve(strict=True))
    checks = 0

    def run(args, *, answer=None, diagnostic=None):
        nonlocal checks
        proc = subprocess.run([exe, *args], capture_output=True, timeout=10)
        if diagnostic is None:
            ok = proc.returncode == 0 and proc.stdout == answer and not proc.stderr
        else:
            ok = proc.returncode > 0 and not proc.stdout and diagnostic in proc.stderr
        if not ok:
            raise SystemExit(f"CLI check failed for {args!r}, got {proc!r}")
        checks += 1
        return proc

    version = subprocess.check_output([exe, "--version"], timeout=10)
    help_text = subprocess.check_output([exe, "--help"], timeout=10)
    if not version.startswith(b"Auk ") or b"https://aukdb.com" not in help_text:
        raise AssertionError((version, help_text))
    checks += 2

    examples = Path(__file__).resolve().parents[1] / "examples"
    example = ["query", "--input", str(examples / "events.csv"),
               "--sql", (examples / "range.sql").read_text(encoding="ascii"),
               "--bind", "3", "--bind", "7"]
    for flags in ([], ["--no-prune"]):
        run(example + flags, answer=b"117\n")

    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / "events data.csv"
        source = ["--input", str(path)]
        sql = ["--sql", QUERY.format(AGGS[0])]
        binds = ["--bind", "-0002", "--bind", "0006"]
        query = ["query", *source, *sql, *binds]
        run(query, diagnostic=b"cannot open")
        path.write_bytes(b"event_id,amount\r\n-2,7\r\n3,\r\n,99\r\n6,100")
        run(["query", "--no-prune", *binds, *sql, *source], answer=b"7\n")
        # A buffered write can fail only when stdout is flushed. Exercise
        # both result formats with a read-only output descriptor.
        for hi in ("6", "-2"):
            with path.open("rb") as read_only:
                proc = subprocess.run([exe, *query[:-1], hi], stdout=read_only,
                                      stderr=subprocess.PIPE, timeout=10)
            if proc.returncode <= 0 or b"stdout" not in proc.stderr:
                raise SystemExit(f"CLI did not report an output failure: {proc!r}")
            checks += 1
        run(["query", *source], diagnostic=b"--sql")
        run(["query", *sql], diagnostic=b"--input")
        for extra in (source, sql, ["--no-prune"] * 2, ["--bind"], ["--invalid"], ["junk"]):
            run(query + extra, diagnostic=extra[0].encode())
        for number in ("", "+1", "--", " 1", "1 ", "1.0", "1e1", "１"):
            run(["query", *sql, *source, "--bind", number, "--bind", "2"], diagnostic=b"--bind 1")
        run(["query", *source, "--sql", sql[1] + ";X", *binds], diagnostic=b"byte ")
        run(["query", *source, "--sql", sql[1].replace("events", "e"), *binds],
            diagnostic=b"binding error")
        directory = run(["query", "--input", tmp, *sql, *binds], diagnostic=b"input error")
        if b" row " in directory.stderr:
            raise SystemExit(f"Unexpected CSV row for directory read error: {directory.stderr!r}")

        # Cross a full block and a bitmap boundary. Corrupt only a trailing
        # nonmatching row to check validation independently of pruning.
        rows = [(i, i % 31 - 10 if i % 7 else None) for i in range(16384)]
        rows += [(None, 5), (16384, -3), (16385, None), (16384, 2), (29000, 8)]
        path.write_bytes(encode(rows).rstrip("\n").encode())
        lo, hi = 16382, 16386
        for agg, answer in zip(AGGS, reference(rows, lo, hi)):
            args = ["query", *source, "--sql", QUERY.format(agg), "--bind", str(lo), "--bind", str(hi)]
            for flags in ([], ["--no-prune"]):
                run(args + flags, answer=(answer + "\n").encode())
        with path.open("ab") as f:
            f.write(b"\n99999,1\0")
        for flags in ([], ["--no-prune"]):
            run(query + flags, diagnostic=f"row {len(rows) + 2} field 2".encode())
    print(f"Passed {checks} additional Auk CLI checks.")


if __name__ == "__main__":
    main()
