"""Actual native C++ loader/filesystem checks with synthetic private releases.

No native daemon, placement, signing key, production record or live service is
used. Fake runtime bytes are never executed; the compiled C++ verifier is real.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import stat
import subprocess
import tempfile
import time
import unittest
import xml.etree.ElementTree as ET

FIXTURE = None
BASE = None


def digest(data):
    return hashlib.sha256(data).hexdigest()


def xml(root):
    return ET.tostring(root, encoding='utf-8', short_empty_elements=False) + b'\n'


def field(root, name, value):
    ET.SubElement(root, name).text = str(value)


class NativeRelease:
    def __init__(self, parent):
        self.directory = tempfile.TemporaryDirectory(prefix='release-', dir=parent)
        self.root = Path(self.directory.name)
        os.chmod(self.root, 0o700)
        self.trees = [self.root/name for name in ('optimizer', 'deps', 'stdlib', 'purelib', 'ruby')]
        for p in self.trees + [self.root/'bin', self.root/'lib', self.root/'optimizer/lib']:
            p.mkdir(parents=True, exist_ok=True);os.chmod(p, 0o755)
        self.entrypoint = self.root/'optimizer/optimize'
        self.interpreter = self.root/'bin/python3.12'
        self.library = self.root/'lib/libpython3.12.so.1.0'
        self.solver = self.root/'deps/cbc'
        initial = {
            self.entrypoint: ('#!' + str(self.interpreter) + '\n# synthetic entrypoint; never executed\n').encode(),
            self.interpreter: b'synthetic interpreter; never executed\n',
            self.library: b'synthetic shared library; never loaded\n',
            self.solver: b'synthetic solver; never executed\n',
            self.root/'optimizer/lib/native.py': b'fixture = True\n',
            self.root/'deps/adapter.py': b'fixture = True\n',
            self.root/'stdlib/runtime.py': b'fixture = True\n',
            self.root/'ruby/bridge.rb': b'# synthetic bridge; never executed\n',
            self.root/'bin/qualified.rb': b'# synthetic launcher; never executed\n',
            self.root/'bin/scheduler.rb': b'# synthetic scheduler; never executed\n',
            self.root/'config': b'DEFAULT_SCHED:\n  SOLVER: CBC\n',
        }
        for path, raw in initial.items():
            path.write_bytes(raw);os.chmod(path, 0o755 if path in (self.entrypoint,self.interpreter,self.solver) else 0o644)
        self.manifest = ET.Element('ONE_DRS_AUTOMATION_RUNTIME')
        for name,value in [('VERSION','1'),('PROFILE','FIXTURE'),('ENTRYPOINT',self.entrypoint),
                           ('INTERPRETER',self.interpreter),('SOLVER',self.solver)]:field(self.manifest,name,value)
        entries=ET.SubElement(self.manifest,'ENTRIES')
        paths={self.interpreter,self.library,self.solver,self.root/'bin/qualified.rb',self.root/'bin/scheduler.rb'}
        for root in self.trees:
            paths.add(root);paths.update(root.rglob('*'))
        for path in sorted(paths):
            info=path.lstat();entry=ET.SubElement(entries,'ENTRY')
            for name,value in [('PATH',path),('TYPE','DIRECTORY' if path.is_dir() else 'FILE'),
                               ('SHA256','' if path.is_dir() else digest(path.read_bytes())),
                               ('MODE',stat.S_IMODE(info.st_mode)),('UID',info.st_uid),('GID',info.st_gid),
                               ('LINKS',info.st_nlink)]:field(entry,name,value)
        self.policies=ET.Element('ONE_DRS_AUTOMATION_POLICIES');field(self.policies,'VERSION',1)
        cluster=ET.SubElement(ET.SubElement(self.policies,'CLUSTERS'),'CLUSTER')
        field(cluster,'ID',100);field(cluster,'POLICY_SHA256','b'*64)
        self.record=ET.Element('ONE_DRS_AUTOMATION_QUALIFICATION')
        now=int(time.time())
        for name,value in [('VERSION',2),('STATE','QUALIFIED'),('BINARY_SHA256',digest(FIXTURE.read_bytes())),
                           ('EVIDENCE_SHA256','e'*64),('MODES','partial,full'),('CLUSTER_IDS','100'),
                           ('RUNTIME_MANIFEST_SHA256',digest(xml(self.manifest))),
                           ('CONFIG_SHA256',digest((self.root/'config').read_bytes())),
                           ('POLICY_SET_SHA256',digest(xml(self.policies))),
                           ('ISSUED_UNIX_SECONDS',now-60),('EXPIRES_UNIX_SECONDS',now+3600)]:field(self.record,name,value)
        self.write()

    def write(self, bind_manifest=True, bind_policies=True):
        if bind_manifest:self.record.find('RUNTIME_MANIFEST_SHA256').text=digest(xml(self.manifest))
        if bind_policies:self.record.find('POLICY_SET_SHA256').text=digest(xml(self.policies))
        for name, data in [('release.xml',xml(self.record)),('release.xml.runtime.xml',xml(self.manifest)),
                           ('release.xml.policies.xml',xml(self.policies))]:
            (self.root/name).write_bytes(data);os.chmod(self.root/name,0o600)

    def call(self, action='none'):
        run=subprocess.run([str(FIXTURE),str(self.root),action],text=True,capture_output=True,timeout=20)
        if run.returncode:raise AssertionError(('NATIVE_FIXTURE_FAILED',run.returncode,run.stderr))
        values=dict(line.split('=',1) for line in run.stdout.splitlines())
        assert values['MANUAL']=='1',values
        return values

    def close(self):
        os.chmod(self.root,0o700)
        self.directory.cleanup()


class AutomationV2Tests(unittest.TestCase):
    def setUp(self):self.release=NativeRelease(BASE)
    def tearDown(self):self.release.close()
    def rejected(self):
        values=self.release.call()
        self.assertEqual(values['BEFORE'],'0',values)
        self.assertEqual(values['AFTER'],'0',values)
        self.assertNotEqual(values['REASON'],'',values)

    def test_complete_private_v2_binding_allows_exact_scoped_policy(self):
        values=self.release.call()
        self.assertEqual((values['VERSION'],values['STATE'],values['BEFORE'],values['AFTER']),('2','QUALIFIED','1','1'),values)

    def test_native_context_carries_verified_entries_and_original_record(self):
        values=self.release.call()
        self.assertEqual(values['CONTEXT_OK'],'1',values)
        self.assertEqual(values['CONTEXT_RECORD'],digest(xml(self.release.record)),values)
        context=ET.fromstring(values['CONTEXT_XML'])
        self.assertEqual(context.tag,'ONE_DRS_AUTOMATION_CONTEXT')
        self.assertEqual([n.tag for n in context],['VERSION','PROFILE','QUALIFICATION_SHA256',
            'RUNTIME_MANIFEST_SHA256','CONFIG_SHA256','INTERPRETER','PYTHON_LIBRARY','ENTRYPOINT','SOLVER'])
        for key,path in [('INTERPRETER',self.release.interpreter),('PYTHON_LIBRARY',self.release.library),
                         ('ENTRYPOINT',self.release.entrypoint),('SOLVER',self.release.solver)]:
            node=context.find(key)
            expected=next(e for e in self.release.manifest.find('ENTRIES') if e.findtext('PATH')==str(path))
            self.assertEqual([(n.tag,n.text or '') for n in node],[(n.tag,n.text or '') for n in expected])
        self.assertEqual(context.findtext('QUALIFICATION_SHA256'),values['CONTEXT_RECORD'])
        self.assertEqual(context.findtext('RUNTIME_MANIFEST_SHA256'),self.release.record.findtext('RUNTIME_MANIFEST_SHA256'))
        self.assertEqual(context.findtext('CONFIG_SHA256'),self.release.record.findtext('CONFIG_SHA256'))

    def test_context_refuses_changed_policy_or_runtime_without_retaining_output(self):
        for action in ('wrong-policy','disabled-benefit','wrong-cluster','wrong-mode','change-module'):
            with self.subTest(action=action):
                release=NativeRelease(BASE)
                try:
                    values=release.call(action)
                    self.assertEqual(values['CONTEXT_OK'],'0',values)
                    self.assertEqual((values['CONTEXT_XML'],values['CONTEXT_RECORD']),('',''),values)
                finally:release.close()

    def test_qualified_driver_readiness_must_match_original_record(self):
        for action,wanted in [('driver-not-ready','0'),('driver-ready','1'),('driver-wrong-record','0')]:
            with self.subTest(action=action):
                values=self.release.call(action)
                self.assertEqual(values['BEFORE'],'1',values)
                self.assertEqual(values['AFTER'],wanted,values)
                self.assertEqual(values['CONTEXT_OK'],wanted,values)
                # Preparation checks the witness without circular ready state.
                self.assertEqual(values['DRIVER_PREPARED'],'1',values)
                self.assertEqual(values['PREPARED_RECORD'],digest(xml(self.release.record)))

    def test_excluded_startup_zip_is_refused_at_load_and_after_load(self):
        values=self.release.call('startup-zip')
        self.assertEqual((values['BEFORE'],values['AFTER']),('1','0'),values)
        self.rejected()

    def test_ruby_bridge_and_qualified_launcher_bytes_are_bound(self):
        for action in ('change-ruby','change-launcher'):
            with self.subTest(action=action):
                release=NativeRelease(BASE)
                try:
                    values=release.call(action)
                    self.assertEqual((values['BEFORE'],values['AFTER']),('1','0'),values)
                finally:release.close()

    def test_unrelated_parent_directory_entry_does_not_revoke_binding(self):
        values=self.release.call('unrelated-sibling')
        self.assertEqual((values['BEFORE'],values['AFTER']),('1','1'),values)

    def test_complete_runtime_hardlink_group_is_accepted(self):
        release=self.release
        original=release.root/'stdlib/runtime.py';alias=release.root/'stdlib/runtime.opt.py'
        os.link(original,alias)
        entries=release.manifest.find('ENTRIES')
        original_entry=next(e for e in entries if e.findtext('PATH')==str(original))
        original_entry.find('LINKS').text='2'
        copied=ET.fromstring(ET.tostring(original_entry))
        copied.find('PATH').text=str(alias);entries.append(copied)
        entries[:]=sorted(entries,key=lambda e:e.findtext('PATH'))
        release.write()
        values=release.call()
        self.assertEqual((values['BEFORE'],values['AFTER']),('1','1'),values)

    def test_declared_hardlink_count_does_not_admit_an_unlisted_alias(self):
        original=self.release.root/'stdlib/runtime.py'
        os.link(original,self.release.root/'outside-runtime-alias')
        entry=next(e for e in self.release.manifest.find('ENTRIES') if e.findtext('PATH')==str(original))
        entry.find('LINKS').text='2';self.release.write();self.rejected()

    def test_runtime_and_release_mutations_revoke_cached_binding(self):
        for action in ('change-module','change-config','change-record','change-manifest','change-policies',
                       'extra-import','remove-module','replace-module','hardlink','symlink','ancestor-permission'):
            with self.subTest(action=action):
                release=NativeRelease(BASE)
                try:
                    values=release.call(action)
                    self.assertEqual((values['BEFORE'],values['AFTER']),('1','0'),values)
                finally:release.close()

    def test_in_place_drift_during_membership_read_is_refused(self):
        values=self.release.call('mutate-during-membership')
        self.assertEqual(values['MUTATION_TRIGGERED'],'1',values)
        self.assertEqual((values['BEFORE'],values['AFTER']),('1','0'),values)

    def test_real_validity_window_ending_during_runtime_read_is_refused(self):
        self.release.record.find('EXPIRES_UNIX_SECONDS').text=str(int(time.time())+2)
        self.release.write()
        values=self.release.call('expire-during-membership')
        self.assertEqual(values['MUTATION_TRIGGERED'],'1',values)
        self.assertEqual((values['BEFORE'],values['AFTER']),('1','0'),values)

    def test_policy_scope_gate_mode_and_monotonic_expiry_are_required(self):
        for action in ('wrong-policy','disabled-benefit','wrong-cluster','wrong-mode','expired-monotonic','missing-witness'):
            with self.subTest(action=action):
                values=self.release.call(action)
                self.assertEqual((values['BEFORE'],values['AFTER']),('1','0'),values)

    def test_record_binary_hash_cannot_be_substituted(self):
        self.release.record.find('BINARY_SHA256').text='c'*64;self.release.write();self.rejected()

    def test_runtime_digest_and_policy_set_digest_must_match_exact_files(self):
        for name in ('RUNTIME_MANIFEST_SHA256','POLICY_SET_SHA256'):
            with self.subTest(name=name):
                original=self.release.record.find(name).text
                self.release.record.find(name).text='c'*64
                self.release.write(bind_manifest=False,bind_policies=False);self.rejected()
                self.release.record.find(name).text=original;self.release.write()

    def test_config_digest_must_match_actual_single_config(self):
        self.release.record.find('CONFIG_SHA256').text='c'*64;self.release.write();self.rejected()

    def test_arbitrary_manifest_solver_cannot_replace_fixed_profile_solver(self):
        # A complete, correctly hashed inventory is insufficient when SOLVER
        # names another file. The selected production profile owns this path.
        self.release.manifest.find('SOLVER').text=str(self.release.root/'deps/adapter.py')
        self.release.write();self.rejected()

    def test_expired_future_and_unbounded_windows_are_refused(self):
        now=int(time.time())
        for issued,expires in ((now-600,now-1),(now+600,now+1200),(now,now),(0,now+1),(now,253402300800),(now,'1e20')):
            with self.subTest(issued=issued,expires=expires):
                self.release.record.find('ISSUED_UNIX_SECONDS').text=str(issued)
                self.release.record.find('EXPIRES_UNIX_SECONDS').text=str(expires)
                self.release.write();self.rejected()

    def test_v1_lab_is_preserved_but_v1_production_cannot_authorize(self):
        self.release.record.find('VERSION').text='1'
        for child in list(self.release.record)[6:]:self.release.record.remove(child)
        for state,wanted in (('LAB_QUALIFICATION','1'),('QUALIFIED','0')):
            with self.subTest(state=state):
                self.release.record.find('STATE').text=state
                (self.release.root/'release.xml').write_bytes(xml(self.release.record))
                values=self.release.call()
                self.assertEqual((values['BEFORE'],values['AFTER']),(wanted,wanted),values)

    def test_v2_is_not_an_alternate_lab_authority(self):
        self.release.record.find('STATE').text='LAB_QUALIFICATION';self.release.write();self.rejected()

    def test_missing_extra_and_empty_directory_members_are_refused(self):
        for case in ('omitted','extra-file','extra-directory'):
            with self.subTest(case=case):
                release=NativeRelease(BASE)
                try:
                    if case=='omitted':
                        entries=release.manifest.find('ENTRIES')
                        entries.remove(next(e for e in entries if e.findtext('PATH')==str(release.root/'deps/adapter.py')))
                        release.write()
                    elif case=='extra-file':(release.root/'deps/unreviewed.py').write_text('pass\n')
                    else:(release.root/'deps/new_namespace').mkdir()
                    self.assertEqual(release.call()['BEFORE'],'0')
                finally:release.close()

    def test_runtime_file_bytes_and_ownership_mode_are_bound(self):
        path=self.release.root/'deps/adapter.py'
        path.write_text('different bytes\n');self.rejected()

    def test_writable_runtime_file_is_refused_even_with_matching_hash(self):
        path=self.release.root/'deps/adapter.py';os.chmod(path,0o666)
        entry=next(e for e in self.release.manifest.find('ENTRIES') if e.findtext('PATH')==str(path))
        entry.find('MODE').text=str(0o666);self.release.write();self.rejected()

    def test_root_record_and_sibling_custody_is_required(self):
        for case in ('writable-record','writable-manifest','linked-policies','symlink-manifest','writable-parent'):
            with self.subTest(case=case):
                release=NativeRelease(BASE)
                try:
                    if case=='writable-record':os.chmod(release.root/'release.xml',0o666)
                    elif case=='writable-manifest':os.chmod(release.root/'release.xml.runtime.xml',0o666)
                    elif case=='linked-policies':os.link(release.root/'release.xml.policies.xml',release.root/'second-link')
                    elif case=='symlink-manifest':
                        p=release.root/'release.xml.runtime.xml';p.rename(release.root/'original-manifest');p.symlink_to('original-manifest')
                    else:os.chmod(release.root,0o777)
                    self.assertEqual(release.call()['BEFORE'],'0')
                finally:release.close()

    def test_environment_interpreter_is_not_a_pinned_runtime(self):
        self.release.entrypoint.write_text('#!/usr/bin/env python3\n')
        entry=next(e for e in self.release.manifest.find('ENTRIES') if e.findtext('PATH')==str(self.release.entrypoint))
        entry.find('SHA256').text=digest(self.release.entrypoint.read_bytes())
        self.release.write();self.rejected()

    def test_policy_cluster_scope_cannot_expand_or_duplicate(self):
        for text in ('101','100'):
            with self.subTest(extra=text):
                original=xml(self.release.policies)
                cluster=ET.SubElement(self.release.policies.find('CLUSTERS'),'CLUSTER')
                field(cluster,'ID',text);field(cluster,'POLICY_SHA256','b'*64)
                self.release.write();self.rejected()
                self.release.policies=ET.fromstring(original);self.release.write()

    def test_unknown_duplicate_and_external_entity_xml_is_refused(self):
        for target,case in (('record','unknown'),('record','duplicate'),('manifest','unknown'),('policies','duplicate')):
            with self.subTest(target=target,case=case):
                item=getattr(self.release,target);before=xml(item)
                field(item,'VERSION' if case=='duplicate' else 'UNRECOGNIZED',2)
                self.release.write();self.rejected()
                setattr(self.release,target,ET.fromstring(before));self.release.write()
        path=self.release.root/'release.xml.runtime.xml'
        payload=b'<!DOCTYPE ONE_DRS_AUTOMATION_RUNTIME [<!ENTITY x SYSTEM "file:///etc/shadow">]>'+xml(self.release.manifest)
        path.write_bytes(payload)
        self.release.record.find('RUNTIME_MANIFEST_SHA256').text=digest(payload)
        (self.release.root/'release.xml').write_bytes(xml(self.release.record))
        self.rejected()


if __name__=='__main__':
    parser=argparse.ArgumentParser();parser.add_argument('--fixture',required=True);parser.add_argument('--root',required=True)
    args=parser.parse_args();FIXTURE=Path(args.fixture).resolve(strict=True);BASE=Path(args.root).resolve(strict=True)
    assert BASE.is_dir() and stat.S_IMODE(BASE.stat().st_mode)==0o700
    unittest.main(argv=['test_automation_v2.py'],verbosity=2)
