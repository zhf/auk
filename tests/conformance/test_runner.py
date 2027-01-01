"""Standard-library checks for the harness, including its failure paths."""
from datetime import date, datetime
from decimal import Decimal
import hashlib
import json
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest.mock import patch

from compare import BLOCKING, MODES, Verdict, compare, judge, parse_output, probe
from reference import Answer, csv_value, fixture_type
from runner import differences, expand, inventory, unsupported_context
import slt


class CorpusTest(unittest.TestCase):
    def test_storage_inventory(self):
        files = slt.sources(slt.ROOT.parent / "duckfile")
        counts = {}
        for name, text in files.items():
            records = slt.parse(text, storage=True)
            self.assertEqual(len(records), len({r.key for r in records}), name)
            for r in records:
                counts[r.kind] = counts.get(r.kind, 0) + 1
                if r.kind == "query":
                    slt.expected_rows(r)
                if r.kind == "read":
                    self.assertTrue(r.label, name)
        self.assertEqual(len(files), 56)
        self.assertEqual(counts, {"setup": 401, "query": 230, "load": 55, "restart": 42,
                                  "require": 17, "read": 16, "error": 2})

    def test_complete_inventory(self):
        files = slt.sources()
        baseline = json.loads((slt.ROOT / "baseline.json").read_text())
        cases = {}
        setup = 0
        for path, text in files.items():
            for record in slt.parse(text):
                if record.kind == "setup":
                    setup += 1
                    continue
                if record.kind == "query":
                    slt.expected_rows(record)
                key = f"{path}:{record.key}"
                self.assertNotIn(key, cases)
                cases[key] = record.sql
        self.assertEqual((len(files), setup, len(cases)), (87, 296, 928))
        self.assertEqual(set(cases), set(expand(baseline)))
        self.assertFalse(differences(baseline, baseline))
        profile = json.loads((slt.ROOT / "duckdb-baseline.json").read_text())
        self.assertEqual(set(cases), set(expand(profile)))
        self.assertFalse(differences(profile, profile))

    def test_pin_and_unlisted_files(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            sql = root / "duckdb/test/sql"
            sql.mkdir(parents=True)
            digest = hashlib.sha256(b"data").hexdigest()
            (root / "sources.sha256").write_text(
                f"{digest}  LICENSE\n{digest}  test/sql/query.test\n")
            (root / "duckdb/LICENSE").write_text("data")
            test = sql / "query.test"
            test.write_text("data")
            self.assertEqual(slt.sources(root), {"test/sql/query.test": "data"})
            test.write_text("changed")
            with self.assertRaisesRegex(ValueError, "checksum"):
                slt.sources(root)
            test.write_text("data")
            (sql / "extra.test").write_text("data")
            with self.assertRaisesRegex(ValueError, "inventory"):
                slt.sources(root)

    def test_optimizer_inventory_and_regressions(self):
        files = slt.sources()
        profile = json.loads((slt.ROOT / "duckdb-baseline.json").read_text())
        self.assertEqual(sum(name.startswith("test/optimizer/") for name in files), 4)
        joins = profile["test/optimizer/statistics/statistics_join_arbitrary_condition.test"]
        self.assertEqual(set(joins), {"match"})
        self.assertEqual(len(joins["match"].split()), 28)
        groups = profile["test/sql/subquery/scalar/test_grouped_correlated_subquery.test"]
        self.assertIn("156", groups["match"].split())

    def test_read_and_setup_have_separate_roles(self):
        records = slt.parse("# header\nstatement ok\nCREATE TABLE t (x INTEGER)\n\n"
                            "statement ok\nSELECT x\n  FROM t;\n\nquery I\nSELECT x FROM t\n----\n")
        self.assertEqual([r.kind for r in records], ["setup", "read", "query"])
        self.assertEqual(records[1].sql, "SELECT x\n  FROM t;")
        self.assertEqual(slt.expected_rows(records[2]), [])

    def test_expansion_preserves_source_locations(self):
        records = slt.parse("foreach k a b\n\nquery I\nSELECT {k} FROM t\n----\n{k}\n\nendloop")
        self.assertEqual([(r.key, r.sql, r.expected) for r in records],
                         [("3.1", "SELECT a FROM t", "a"), ("3.2", "SELECT b FROM t", "b")])

    def test_unsupported_directives_fail_closed(self):
        for bad in ("restart\n", "query I ignored\nSELECT 1\n----\n1", "require httpfs\n",
                    "query I\nSELECT 1", "endloop", "foreach x a b", "statement ok\nLOAD abc"):
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                slt.parse(bad)

    def test_script_formats_and_reference_disagreement(self):
        for text in ("1\t2.0000\nNULL\t(empty)", "1\n2.0000\nNULL\n(empty)"):
            record = slt.Record(1, "query", "sql", text, 2)
            slt.check_expected(record, ("a", "b"), [(True, 2), (None, "")])
            with self.assertRaisesRegex(ValueError, "reference row"):
                slt.check_expected(record, ("a", "b"), [(True, 3), (None, "")])
        with self.assertRaisesRegex(ValueError, "width"):
            slt.expected_rows(slt.Record(1, "query", "sql", "a\nb\nc", 2))
        self.assertTrue(slt.pattern_matches("<REGEX>:first.*last", "first\nlast"))
        self.assertFalse(slt.pattern_matches("<!REGEX>:.*bad.*", "bad text"))

    def test_fixture_rules(self):
        self.assertEqual([csv_value(v) for v in (None, "", "NULL", 'a,"\nb')],
                         ["", '""', '"NULL"', '"a,""\nb"'])
        self.assertEqual(fixture_type("INTEGER"), "bigint")
        self.assertEqual(fixture_type("DECIMAL(12,2)"), "decimal(12,2)")
        self.assertIsNone(fixture_type("DECIMAL(38,2)"))
        self.assertIsNone(fixture_type("INTERVAL"))
        for sql in ("SELECT random()", "PRAGMA check", "EXECUTE p"):
            self.assertTrue(unsupported_context(slt.Record(1, "query", sql)))


class ComparisonTest(unittest.TestCase):
    record = slt.Record(1, "query", "SELECT i FROM t")
    one = Answer(("BIGINT",), ((1,),))
    two = Answer(("BIGINT",), ((2,),))

    def test_typed_wire_format(self):
        got = parse_output(b"text\ttext\ttext\ttext\tdecimal(5,2)\tdate\ttimestamp\tboolean\n"
                           b"x\tNULL\tx4e554c4c\txe78cab\t-110\t0\t-1\t1\n")
        self.assertEqual(got.rows[0], ("", None, "NULL", "猫", Decimal("-1.10"),
                                       date(1970, 1, 1), datetime(1969, 12, 31, 23, 59, 59, 999999), True))
        for bad in (b"", b"unknown\n", b"text\nbad\n", b"text\nx\tNULL\n"):
            with self.assertRaises(ValueError):
                parse_output(bad)

    def test_diagnostic_source_offsets(self):
        error = slt.Record(1, "error", "SELECT a")
        ref = Answer(category="binder", message='Binder Error: bad name "a"\nLINE 1: SELECT a')
        for message, expected in [('Binder Error: bad name "a"', "error_match"),
                                  ('Binder Error: bad name "b"', "error_mismatch"),
                                  ('Binder Error: bad name', "error_mismatch")]:
            got = Answer(category="binder", message=message+" (compile, byte 7)")
            self.assertEqual(compare(error, ref, got).status, expected)

    def test_integer_widths_and_diagnostics(self):
        self.assertEqual(fixture_type("INTEGER","duckdb"),"integer")
        self.assertEqual(fixture_type("HUGEINT","duckdb"),"hugeint")
        wide = parse_output(b"integer\thugeint\n-2147483648\t9223372036854775808\n")
        self.assertEqual(wide.types,("INTEGER","HUGEINT"))
        self.assertEqual(wide.rows,((-2147483648,2**63),))
        failure = slt.Record(1, "error", "SELECT AVG(AVG(1))")
        reason = "aggregate function calls cannot be nested"
        expected = Answer(category="binder", message=reason)
        for wrong in ("unknown column", "invalid operand or parameter type", "aggregate takes one argument"):
            self.assertEqual(compare(failure,expected,Answer(category="binder",message=wrong)).status,
                             "error_mismatch")
        self.assertEqual(compare(failure,expected,expected).status,"error_match")

    def test_values_types_and_nulls(self):
        for other, status in [
            (self.one, "match"), (self.two, "wrong_result"),
            (Answer(("INTEGER",), ((1,),)), "type_difference"),
            (Answer(("BOOLEAN",), ((True,),)), "wrong_result"),
            (Answer(("BIGINT",), ((None,),)), "wrong_result"),
            (Answer(("BIGINT",), ()), "wrong_result"),
            (Answer(("BIGINT", "BIGINT"), ((1, 1),)), "wrong_result"),
            (Answer(category="parser"), "unsupported"),
            (Answer(category="division"), "execution_error"),
        ]:
            self.assertEqual(compare(self.record, self.one, other).status, status)
        a = Answer(("BIGINT",), ((2**62,),))
        b = Answer(("BIGINT",), ((2**62+1,),))
        self.assertEqual(compare(self.record, a, b).status, "wrong_result")

    def test_order_and_multiplicity(self):
        ref = Answer(("BIGINT",), ((1,), (1,), (2,)))
        reordered = Answer(ref.types, ((2,), (1,), (1,)))
        duplicate = Answer(ref.types, ((2,), (2,), (1,)))
        sorted_case = slt.Record(1, "query", "sql", sort="rowsort")
        self.assertEqual(compare(self.record, ref, reordered).status, "order_difference")
        self.assertEqual(compare(sorted_case, ref, reordered).status, "match")
        self.assertEqual(compare(sorted_case, ref, duplicate).status, "wrong_result")

    def test_negative_must_fail_for_the_right_reason(self):
        error = slt.Record(1, "error", "sql", "unknown field")
        ref = Answer(category="binder", message="unknown field")
        self.assertEqual(compare(error, ref, ref).status, "error_match")
        for got in (Answer(category="parser", message="unknown field"),
                    Answer(category="binder", message="wrong type")):
            self.assertEqual(compare(error, ref, got).status, "error_mismatch")
        self.assertEqual(compare(error, ref, self.one).status, "unexpected_success")
        self.assertEqual(compare(slt.Record(1, "error", "sql"),
                                 Answer(category="binder", message="cannot nest aggregates"),
                                 Answer(category="binder", message="unknown column")).status,
                         "error_mismatch")

    def test_mode_mismatch_and_crash(self):
        modes = dict.fromkeys(MODES, self.one)
        modes["full"] = self.two
        self.assertEqual(judge(self.record, self.one, modes).status, "mode_mismatch")
        modes["spill"] = Verdict("crash")
        self.assertEqual(judge(self.record, self.one, modes).status, "crash")

    @patch("compare.subprocess.run")
    def test_process_failures(self, run):
        for code, stdout, stderr, expected in [
            (-11, b"", b"", "crash"),
            (1, b"", b"fixture\tbinder\t0\tfailure\n", "probe_error"),
            (1, b"partial", b"execute\trange\t0\tfailure\n", "probe_error"),
            (0, b"bad header", b"", "probe_error"),
            (2, b"", b"", "probe_error"),
        ]:
            run.return_value = subprocess.CompletedProcess([], code, stdout, stderr)
            self.assertEqual(probe("probe", "full", "sql", []).status, expected)
        run.side_effect = subprocess.TimeoutExpired("probe", 1)
        self.assertEqual(probe("probe", "full", "sql", []).status, "timeout")

    def test_case_level_gate(self):
        def group(*outcomes):
            return inventory([{"file": "file", "case": str(i), "signature": status}
                              for i, status in enumerate(outcomes)])
        baseline = group("match", "unsupported/parser")
        self.assertFalse(differences(baseline, baseline))
        self.assertEqual(len(differences(baseline, group("unsupported/parser", "match"))), 2)
        self.assertTrue(differences(baseline, group("match")))
        self.assertTrue(differences(baseline, group("match", "match")))
        for fatal in BLOCKING | {"order_difference/other"}:
            self.assertTrue(differences(group(fatal), group(fatal)))
        with self.assertRaises(ValueError):
            expand({"file": {"match": "2", "unsupported": "2"}})


if __name__ == "__main__":
    unittest.main()
