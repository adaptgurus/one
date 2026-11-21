import copy
import ctypes
import hashlib
import importlib.machinery
import importlib.util
import io
import json
import os
import pathlib
import stat
import signal
import subprocess
import tempfile
import time
import types
import unittest
from unittest import mock
import xml.etree.ElementTree as ET

PATH = pathlib.Path(__file__).resolve().parents[3] / "src/vmm_mad/remotes/kvm/onedrs_cpu_preflight"
loader = importlib.machinery.SourceFileLoader("cpu_collector", str(PATH))
spec = importlib.util.spec_from_loader(loader.name, loader)
collector = importlib.util.module_from_spec(spec)
loader.exec_module(collector)

REALM = "f3b67d7a-0afc-4b25-926d-8163a4bd5b60"
VM_UUID = "4211853b-501c-4a48-94fe-2692ead8fd17"
SOURCE_BOOT = "4b93df34-344a-4e93-8772-a0850d7c91df"
TARGET_BOOT = "159dc673-cb1d-4f85-bf37-2b18ac2d4c69"
CPU = b'<cpu mode="custom" match="exact" check="full"><model fallback="forbid">EPYC</model><vendor>AMD</vendor><feature policy="require" name="sse4.2" /></cpu>'
NICS = [dict(NIC_ID="0", NETWORK_ID="100", MAC="02:00:00:00:00:42",
             BRIDGE="br-rc-guest", VN_MAD="dummy", MTU="1450")]
INTERFACE = (b'<interface type="bridge"><mac address="02:00:00:00:00:42"/>'
             b'<source bridge="br-rc-guest"/><target dev="vnet7"/><model type="virtio"/>'
             b'<alias name="net0"/><address type="pci" domain="0x0000" bus="0x00" slot="0x03" function="0x0"/>'
             b'<mtu size="1450"/><driver name="vhost" queues="1"/><link state="up"/></interface>')
DOMAIN = (b'<domain type="kvm"><name>one-42</name><uuid>' + VM_UUID.encode()
          + b'</uuid><os><type arch="x86_64" machine="pc-q35-rhel9.6.0">hvm</type></os>'
          + CPU + b'<devices><emulator>/usr/libexec/qemu-kvm</emulator>' + INTERFACE + b'</devices></domain>')
CAPS = b'<domainCapabilities><path>/usr/libexec/qemu-kvm</path><domain>kvm</domain><machine>pc-q35-rhel9.6.0</machine><arch>x86_64</arch></domainCapabilities>'


def request(nics=None, live="1"):
    nics = copy.deepcopy(NICS if nics is None else nics)
    return dict(SCHEMA=collector.SCHEMA, CHALLENGE="a" * 64, REALM_UUID=REALM,
                VM_ID="42", VM_UUID=VM_UUID, DEPLOY_ID=VM_UUID, DOMAIN_NAME="one-42",
                SOURCE_HOST_ID="0", SOURCE_HOST="rc01.candidate-lab.internal",
                TARGET_HOST_ID="1", TARGET_HOST="rc02.candidate-lab.internal", LIVE=live,
                NIC_MATERIAL_SHA256=collector.nic_material_sha256(nics), NICS=nics)


def request_xml(values=None):
    root = ET.Element("ONEDRS_CPU_REQUEST")
    for key, value in (request() if values is None else values).items():
        child = ET.SubElement(root, key)
        if key == "NICS":
            for nic in value:
                element = ET.SubElement(child, "NIC")
                for name, field in nic.items():
                    ET.SubElement(element, name).text = field
        else:
            child.text = value
    return ET.tostring(root)


def source_profile(nics=None):
    nics = NICS if nics is None else nics
    return dict(boot_id=SOURCE_BOOT, domain_id="7", domain_sha256="b" * 64,
                cpu_xml=CPU.decode(), cpu_sha256=hashlib.sha256(CPU).hexdigest(),
                emulator="/usr/libexec/qemu-kvm", arch="x86_64", machine="pc-q35-rhel9.6.0",
                cpu_mode="custom", qemu_version="10.1.0", qemu_package="reviewed-build",
                libvirt_version="11.10.0", network_sha256="e" * 64,
                bridge_mtus={n["BRIDGE"]: "1450" for n in nics})


def target_profile():
    return dict(boot_id=TARGET_BOOT, capabilities_sha256="c" * 64,
                compare_sha256="d" * 64, qemu_version="10.1.0",
                qemu_package="reviewed-build", libvirt_version="11.10.0", compatible=True,
                network_sha256="f" * 64, network_compatible=True, cpu_checked=True)


class CollectorTests(unittest.TestCase):
    def test_exact_scope_input(self):
        self.assertEqual(collector.parse_request(request_xml()), request())

    def test_ambiguous_or_command_bearing_input_refused(self):
        mutations = [
            lambda r: r.update(VM_ID="042"), lambda r: r.update(DEPLOY_ID="one-43"),
            lambda r: r.update(DOMAIN_NAME="one-43"),
            lambda r: r.update(DEPLOY_ID=TARGET_BOOT),
            lambda r: r.update(VM_UUID="00000000-0000-0000-0000-000000000000"),
            lambda r: r.update(SOURCE_HOST="-oProxyCommand=anything"),
            lambda r: r.update(SOURCE_HOST="rc01.internal; command"),
            lambda r: r.update(TARGET_HOST=r["SOURCE_HOST"]),
            lambda r: r.update(TARGET_HOST_ID=r["SOURCE_HOST_ID"]),
            lambda r: r.update(CHALLENGE="a" * 63), lambda r: r.update(COMMAND="anything"),
            lambda r: r.update(LIVE="true"), lambda r: r.update(NIC_MATERIAL_SHA256="0" * 64),
        ]
        for mutate in mutations:
            values = request(); mutate(values)
            with self.subTest(values=values), self.assertRaises(collector.Unqualified):
                collector.parse_request(request_xml(values))
        for raw in (b'<!DOCTYPE x SYSTEM "file:///etc/passwd">' + request_xml(),
                    request_xml().replace(b"<VM_ID>42</VM_ID>", b"<VM_ID>42</VM_ID><VM_ID>42</VM_ID>"),
                    request_xml().replace(b"<VM_ID>", b'<VM_ID trusted="1">'),
                    request_xml() + b"<second/>", b"x" * 16385):
            with self.subTest(raw=raw[:40]), self.assertRaises(collector.Unqualified):
                collector.parse_request(raw)

    def test_collector_binds_actual_observations_and_time_independent_digest(self):
        seen = []
        def observe(host, data, deadline):
            seen.append((host, copy.deepcopy(data)))
            self.assertGreater(deadline, time.monotonic())
            return source_profile() if data["action"] == "SOURCE" else target_profile()
        first = ET.fromstring(collector.collect(request(), observe, lambda: 1800000000))
        values = {x.tag: x.text or "" for x in first}
        self.assertEqual(len(values), len(first))
        self.assertEqual(values["COMPATIBLE"], "1")
        self.assertEqual(values["NETWORK_COMPATIBLE"], "1")
        self.assertEqual(values["CPU_CHECKED"], "1")
        self.assertEqual(values["NIC_MATERIAL_SHA256"], request()["NIC_MATERIAL_SHA256"])
        self.assertNotIn("NICS", values)
        self.assertEqual(values["DEPLOY_ID"], VM_UUID)
        self.assertEqual(values["DOMAIN_NAME"], "one-42")
        self.assertEqual(values["SOURCE_BOOT_ID"], SOURCE_BOOT)
        self.assertEqual(values["TARGET_BOOT_ID"], TARGET_BOOT)
        self.assertEqual(values["SEMANTIC_SHA256"], collector.semantic_sha256(values))
        self.assertEqual(seen[1][1]["source"], source_profile())
        changed = request(); changed["CHALLENGE"] = "e" * 64
        second = ET.fromstring(collector.collect(changed, observe, lambda: 1800000020))
        self.assertEqual(first.findtext("SEMANTIC_SHA256"), second.findtext("SEMANTIC_SHA256"))
        values["SOURCE_BOOT_ID"] = TARGET_BOOT
        self.assertNotEqual(first.findtext("SEMANTIC_SHA256"), collector.semantic_sha256(values))

    def test_refused_changed_or_unavailable_observation_has_no_success_receipt(self):
        for mutation in (lambda s,t:t.update(compatible=False),
                         lambda s,t:t.update(qemu_version="10.2.0"),
                         lambda s,t:t.update(libvirt_version="11.11.0"),
                         lambda s,t:s.update(cpu_mode="host-passthrough"),
                         lambda s,t:s.update(cpu_sha256="a" * 64),
                         lambda s,t:t.update(boot_id="unknown"),
                         lambda s,t:t.update(network_compatible=False),
                         lambda s,t:t.update(cpu_checked=False),
                         lambda s,t:s.update(bridge_mtus={}),
                         lambda s,t:s.update(network_sha256="unknown")):
            source, target = source_profile(), target_profile(); mutation(source, target)
            def observe(host, data, deadline):
                return source if data["action"] == "SOURCE" else target
            with self.subTest(mutation=mutation), self.assertRaises(collector.Unqualified):
                collector.collect(request(), observe)
        with self.assertRaises(collector.Unqualified):
            collector.collect(request(), lambda *a: (_ for _ in ()).throw(collector.Unqualified("SSH_FAILED")))

    def test_ssh_has_exact_fixed_program_and_no_new_trust(self):
        with mock.patch.object(collector, "bounded_process", return_value=json.dumps(source_profile()).encode()) as run:
            collector.ssh_observe(request()["SOURCE_HOST"], {"bounded": "data"}, time.monotonic()+2)
        args, data, _, _ = run.call_args.args
        self.assertEqual(args[0], "/usr/bin/ssh")
        self.assertIn("StrictHostKeyChecking=yes", args)
        self.assertIn("BatchMode=yes", args)
        self.assertIn("ClearAllForwardings=yes", args)
        self.assertIn("ForwardAgent=no", args)
        self.assertIn("ControlPath=none", args)
        self.assertIn("ProxyCommand=none", args)
        self.assertEqual(args[-3:-1], ["/usr/bin/python3", "-c"])
        self.assertEqual(json.loads(data), {"bounded": "data"})
        self.assertNotIn("UserKnownHostsFile=", " ".join(args))

    def test_bounded_process_enforces_size_and_deadline(self):
        out = collector.bounded_process([sys_executable(), "-c", "import sys;sys.stdout.buffer.write(sys.stdin.buffer.read())"], b"exact", time.monotonic()+3, 32)
        self.assertEqual(out, b"exact")
        with self.assertRaises(collector.Unqualified):
            collector.bounded_process([sys_executable(), "-c", "print('x'*4096)"], b"", time.monotonic()+3, 32)
        with self.assertRaises(collector.Unqualified):
            collector.bounded_process([sys_executable(), "-c", "import time;time.sleep(1)"], b"", time.monotonic()+0.05, 32)

    def test_cold_receipt_requires_network_and_cpu_comparison(self):
        def observe(host, data, deadline):
            return source_profile() if data["action"] == "SOURCE" else target_profile()
        values = {x.tag: x.text or "" for x in ET.fromstring(collector.collect(request(live="0"), observe))}
        self.assertEqual(values["CPU_CHECKED"], "1")
        self.assertEqual(values["COMPARE_SHA256"], "d" * 64)
        self.assertEqual(values["NETWORK_COMPATIBLE"], "1")
        for bad in (dict(network_compatible=False), dict(compare_sha256=""), dict(cpu_checked=False)):
            def unavailable(host, data, deadline):
                if data["action"] == "SOURCE":return source_profile()
                value=target_profile();value.update(bad);return value
            with self.subTest(bad=bad), self.assertRaises(collector.Unqualified):
                collector.collect(request(live="0"), unavailable)

    def test_semantic_proof_binds_both_network_snapshots_and_native_inventory(self):
        def observe(host, data, deadline):
            return source_profile() if data["action"] == "SOURCE" else target_profile()
        value = {x.tag: x.text or "" for x in ET.fromstring(collector.collect(request(), observe))}
        first = value["SEMANTIC_SHA256"]
        for name, changed in (("SOURCE_NETWORK_SHA256", "9"*64), ("TARGET_NETWORK_SHA256", "8"*64),
                              ("NIC_MATERIAL_SHA256", "7"*64), ("LIVE", "0"), ("CPU_CHECKED", "0")):
            successor=dict(value);successor[name]=changed
            with self.subTest(name=name):self.assertNotEqual(first,collector.semantic_sha256(successor))


class NetworkInputTests(unittest.TestCase):
    def test_nic_digest_matches_fixed_remote_framing_including_empty(self):
        ns={"__name__":"network_input_fixture"};exec(collector.REMOTE_PROGRAM,ns)
        for nics in ([],NICS,[*NICS,dict(NICS[0],NIC_ID="2",MAC="02:00:00:00:00:43")]):
            with self.subTest(count=len(nics)):
                self.assertEqual(collector.nic_material_sha256(nics),ns["nic_sha"](nics))
                self.assertEqual(collector.parse_request(request_xml(request(nics)))["NICS"],nics)
        self.assertNotEqual(collector.nic_material_sha256([]),collector.nic_material_sha256(NICS))

    def test_native_nic_identity_and_driver_scope_are_exact(self):
        mutations = [dict(NIC_ID="00"), dict(NETWORK_ID="-1"), dict(MAC="01:00:00:00:00:42"),
                     dict(MAC="00:00:00:00:00:00"), dict(MAC="02:00:00:00:AA:42"),
                     dict(BRIDGE="br/../else"), dict(BRIDGE="-command"), dict(BRIDGE="a"*16),
                     dict(BRIDGE="br:alias"),dict(VN_MAD="ovswitch"),dict(VN_MAD="802.1Q"),
                     dict(MTU="01450"),dict(MTU="67"),dict(MTU="65536"),dict(MTU="-1"),
                     dict(NIC_ALIAS="YES")]
        for change in mutations:
            nics=copy.deepcopy(NICS);nics[0].update(change)
            with self.subTest(change=change),self.assertRaises(collector.Unqualified):
                collector.validate_nics(nics)
        for nics in ([NICS[0],NICS[0]], [NICS[0],dict(NICS[0],NIC_ID="1")],
                     [dict(NICS[0],NIC_ID="1"),dict(NICS[0],MAC="02:00:00:00:00:43")], NICS*33):
            with self.subTest(nics=nics[:2]),self.assertRaises(collector.Unqualified):collector.validate_nics(nics)

    def test_nic_xml_cannot_reorder_duplicate_or_smuggle_fields(self):
        raw=request_xml()
        cases=[raw.replace(b'<NICS>',b'<NICS trusted="1">'),
               raw.replace(b'<NIC>',b'<NIC trusted="1">'),
               raw.replace(b'<MAC>',b'<MAC trusted="1">'),
               raw.replace(b'<NIC_ID>0</NIC_ID>',b'<NIC_ID>0</NIC_ID><NIC_ID>0</NIC_ID>'),
               raw.replace(b'<NIC_ID>0</NIC_ID><NETWORK_ID>100</NETWORK_ID>',b'<NETWORK_ID>100</NETWORK_ID><NIC_ID>0</NIC_ID>'),
               raw.replace(b'</NIC>',b'<NIC_ALIAS>YES</NIC_ALIAS></NIC>'),
               raw.replace(b'<NICS>',b'<NICS>unexpected'),
               raw.replace(b'<BRIDGE>br-rc-guest</BRIDGE>',b'<BRIDGE>br-rc-other</BRIDGE>')]
        for value in cases:
            with self.subTest(value=value[-150:]),self.assertRaises(collector.Unqualified):collector.parse_request(value)

    def test_no_nics_is_exact_absence_and_positive_mtu_is_canonical(self):
        self.assertEqual(collector.parse_request(request_xml(request([])))["NICS"],[])
        for mtu in ("0","68","1450","65535"):
            nics=[dict(NICS[0],MTU=mtu)]
            self.assertEqual(collector.parse_request(request_xml(request(nics)))["NICS"],nics)

    def test_maximum_supported_inventory_fits_fixed_xml_bound(self):
        nics=[dict(NICS[0],NIC_ID=str(i),MAC="02:00:00:00:01:%02x" % i) for i in range(32)]
        raw=request_xml(request(nics))
        self.assertLessEqual(len(raw),16384)
        self.assertEqual(collector.parse_request(raw)["NICS"],nics)



class ProcessLifetimeTests(unittest.TestCase):
    def test_local_and_remote_probe_die_with_parent(self):
        # Genuine local child lifetime proof. No SSH or libvirt is invoked.
        libc = ctypes.CDLL(None, use_errno=True)
        previous = ctypes.c_int()
        self.assertEqual(libc.prctl(37, ctypes.byref(previous), 0, 0, 0), 0)
        self.assertEqual(libc.prctl(36, 1, 0, 0, 0), 0)
        try:
            for mode in ("local", "remote"):
                with self.subTest(mode=mode), tempfile.TemporaryDirectory() as root:
                    pidfile = pathlib.Path(root) / "child.pid"
                    # Fixed source is imported in a separate single-threaded
                    # parent, which is then killed while its child is waiting.
                    program = """import importlib.machinery,importlib.util,sys,time
loader=importlib.machinery.SourceFileLoader('collector',sys.argv[1])
spec=importlib.util.spec_from_loader(loader.name,loader)
c=importlib.util.module_from_spec(spec);loader.exec_module(c)
child=[sys.executable,'-c','import os,pathlib,sys,time;pathlib.Path(sys.argv[1]).write_text(str(os.getpid()));time.sleep(30)',sys.argv[3]]
if sys.argv[2]=='local':c.bounded_process(child,b'',time.monotonic()+25,1024)
else:
 ns={'__name__':'fixture'};exec(c.REMOTE_PROGRAM,ns);ns['DEADLINE']=time.monotonic()+25;ns['run'](child)
"""
                    worker = subprocess.Popen([sys_executable(), "-c", program, str(PATH), mode, str(pidfile)], stdout=subprocess.PIPE, stderr=subprocess.PIPE)
                    child = None
                    try:
                        deadline = time.monotonic()+5
                        while time.monotonic()<deadline and not pidfile.exists():
                            if worker.poll() is not None:
                                self.fail("probe parent exited before lifetime check")
                            time.sleep(.01)
                        self.assertTrue(pidfile.exists())
                        child = int(pidfile.read_text())
                        worker.kill(); worker.communicate(timeout=3)
                        end = time.monotonic()+3
                        waited = status = 0
                        while time.monotonic()<end:
                            waited,status = os.waitpid(child, os.WNOHANG)
                            if waited:break
                            time.sleep(.01)
                        self.assertEqual(waited, child, "probe outlived its killed parent")
                        child = None
                        self.assertTrue(os.WIFSIGNALED(status))
                        self.assertEqual(os.WTERMSIG(status), signal.SIGKILL)
                    finally:
                        if worker.poll() is None:worker.kill()
                        worker.communicate()
                        if child is not None:
                            try:os.kill(child,signal.SIGKILL)
                            except ProcessLookupError:pass
                            try:os.waitpid(child,0)
                            except ChildProcessError:pass
        finally:
            self.assertEqual(libc.prctl(36, previous.value, 0, 0, 0), 0)

    def test_parent_race_refuses_before_exec(self):
        child = subprocess.run([sys_executable(), "-c", "print('should-not-run')"], preexec_fn=lambda: collector.child_parent_death_guard(0), stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=2)
        self.assertEqual(child.returncode,125)
        self.assertEqual(child.stdout,b"")


def sys_executable():
    import sys
    return sys.executable


class RemoteReadOnlyTests(unittest.TestCase):
    def setUp(self):
        self.ns = {"__name__": "ordinary_source_fixture"}
        exec(collector.REMOTE_PROGRAM, self.ns)
        self.ns["DEADLINE"] = time.monotonic()+10
        self.calls = []
        self.ns["boot"] = lambda: SOURCE_BOOT
        self.ns["safe_emulator"] = lambda value: value if value == "/usr/libexec/qemu-kvm" else (_ for _ in ()).throw(self.ns["Refused"]("EMULATOR_SCOPE"))
        def virsh(*args, stdin=b"", limit=262144):
            self.calls.append((args, stdin))
            if args == ("version", "--daemon"): return b"Running against daemon: 11.10.0\n"
            if args[0] == "domstate": return b"running\n"
            if args[0] == "domid": return b"7\n"
            if args[0] == "domuuid": return VM_UUID.encode()+b"\n"
            if args[0] == "dumpxml": return DOMAIN
            if args[0] == "qemu-monitor-command": return b'{"return":{"qemu":{"major":10,"minor":1,"micro":0},"package":"reviewed-build"}}'
            if args[0] == "domcapabilities": return CAPS
            if args[0] == "hypervisor-cpu-compare": return b"CPU is compatible\n"
            raise AssertionError("unexpected command " + repr(args))
        self.ns["virsh"] = virsh
        self.ns["run"] = lambda argv, **kwargs: b"QEMU emulator version 10.1.0 (reviewed-build)\n"
        self.ns["bridge"] = lambda name: dict(name=name,ifindex="8",type="1",flags="0x1003",operstate="up",carrier="1",mtu="1450")

    def req(self, action):
        return dict(action=action,host="rc01.candidate-lab.internal",vm_id=42,vm_uuid=VM_UUID,deploy_id=VM_UUID,domain_name="one-42",source=None,
                    live="1",nics=copy.deepcopy(NICS),nic_material_sha256=collector.nic_material_sha256(NICS))

    def observe(self, req):
        with mock.patch.object(self.ns["socket"], "gethostname", return_value=req["host"]):
            return self.ns["observe"](req)

    def test_running_domain_cpu_is_actual_and_target_compare_is_fixed(self):
        source = self.observe(self.req("SOURCE"))
        self.assertEqual(source["cpu_sha256"], hashlib.sha256(source["cpu_xml"].encode()).hexdigest())
        self.assertEqual(source["domain_sha256"], hashlib.sha256(DOMAIN).hexdigest())
        self.assertIn((("dumpxml", "--migratable", "one-42"), b""), self.calls)
        self.assertIn((("qemu-monitor-command", "one-42", '{"execute":"query-version"}'), b""), self.calls)
        req = self.req("TARGET"); req["source"] = source
        target = self.observe(req)
        self.assertTrue(target["compatible"])
        compare = [x for x in self.calls if x[0][0] == "hypervisor-cpu-compare"]
        self.assertEqual(len(compare),1)
        self.assertEqual(compare[0][0], ("hypervisor-cpu-compare", "/dev/stdin", "--virttype", "kvm", "--emulator", "/usr/libexec/qemu-kvm", "--arch", "x86_64", "--machine", "pc-q35-rhel9.6.0", "--error", "--validate"))
        self.assertEqual(compare[0][1], source["cpu_xml"].encode())
        self.assertFalse(any(x[0][0] in ("migrate", "define", "start", "qemu-agent-command", "cpu-models") for x in self.calls))

    def test_source_material_change_without_domain_restart_refuses(self):
        original=self.ns["virsh"]; reads=0
        def changed(*args,**kwargs):
            nonlocal reads
            if args[0]=="dumpxml":
                reads+=1
                return DOMAIN if reads==1 else DOMAIN.replace(b"EPYC",b"EPYC-v4")
            return original(*args,**kwargs)
        self.ns["virsh"]=changed
        with self.assertRaises(self.ns["Refused"]): self.observe(self.req("SOURCE"))

    def test_host_passthrough_or_ambiguous_cpu_never_compares(self):
        for old, new in ((b'mode="custom"', b'mode="host-passthrough"'),
                         (b'fallback="forbid"', b'fallback="allow"'),
                         (b'policy="require"', b'policy="force"'),
                         (b'</cpu>', b'<numa/></cpu>'),
                         (b'</cpu>', b'<model fallback="forbid">EPYC</model></cpu>')):
            with self.subTest(new=new), self.assertRaises(self.ns["Refused"]):
                self.ns["cpu_xml"](CPU.replace(old,new))
        with self.assertRaises(self.ns["Refused"]):
            self.ns["cpu_xml"](b'<!DOCTYPE cpu SYSTEM "file:///etc/passwd">'+CPU)

    def test_changed_domain_or_boot_or_incompatible_target_refuses(self):
        original=self.ns["virsh"]
        for selected, reply in (("domuuid", b"other\n"), ("domstate", b"paused\n")):
            self.ns["virsh"] = lambda *args, _selected=selected, _reply=reply, **kwargs: _reply if args[0]==_selected else original(*args,**kwargs)
            with self.subTest(selected=selected), self.assertRaises(self.ns["Refused"]): self.observe(self.req("SOURCE"))
        self.ns["virsh"] = original
        boots=iter([SOURCE_BOOT,TARGET_BOOT]);self.ns["boot"] = lambda:next(boots)
        with self.assertRaises(self.ns["Refused"]):self.observe(self.req("SOURCE"))
        self.ns["boot"]=lambda:SOURCE_BOOT
        source=self.observe(self.req("SOURCE"))
        def incompatible(*args,**kwargs):
            if args[0]=="hypervisor-cpu-compare":raise self.ns["Refused"]("PROBE_REFUSED")
            return original(*args,**kwargs)
        self.ns["virsh"]=incompatible
        req=self.req("TARGET");req["source"]=source
        with self.assertRaises(self.ns["Refused"]):self.observe(req)

    def test_source_exact_nic_set_and_supported_domain_semantics(self):
        original=self.ns["virsh"]
        variants=[DOMAIN.replace(INTERFACE,b''),DOMAIN.replace(INTERFACE,INTERFACE+INTERFACE),
                  DOMAIN.replace(b'02:00:00:00:00:42',b'02:00:00:00:00:43'),
                  DOMAIN.replace(b'bridge="br-rc-guest"',b'bridge="br-rc-other"'),
                  DOMAIN.replace(b'type="bridge"',b'type="network"'),
                  DOMAIN.replace(b'<model type="virtio"/>',b'<model type="e1000"/>'),
                  DOMAIN.replace(b'state="up"',b'state="down"'),
                  DOMAIN.replace(b'<devices>',b'<devices><hostdev/>')]
        for extra in (b'<virtualport type="openvswitch"/>',b'<vlan><tag id="10"/></vlan>',
                      b'<filterref filter="unobserved"/>',b'<bandwidth/>',b'<teaming/>',
                      b'<source bridge="br-rc-guest"/>',b'<unknown/>'):
            variants.append(DOMAIN.replace(b'</interface>',extra+b'</interface>'))
        for domain in variants:
            self.ns["virsh"] = lambda *args, _domain=domain, **kw: _domain if args[0]=="dumpxml" else original(*args,**kw)
            with self.subTest(domain=domain[-220:]),self.assertRaises(self.ns["Refused"]):self.observe(self.req("SOURCE"))
        self.ns["virsh"]=original

    def test_zero_native_nics_require_zero_actual_domain_interfaces(self):
        req=self.req("SOURCE");req["nics"]=[];req["nic_material_sha256"]=collector.nic_material_sha256([])
        with self.assertRaises(self.ns["Refused"]):self.observe(req)
        original=self.ns["virsh"]
        self.ns["virsh"] = lambda *args, **kw: DOMAIN.replace(INTERFACE,b'') if args[0]=="dumpxml" else original(*args,**kw)
        with mock.patch.dict(self.ns,bridge=lambda name: (_ for _ in ()).throw(AssertionError("no bridge observation exists for zero NICs"))):
            source=self.observe(req)
            self.assertEqual(source["bridge_mtus"],{})
            target=copy.deepcopy(req);target.update(action="TARGET",source=source)
            result=self.observe(target)
            self.assertTrue(result["network_compatible"])
        self.assertEqual(len(source["network_sha256"]),64)

    def test_cold_checks_network_versions_and_actual_cpu_comparison(self):
        req=self.req("SOURCE");req["live"]="0";source=self.observe(req)
        target=copy.deepcopy(req);target.update(action="TARGET",source=source)
        result=self.observe(target)
        self.assertTrue(result["network_compatible"])
        self.assertTrue(result["cpu_checked"])
        self.assertEqual(result["compare_sha256"],hashlib.sha256(b"CPU is compatible\n").hexdigest())
        self.assertEqual(sum(x[0][0]=="hypervisor-cpu-compare" for x in self.calls),1)
        self.ns["bridge"] = lambda name: (_ for _ in ()).throw(self.ns["Refused"]("BRIDGE_NOT_UP"))
        with self.assertRaises(self.ns["Refused"]):self.observe(target)
        self.assertEqual(sum(x[0][0]=="hypervisor-cpu-compare" for x in self.calls),1)

    def test_positive_and_absent_native_mtu_bind_actual_both_hosts(self):
        for native_mtu in ("1450","0"):
            req=self.req("SOURCE");req["nics"][0]["MTU"]=native_mtu;req["nic_material_sha256"]=collector.nic_material_sha256(req["nics"])
            source=self.observe(req);target=copy.deepcopy(req);target.update(action="TARGET",source=source)
            self.assertTrue(self.observe(target)["network_compatible"])
            bridge=self.ns["bridge"]
            self.ns["bridge"]=lambda name:dict(bridge(name),mtu="1500")
            with self.subTest(native_mtu=native_mtu),self.assertRaises(self.ns["Refused"]):self.observe(target)
            self.ns["bridge"]=bridge
        req=self.req("SOURCE");req["nics"][0]["MTU"]="1500";req["nic_material_sha256"]=collector.nic_material_sha256(req["nics"])
        with self.assertRaises(self.ns["Refused"]):self.observe(req)
        original=self.ns["virsh"]
        self.ns["virsh"] = lambda *args, **kw: DOMAIN.replace(b'size="1450"',b'size="1500"') if args[0]=="dumpxml" else original(*args,**kw)
        with self.assertRaises(self.ns["Refused"]):self.observe(self.req("SOURCE"))

    def test_missing_domain_mtu_does_not_invent_guest_mtu(self):
        original=self.ns["virsh"]
        self.ns["virsh"] = lambda *args, **kw: DOMAIN.replace(b'<mtu size="1450"/>',b'') if args[0]=="dumpxml" else original(*args,**kw)
        source=self.observe(self.req("SOURCE"))
        self.assertEqual(source["bridge_mtus"],{"br-rc-guest":"1450"})
        value=self.ns["interface"](ET.fromstring(INTERFACE.replace(b'<mtu size="1450"/>',b'')))
        self.assertEqual(value["mtu"],"0")

    def test_source_and_target_bridge_recreation_between_snapshots_refuses(self):
        initial=self.ns["bridge"];req=self.req("SOURCE")
        source=self.observe(req)
        for action in ("SOURCE","TARGET"):
            count=0
            def changing(name):
                nonlocal count
                count+=1
                return dict(initial(name),ifindex=str(8+count))
            self.ns["bridge"]=changing
            value=self.req(action)
            if action=="TARGET":value["source"]=source
            with self.subTest(action=action),self.assertRaises(self.ns["Refused"]):self.observe(value)
            self.assertEqual(count,2)
        self.ns["bridge"]=initial

    def test_network_hash_retains_actual_kernel_identity(self):
        source=self.observe(self.req("SOURCE"))
        bridge=self.ns["bridge"];self.ns["bridge"]=lambda name:dict(bridge(name),ifindex="9")
        changed=self.observe(self.req("SOURCE"))
        self.assertNotEqual(source["network_sha256"],changed["network_sha256"])
        self.assertEqual(source["domain_sha256"],changed["domain_sha256"])


class KernelBridgeTests(unittest.TestCase):
    def setUp(self):
        self.ns={"__name__":"kernel_bridge_fixture"};exec(collector.REMOTE_PROGRAM,self.ns)
        self.facts=dict(ifindex="8",type="1",flags="0x1003",operstate="up",carrier="1",mtu="1450")

    def test_kernel_bridge_requires_root_linux_bridge_up_carrier_and_mtu(self):
        def read_net(name,key):
            self.assertEqual(name,"br-rc-guest");return self.facts[key]
        self.ns["read_net"]=read_net
        good=types.SimpleNamespace(st_mode=stat.S_IFDIR|0o755,st_uid=0)
        with mock.patch.object(self.ns["os"],"stat",return_value=good) as observed:
            self.assertEqual(self.ns["bridge"]("br-rc-guest"),dict(name="br-rc-guest",**self.facts))
            observed.assert_called_once_with("/sys/class/net/br-rc-guest/bridge")
            for key,value in (("ifindex","0"),("type","2"),("flags","0x1002"),("operstate","down"),("carrier","0"),("mtu","67"),("mtu","01450")):
                original=self.facts[key];self.facts[key]=value
                with self.subTest(key=key),self.assertRaises(self.ns["Refused"]):self.ns["bridge"]("br-rc-guest")
                self.facts[key]=original
        for bad in (types.SimpleNamespace(st_mode=stat.S_IFREG|0o644,st_uid=0),
                    types.SimpleNamespace(st_mode=stat.S_IFDIR|0o777,st_uid=0),
                    types.SimpleNamespace(st_mode=stat.S_IFDIR|0o755,st_uid=1000)):
            with mock.patch.object(self.ns["os"],"stat",return_value=bad),self.assertRaises(self.ns["Refused"]):self.ns["bridge"]("br-rc-guest")
        with mock.patch.object(self.ns["os"],"stat",side_effect=FileNotFoundError),self.assertRaises(FileNotFoundError):self.ns["bridge"]("br-rc-guest")

    def test_sysfs_read_uses_only_fixed_leaf_and_validated_interface(self):
        with mock.patch("builtins.open",return_value=io.StringIO("1450\n")) as opened:
            self.assertEqual(self.ns["read_net"]("br-rc-guest","mtu"),"1450")
            opened.assert_called_once_with("/sys/class/net/br-rc-guest/mtu",encoding="ascii")
        for name,leaf in (("../etc","mtu"),("br-rc-guest","../../passwd"),("br:alias","mtu")):
            with mock.patch("builtins.open") as opened,self.assertRaises(self.ns["Refused"]):self.ns["read_net"](name,leaf)
            opened.assert_not_called()
        for bad in ("1450", "1450\nextra\n", "x"*129):
            with mock.patch("builtins.open",return_value=io.StringIO(bad)),self.assertRaises(self.ns["Refused"]):self.ns["read_net"]("br-rc-guest","mtu")


if __name__ == "__main__":
    unittest.main()
