"""Synthetic wire fixtures for the native context; no qualification is issued."""
import copy
import unittest
import xml.etree.ElementTree as ET

from native_automation_context import parse_context, AutomationContextError

PATHS = {"interpreter": "/usr/bin/python3.12", "python_library": "/usr/lib64/libpython3.12.so.1.0",
         "entrypoint": "/var/lib/one/remotes/scheduler/one_drs/optimize",
         "solver": "/usr/lib/one/python/pulp/solverdir/cbc/linux/i64/cbc"}


def context_fixture(config_sha256="1" * 64, solver=None):
    result = {"version": 1, "profile": "EL9_PY312_V1", "qualification_sha256": "2" * 64,
              "runtime_manifest_sha256": "3" * 64, "config_sha256": config_sha256}
    for key, path in PATHS.items():
        result[key] = {"path": path, "type": "FILE", "sha256": "4" * 64,
                       "mode": 493, "uid": 0, "gid": 0, "links": 1}
    if solver is not None:
        result["solver"] = copy.deepcopy(solver)
    return result


def context_element(context):
    node = ET.Element("ONE_DRS_AUTOMATION_CONTEXT")
    for key in ("version", "profile", "qualification_sha256", "runtime_manifest_sha256", "config_sha256"):
        ET.SubElement(node, key.upper()).text = str(context[key])
    for key in PATHS:
        child = ET.SubElement(node, key.upper())
        for field in ("path", "type", "sha256", "mode", "uid", "gid", "links"):
            ET.SubElement(child, field.upper()).text = str(context[key][field])
    return node


def wire(context=None):
    root = ET.Element("SCHEDULER_DRIVER_ACTION")
    if context is not None:
        root.append(context_element(context))
    return ET.tostring(root)


class AutomationContextTests(unittest.TestCase):
    def test_absent_legacy_and_exact_full_typed_context(self):
        self.assertIsNone(parse_context(wire()))
        wanted = context_fixture()
        self.assertEqual(parse_context(wire(wanted)), wanted)
        first = parse_context(wire(wanted))
        first["solver"]["uid"] = 123
        self.assertEqual(parse_context(wire(wanted)), wanted)

    def test_opaque_vm_content_cdata_and_comments_remain_opaque(self):
        body = b'<VM_POOL><VM><USER_TEMPLATE><arbitrary><![CDATA[<!DOCTYPE text>]]></arbitrary><!--opaque--></USER_TEMPLATE></VM></VM_POOL>'
        raw = wire(context_fixture()).replace(b'<SCHEDULER_DRIVER_ACTION>', b'<SCHEDULER_DRIVER_ACTION>' + body)
        self.assertEqual(parse_context(raw), context_fixture())
        raw = raw.replace(b'<PROFILE>EL9_PY312_V1</PROFILE>', b'<PROFILE><![CDATA[EL9_PY312_V1]]></PROFILE>')
        self.assertEqual(parse_context(raw), context_fixture())

    def test_duplicate_missing_reordered_and_unknown_fields_refuse(self):
        root = ET.fromstring(wire(context_fixture()))
        cases = []
        duplicate = copy.deepcopy(root)
        duplicate.append(copy.deepcopy(duplicate[0]))
        cases.append(duplicate)
        for index in (0, 3, 8):
            missing = copy.deepcopy(root)
            missing[0].remove(missing[0][index])
            cases.append(missing)
        reorder = copy.deepcopy(root)
        reorder[0][0], reorder[0][1] = reorder[0][1], reorder[0][0]
        cases.append(reorder)
        unknown = copy.deepcopy(root)
        ET.SubElement(unknown[0], "UNSUPPORTED").text = "value"
        cases.append(unknown)
        for index, value in enumerate(cases):
            with self.subTest(index=index), self.assertRaises(AutomationContextError):
                parse_context(ET.tostring(value))

    def test_attributes_mixed_content_comments_and_pi_inside_context_refuse(self):
        source = wire(context_fixture())
        cases = [source.replace(b'<ONE_DRS_AUTOMATION_CONTEXT>', b'<ONE_DRS_AUTOMATION_CONTEXT x="y">'),
                 source.replace(b'<SOLVER>', b'<SOLVER x="y">'),
                 source.replace(b'<PATH>', b'<PATH x="y">', 1),
                 source.replace(b'<SOLVER>', b'<SOLVER>unvalidated'),
                 source.replace(b'</SOLVER>', b'</SOLVER>unvalidated'),
                 source.replace(b'<SOLVER>', b'<SOLVER><!--unvalidated-->'),
                 source.replace(b'<SOLVER>', b'<SOLVER><?unvalidated data?>')]
        for index, raw in enumerate(cases):
            with self.subTest(index=index), self.assertRaises(AutomationContextError):
                parse_context(raw)

    def test_scalar_types_paths_and_numeric_encodings_are_closed(self):
        for key in PATHS:
            for field, value in (("path", "/tmp/substitute"), ("type", "DIRECTORY"),
                                 ("mode", "+493"), ("uid", "00"), ("gid", "-1"),
                                 ("links", "0"), ("sha256", "A" * 64)):
                with self.subTest(key=key, field=field):
                    context = context_fixture()
                    context[key][field] = value
                    with self.assertRaises(AutomationContextError):
                        parse_context(wire(context))

    def test_unsupported_profile_and_digest_refuse(self):
        for key, value in (("version", 2), ("profile", "OTHER"),
                           ("qualification_sha256", ""), ("runtime_manifest_sha256", "F" * 64),
                           ("config_sha256", "x")):
            with self.subTest(key=key):
                context = context_fixture()
                context[key] = value
                with self.assertRaises(AutomationContextError):
                    parse_context(wire(context))

    def test_actual_dtd_refused_in_utf8_and_utf16(self):
        declaration = '<!DOCTYPE SCHEDULER_DRIVER_ACTION [<!ENTITY marker "native">]>'
        text = declaration + wire(context_fixture()).decode()
        for raw in (text.encode(), ('<?xml version="1.0" encoding="UTF-16"?>' + text).encode('utf-16')):
            with self.subTest(encoding=raw[:4]), self.assertRaises(AutomationContextError):
                parse_context(raw)

    def test_nested_user_context_cannot_become_native_authority(self):
        root = ET.Element("SCHEDULER_DRIVER_ACTION")
        user = ET.SubElement(ET.SubElement(ET.SubElement(root, "VM_POOL"), "VM"), "USER_TEMPLATE")
        user.append(context_element(context_fixture()))
        self.assertIsNone(parse_context(ET.tostring(root)))


if __name__ == "__main__":
    unittest.main()
