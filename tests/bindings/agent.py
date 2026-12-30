"""One granted session, three processes, two language packages."""
from pathlib import Path
import subprocess
import sys
import tempfile

import aukdb

with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    data, store, exports = (root / name for name in ("inputs", "private", "exports"))
    for d in (data, store, exports):
        d.mkdir()
    (data / "sales.csv").write_text('id,price,day\n001,"1,200.05",23/03/2026\n002,N/A,2026-03-04\n'
                                   '003,17.09,31/02/2026\n')
    db = aukdb.Agent(data, session=store, export_root=exports, preview_rows=1)
    assert db.policy()["read_only"] and db.inspect()["tables"][0]["rows"] == 3
    assert db.run("SELECT unknown FROM sales").tool_result()["errors"][0]["code"] == "UNKNOWN_COLUMN"
    result = db.table("sales", types={"price": "decimal(12,2)", "day": "date(DD/MM/YYYY|YYYY-MM-DD)"},
                      thousands=",", null_token="N/A")
    assert result["accepted"] == 2 and result["rejected"] == 1
    assert db.sql("SELECT * FROM sales", keep_as="purchases")["truncated"]
    assert db.assert_sql("SELECT COUNT(*)=2 FROM purchases")["passed"]
    assert db.assert_sql("SELECT false")["errors"][0]["code"] == "ASSERT_FALSE"
    assert db.receipt("purchases", "sale.receipt")["assertions"] == 1
    subprocess.run(["node", "agent.js", data, store, exports], check=True)
    assert db.verify("numbers.receipt")["verified"]
    assert db.sql("SELECT COUNT(*) FROM numbers")["rows"] == [["512"]]
    assert db.export("numbers", "numbers.csv")["row_count"] == 512
    assert (exports / "numbers.csv").read_text().splitlines()[-1] == "511"
    if len(sys.argv) > 1:
        # Load the optional Arrow dependency only in the reference interpreter.
        consumer = """
import sys
sys.path.insert(0,sys.argv[1])
import aukdb
import pyarrow.parquet as pq
db=aukdb.Agent(sys.argv[2],session=sys.argv[3])
purchases=db.result("purchases",batch_rows=1)
assert purchases.arrow().equals(pq.read_table(sys.argv[4]))
with db.result("numbers",batch_rows=100).batches() as batches:
    assert [len(batch) for batch in batches]==[100,100,100,100,100,12]
"""
        subprocess.run([sys.argv[1], "-B", "-c", consumer, Path(aukdb.__file__).parent.parent,
                        data, store, exports / "purchases.parquet"], check=True)
    assert db.forget("purchases")["forgotten"] == "purchases"
print("Installed agent bindings passed shared session and Arrow checks")
