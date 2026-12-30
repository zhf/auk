"""A checked compile publishes nothing on failure. Watches distinguish rows from errors."""
from pathlib import Path
import subprocess
import sys
import tempfile


def exercise(cli, runtime, root):
    calls = 0

    def call(binary, args, code=0, contains=b""):
        nonlocal calls
        calls += 1
        p = subprocess.run([binary, *args], capture_output=True, timeout=10)
        assert p.returncode == code and contains in p.stderr, (args, p)
        return p.stdout

    data, plan, expected = (root / n for n in ["refunds.csv", "alert.plan", "expected.csv"])
    data.write_text('reason,refunded\nlate,2026-03-03\ndamaged,2026-02-01\ndamaged,2026-03-01\ndamaged,2026-03-02\n')
    sql = ("SELECT reason, COUNT(*) AS n FROM refunds WHERE refunded >= ? "
           "GROUP BY reason HAVING COUNT(*) > ? ORDER BY reason")
    table = ["--table", f"refunds={data}", "--schema", "refunds=text,date"]
    compile_plan = ["compile", *table, "--sql", sql, "--param", "since:date", "--param", "threshold:bigint",
                    "--output", plan]
    check = ["--example", "threshold=1", "--example", "since=2026-03-01", "--expect", expected]
    for value in ("damaged,3\n", "damaged,2\nextra\n", "damaged,2", ""):
        expected.write_text(value)
        call(cli, compile_plan + check, 1, b"EXAMPLE_MISMATCH")
        assert not plan.exists()
    expected.write_text("damaged,2\n")
    call(cli, compile_plan + check[2:], 1)
    call(cli, compile_plan + ["--example", "threshold=2"], 1)
    call(cli, compile_plan + ["--param", "since:bigint"], 1)
    assert not plan.exists()
    assert call(cli, compile_plan + check, 0, b"example matched") == b""
    contents = plan.read_bytes()
    assert sql.encode() not in contents and b"2026-03-01" not in contents
    call(cli, compile_plan + check, 1)
    assert contents == plan.read_bytes()
    run = ["run", *table, "--plan", plan]
    watch = ["--exit-code-if-rows"]
    yes = ["--bind", "threshold=1", "--bind", "since=2026-03-01"]
    no = ["--bind", "since=2026-03-01", "--bind", "threshold=2"]
    for binary in (cli, runtime):
        assert call(binary, run + yes) == b"damaged,2\n"
        assert call(binary, run + yes + watch, 3) == b"damaged,2\n"
        assert call(binary, run + yes + watch + ["--stats", "--no-prune"], 3, b"rows=1") == b"damaged,2\n"
        assert call(binary, run + no + watch) == b""
        assert call(binary, run + no + watch + ["--header"]) == b"reason,n\n"
        assert call(binary, run + yes + ["--expect", expected]) == b""
        call(binary, run + no + watch + ["--expect", expected], 1, b"EXAMPLE_MISMATCH")
        for value in ("since=2026-02-29", "oops=1", "threshold=0", "date:2026-03-01"):
            call(binary, run + yes[:2] + ["--bind", value] + watch, 1)
        call(binary, run + watch, 1)
    data.write_text("category,refunded\nlate,2026-03-01\n")
    for binary in (cli, runtime):
        call(binary, run + yes + watch, 1, b"PLAN_INCOMPATIBLE")
        call(binary, run + yes + watch, 1, b"refunds.reason")
    data.write_text("reason,refunded\nlate,not-a-date\n")
    call(runtime, run + yes + watch, 1)
    data.write_text('reason,refunded\n"la,te",2026-03-01\n"la,te",2026-03-02\n')
    assert call(runtime, run + yes + watch, 3) == b'"la,te",2\n'

    # Preserve the original positional format and typed bind syntax.
    plan = root / "positional.plan"
    expected.write_bytes(b'answer\n"line\n""quoted"""\n')
    text = 'line\n"quoted"'
    call(cli, ["compile", "--sql", "SELECT ? AS answer", "--param", "text", "--header",
               "--example", text, "--expect", expected, "--output", plan])
    assert call(runtime, ["run", "--plan", plan, "--header", "--bind", "text:"+text]) == expected.read_bytes()
    print(f"Checked examples and watch exit codes passed {calls} processes")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as d:
        exercise(*map(Path, sys.argv[1:]), Path(d))
