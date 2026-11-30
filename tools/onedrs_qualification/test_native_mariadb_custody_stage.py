"""Pure source regression cases; MariaDB transaction qualification is separate."""
import sqlite3
import unittest
from unittest.mock import patch

from native_custody_stage import REQUIRED, Refused
from native_mariadb_custody_stage import (
    assert_stage_name, canonical_sha, compare_target, ensure_empty, exact_layout,
    framed_cell, row_manifest, sqlite_layout, source_or_copy_manifest,
)


class ExactLogicalCustodyTest(unittest.TestCase):
    def test_types_are_not_silently_coerced(self):
        values = [None, 1, "1", b"1", 1.0, "", b""]
        self.assertEqual(len({framed_cell(x) for x in values}), len(values))
        with self.assertRaises(Refused):
            framed_cell(True)
        with self.assertRaises(Refused):
            framed_cell(float("nan"))

    def test_order_independent_but_duplicate_sensitive(self):
        source = [(1, "原始"), (2, None), (1, "原始")]
        self.assertEqual(row_manifest(source), row_manifest(reversed(source)))
        self.assertNotEqual(row_manifest(source), row_manifest(source[:2]))
        self.assertNotEqual(row_manifest(source), row_manifest([(1, "原始"), (2, ""), (1, "原始")]))

    def test_staging_name_and_schema_contract(self):
        self.assertEqual(assert_stage_name("onedrs_custody_stage_original"), "onedrs_custody_stage_original")
        for invalid in ("opennebula", "one", "onedrs_custody_stage_../x", "onedrs_custody_stage_a"):
            with self.assertRaises(Refused):
                assert_stage_name(invalid)
        exact_layout({"a": ["x", "y"]}, {"a": ["x", "y"]})
        with self.assertRaises(Refused):
            exact_layout({"a": ["x", "y"]}, {"a": ["y", "x"]})
        with self.assertRaises(Refused):
            exact_layout({"a": ["x"]}, {"a": ["x"], "b": ["x"]})

    def test_source_rows_preserve_original_text_and_null(self):
        db = sqlite3.connect(":memory:")
        try:
            for name in REQUIRED:
                db.execute(f'CREATE TABLE "{name}"(oid INTEGER PRIMARY KEY,body TEXT)')
            db.execute("INSERT INTO system_attributes VALUES(?,?)", (7, '{"nonce":"original"}'))
            layout = sqlite_layout(db)
            manifest = source_or_copy_manifest(db, None, layout, False)
            self.assertEqual(manifest["system_attributes"], row_manifest([(7, '{"nonce":"original"}')]))
            self.assertEqual(manifest["history"], row_manifest([]))
            self.assertEqual(canonical_sha(manifest), canonical_sha(dict(reversed(list(manifest.items())))))
            db.execute("CREATE VIEW foreign_view AS SELECT * FROM system_attributes")
            with self.assertRaises(Refused):
                sqlite_layout(db)
        finally:
            db.close()

    def test_nonempty_stage_and_mismatched_target_are_refused(self):
        with patch("native_mariadb_custody_stage.scalar", return_value=1):
            with self.assertRaises(Refused):
                ensure_empty(None, {"history": ["oid"]})
        expected = {"history": row_manifest([(1, "original")])}
        with patch("native_mariadb_custody_stage.target_manifest",
                   return_value=row_manifest([(1, "changed")])):
            with self.assertRaises(Refused):
                compare_target(None, None, {"history": ["oid", "body"]}, expected)

    def test_missing_native_tables_and_sequence_custody_refuse(self):
        db = sqlite3.connect(":memory:")
        try:
            with self.assertRaises(Refused):
                sqlite_layout(db)
            for name in REQUIRED:
                db.execute(f'CREATE TABLE "{name}"(oid INTEGER PRIMARY KEY,body TEXT)')
            db.execute("CREATE TABLE counter(oid INTEGER PRIMARY KEY AUTOINCREMENT)")
            db.execute("INSERT INTO counter DEFAULT VALUES")
            with self.assertRaises(Refused):
                sqlite_layout(db)
        finally:
            db.close()


if __name__ == "__main__":
    unittest.main()
