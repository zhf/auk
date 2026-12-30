"""C, Python and Node reopen the same Teal catalog in separate processes."""

from pathlib import Path
import subprocess
import sys
import tempfile

here = Path(__file__).resolve().parent
sys.path.insert(0, str(here.parent / "transactions"))
import runner

lib = runner.library(sys.argv[1])
with tempfile.TemporaryDirectory() as d:
    file = Path(d) / "interop.tdb"

    def run(sql):
        cases = [("c", runner.slt.Record(i, "ok", q)) for i, q in enumerate(sql)]
        results = runner.replay(lib, cases, str(file).encode(), False)
        assert all("error" not in r for r in results), results
        return results[-1]

    run(["CREATE TABLE ledger(i INTEGER, v DECIMAL(8,2))", "INSERT INTO ledger VALUES (1,1)"])
    subprocess.run(
        [
            sys.executable,
            "-I",
            "-c",
            "import tealdb,sys; c=tealdb.connect(sys.argv[1]); "
            "c.execute('INSERT INTO ledger VALUES (?,?)',[2,2]); c.close()",
            file,
        ],
        check=True,
    )
    subprocess.run(["node", "cross.js", file], check=True)
    assert run(["SELECT i,v FROM ledger"])["rows"] == [["1", "3.45"]]
print("C, Python and Node catalog roundtrip passed")
