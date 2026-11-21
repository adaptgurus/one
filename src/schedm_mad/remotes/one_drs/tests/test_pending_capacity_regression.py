"""Synthetic exact wire regression for native all-PENDING free-capacity inputs."""
import unittest
import xml.etree.ElementTree as ET
import test_benefit_parser as native


def pending_wire(missing=None):
    root = ET.fromstring(native.wire(native.QUALITY))
    for vm in root.findall("VM_POOL/VM"):
        vm.find("STATE").text = "1"
        vm.find("LCM_STATE").text = "0"
    for host in root.findall("HOST_POOL/HOST"):
        host.find("HOST_SHARE/CPU_USAGE").text = "0"
        host.find("MONITORING/CAPACITY/USED_MEMORY").text = "0"
        ET.SubElement(host.find("MONITORING/CAPACITY"), "USED_CPU_FORECAST").text = "20"
        ET.SubElement(host.find("MONITORING/CAPACITY"), "USED_MEMORY_FORECAST").text = "1024"
    if missing:
        host = root.find("HOST_POOL/HOST")
        parent_name, field = missing.rsplit("/", 1)
        parent = host.find(parent_name)
        parent.remove(parent.find(field))
    return ET.tostring(root)


class PendingCapacityProofRegressionTests(unittest.TestCase):
    def test_missing_host_usage_cannot_admit_pending_vms_as_free_capacity(self):
        for field in ("HOST_SHARE/CPU_USAGE", "MONITORING/CAPACITY/USED_MEMORY"):
            for predictive in (0, 0.5, 1):
                with self.subTest(field=field, predictive=predictive):
                    actor = native.parser(pending_wire(field))
                    actor.config["PREDICTIVE"] = predictive
                    optimizer, unused = native.build(actor)
                    self.assertTrue(optimizer._narrow)
                    self.assertFalse(optimizer._benefit_inputs["hard_input_available"],
                                     "missing raw host usage became observed free capacity")
                    with self.assertRaisesRegex(ValueError, "hard capacity/host observations"):
                        optimizer.map()

    def test_explicit_zero_usage_stays_valid_for_native_pending_admission(self):
        optimizer, unused = native.build(native.parser(pending_wire()))
        self.assertTrue(optimizer._narrow)
        self.assertTrue(optimizer._benefit_inputs["hard_input_available"])
        optimizer.map()
        self.assertEqual(optimizer.benefit_decision["native_admitted_pending_vm_ids"], [1, 2])


if __name__ == "__main__":
    unittest.main(verbosity=2)
