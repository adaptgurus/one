"""Isolated real filesystem enrollment and receipt regressions.

No native RPC, production guest, mount, credentials or daemon is used.
"""
import importlib.machinery
import importlib.util
import os
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch
from copy import deepcopy

SOURCE = Path(__file__).resolve().parents[2] / "src/vmm_mad/remotes/kvm/onedrs-shared-security"
loader = importlib.machinery.SourceFileLoader("shared_security_fixture", str(SOURCE))
spec = importlib.util.spec_from_loader(loader.name, loader)
shared = importlib.util.module_from_spec(spec)
loader.exec_module(shared)


class StatePublicationTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        self.fd = os.open(self.root, os.O_RDONLY | os.O_DIRECTORY)
        self.name = "tpm2-00.permall"
        self.data = b"original stopped state fixture"
        self.target = self.root / self.name
        self.prepared = self.root / (".onedrs-enroll-" + shared.digest(self.data) + "-" + self.name)
        self.uid = os.geteuid()

    def tearDown(self):
        os.close(self.fd)
        self.tmp.cleanup()

    def write(self, path, data, mode=0o600):
        fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, mode)
        with os.fdopen(fd, "wb") as stream:
            stream.write(data)

    def publish(self):
        shared.publish_current_state(self.fd, self.name, self.data, self.uid)

    def pair(self, data):
        self.write(self.prepared, data)
        os.link(self.prepared, self.target)

    def test_new_publication_and_idempotent_retry(self):
        self.publish()
        inode = self.target.stat().st_ino
        self.publish()
        self.assertEqual(self.data, self.target.read_bytes())
        self.assertEqual(inode, self.target.stat().st_ino)
        self.assertEqual(1, self.target.stat().st_nlink)
        self.assertFalse(self.prepared.exists())

    def test_incomplete_original_temporary_is_repaired(self):
        self.write(self.prepared, self.data[:4])
        inode = self.prepared.stat().st_ino
        self.publish()
        self.assertEqual(inode, self.target.stat().st_ino)
        self.assertEqual(self.data, self.target.read_bytes())
        self.assertFalse(self.prepared.exists())

    def test_exact_interrupted_pair_is_reconciled(self):
        self.pair(self.data)
        inode = self.target.stat().st_ino
        self.publish()
        self.assertEqual(self.data, self.target.read_bytes())
        self.assertEqual(inode, self.target.stat().st_ino)
        self.assertEqual(1, self.target.stat().st_nlink)
        self.assertFalse(self.prepared.exists())

    def test_corrupt_pair_retains_both_original_names(self):
        self.pair(b"wrong bytes")
        with self.assertRaises(shared.Refused):
            self.publish()
        self.assertEqual(2, self.target.stat().st_nlink)
        self.assertEqual(self.target.stat().st_ino, self.prepared.stat().st_ino)
        self.assertEqual(b"wrong bytes", self.target.read_bytes())

    def test_unknown_second_link_is_not_recreated_or_removed(self):
        self.write(self.target, self.data)
        foreign = self.root / "foreign"
        os.link(self.target, foreign)
        with self.assertRaises(shared.Refused):
            self.publish()
        self.assertEqual(2, self.target.stat().st_nlink)
        self.assertFalse(self.prepared.exists())
        self.assertEqual(self.data, foreign.read_bytes())

    def test_foreign_partner_not_removed(self):
        self.write(self.target, self.data)
        os.link(self.target, self.root / "foreign")
        self.write(self.prepared, self.data)
        with self.assertRaises(shared.Refused):
            self.publish()
        self.assertEqual(2, self.target.stat().st_nlink)
        self.assertEqual(1, self.prepared.stat().st_nlink)

    def test_foreign_existing_current_never_overwritten(self):
        self.write(self.target, b"foreign")
        with self.assertRaises(shared.Refused):
            self.publish()
        self.assertEqual(b"foreign", self.target.read_bytes())
        self.assertFalse(self.prepared.exists())

    def test_existing_current_with_separate_temporary_is_held(self):
        self.write(self.target, self.data)
        self.write(self.prepared, b"foreign")
        with self.assertRaises(shared.Refused):
            self.publish()
        self.assertEqual(self.data, self.target.read_bytes())
        self.assertEqual(b"foreign", self.prepared.read_bytes())

    def test_symlink_prepared_cannot_touch_foreign_file(self):
        other = self.root / "foreign"
        self.write(other, b"foreign")
        self.prepared.symlink_to(other)
        with self.assertRaises(OSError):
            self.publish()
        self.assertEqual(b"foreign", other.read_bytes())
        self.assertFalse(self.target.exists())

    def test_prepared_hardlink_to_unrelated_file_is_not_repaired(self):
        other = self.root / "foreign"
        self.write(other, b"foreign")
        os.link(other, self.prepared)
        with self.assertRaises(shared.Refused):
            self.publish()
        self.assertEqual(b"foreign", other.read_bytes())
        self.assertFalse(self.target.exists())

    def test_nonprivate_current_or_prepared_is_held(self):
        self.write(self.prepared, b"partial", 0o644)
        self.prepared.chmod(0o644)
        with self.assertRaises(shared.Refused):
            self.publish()
        self.assertEqual(b"partial", self.prepared.read_bytes())
        self.prepared.unlink()
        self.write(self.target, self.data, 0o644)
        self.target.chmod(0o644)
        with self.assertRaises(shared.Refused):
            self.publish()
        self.assertEqual(self.data, self.target.read_bytes())

    def test_lost_unlink_reply_reconciles_same_pair(self):
        with patch.object(shared.os, "unlink", side_effect=OSError("fixture lost unlink before effect")):
            with self.assertRaises(OSError):
                self.publish()
        self.assertEqual(2, self.target.stat().st_nlink)
        self.assertTrue(self.prepared.exists())
        self.publish()
        self.assertEqual(1, self.target.stat().st_nlink)
        self.assertEqual(self.data, self.target.read_bytes())

    def test_directory_sync_failure_does_not_remove_original_link(self):
        self.pair(self.data)
        fsync = os.fsync
        def fault(fd):
            if fd == self.fd:
                raise OSError("fixture failed directory sync")
            return fsync(fd)
        with patch.object(shared.os, "fsync", side_effect=fault):
            with self.assertRaises(OSError):
                self.publish()
        self.assertEqual(2, self.target.stat().st_nlink)
        self.assertTrue(self.prepared.exists())
        self.publish()
        self.assertEqual(1, self.target.stat().st_nlink)


class EnrollmentReceiptTests(unittest.TestCase):
    def setUp(self):
        self.actor = shared.Authority.__new__(shared.Authority)
        self.actor.journal = "/fixture/journal"
        self.actor.hid = 7
        self.actor.boot = "11111111-2222-3333-4444-555555555555"
        self.actor.pin = "c" * 64
        self.profile = {"vm_id": 9, "vm_stime": 10, "source_host_id": 7,
                        "source_history_sequence": 2, "enrollment_id": "d" * 64,
                        "state_generation": "e" * 64,
                        "state": {"source_observation_sha256": "f" * 64}}
        self.evidence = {"schema": "onedrs.shared-security-enrollment/v1",
                         "catalog_sha256": "a" * 64,
                         "profile_sha256": shared.digest(shared.canonical(self.profile)),
                         "host_id": 7, "host_boot_id": self.actor.boot,
                         "vm_id": 9, "vm_stime": 10, "history_sequence": 2,
                         "state_generation": "e" * 64, "source_observation_sha256": "f" * 64,
                         "nvram_sha256": "1" * 64, "tpm_sha256": "2" * 64}
        self.saved = {"evidence": self.evidence,
                      "evidence_sha256": shared.digest(shared.canonical(self.evidence))}
        self.record = {"schema": "onedrs.shared-security-record/v1",
                       "vm_id": 9, "vm_stime": 10, "enrollment_id": "d" * 64,
                       "state_generation": "e" * 64,
                       "profile_sha256": self.evidence["profile_sha256"],
                       "enrollment_boot_id": self.actor.boot,
                       "enrollment_evidence_sha256": self.saved["evidence_sha256"],
                       "attempts": []}

    def validate(self, saved, record):
        with patch.object(shared, "read_file", return_value=shared.canonical(saved) + b"\n"):
            return self.actor.enrollment_receipt(self.profile, record)

    def test_original_receipt_remains_valid_after_catalog_renewal(self):
        self.assertEqual(self.saved, self.validate(self.saved, self.record))
        self.assertEqual(self.saved, self.validate(self.saved, None))

    def test_changed_evidence_under_retained_digest_is_refused(self):
        bad = deepcopy(self.saved)
        bad["evidence"]["nvram_sha256"] = "3" * 64
        with self.assertRaises(shared.Refused):
            self.validate(bad, self.record)

    def test_rehashed_foreign_identity_is_refused_even_before_ack(self):
        for field, value in (("host_id", 8), ("vm_id", 11), ("vm_stime", 12),
                             ("history_sequence", 3), ("state_generation", "a" * 64),
                             ("source_observation_sha256", "a" * 64),
                             ("host_boot_id", "aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee")):
            with self.subTest(field=field):
                bad = deepcopy(self.saved)
                bad["evidence"][field] = value
                bad["evidence_sha256"] = shared.digest(shared.canonical(bad["evidence"]))
                with self.assertRaises(shared.Refused):
                    self.validate(bad, None)

    def test_rehashed_changed_bytes_not_acknowledged_by_native(self):
        bad = deepcopy(self.saved)
        bad["evidence"]["tpm_sha256"] = "3" * 64
        bad["evidence_sha256"] = shared.digest(shared.canonical(bad["evidence"]))
        with self.assertRaises(shared.Refused):
            self.validate(bad, self.record)

    def test_foreign_native_receipt_cannot_acknowledge_original(self):
        for field, value in (("enrollment_id", "a" * 64), ("profile_sha256", "a" * 64),
                             ("state_generation", "a" * 64), ("vm_stime", 11),
                             ("enrollment_boot_id", "aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee")):
            with self.subTest(field=field):
                record = dict(self.record)
                record[field] = value
                with self.assertRaises(shared.Refused):
                    self.validate(self.saved, record)


if __name__ == "__main__":
    unittest.main()
