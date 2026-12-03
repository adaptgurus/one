#!/usr/bin/env python3
"""Native plan concurrency/timeout regression using exact production bodies.
No installed oned, VM actions or external authority.
"""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT=Path(__file__).resolve().parents[2]

def body(source, marker):
    start=source.index(marker)
    opening=source.index("{",start)
    depth=1
    end=opening+1
    while depth:
        if source[end]=="{":depth+=1
        elif source[end]=="}":depth-=1
        end+=1
    return source[start:end]

class NativeBudget(unittest.TestCase):
    def test_actual_native_budget_and_plan_timeout_lifecycle(self):
        plan=(ROOT/"src/schedm/Plan.cc").read_text()
        header=(ROOT/"include/Plan.h").read_text()
        manager=(ROOT/"src/schedm/PlanManager.cc").read_text()
        pieces="\n".join(body(plan,s) for s in ("void Plan::check_completed()","void Plan::timeout_actions(","bool Plan::action_finished("))
        pending=body(header,"bool execution_pending() const")
        footprint=body(manager,"bool dispatch_footprint(")
        fixture=r'''
#include "OneDRSDispatchBudget.h"
#include <algorithm>
#include <ctime>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>
using namespace one_drs_dispatch;
enum PlanState { NONE=-1, READY=0, APPLYING=1, DONE=2, ERROR=3, TIMEOUT=4 };
struct PlanAction {
    int v=1,h=2,ordinal=0;
    std::string op="migrate";
    PlanState status=READY;
    time_t stamp=0;
    int vm_id() const{return v;}
    int host_id() const{return h;}
    int id() const{return ordinal;}
    const std::string& operation() const{return op;}
    PlanState state()const{return status;}
    void state(PlanState s){status=s;}
    time_t timestamp()const{return stamp;}
    void timestamp(time_t t){stamp=t;}
};
struct Plan {
    int cluster=7;
    std::string gen=std::string(64,'a');
    PlanState _state=APPLYING;
    std::vector<PlanAction> _actions;
    int cid()const{return cluster;}
    const std::string& generation()const{return gen;}
    void check_completed();
    void timeout_actions(int timeout);
    bool action_finished(int id,PlanState state);
    EXECUTION_PENDING
};
struct Host { int cluster; int get_cluster_id()const{return cluster;} };
struct VirtualMachine {
    int h=1,c=7,previous=1,previous_c=7,plan=7,action=0;
    bool history=true,previous_history=true;
    std::string gen=std::string(64,'b');
    int get_hid()const{return h;}
    int get_cid()const{return c;}
    int get_previous_hid()const{return previous;}
    int get_previous_cid()const{return previous_c;}
    int plan_id()const{return plan;}
    int action_id()const{return action;}
    const std::string& plan_action_generation()const{return gen;}
    bool hasHistory()const{return history;}
    bool hasPreviousHistory()const{return previous_history;}
};
template<class T> struct Pool {
    std::map<int,T> rows;
    std::unique_ptr<T> get_ro(int id) const {
        auto it=rows.find(id);
        return it==rows.end()?nullptr:std::make_unique<T>(it->second);
    }
};
struct Nebula {
    Pool<Host> hosts;
    Pool<VirtualMachine> vms;
    static Nebula& instance(){static Nebula n;return n;}
    Pool<Host>* get_hpool(){return &hosts;}
    Pool<VirtualMachine>* get_vmpool(){return &vms;}
};
PLAN_FUNCTIONS
FOOTPRINT_FUNCTION
int count=0;
void check(bool ok,const char* label){
    if(!ok)throw std::runtime_error(label);
    ++count;
    std::cout<<"PASS "<<label<<"\n";
}
int main(){
    Budget b;
    Footprint inbound{1,1,7,2,7};
    check(b.include(inbound),"first native migration reserved");
    check(!b.allows({2,1,7,3,7},1,10),"outbound source limit across plans");
    check(!b.allows({2,3,7,2,7},1,10),"inbound destination limit across plans");
    check(!b.allows({1,-1,-1,4,8},10,10),"same VM cannot dispatch twice");
    check(b.allows({2,3,7,4,7},1,2),"one same-cluster action counted once");
    check(!b.allows({2,3,7,4,7},1,1),"cluster limit across global and optimize plans");
    check(b.allows({2,-1,-1,4,8},1,1),"unrelated cluster remains eligible");
    check(b.include({2,4,8,5,9}),"cross-cluster native action reserved");
    check(!b.allows({3,-1,-1,6,8},10,1),"source cluster counted for cross-cluster action");
    check(!b.allows({3,-1,-1,6,9},10,1),"target cluster counted for cross-cluster action");
    Budget same;
    check(same.include({9,5,7,5,7}),"same host counted once");
    check(same.allows({10,-1,-1,5,7},2,2),"same host action counts one slot");
    check(!same.include({11,5,7,5,8}),"same host conflicting cluster refused");
    check(!same.include({11,5,-1,6,7}),"missing source cluster refused");

    Plan p;
    PlanAction a;
    auto& n=Nebula::instance();
    n.hosts.rows={{1,{7}},{2,{7}},{3,{8}}};
    n.vms.rows.emplace(1,VirtualMachine{});
    Footprint f;
    check(dispatch_footprint(p,a,f)&&f==inbound,"ready action uses actual source and target");
    auto& vm=n.vms.rows[1];
    vm.h=2;vm.gen=p.gen;
    check(dispatch_footprint(p,a,f,nullptr,true)&&f==inbound,"started action uses previous source of same generation");
    vm.gen=std::string(64,'b');
    check(!dispatch_footprint(p,a,f,nullptr,true),"foreign target History cannot hide source");
    vm.gen=p.gen;vm.previous_history=false;
    check(!dispatch_footprint(p,a,f,nullptr,true),"missing previous History refused");
    vm.previous_history=true;vm.h=1;
    check(dispatch_footprint(p,a,f,nullptr,true)&&f==inbound,"source retained before History or after rollback");
    n.hosts.rows[1].cluster=9;
    check(!dispatch_footprint(p,a,f),"source cluster drift refused");
    n.hosts.rows[1].cluster=7;
    a.op="deploy";vm.history=false;
    check(dispatch_footprint(p,a,f)&&f.source==-1,"initial deployment needs only target");
    a.h=3;
    check(!dispatch_footprint(p,a,f),"foreign optimization cluster refused");
    p.cluster=-1;
    check(dispatch_footprint(p,a,f)&&f.target_cluster==8,"global PLACE charged to actual cluster");

    p._actions={{1,2,0,"migrate",APPLYING,time(nullptr)-10},{2,3,1,"migrate",READY,0}};
    p.timeout_actions(5);
    check(p._actions[0].state()==TIMEOUT,"expired native action marked TIMEOUT");
    p._actions[1].state(ERROR);
    p.check_completed();
    check(p._state==APPLYING&&p.execution_pending(),"timeout retains plan generation and custody");
    check(p.action_finished(0,DONE),"late original LCM completion accepted");
    p.check_completed();
    check(p._state==ERROR&&!p.execution_pending(),"resolved cohort retains sibling failure");
    p._state=TIMEOUT;p._actions={{1,2,0,"migrate",TIMEOUT,1}};
    check(p.execution_pending(),"historical terminal timeout still owns action");
    check(p.action_finished(0,ERROR),"historical exact completion can settle");
    p.check_completed();
    check(p._state==ERROR&&!p.execution_pending(),"historical original closure clears budget");
    p._state=APPLYING;p._actions={{1,2,0,"deploy",APPLYING,0}};
    p.timeout_actions(300);
    check(p._actions[0].state()==TIMEOUT,"missing durable timestamp held");
    p._actions[0].state(APPLYING);p._actions[0].timestamp(time(nullptr));
    p.timeout_actions(300);
    check(p._actions[0].state()==APPLYING,"fresh action not expired");
    std::cout<<"CHECKS "<<count<<"\n";
}
'''
        fixture=fixture.replace("EXECUTION_PENDING",pending).replace("PLAN_FUNCTIONS",pieces).replace("FOOTPRINT_FUNCTION",footprint)
        with tempfile.TemporaryDirectory(prefix="onedrs-r63-budget-") as temp:
            tmp=Path(temp);src=tmp/"test.cc";exe=tmp/"test"
            src.write_text(fixture)
            subprocess.run(["g++","-std=c++17","-Wall","-Wextra","-Werror","-I"+str(ROOT/"include"),str(src),"-o",str(exe)],check=True,timeout=45)
            subprocess.run([str(exe)],check=True,timeout=10)

    def test_actual_planmanager_budget_and_retention_callers(self):
        s=(ROOT/"src/schedm/PlanManager.cc").read_text()
        run=body(s,"void PlanManager::execute_plans()")
        self.assertLess(run.index("get_active_plans(plans) != 0"),run.index("one_drs_dispatch::Budget budget"))
        self.assertIn("PlanState::APPLYING && action.state()!=PlanState::TIMEOUT",run)
        self.assertLess(run.index("budget.include(footprint)"),run.index("execute_plan(*plan,budget)"))
        cycle=body(s,"void PlanManager::execute_plan(")
        self.assertLess(cycle.index("plan.timeout_actions"),cycle.index("budget.allows"))
        self.assertLess(cycle.index("budget.allows"),cycle.index("start_action(plan,*action,footprint)"))
        self.assertIn("action->state()==PlanState::TIMEOUT",cycle)
        self.assertIn('fail_ready_actions(plan,"Native API outcome is unresolved',cycle)
        start=body(s,"bool PlanManager::start_action(")
        self.assertIn("dispatch_footprint(plan,action,current,&vm)",start)
        self.assertIn("action.state(no_dispatch ? PlanState::ERROR : PlanState::TIMEOUT)",start)
        self.assertIn("no_dispatch && vm && !published",start)
        self.assertIn("no_dispatch && ra.group_placement_busy",start)
        delete=(ROOT/"src/rm/api/ClusterAPI.cc").read_text()
        self.assertIn("plan->generating() || plan->execution_pending()",body(delete,"Request::ErrorCode ClusterAPI::PlanDelete("))
        self.assertIn("plan->execution_pending()",body(delete,"int ClusterAPI::drop("))
        self.assertIn("cplan->execution_pending()",body(s,"void PlanManager::add_plan("))
        pool=(ROOT/"src/schedm/PlanPool.cc").read_text()
        self.assertIn("WHERE STATE IN (1,3,4)",pool)
        self.assertIn("return rc;",body(pool,"int PlanPool::get_active_plans("))

if __name__=="__main__":unittest.main(verbosity=2)
