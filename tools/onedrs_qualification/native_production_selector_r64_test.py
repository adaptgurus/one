#!/usr/bin/env python3
"""Compile the exact production selector header with controlled native objects."""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT=Path(__file__).resolve().parents[2]

class NativeProduction(unittest.TestCase):
    def test_exact_native_selector_and_target(self):
        stub=r'''
#pragma once
#include <algorithm>
#include <cctype>
#include <map>
#include <string>
#include <vector>
struct SingleAttribute {
    std::string text;
    const std::string& value() const {return text;}
};
struct VectorAttribute {
    std::map<std::string,std::string> fields;
    const auto& value() const {return fields;}
};
struct Attributes {
    std::map<std::string,std::vector<SingleAttribute>> scalars;
    std::map<std::string,std::vector<VectorAttribute>> vectors;
    void get_template_attribute(const std::string& key,std::vector<const SingleAttribute*>& out) const {
        auto it=scalars.find(key);
        if(it!=scalars.end())for(auto& v:it->second)out.push_back(&v);
    }
    void get_template_attribute(const std::string& key,std::vector<const VectorAttribute*>& out) const {
        auto it=vectors.find(key);
        if(it!=vectors.end())for(auto& v:it->second)out.push_back(&v);
    }
};
struct Cluster:Attributes {int id=7;int get_oid()const{return id;}};
struct Host:Attributes {
    enum {MONITORED=2, ERROR=3, DISABLED=4};
    int state=MONITORED,cluster=7;
    int get_state()const{return state;}
    int get_cluster_id()const{return cluster;}
};
struct VirtualMachine:Attributes {
    template<typename T> void get_user_template_attribute(const std::string& key,T& out)const {
        get_template_attribute(key,out);
    }
};
namespace one_util{
inline std::string trim(std::string v){
    auto start=v.find_first_not_of(" \t\n");
    if(start==std::string::npos)return "";
    return v.substr(start,v.find_last_not_of(" \t\n")-start+1);
}
inline void toupper(std::string& v){
    for(auto& c:v)c=static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
}
}
'''
        fixture=r'''
#include "OneDRSProduction.h"
#include <iostream>
#include <stdexcept>
using namespace one_drs_production;
int checks=0;
void check(bool ok,const char* why){if(!ok)throw std::runtime_error(why);++checks;std::cout<<"PASS "<<why<<"\n";}
int main(){
    VirtualMachine vm; Host target; Cluster policy_cluster;
    std::string tag,error;
    const std::string key="LAYERSENTRY_ENVIRONMENT";
    check(environment(vm,tag)&&tag.empty()&&!selected(vm),"absent tag not production");
    vm.scalars[key]={{"production"}};
    check(selected(vm),"exact production scalar selected");
    vm.scalars[key]={{"production"},{"production"}};
    check(!selected(vm)&&!environment(vm,tag),"duplicate equal scalar refused");
    vm.scalars[key]={{"production"},{"development"}};
    check(!selected(vm),"conflicting scalar refused");
    vm.scalars[key]={{"production"}};vm.vectors[key]={{}};
    check(!selected(vm),"mixed scalar vector refused");
    vm.scalars.clear();
    check(!selected(vm),"vector only refused");
    vm.vectors.clear();
    for(const auto* value:{"Production"," production","production ","production-dev",""})
    {
        vm.scalars[key]={{value}};
        check(!selected(vm),"nonexact tag not selected");
    }
    vm.scalars[key]={{"production"}};
    check(scheduled_target(vm,target,policy_cluster,true,error),"ordinary unmarked target remains eligible");
    policy_cluster.vectors["ONE_DRS"]={{{{"PRODUCTION_ONLY","YES"}}}};
    check(!scheduled_target(vm,target,policy_cluster,true,error),"production target needs explicit readiness");
    target.scalars["DRS_READY"]={{"YES"}};
    check(scheduled_target(vm,target,policy_cluster,true,error),"ready exact production target");
    vm.scalars[key]={{"development"}};
    check(!scheduled_target(vm,target,policy_cluster,true,error),"nonproduction optimization refused");
    check(scheduled_target(vm,target,policy_cluster,false,error),"ordinary deployment or planned maintenance allowed");
    target.scalars["LAYERSENTRY_DRS_READY"]={{"NO"}};
    check(!scheduled_target(vm,target,policy_cluster,false,error),"explicit conflicting readiness dominates");
    target.scalars.erase("LAYERSENTRY_DRS_READY");
    target.state=Host::DISABLED;
    check(!scheduled_target(vm,target,policy_cluster,false,error),"disabled target never eligible");
    target.state=Host::ERROR;
    check(!scheduled_target(vm,target,policy_cluster,false,error),"failed target never eligible");
    target.state=Host::MONITORED;target.cluster=8;
    check(!scheduled_target(vm,target,policy_cluster,false,error),"foreign cluster refused");
    target.cluster=7;
    policy_cluster.vectors["ONE_DRS"].push_back({});
    check(!scheduled_target(vm,target,policy_cluster,false,error),"ambiguous native policy refused");
    const std::string pin="ONEDRS_BLOCKED";
    check(!migration_blocked(vm),"absent native migration exclusion remains ordinary");
    for(const auto* value:{"YES","true","1"," YES ","unknown"})
    {
        vm.scalars[pin]={{value}};
        check(migration_blocked(vm),"active or unknown exclusion holds");
    }
    for(const auto* value:{"NO","FALSE","0",""})
    {
        vm.scalars[pin]={{value}};
        check(!migration_blocked(vm),"explicit false or legacy empty exclusion allowed");
    }
    vm.scalars[pin]={{"NO"},{"YES"}};
    check(migration_blocked(vm),"duplicate native flag fails closed");
    vm.scalars.erase(pin);vm.vectors[pin]={{}};
    check(migration_blocked(vm),"vector flag fails closed");
    Host observed;
    Cluster native_policy;
    auto route=[&](const std::string& guard){return std::string(recovery_owner(observed,native_policy,guard));};
    check(route("")=="LEGACY_CONDITIONAL","ordinary legacy owner available");
    check(route("v1")=="HELD","guarded nonproduction legacy route held");
    check(route("unknown")=="HELD","invalid guardian never selects legacy");
    native_policy.vectors["ONE_DRS"]={{{{"PRODUCTION_ONLY","YES"}}}};
    check(route("")=="NATIVE_C3","unguarded production belongs to native C3");
    check(route("v1")=="NATIVE_C3","guarded production belongs to native C3");
    observed.scalars["LAYERSENTRY_ENROLLMENT_ID"]={{""}};
    check(enrollment_guard_required(observed),"partial enrollment marker is protected");
    check(route("")=="HELD","marked host missing guardian held");
    check(route("v1")=="NATIVE_C3","marked host with guardian uses C3");
    observed.scalars.clear();observed.vectors["LAYERSENTRY_SITE"]={{}};
    check(enrollment_guard_required(observed)&&route("")=="HELD","malformed enrollment marker held");
    observed.vectors.clear();observed.cluster=8;
    check(route("")=="HELD","foreign cluster owner held");
    observed.cluster=7;native_policy.vectors["ONE_DRS"].push_back({});
    check(route("")=="HELD","ambiguous native policy owner held");
    std::cout<<"CHECKS "<<checks<<"\n";
}
'''
        with tempfile.TemporaryDirectory(prefix="r64-native-production-") as d:
            d=Path(d)
            (d/"OneDRSProduction.h").write_bytes((ROOT/"include/OneDRSProduction.h").read_bytes())
            (d/"fixture.h").write_text(stub)
            for name in ("Cluster.h","Host.h","NebulaUtil.h","VirtualMachine.h"):
                (d/name).write_text('#include "fixture.h"\n')
            (d/"test.cc").write_text(fixture)
            subprocess.run(["g++","-std=c++17","-Wall","-Wextra","-Werror","-I"+str(d),str(d/"test.cc"),"-o",str(d/"test")],check=True,timeout=45)
            subprocess.run([str(d/"test")],check=True,timeout=10)

    def test_native_exclusion_at_actual_dispatch_and_checked_capacity(self):
        plan=(ROOT/"src/schedm/PlanManager.cc").read_text()
        self.assertIn('plan.cid()>=0 && action.operation()=="migrate" &&',plan)
        self.assertIn("one_drs_production::migration_blocked(*vm)",plan)
        locked=plan[plan.index("auto validate = [&](const VirtualMachine& vm)"):plan.index("Request::ErrorCode rc",plan.index("auto validate = [&](const VirtualMachine& vm)"))]
        self.assertIn("plan_id>=0 && vm_action==VMActions::MIGRATE_ACTION",locked)
        self.assertIn("one_drs_production::migration_blocked(vm)",locked)
        eligible=(ROOT/"include/OneDRSEligibility.h").read_text()
        self.assertIn("if (one_drs_production::migration_blocked(vm))",eligible)
        self.assertIn('return fail("STALE", "Native OneDRS migration exclusion',eligible)
        lcm=(ROOT/"src/lcm/LifeCycleActions.cc").read_text()
        self.assertIn("vm->checked_eligibility_sha256(), true, why",lcm)
        move=(ROOT/"src/schedm/OneDRSMove.cc").read_text()
        self.assertIn('migration_blocked(*vm))block(s,"VM_BLOCKED"',move)
        operator=(ROOT/"src/rm/xml-rpc/OneDRSOperatorXRPC.cc").read_text()
        self.assertIn("if (one_drs_production::migration_blocked(*vm))",operator)

    def test_native_recovery_ownership_is_read_only_and_shared(self):
        host=(ROOT/"src/rm/api/HostAPI.cc").read_text()
        a=host.index("Request::ErrorCode HostAPI::recovery_owner(")
        read=host[a:host.index("Request::ErrorCode HostAPI::shared_security(",a)]
        self.assertIn("basic_authorization(oid,att)",read)
        self.assertIn("hpool->get_ro(oid)",read)
        self.assertIn("one_drs_production::recovery_owner(*host,*cluster,guardian)",read)
        self.assertNotIn("->update(",read)
        self.assertNotIn("trigger_",read)
        self.assertNotIn("register_context",read)
        rpc=(ROOT/"src/rm/xml-rpc/RequestManagerXRPC.cc").read_text()
        self.assertIn('"one.host.onedrsrecoveryowner"',rpc)
        plan=(ROOT/"src/schedm/PlanManager.cc").read_text()
        self.assertIn("one_drs_production::enrollment_guard_required(*h)",plan)
        op=(ROOT/"src/rm/xml-rpc/OneDRSOperatorXRPC.cc").read_text()
        self.assertIn('one_drs_production::recovery_owner(*host,*cluster,guardian)',op)

    def test_actual_callers_reuse_production_predicate(self):
        m=(ROOT/"src/schedm/PlanManager.cc").read_text()
        self.assertIn("scheduled_target(*vm,*host,*cluster,selective,error)",m)
        self.assertIn("scheduled_target(vm,*target,*cluster,",m)
        self.assertIn("plan_id>=0 || degraded,policy_error",m)
        e=(ROOT/"include/OneDRSEligibility.h").read_text()
        self.assertIn('if (!one_drs_production::environment(vm, environment)) return "";',e)
        self.assertIn("scheduled_target(vm, target, cluster, true, error)",e)

if __name__=="__main__":unittest.main(verbosity=2)
