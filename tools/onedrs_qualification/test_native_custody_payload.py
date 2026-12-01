"""Private source-overlay fixtures; no RPM build or installed mutation."""
import hashlib
import importlib.util
import os
from pathlib import Path
import stat
import tempfile
import unittest

from test_native_runtime_manifest import fixture, runtime

spec = importlib.util.spec_from_file_location("package", Path(__file__).with_name("build_native_rpm_pair.py"))
package = importlib.util.module_from_spec(spec)
spec.loader.exec_module(package)


class CustodyPayloadTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.payload = Path(self.tmp.name) / "payload"
        self.payload.mkdir()
        self.files = runtime.runtime_files(fixture())
        self.cohort = [f for f in self.files if "/" + f["path"] in
                       package.CUSTODY_ROOT_EXECUTABLES | package.CUSTODY_REMOTE_DRIVERS]
        self.metadata = {}
        for f in self.cohort:
            path = "/" + f["path"]
            if path in package.CUSTODY_REMOTE_DRIVERS:
                self.metadata[path] = package.new_attrs(stat.S_IFREG | 0o750, "oneadmin", "oneadmin")
                target = self.payload / f["path"]
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_bytes(b"original baseline")

    def tearDown(self):
        self.tmp.cleanup()

    def test_exact_root_helpers_and_lifecycle_cohort(self):
        package.overlay(self.cohort, self.payload, self.metadata, "opennebula")
        observed = package.verify_custody_cohort(self.cohort, self.payload, self.metadata)
        self.assertEqual(5, len(observed))
        for path in package.CUSTODY_ROOT_EXECUTABLES:
            self.assertEqual(stat.S_IFREG | 0o755, self.metadata[path]["mode"])
            self.assertEqual("root", self.metadata[path]["user"])
            self.assertEqual("root", self.metadata[path]["group"])
        target = self.payload / "var/lib/one/remotes/vmm/kvm/deploy"
        target.write_bytes(b"stale older driver")
        with self.assertRaisesRegex(ValueError, "Custody source bytes differ"):
            package.verify_custody_cohort(self.cohort, self.payload, self.metadata)

    def test_missing_lifecycle_member_is_refused(self):
        with self.assertRaisesRegex(ValueError, "Incomplete frozen"):
            package.verify_custody_cohort(self.cohort[1:], self.payload, self.metadata)

    def test_unowned_existing_protected_file_is_refused(self):
        target = self.payload / "usr/libexec/onedrs-shared-security"
        target.parent.mkdir(parents=True)
        target.write_bytes(b"existing")
        with self.assertRaisesRegex(ValueError, "Unowned protected"):
            package.overlay(self.cohort, self.payload, self.metadata, "opennebula")
        self.assertEqual(b"existing", target.read_bytes())

    def test_foreign_protected_metadata_is_not_adopted(self):
        name = "/usr/libexec/onedrs-shared-security"
        self.metadata[name] = package.new_attrs(stat.S_IFREG | 0o775, "oneadmin", "oneadmin")
        with self.assertRaisesRegex(ValueError, "Protected executable RPM metadata"):
            package.overlay(self.cohort, self.payload, self.metadata, "opennebula")

    def test_ancestor_symlink_refuses_without_outside_write(self):
        outside = Path(self.tmp.name) / "outside"
        outside.mkdir()
        (self.payload / "usr").symlink_to(outside, target_is_directory=True)
        with self.assertRaisesRegex(ValueError, "Runtime path is symlink"):
            package.overlay(self.cohort, self.payload, self.metadata, "opennebula")
        self.assertEqual([], list(outside.iterdir()))

    def test_protected_parent_metadata_and_post_overlay_mode_are_verified(self):
        self.metadata["/usr/libexec"] = package.new_attrs(stat.S_IFDIR | 0o775, "oneadmin", "oneadmin")
        with self.assertRaisesRegex(ValueError, "Protected executable parent RPM metadata"):
            package.overlay(self.cohort, self.payload, self.metadata, "opennebula")
        self.metadata["/usr/libexec"] = package.new_attrs(stat.S_IFDIR | 0o755)
        package.overlay(self.cohort, self.payload, self.metadata, "opennebula")
        target = self.payload / "usr/libexec/onedrs-shared-security"
        target.chmod(0o775)
        with self.assertRaisesRegex(ValueError, "Custody executable owner or mode"):
            package.verify_custody_cohort(self.cohort, self.payload, self.metadata)

    def test_new_explicit_scheduler_context_files_preserve_closed_mapping(self):
        files = [f for f in self.files if "/" + f["path"] in package.SCHEDULER_CONTEXT_MODULES]
        self.assertEqual(2, len(files))
        package.overlay(files, self.payload, self.metadata, "opennebula")
        for item in files:
            actual = self.metadata["/" + item["path"]]
            self.assertEqual(stat.S_IFREG | 0o640, actual["mode"])
            self.assertEqual("oneadmin", actual["user"])
            self.assertEqual(item["content"], (self.payload / item["path"]).read_bytes())

    def test_expected_library_changes_derive_from_exact_cohort(self):
        libs = [f for f in self.files if f["rpm_component"] == "opennebula-libs"]
        original = {"/" + f["path"]: dict(package.new_attrs(stat.S_IFREG | 0o644), digest=f["sha256"])
                    for f in libs}
        self.assertEqual(set(), package.expected_library_changes(libs, original))
        first = "/" + libs[0]["path"]
        original[first]["digest"] = hashlib.sha256(b"prior vendor data").hexdigest()
        self.assertEqual({first}, package.expected_library_changes(libs, original))
        del original[first]
        with self.assertRaisesRegex(ValueError, "reviewed vendor metadata"):
            package.expected_library_changes(libs, original)


if __name__ == "__main__":
    unittest.main()
