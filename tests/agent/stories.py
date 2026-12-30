"""Small independent fixtures for the read-only stories. DuckDB is only a test oracle."""
from pathlib import Path
import sys
from tempfile import TemporaryDirectory

REFUNDS = """SELECT reason,
  COUNT(*) FILTER (WHERE refunded >= DATE '2026-03-01') AS march,
  COUNT(*) FILTER (WHERE refunded < DATE '2026-03-01') AS february
  FROM refunds WHERE refunded >= DATE '2026-02-01' AND refunded < DATE '2026-04-01'
  GROUP BY reason ORDER BY march DESC"""
BAD = "SELECT store_id, date_format(placed, '%Y-%m') AS month, SUM(price) FROM orders GROUP BY ALL"
FIXED = "SELECT store, strftime(placed, '%Y-%m') AS month, SUM(price) FROM orders GROUP BY ALL ORDER BY 1,2"
EMPTY = "SELECT COUNT(*) FROM orders WHERE status = 'Refunded'"
FANOUT = "SELECT SUM(o.price) FROM orders o JOIN promotions p ON o.store = p.store"
CORRECT = FANOUT + " AND p.month = DATE '2026-03-01'"
EXPECTED = [(REFUNDS, [["damaged", "3", "1"], ["late", "1", "1"]]),
            (FIXED, [["1", "2026-02", "2.10"], ["1", "2026-03", "10.00"], ["2", "2026-03", "4.25"]]),
            (EMPTY, [["0"]]), (FANOUT, [["32.70"]]), (CORRECT, [["16.35"]])]


def fixtures(folder, reference=False):
    files = {
        "orders": "order_id,store,placed,price,status\n1,1,2026-02-03,2.10,paid\n"
                  "2,1,2026-03-01,10.00,refunded\n3,2,2026-03-02,4.25,void\n",
        "refunds": "order_id,refunded,reason\n1,2026-02-01,damaged\n2,2026-02-28,late\n"
                   "3,2026-03-01,damaged\n4,2026-03-02,damaged\n5,2026-03-04,damaged\n"
                   "6,2026-03-31,late\n7,2026-04-01,late\n",
        "promotions": "store,month\n1,2026-02-01\n1,2026-03-01\n2,2026-02-01\n2,2026-03-01\n",
        "stores": "store,city\n1,Oslo\n2,Antwerp\n",
    }
    for name, data in files.items():
        (folder / (name + ".csv")).write_text(data)
    if reference:
        import duckdb
        with duckdb.connect() as db:
            for name in files:
                db.execute(f"CREATE TABLE {name} AS SELECT * FROM read_csv(?)",
                           [str(folder / (name + ".csv"))])
            db.execute("ALTER TABLE orders ALTER price TYPE DECIMAL(12,2)")
            for sql, rows in EXPECTED:
                assert [[str(v) for v in r] for r in db.execute(sql).fetchall()] == rows, sql
            db.execute("COPY orders TO ? (FORMAT PARQUET, COMPRESSION UNCOMPRESSED)",
                       [str(folder / "orders.parquet")])
            (folder / "orders.csv").unlink()


if __name__ == "__main__":
    fixtures(Path(sys.argv[1]), True)
