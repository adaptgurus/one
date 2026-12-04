#!/usr/bin/env python3
"""Conditional legacy recovery source contract and exact History nonce codec."""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT=Path(__file__).resolve().parents[2]

class NativeRecoveryCAS(unittest.TestCase):
    def test_actual_rpc_uses_vm_lock_and_original_fence_gate(self):
        rpc=(ROOT/"src/rm/xml-rpc/OneDRSOperatorXRPC.cc").read_text()
        a=rpc.index("        if (action == VMAction::RECOVER)")
        b=rpc.index("        if (action == VMAction::RESCHED)",a)
        recover=rpc[a:b]
        self.assertIn('if (!att.is_admin())',recover)
        self.assertIn('if (!direct_recovery_configured())',recover)
        self.assertIn('VirtualMachine::RUNNING:VirtualMachine::UNKNOWN',recover)
        self.assertIn('live?Host::DISABLED:Host::ERROR',recover)
        self.assertIn('material!=expected',recover)
        self.assertIn('!one_drs_move::idle(vid)',recover)
        self.assertIn('!journal.idle(vid,-1)',recover)
        self.assertIn('!source->get_vm_ids().count(vid) || target->get_vm_ids().count(vid)',recover)
        self.assertIn('ds->get_type()!=Datastore::SYSTEM_DS || !ds->is_shared()',recover)
        self.assertIn('one_drs_production::recovery_owner(*host,*cluster,guardian)',recover)
        self.assertIn('LAYERSENTRY_ENROLLMENT_ID',(ROOT/'include/OneDRSProduction.h').read_text())
        self.assertIn('att.recovery_attempt_nonce=nonce;',recover)
        self.assertIn('migrate(vid,target_id,live,true,-1,live?0:2,att,validate)',recover)
        self.assertIn('vm("one.vm.onedrsrecoverchecked", "A:sisiiiiibss", VMAction::RECOVER, 11)',rpc)
        api=(ROOT/"src/rm/api/VirtualMachineAPI.cc").read_text()
        a=api.index("Request::ErrorCode VirtualMachineAPI::migrate(")
        b=api.index("Request::ErrorCode VirtualMachineAPI::disk_save_as(",a)
        migrate=api[a:b]
        self.assertLess(migrate.index("auto vm = vmpool->get(vid)"),migrate.index("scheduler_validate(*vm)"))
        self.assertLess(migrate.index("scheduler_validate(*vm)"),migrate.index("one_drs_fenced_recovery::security_supported"))
        self.assertLess(migrate.index("one_drs_fenced_recovery::known_source"),migrate.index("add_history(vm.get()"))
        self.assertLess(migrate.index("one_drs_shared_security::action_allowed"),migrate.index("add_history(vm.get()"))
        self.assertLess(migrate.index("group_pool->placement_guard"),migrate.index("add_history(vm.get()"))
        h=api[api.index("int VirtualMachineAPI::add_history("):]
        self.assertLess(h.index("vm->add_history("),h.index("vm->recovery_attempt_nonce(att.recovery_attempt_nonce)"))
        self.assertLess(h.index("vm->recovery_attempt_nonce(att.recovery_attempt_nonce)"),h.index("vmpool->upsert_checked_history(vm)"))
        self.assertNotIn("recovery_attempt_nonce", (ROOT/"src/vm/VirtualMachine.cc").read_text())

    def test_exact_history_codec_refuses_malformed_and_preserves_legacy(self):
        source=(ROOT/"src/vm/History.cc").read_text()
        expression=next(line.strip()[:-2].strip() for line in source.splitlines()
            if 'recovery_attempt_nonce.empty() ? ""' in line)
        start=source.index('    xpath(recovery_attempt_nonce,')
        end=source.index('    xpath(checked_plan_generation,',start)
        decoder=source[start:end]
        fixture=r'''
#include <string>
#include <iostream>
#include <stdexcept>
using namespace std;
struct Row {
    string recovery_attempt_nonce;
    string input;
    int occurrences=0;
    int xpath(string& out,const char*,const char*) {out=input;return 0;}
    int count_nodes(const char*)const{return occurrences;}
    int load(){
        DECODER
        return 0;
    }
    string xml()const{return EXPRESSION;}
};
int checks=0;
void check(bool ok,const char* why){if(!ok)throw runtime_error(why);++checks;cout<<"PASS "<<why<<"\n";}
int main(){
    Row row;
    check(row.load()==0&&row.xml().empty(),"legacy omission preserves material XML");
    row.input=string(64,'a');row.occurrences=1;
    check(row.load()==0&&row.xml()=="<RECOVERY_ATTEMPT_NONCE>"+row.input+"</RECOVERY_ATTEMPT_NONCE>","valid exact nonce round trip");
    row.occurrences=2;
    check(row.load()!=0,"duplicate native History nonce rejected");
    row.occurrences=1;
    for(const auto& bad:{string(63,'a'),string(65,'a'),string(64,'A'),string(64,'z'),string("<foreign>")}){
        row.input=bad;check(row.load()!=0,"malformed native nonce rejected");
    }
    cout<<"CHECKS "<<checks<<"\n";
}
'''
        fixture=fixture.replace("DECODER",decoder).replace("EXPRESSION",expression)
        with tempfile.TemporaryDirectory(prefix="r72-recovery-history-") as tmp:
            p=Path(tmp)
            (p/"test.cc").write_text(fixture)
            subprocess.run(["g++","-std=c++17","-Wall","-Wextra","-Werror",str(p/"test.cc"),"-o",str(p/"test")],check=True,timeout=45)
            subprocess.run([str(p/"test")],check=True,timeout=10)

if __name__=="__main__":unittest.main(verbosity=2)
