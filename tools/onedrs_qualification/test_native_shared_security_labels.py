"""Actual host-helper security policy/identity code, isolated fixtures only.

No guest boot, SELinux changes, libvirt RPC, production credentials or state.
"""
import os
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch
import xml.etree.ElementTree as ET

from test_native_shared_enrollment import shared

UID, GID = 107, 107


def live_domain(categories="c10,c20"):
    return ET.fromstring("""<domain type="kvm" id="1">
      <name>one-7</name><uuid>11111111-2222-3333-4444-555555555555</uuid>
      <os><loader>/fixture/OVMF_CODE.fd</loader><nvram>/fixture/nvram</nvram></os>
      <cpu><model>fixture-cpu</model></cpu>
      <devices><emulator>/fixture/qemu</emulator><tpm><backend/></tpm></devices>
      <seclabel type="dynamic" model="selinux" relabel="yes">
        <label>system_u:system_r:svirt_t:s0:%s</label>
        <imagelabel>system_u:object_r:svirt_image_t:s0:%s</imagelabel>
      </seclabel>
      <seclabel type="dynamic" model="dac" relabel="yes">
        <label>+107:+107</label><imagelabel>+107:+107</imagelabel>
      </seclabel>
    </domain>""" % (categories, categories))


class DynamicSecurityTests(unittest.TestCase):
    def test_source_label_is_not_carried_into_destination_xml(self):
        source = live_domain()
        raw = ET.tostring(source)
        self.assertEqual(shared.dynamic_security_labels(source, True, UID, GID),
                         "system_u:system_r:svirt_t:s0:c10,c20")
        prepared = shared.xml(raw)
        shared.deployment_security_labels(prepared, UID, GID)
        self.assertEqual(raw, ET.tostring(source))
        self.assertEqual(2, len(prepared.findall("seclabel")))
        self.assertTrue(all(not list(x) for x in prepared.findall("seclabel")))
        self.assertNotIn(b"c10,c20", ET.tostring(prepared))
        self.assertNotIn(b"+107:+107", ET.tostring(prepared))
        self.assertIsNone(shared.dynamic_security_labels(prepared, False))

    def test_weak_or_static_policy_cannot_be_normalized_to_dynamic(self):
        for key, value in (("type", "static"), ("type", "none"),
                           ("model", "none"), ("relabel", "no")):
            with self.subTest(key=key, value=value):
                d = live_domain()
                d.find("seclabel").set(key, value)
                before = ET.tostring(d)
                with self.assertRaises(shared.Refused):
                    shared.deployment_security_labels(d, UID, GID)
                self.assertEqual(before, ET.tostring(d))

    def test_duplicate_missing_and_nested_override_refused(self):
        for change in ("duplicate", "missing", "nested", "base"):
            with self.subTest(change=change):
                d = live_domain()
                if change == "duplicate":
                    d.findall("seclabel")[1].set("model", "selinux")
                elif change == "missing":
                    d.remove(d.findall("seclabel")[1])
                elif change == "nested":
                    ET.SubElement(d.find("devices"), "seclabel", {"model": "selinux", "relabel": "no"})
                else:
                    ET.SubElement(d.find("seclabel"), "baselabel").text = "fixture"
                with self.assertRaises(shared.Refused):
                    shared.dynamic_security_labels(d, True, UID, GID)

    def test_runtime_label_mismatch_and_wrong_dac_refused(self):
        d = live_domain()
        d.find("seclabel/imagelabel").text = "system_u:object_r:svirt_image_t:s0:c11,c20"
        with self.assertRaisesRegex(shared.Refused, "categories differ"):
            shared.dynamic_security_labels(d, True, UID, GID)
        d = live_domain()
        with self.assertRaisesRegex(shared.Refused, "qualified QEMU identity"):
            shared.dynamic_security_labels(d, True, 108, GID)

    def test_mcs_context_requires_canonical_bounded_distinct_pair(self):
        for value in ("s0", "s0:c10", "s0:c20,c10", "s0:c10,c10", "s0:c0,c1024",
                      "s0:c010,c20", "s0:c10,c20,c30"):
            with self.subTest(value=value), self.assertRaises(shared.Refused):
                shared.mcs_context("system_u:system_r:svirt_t:" + value)
        with self.assertRaises(shared.Refused):
            shared.mcs_context("system_u:system_r:unconfined_t:s0:c10,c20")
        self.assertEqual((0,1023),shared.mcs_context("system_u:system_r:svirt_t:s0:c0,c1023"))

    def test_deployment_never_accepts_retained_allocated_labels(self):
        with self.assertRaisesRegex(shared.Refused, "cannot reuse"):
            shared.dynamic_security_labels(live_domain(), False)

    def test_enforcement_required(self):
        for raw in (b"0", b"", b"disabled"):
            with self.subTest(raw=raw), patch.object(shared, "Path") as path:
                path.return_value.read_bytes.return_value = raw
                with self.assertRaises(shared.Refused):
                    shared.enforcing_selinux()
        with patch.object(shared, "Path") as path:
            path.return_value.read_bytes.return_value = b"1\n"
            shared.enforcing_selinux()

    def test_verify_live_accepts_new_dynamic_categories_not_weaker_policy(self):
        actor = shared.Authority.__new__(shared.Authority)
        actor.runtime = {"qemu_uid": UID, "qemu_gid": GID}
        actor.hid, actor.boot = 2, "aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee"
        profile = {"uuid": "11111111-2222-3333-4444-555555555555", "vm_id": 7}
        expected = live_domain()
        expected.attrib.pop("id")
        shared.deployment_security_labels(expected, UID, GID)
        class Domain:
            def __init__(self, value): self.value = value
            def XMLDesc(self, flags): return ET.tostring(self.value, encoding="unicode")
            def UUIDString(self): return profile["uuid"]
            def name(self): return "one-7"
        actual = live_domain("c30,c40")
        # Driver order is not the source host allocation.
        label = actual.findall("seclabel")[0]
        actual.remove(label)
        actual.append(label)
        with patch.object(actor, "qualified_processes", return_value={"fixture":"writers"}) as check:
            evidence = actor.verify_live(profile, expected, Domain(actual))
            self.assertEqual(64,len(evidence))
            self.assertEqual(shared.dynamic_security_labels(check.call_args.args[1],True,UID,GID),
                             "system_u:system_r:svirt_t:s0:c30,c40")
            actual.find("seclabel").set("relabel","no")
            with self.assertRaises(shared.Refused):
                actor.verify_live(profile, expected, Domain(actual))


class WriterIdentityTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.proc = Path(self.tmp.name)
        self.args = [b"/fixture/qemu", b"-uuid", b"fixture", b""]
        self.exe = "/fixture/qemu"
        self.label = "system_u:system_r:svirt_t:s0:c10,c20"
        (self.proc / "exe").symlink_to(self.exe)
        (self.proc / "cmdline").write_bytes(b"\0".join(self.args))
        (self.proc / "attr").mkdir()
        (self.proc / "attr/current").write_bytes(self.label.encode() + b"\0\n")
        self.write_stat(12345)

    def tearDown(self):
        self.tmp.cleanup()

    def write_stat(self, start):
        # /proc/stat field 22 is starttime. Name may contain ')' or spaces.
        rest = ["S"] + ["0"]*18 + [str(start)] + ["0"]*5
        (self.proc / "stat").write_text("123 (fixture ) worker) " + " ".join(rest))

    def validate(self):
        return shared.writer_security(self.proc,self.args,self.exe,12345,self.label)

    def test_original_writer_matches_context_and_process_incarnation(self):
        self.assertEqual(shared.digest(self.label.encode()),self.validate())

    def test_pid_reuse_wrong_label_and_changed_command_are_refused(self):
        self.write_stat(12346)
        with self.assertRaisesRegex(shared.Refused,"process changed"):
            self.validate()
        self.write_stat(12345)
        (self.proc / "attr/current").write_text("system_u:system_r:svirt_t:s0:c11,c20")
        with self.assertRaisesRegex(shared.Refused,"context differs"):
            self.validate()
        (self.proc / "attr/current").write_text(self.label)
        (self.proc / "cmdline").write_bytes(b"changed")
        with self.assertRaisesRegex(shared.Refused,"process changed"):
            self.validate()

    def test_changed_executable_is_refused(self):
        (self.proc / "exe").unlink()
        (self.proc / "exe").symlink_to("/fixture/foreign")
        with self.assertRaisesRegex(shared.Refused,"process changed"):
            self.validate()


if __name__ == "__main__":
    unittest.main()
