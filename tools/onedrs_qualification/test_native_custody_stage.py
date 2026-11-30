"""Isolated source tests for the offline custody staging utility."""
import hashlib
import os
from pathlib import Path
import sqlite3
import tempfile
import unittest
from unittest.mock import patch
import uuid

from native_custody_stage import REQUIRED, Refused, stage


class CustodyStageTest(unittest.TestCase):
    def setUp(self):
        # The source utility refuses world-writable ancestors such as /tmp.
        self.tmp = tempfile.TemporaryDirectory(dir=Path.home())
        root = Path(self.tmp.name)
        self.source_dir = root / "onedrs-custody-stage-original"
        self.target_dir = root / "onedrs-custody-stage-fixture"
        self.source_dir.mkdir(mode=0o700)
        self.target_dir.mkdir(mode=0o700)
        self.source = self.source_dir / "snapshot.db"
        self.target = self.target_dir / "original.stage.sqlite"
        with sqlite3.connect(self.source) as db:
            for name in REQUIRED:
                if name in ("db_versioning", "local_db_versioning"):
                    db.execute(f"CREATE TABLE {name}(oid INTEGER PRIMARY KEY, version TEXT)")
                    db.execute(f"INSERT INTO {name} VALUES(1,'7.4.0')")
                elif name == "system_attributes":
                    db.execute("CREATE TABLE system_attributes(name TEXT PRIMARY KEY, body TEXT)")
                    db.execute("INSERT INTO system_attributes VALUES(?,?)",
                               ("ONE_DRS_MOVE_V1_7", "<ORIGINAL>unknown</ORIGINAL>"))
                else:
                    db.execute(f"CREATE TABLE {name}(oid INTEGER PRIMARY KEY, body TEXT)")
        db.close()
        self.source.chmod(0o600)
        self.original = self.source.read_bytes()
        self.pin = hashlib.sha256(self.original).hexdigest()

    def tearDown(self):
        self.tmp.cleanup()

    def test_exact_stage_and_restart_verify(self):
        receipt = stage(self.source, self.target, self.pin)
        self.assertEqual(receipt["status"], "EXACT_OFFLINE_COPY_VERIFIED")
        self.assertFalse(receipt["activation_authority"])
        self.assertFalse(receipt["schema_conversion"])
        self.assertEqual(self.target.read_bytes(), self.original)
        self.assertEqual(self.source.read_bytes(), self.original)
        self.assertNotEqual(self.source.stat().st_ino, self.target.stat().st_ino)
        self.assertEqual(stage(self.source, self.target, self.pin, True)["operation"], "verify")
        with self.assertRaises(Refused):
            stage(self.source, self.target, self.pin)
        self.assertEqual(self.target.read_bytes(), self.original)

    def test_wrong_pin_refuses_without_stage(self):
        with self.assertRaises(Refused):
            stage(self.source, self.target, "0" * 64)
        self.assertFalse(self.target.exists())

    def test_sidecar_refuses_even_with_matching_file_pin(self):
        Path(str(self.source) + "-wal").touch()
        with self.assertRaises(Refused):
            stage(self.source, self.target, self.pin)
        self.assertFalse(self.target.exists())

    def test_source_symlink_refuses(self):
        alias = self.source_dir / "alias.db"
        alias.symlink_to(self.source)
        with self.assertRaises((Refused, OSError)):
            stage(alias, self.target, self.pin)
        self.assertFalse(self.target.exists())

    def test_existing_target_is_not_overwritten(self):
        self.target.write_bytes(b"original target")
        self.target.chmod(0o600)
        with self.assertRaises(Refused):
            stage(self.source, self.target, self.pin)
        self.assertEqual(self.target.read_bytes(), b"original target")

    def test_existing_random_temp_is_never_removed(self):
        fixed = uuid.UUID("00000000-0000-0000-0000-000000000001")
        occupied = self.target_dir / (".onedrs-stage-" + fixed.hex)
        occupied.write_bytes(b"unrelated existing artifact")
        occupied.chmod(0o600)
        with patch("native_custody_stage.uuid.uuid4", return_value=fixed):
            with self.assertRaises(OSError):
                stage(self.source, self.target, self.pin)
        self.assertEqual(occupied.read_bytes(), b"unrelated existing artifact")
        self.assertFalse(self.target.exists())

    def test_changed_stage_refused_on_verify(self):
        stage(self.source, self.target, self.pin)
        with self.target.open("ab") as stream:
            stream.write(b"changed")
        with self.assertRaises(Refused):
            stage(self.source, self.target, self.pin, True)

    def test_missing_native_table_refuses(self):
        with sqlite3.connect(self.source) as db:
            db.execute("DROP TABLE history")
        db.close()
        pin = hashlib.sha256(self.source.read_bytes()).hexdigest()
        with self.assertRaises(Refused):
            stage(self.source, self.target, pin)
        self.assertFalse(self.target.exists())

    def test_stage_directory_must_be_separate(self):
        with self.assertRaises(Refused):
            stage(self.source, self.source_dir / "another.stage.sqlite", self.pin)

    def test_target_hardlink_is_not_a_distinct_stage(self):
        os.link(self.source, self.target)
        with self.assertRaises(Refused):
            stage(self.source, self.target, self.pin, True)


if __name__ == "__main__":
    unittest.main()
