#!/usr/bin/python3
"""Exercise the exact native managed move and crash-only security gate bodies.

Only the surrounding native pool/VM state and SystemDB/catalog reads are
fixtures. No provider, daemon, storage mutation, guest boot or migration is
executed. Full production translation units must be compiled separately.
"""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess


def function(source, signature):
    start = source.index(signature)
    return source[start:source.index("\n}\n", start) + 3]


PREAMBLE = r"""
#include <nlohmann/json.hpp>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>
#include <algorithm>
#include <cctype>
#include <climits>

struct VectorAttribute {
    std::map<std::string,std::string> values;
    std::string vector_value(const std::string& name) const {
        const auto i=values.find(name);
        return i==values.end() ? "" : i->second;
    }
};
struct HostShareCapacity { std::vector<int> nodes,pci; };
class VirtualMachine {
public:
    enum State { ACTIVE=3, POWEROFF=8, SUSPENDED=5, DONE=6 };
    enum LCM { RUNNING=3, UNKNOWN=16, PROLOG_MIGRATE_UNKNOWN=29,
               PROLOG_MIGRATE_POWEROFF=30, EPILOG=11, CLEANUP_DELETE=24 };
    State state=ACTIVE;
    LCM lcm=RUNNING;
    bool history=true, history_open=true, pending=false, driver=false, cleanup=false, previous_open=false,
         pinned=false,resched=false;
    int hid=1,cid=7,ds=2,id=42,sequence=0;
    HostShareCapacity capacity;
    VectorAttribute os{{{"FIRMWARE","UEFI"}}};
    std::vector<VectorAttribute*> raw;
    std::map<std::string,std::string> user;
    bool hasHistory() const {return history;}
    bool is_resched() const {return resched;}
    int history_sequence() const {return history ? sequence : -1;}
    bool is_history_open() const {return history && history_open;}
    bool hasPreviousHistory() const {return true;}
    State get_state() const {return state;}
    LCM get_lcm_state() const {return lcm;}
    bool capacity_admission_pending() const {return pending;}
    bool driver_request_pending() const {return driver;}
    bool cleanup_pending() const {return cleanup;}
    bool is_previous_history_open() const {return previous_open;}
    int get_hid() const {return hid;}
    int get_cid() const {return cid;}
    int get_ds_id() const {return ds;}
    int get_previous_ds_id() const {return ds;}
    int get_oid() const {return id;}
    std::string get_tm_mad() const {return "shared";}
    void get_capacity(HostShareCapacity& out) const {out=capacity;}
    bool is_pinned() const {return pinned;}
    const VectorAttribute* get_template_attribute(const std::string& name) const {
        return name=="OS" ? &os : nullptr;
    }
    void get_template_attribute(const std::string&,std::vector<VectorAttribute*>& out) const {out=raw;}
    void get_user_template_attribute(const std::string& field,std::string& out) const {
        auto i=user.find(field);out=i==user.end()?"":i->second;
    }
    bool checked_migration_supported(int,int,int,std::string&,bool=false) const;
};
class Host {
public:
    enum HostState { INIT=0, MONITORED=2, ERROR=3, DISABLED=4, OFFLINE=8 };
    int id=0,cid=7;
    HostState state=MONITORED;
    std::set<int> vms;
    HostState get_state() const {return state;}
    int get_cluster_id() const {return cid;}
    int get_oid() const {return id;}
    const std::set<int>& get_vm_ids() const {return vms;}
};
struct HostPool {
    std::map<int,Host> rows;
    std::unique_ptr<Host> get_ro(int id) {
        const auto i=rows.find(id);
        return i==rows.end()?nullptr:std::make_unique<Host>(i->second);
    }
};
struct Nebula {
    HostPool pool; bool pool_ready=true;
    static Nebula& instance(){static Nebula n;return n;}
    HostPool* get_hpool(){return pool_ready?&pool:nullptr;}
};
namespace one_util {
bool icasecmp(std::string a,std::string b) {
    for(auto& c:a)c=std::toupper(static_cast<unsigned char>(c));
    for(auto& c:b)c=std::toupper(static_cast<unsigned char>(c));
    return a==b;
}
}
namespace one_drs_shared_security {
using JSON=nlohmann::json;
enum Result {PRESENT=0,ABSENT=1,INVALID=-1};
bool config_bad=false,read_bad=false,catalog_profile=false,poweroff_pending=false;
JSON original_record=nullptr;
Result crash_result=ABSENT;
void configured(){if(config_bad)throw std::runtime_error("Invalid protected catalog");}
JSON load(const VirtualMachine&){if(read_bad)throw std::runtime_error("Native custody unreadable");return original_record;}
bool vm_profile(int){return catalog_profile;}
bool pending_poweroff(const VirtualMachine&,const JSON&){return poweroff_pending;}
std::string text(const JSON& j,const char* field){return j.at(field).get<std::string>();}
std::vector<int> required_writers(const JSON&){return {};}
void require(bool ok,const char* message){if(!ok)throw std::runtime_error(message);}
Result security_supported(const VirtualMachine&,int,std::string& error){
    if(crash_result==INVALID)error="Original crash state unavailable";
    return crash_result;
}
"""
CRASH_FIXTURE = r"""
}
struct Cluster {};
struct VirtualMachineManagerDriver {
    std::string tpm,raw;
    bool secure=false;
    void get_attribute(const VirtualMachine*,const Host*,const Cluster*,
            const char*,const char*,std::string& out)const{out=tpm;}
    void get_attribute(const VirtualMachine*,const Host*,const Cluster*,
            const char*,const char*,bool& out)const{out=secure;}
    void get_attribute(const VirtualMachine*,const Host*,const Cluster*,
            const char*,std::string& out)const{out=raw;}
    bool fenced_recovery_security_supported(const VirtualMachine*,const Host*,
            const Cluster*,std::string&)const;
};
"""
TESTS = r"""
int checks=0;
void check(bool value,const std::string& name){
    if(!value)throw std::runtime_error(name);
    ++checks;std::cout<<"PASS "<<name<<"\n";
}
void reset(){
    using namespace one_drs_shared_security;
    config_bad=read_bad=catalog_profile=poweroff_pending=false;
    original_record=nullptr;crash_result=ABSENT;
    auto& n=Nebula::instance();n.pool_ready=true;
    n.pool.rows={{1,Host{1,7,Host::MONITORED,{42}}},{2,Host{2,7,Host::MONITORED,{}}}};
}
int main(){
    using namespace one_drs_shared_security;
    try{
        std::string error;
        VirtualMachine vm;
        const auto move=[&](){return vm.checked_migration_supported(2,7,2,error);};
        reset();
        check(move(),"ordinary UEFI VM without crash enrollment can use managed migration");
        VirtualMachineManagerDriver driver;Cluster cluster;
        auto source=Nebula::instance().pool.get_ro(1);
        auto crash=[&](){return driver.fenced_recovery_security_supported(&vm,source.get(),&cluster,error);};
        check(!crash(),"unenrolled UEFI still denied abrupt-host recovery");
        vm.os.values["FIRMWARE"]="BIOS";
        check(move(),"ordinary BIOS managed migration");
        check(crash(),"explicit plain BIOS passes security-only crash gate; not a fence proof");
        driver.tpm="tpm-crb";
        check(move(),"TPM managed migration not forced through crash profile");
        check(!crash(),"unenrolled TPM still denied abrupt-host recovery");
        driver.tpm="";driver.secure=true;
        check(move(),"Secure Boot managed migration uses native lifecycle");
        check(!crash(),"unenrolled Secure Boot still denied abrupt-host recovery");
        driver.secure=false;
        vm.os.values["FIRMWARE"]="";
        check(move(),"implicit firmware is not a managed-move blocker");
        check(!crash(),"implicit firmware remains outside qualified crash-only profile");
        vm.os.values["FIRMWARE"]="UEFI";

        reset();catalog_profile=true;
        check(!move()&&error.find("contract")!=std::string::npos,"protected catalog VM cannot use ordinary managed migration");
        reset();original_record={{"attempts",JSON::array()}};
        check(!move(),"retained enrollment cannot be bypassed by removing catalog profile");
        reset();catalog_profile=true;poweroff_pending=true;
        check(!move(),"pending physical poweroff remains held");
        reset();read_bad=true;
        check(!move()&&error=="Native custody unreadable","unavailable durable custody fails closed");
        reset();config_bad=true;
        check(!move()&&error=="Invalid protected catalog","invalid configured catalog fails closed");

        reset();vm.lcm=VirtualMachine::UNKNOWN;
        check(!move(),"UNKNOWN workload cannot use managed migration");
        vm.lcm=VirtualMachine::RUNNING;
        reset();Nebula::instance().pool.rows[1].state=Host::ERROR;
        check(!move(),"stale RUNNING state on failed source cannot move as healthy");
        reset();Nebula::instance().pool.rows[1].state=Host::DISABLED;
        check(!move(),"disabled source cannot enter ordinary optimization or explicit move");
        check(!vm.checked_migration_supported(2,7,2,error,true),"disabled source without native resched flag held");
        vm.resched=true;
        check(vm.checked_migration_supported(2,7,2,error,true),"disabled native live maintenance source may evacuate");
        check(!move(),"resched flag alone cannot change ordinary move scope");
        Nebula::instance().pool.rows[2].state=Host::DISABLED;
        check(!vm.checked_migration_supported(2,7,2,error,true),"disabled maintenance destination held");
        reset();Nebula::instance().pool.rows[1].state=Host::ERROR;
        check(!vm.checked_migration_supported(2,7,2,error,true),"maintenance does not substitute for failed-source fencing");
        reset();Nebula::instance().pool.rows[1].state=Host::DISABLED;
        Nebula::instance().pool.rows[1].vms.clear();
        check(!vm.checked_migration_supported(2,7,2,error,true),"maintenance requires original accounting");
        vm.resched=false;
        reset();Nebula::instance().pool.rows[1].state=Host::OFFLINE;
        check(!move(),"offline source held");
        reset();Nebula::instance().pool.rows[2].state=Host::ERROR;
        check(!move(),"failed target held");
        reset();Nebula::instance().pool.rows[1].vms.clear();
        check(!move(),"missing original source membership held");
        reset();Nebula::instance().pool.rows[2].vms.insert(42);
        check(!move(),"duplicate target accounting held");
        reset();Nebula::instance().pool.rows[2].cid=9;
        check(!move(),"cross-cluster target held");
        reset();Nebula::instance().pool.rows[1].cid=9;
        check(!move(),"cross-cluster source held");
        reset();Nebula::instance().pool.rows.erase(1);
        check(!move(),"missing source snapshot held");
        reset();Nebula::instance().pool.rows.erase(2);
        check(!move(),"missing target snapshot held");
        reset();Nebula::instance().pool_ready=false;
        check(!move(),"missing host pool held");
        reset();vm.pending=true;
        check(!move(),"pending admission held");vm.pending=false;
        vm.driver=true;check(!move(),"pending driver held");vm.driver=false;
        vm.cleanup=true;check(!move(),"pending cleanup held");vm.cleanup=false;
        vm.previous_open=true;check(!move(),"previous open history held");vm.previous_open=false;
        vm.history=false;check(!move(),"missing source history held");vm.history=true;
        vm.history_open=false;check(!move(),"closed current source history held");vm.history_open=true;
        vm.sequence=-1;check(!move(),"negative History sequence held");
        vm.sequence=INT_MAX;check(!move(),"exhausted History sequence held");
        vm.sequence=INT_MAX-1;check(!move(),"no remaining rollback sequence held");
        vm.sequence=INT_MAX-2;check(move(),"last pair of History sequences can be used");
        vm.sequence=0;
        vm.pinned=true;check(!move(),"pinned VM held");vm.pinned=false;
        vm.capacity.pci.push_back(1);check(!move(),"PCI VM held");vm.capacity.pci.clear();
        vm.capacity.nodes.push_back(1);check(!move(),"NUMA VM held");vm.capacity.nodes.clear();
        check(!vm.checked_migration_supported(1,7,2,error),"same-host checked move refused");
        check(!vm.checked_migration_supported(2,7,3,error),"datastore-changing checked move refused");
        check(move()&&error.empty(),"healthy ordinary migration retains no stale failure");
        std::cout<<"CHECKS "<<checks<<"\n";
        return 0;
    }catch(const std::exception& e){std::cerr<<"FAIL "<<e.what()<<"\n";return 1;}
}
"""


def main():
    ap=argparse.ArgumentParser()
    ap.add_argument("--source",required=True,type=Path)
    ap.add_argument("--out",required=True,type=Path)
    args=ap.parse_args()
    source=args.source.resolve()
    out=args.out.resolve()
    out.mkdir(mode=0o700,parents=True,exist_ok=False)
    read=lambda name:(source/name).read_text()
    move=read("src/schedm/OneDRSMove.cc")
    checked=read("src/vm/VirtualMachine.cc")
    security=read("src/schedm/OneDRSSharedSecurity.cc")
    driver=read("src/vmm/VirtualMachineManagerDriver.cc")
    api=read("src/rm/api/VirtualMachineAPI.cc")
    plan=read("src/schedm/PlanManager.cc")
    vmm=read("src/vmm/VirtualMachineManager.cc")
    lcm=read("src/lcm/LifeCycleActions.cc")
    states=read("src/lcm/LifeCycleStates.cc")
    api_migrate=function(api,"Request::ErrorCode VirtualMachineAPI::migrate(")
    assert api_migrate.index("vm->history_sequence() > INT_MAX - 2") < api_migrate.index("vm->get_ds_id()")
    add_history=function(api,"int VirtualMachineAPI::add_history(")
    assert add_history.index("vm->history_sequence() == INT_MAX") < add_history.index("vm->add_history(")
    cancel=function(lcm,"bool LifeCycleManager::cancel_checked_migration(")
    assert cancel.index("vm->history_sequence() == INT_MAX") < cancel.index("hpool->del_checked_capacity")
    assert cancel.index("!vm->driver_request().token.empty()") < cancel.index("hpool->del_checked_capacity")
    rollback=function(states,"bool LifeCycleManager::revert_migrate_after_failure(")
    assert rollback.index("vm->history_sequence() == INT_MAX") < rollback.index("LifecycleContext")
    for signature in ("void LifeCycleManager::recover(", "void LifeCycleManager::retry("):
        recovery=function(lcm,signature)
        assert "vm->checked_capacity_pending()" in recovery.split("switch",1)[0]
        assert "VirtualMachine::CHECKED_MIGRATE_PENDING" in recovery.split("switch",1)[0]
    # Bind all twelve security refusal branches to their original native LCM
    # failure callback.  These are source assertions, not live driver calls.
    refusal_routes={
        "attach":("ATTACH","attach"), "detach":("DETACH","detach"),
        "snapshot_create":("SNAPSHOT_CREATE","snapshot_create"),
        "snapshot_revert":("SNAPSHOT_REVERT","snapshot_revert"),
        "snapshot_delete":("SNAPSHOT_DELETE","snapshot_delete"),
        "disk_snapshot_create":("DISK_SNAPSHOT_CREATE","disk_snapshot"),
        "disk_resize":("DISK_RESIZE","disk_resize"),
        "update_conf":("UPDATE_CONF","update_conf"),
        "attach_nic":("ATTACH_NIC","attach_nic"),
        "detach_nic":("DETACH_NIC","detach_nic"),
        "resize":("RESIZE","resize"), "backup":("BACKUP","backup"),
    }
    for method,(action,callback) in refusal_routes.items():
        body=function(vmm,"void VirtualMachineManager::trigger_"+method+"(")
        gate='if (!one_drs_shared_security::action_allowed(*vm, "'+action+'", shared_state_error))'
        refusal=body[body.index(gate):].split("}",1)[0]
        assert "Nebula::instance().get_lcm()->trigger_"+callback+"_failure(vid);" in refusal, method
        assert "return;" in refusal, method
    disk_resize=function(vmm,"void VirtualMachineManager::trigger_disk_resize(")
    assert "lcm->trigger_disk_resize_failure(vid);" in disk_resize.split("error_common:",1)[1]
    assert "trigger_disk_snapshot_failure" not in disk_resize
    resize=function(vmm,"void VirtualMachineManager::trigger_resize(")
    assert "Nebula::instance().get_lcm()->trigger_resize_failure(vid);" in resize.split("error_common:",1)[1]
    # Source binding checks: actual callers must use the common managed
    # boundary, and the distinct UNKNOWN route must retain its native checks.
    assert "one_drs_fenced_recovery::security_supported" not in move
    assert "vm->checked_migration_supported(target,s.cluster,s.datastore,detail)" in move
    assert "!recovery && !vm->checked_migration_supported" in plan
    assert "att.checked_plan_generation.empty() && !att.plan_action.generation.empty()" in api
    assert "one_drs_fenced_recovery::security_supported(*vm, hid" in api
    assert "one_drs_fenced_recovery::known_source(*vm, source_hid" in api
    bodies=[
        function(security,"bool action_allowed("),
        function(checked,"bool VirtualMachine::checked_migration_supported("),
        function(driver,"bool VirtualMachineManagerDriver::fenced_recovery_security_supported("),
    ]
    combined=PREAMBLE+bodies[0]+CRASH_FIXTURE+bodies[1]+bodies[2]+TESTS
    unit=out/"managed_move_scope.cc"
    unit.write_text(combined)
    binary=out/"managed_move_scope"
    subprocess.run(["g++","-std=c++17","-O0","-I"+str(source/"share/vendor"),
                    str(unit),"-o",str(binary)],check=True,timeout=60)
    r=subprocess.run([str(binary)],check=True,capture_output=True,text=True,timeout=15)
    (out/"checks.log").write_text(r.stdout)
    count=sum(line.startswith("PASS ") for line in r.stdout.splitlines())
    assert count==int(r.stdout.split("CHECKS ")[1].strip())
    receipt={"scope":"EXACT_PRODUCTION_FUNCTION_BODIES_WITH_EXPLICIT_NATIVE_POOL_AND_CUSTODY_FIXTURES",
             "checks_passed":count,"callsite_assertions_passed":6,
             "lifecycle_refusal_route_assertions_passed":12,"resize_failure_route_assertions_passed":2,
             "body_sha256":[hashlib.sha256(x.encode()).hexdigest() for x in bodies],
             "log_sha256":hashlib.sha256((out/"checks.log").read_bytes()).hexdigest(),
             "live_migration":False,"physical_fencing":False,"native_daemon":False}
    (out/"result.json").write_text(json.dumps(receipt,indent=2)+"\n")
    print(r.stdout,end="")
    print(json.dumps(receipt,sort_keys=True))


if __name__=="__main__":
    main()
