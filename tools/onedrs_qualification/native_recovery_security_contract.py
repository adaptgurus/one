"""Negative native recovery tests for firmware and TPM state without custody."""
import xml.etree.ElementTree as ET


def run(ctx):
    globals().update({k: v for k, v in ctx.items() if not k.startswith("__")})
    RESULT["scope"] = "PRIVATE_NATIVE_FENCED_SECURITY_STATE_FAIL_CLOSED_INERT_MADS"
    RESULT["hypervisor_operations"] = False
    RESULT["unsupported_recovery_scope"] = ["implicit firmware", "UEFI/NVRAM",
        "vTPM", "Secure Boot", "custom RAW", "caller-only security-state claims"]

    def vector(root, path, key, value):
        node = root.find(path)
        if node is None:
            parent, _, tag = path.rpartition("/")
            node = ET.SubElement(root.find(parent), tag)
        item = node.find(key)
        if item is None:
            item = ET.SubElement(node, key)
        item.text = value

    cases = ["plain-control", "implicit-firmware", "uefi", "firmware-path",
             "vm-tpm", "secure-boot", "vm-raw", "source-tpm-default",
             "target-tpm-default", "cluster-tpm-default", "host-raw-default",
             "caller-custody-marker"]
    for label in cases:
        reset_case("recovery-security-" + label, start_now=False)
        body = dbread("vm_pool", vms[0])
        put(body, "LCM_STATE", 16)
        vector(body, "TEMPLATE/OS", "FIRMWARE", "BIOS")
        if label == "implicit-firmware":
            os = body.find("TEMPLATE/OS")
            os.remove(os.find("FIRMWARE"))
        elif label == "uefi":
            vector(body, "TEMPLATE/OS", "FIRMWARE", "UEFI")
        elif label == "firmware-path":
            vector(body, "TEMPLATE/OS", "FIRMWARE", "/usr/share/OVMF/OVMF_CODE.secboot.fd")
        elif label == "vm-tpm":
            vector(body, "TEMPLATE/TPM", "MODEL", "tpm-tis")
        elif label == "secure-boot":
            vector(body, "TEMPLATE/OS", "FIRMWARE_SECURE", "YES")
        elif label == "vm-raw":
            vector(body, "TEMPLATE/RAW", "TYPE", "KVM")
            vector(body, "TEMPLATE/RAW", "DATA", "<devices><tpm model='tpm-tis'/></devices>")
        elif label == "caller-custody-marker":
            put(body, "USER_TEMPLATE/LAYERSENTRY_SECURITY_STATE_VERSION", "1")
        dbwrite("vm_pool", vms[0], body, lcm_state=16)
        if label in ["source-tpm-default", "target-tpm-default", "host-raw-default"]:
            hid = target if label == "target-tpm-default" else source
            body = dbread("host_pool", hid)
            if label == "host-raw-default":
                put(body, "TEMPLATE/RAW", "<devices><tpm model='tpm-tis'/></devices>")
            else:
                vector(body, "TEMPLATE/TPM", "MODEL", "tpm-tis")
            dbwrite("host_pool", hid, body)
        elif label == "cluster-tpm-default":
            body = dbread("cluster_pool", cid)
            vector(body, "TEMPLATE/TPM", "MODEL", "tpm-tis")
            dbwrite("cluster_pool", cid, body)
        start("recovery-security-" + label)
        before = (hist(vm(vms[0])).findtext("SEQ"), ledger(source), ledger(target))
        reply = rpc("one.vm.migrate", vms[0], target, False, True, ds, 0)
        check(label + "_recovery_refused", reply[0] is False)
        if label == "plain-control":
            check("explicit_plain_BIOS_passes_security_gate_but_requires_fencing",
                  "fenc" in str(reply[1]).lower() and "security-state" not in str(reply[1]))
        else:
            check(label + "_requires_durable_security_custody",
                  "security-state custody" in str(reply[1]))
        check(label + "_no_history_capacity_or_driver_change",
              before == (hist(vm(vms[0])).findtext("SEQ"), ledger(source), ledger(target))
              and not events("vmm", "MIGRATE") and not events("vmm", "DEPLOY")
              and vm(vms[0]).findtext("LCM_STATE") == "16")
