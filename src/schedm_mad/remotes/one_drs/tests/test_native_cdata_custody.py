"""Source regression of the actual failed native producer/consumer boundary.

The four immutable fixture files were captured by the real 76c native daemon.
Only the read-only production validator runs here. Member/UID observations and
record reads are explicit source-test substitutes: no claim, replay, solver,
daemon, authority store, or production-acceptance assertion is created.
"""
from __future__ import annotations

import copy
import hashlib
import importlib.util
import json
from pathlib import Path
import sys
from types import ModuleType, SimpleNamespace
import unittest
from unittest.mock import patch
import xml.etree.ElementTree as ET


SOURCE = Path(__file__).resolve().parents[1]
FIXTURE = Path(__file__).resolve().parent / "fixtures/native_cdata_custody"
CAPTURED = {
    "healing-native-input.xml": "687a49c69d37f3f466ca0ce5e40b35ccd5b519d99c19d224c0eb9a42c806fa0d",
    "input.bin": "7140caa6aec565dada59e8a6c16c32b283baaf0b5b9c85f26acf297fbdd63d2c",
    "input.json": "0f84c55b43993dc99732e173e334bf93aba28a2b0fa55197139626a0ea4050bf",
    "input.complete": "f8dcbebe334f5bb7ce1c20b5148cd67e834c89c93990a1b42da5ca47e520eee3",
}
FIELDS = ("NONCE", "EPOCH", "INPUT_SHA256", "INSTANCE", "MODE", "RESOURCE_ID")


def load_module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    spec.loader.exec_module(module)
    return module


class NativeCdataCustodyRegression(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.files = {name: (FIXTURE / name).read_bytes() for name in CAPTURED}
        for name, expected in CAPTURED.items():
            if hashlib.sha256(cls.files[name]).hexdigest() != expected:
                raise AssertionError("Actual native fixture changed: " + name)
        cls.metadata = json.loads(cls.files["input.json"])
        cls.member = {"machine_id": cls.metadata["member_machine_id"],
                      "boot_id": cls.metadata["member_boot_id"]}
        cls.evidence = load_module("cdata_production_evidence", SOURCE / "lib/decision_evidence.py")
        # Loading the exact two pure modules avoids importing solver libraries;
        # no production module is patched to make a failed validation succeed.
        cls.checked = load_module("cdata_production_checked_request", SOURCE / "lib/checked_request.py")

    def validate(self, received=None, *, records=None, metadata=None, member=None, uid=None):
        records = self.files if records is None else records
        witness = SimpleNamespace(
            metadata=copy.deepcopy(self.metadata if metadata is None else metadata),
            nonce=self.metadata["nonce"], input_bytes=self.files["input.bin"],
            input_meta=self.files["input.json"], optimizer_member=self.member.copy(),
            _read_file=lambda name: records[name],
        )
        package = ModuleType("lib")
        package.checked_request = self.checked
        with patch.dict(sys.modules, {"lib": package, "lib.checked_request": self.checked}), \
                patch.object(self.evidence, "_member_identity", return_value=self.member if member is None else member), \
                patch.object(self.evidence.os, "geteuid", return_value=self.metadata["native_uid"] if uid is None else uid):
            return self.evidence.DecisionEvidence._validate_input(
                witness, self.files["healing-native-input.xml"] if received is None else received)

    def test_actual_native_cdata_wire_reaches_checked_request_validation(self):
        wire = self.files["healing-native-input.xml"]
        self.assertEqual(ET.fromstring(wire).findtext("ONE_DRS_ADMISSION/NONCE"), self.metadata["nonce"])
        self.assertEqual(wire.count(b"<![CDATA[", wire.index(b"<ONE_DRS_ADMISSION>")), 6)
        self.assertIsNone(self.validate())

    def test_xml_equivalent_rewrites_cannot_borrow_captured_native_bytes(self):
        wire = self.files["healing-native-input.xml"]
        start = wire.index(b"<ONE_DRS_ADMISSION>")
        stop = wire.index(b"</ONE_DRS_ADMISSION>") + len(b"</ONE_DRS_ADMISSION>")
        token = wire[start:stop]
        plain = token.replace(b"<![CDATA[", b"").replace(b"]]>", b"")
        rewritten = {
            "old_plain_fixture_token": wire[:start] + plain + wire[stop:],
            "whole_xml_reserialization": ET.tostring(ET.fromstring(wire)),
            "split_cdata": wire.replace(b"<![CDATA[" + self.metadata["nonce"].encode(),
                                         b"<![CDATA[]]><![CDATA[" + self.metadata["nonce"].encode(), 1),
            "outside_token_whitespace": wire[:start] + b"\n" + wire[start:],
        }
        for name, changed in rewritten.items():
            with self.subTest(name=name), self.assertRaises(self.evidence.EvidenceError):
                self.validate(changed)

    def test_each_original_admission_scalar_remains_exactly_bound(self):
        wire = self.files["healing-native-input.xml"]
        token = ET.fromstring(wire).find("ONE_DRS_ADMISSION")
        for name in FIELDS:
            value = token.findtext(name).encode()
            prior = b"<" + name.encode() + b"><![CDATA[" + value + b"]]></" + name.encode() + b">"
            alternate = (b"0" if value[:1] != b"0" else b"1") + value[1:]
            replacement = prior.replace(value, alternate, 1)
            self.assertEqual(wire.count(prior), 1)
            with self.subTest(field=name), self.assertRaises(self.evidence.EvidenceError):
                self.validate(wire.replace(prior, replacement, 1))

    def test_record_member_uid_and_completion_custody_are_preserved(self):
        for name in ("input.bin", "input.json", "input.complete"):
            changed = dict(self.files)
            changed[name] += b" "
            with self.subTest(record=name), self.assertRaises(self.evidence.EvidenceError):
                self.validate(records=changed)
        for name in ("machine_id", "boot_id"):
            changed = dict(self.member)
            changed[name] = "0" + changed[name][1:]
            self.assertNotEqual(changed[name], self.member[name])
            with self.subTest(member=name), self.assertRaises(self.evidence.EvidenceError):
                self.validate(member=changed)
        with self.assertRaises(self.evidence.EvidenceError):
            self.validate(uid=self.metadata["native_uid"] + 1)
        for name in ("request_nonce", "template_sha256"):
            changed = copy.deepcopy(self.metadata)
            changed[name] = "0" * 64
            with self.subTest(binding=name), self.assertRaises(self.evidence.EvidenceError):
                self.validate(metadata=changed)


if __name__ == "__main__":
    unittest.main()
