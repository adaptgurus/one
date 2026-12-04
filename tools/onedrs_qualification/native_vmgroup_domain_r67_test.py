#!/usr/bin/env python3
"""Compile the actual VMGroup::check_placement body with private native fixtures."""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT=Path(__file__).resolve().parents[2]

class NativeVMGroupDomain(unittest.TestCase):
    def test_actual_guard_and_prefix(self):
        s=(ROOT/"src/vm_group/VMGroup.cc").read_text()
        body=s[s.index("int VMGroup::check_placement("):s.index("int VMGroup::observe_placement(")]
        stub=r'''
#pragma once
#include <map>
#include <string>
#include <vector>
struct SingleAttribute {
 std::string text;
 const std::string& value() const { return text; }
};
struct VectorAttribute {
 std::map<std::string,std::string> fields;
 const auto& value() const { return fields; }
};
struct Host {
 int id=0,cluster=7;
 std::map<std::string,std::vector<SingleAttribute>> scalar;
 std::map<std::string,std::vector<VectorAttribute>> vector;
 int get_oid()const{return id;}
 int get_cluster_id()const{return cluster;}
 void get_template_attribute(const std::string& name,std::vector<const SingleAttribute*>& out)const{
  auto it=scalar.find(name);if(it!=scalar.end())for(const auto& item:it->second)out.push_back(&item);
 }
 void get_template_attribute(const std::string& name,std::vector<const VectorAttribute*>& out)const{
  auto it=vector.find(name);if(it!=vector.end())for(const auto& item:it->second)out.push_back(&item);
 }
};
struct Cluster:Host {};
'''
        fixture=r'''
#include "OneDRSFailureDomain.h"
#include <bitset>
#include <memory>
#include <set>
#include <iostream>
#include <stdexcept>
using namespace std;
enum class VMGroupPolicy { NONE, AFFINED, ANTI_AFFINED };
struct VMGroupRole {
 int role_id;
 string role_name;
 VMGroupPolicy role_policy;
 set<int> members;
 int id()const{return role_id;}
 const string& name()const{return role_name;}
 VMGroupPolicy policy()const{return role_policy;}
 const set<int>& get_vms()const{return members;}
 size_t size_vms()const{return members.size();}
 bool check_host_affinity(int)const{return true;}
};
struct VMGroupRoles {
 static constexpr int MAX_ROLES=32;
 vector<VMGroupRole*> roles;
 auto begin()const{return roles.begin();}
 auto end()const{return roles.end();}
 VMGroupRole* get(const string& name)const{for(auto r:roles)if(r->name()==name)return r;return nullptr;}
 VMGroupRole* get(int id)const{for(auto r:roles)if(r->id()==id)return r;return nullptr;}
};
struct VMGroupRule {
 bitset<VMGroupRoles::MAX_ROLES> ids;
 VMGroupPolicy policy;
 using rule_set=vector<VMGroupRule>;
 const auto& get_roles()const{return ids;}
 VMGroupPolicy get_policy()const{return policy;}
 static void reduce(const rule_set& a,rule_set& b){b=a;}
};
template<class T>struct Pool {
 map<int,T> rows;
 unique_ptr<T> get_ro(int id)const{
  auto it=rows.find(id);return it==rows.end()?nullptr:make_unique<T>(it->second);
 }
};
struct Nebula {
 Pool<Host> hosts;Pool<Cluster> clusters;
 static Nebula& instance(){static Nebula n;return n;}
 Pool<Host>* get_hpool(){return &hosts;}
 Pool<Cluster>* get_clpool(){return &clusters;}
};
struct VMGroup {
 enum {PLACEMENT_INVALID=-1,PLACEMENT_UNAVAILABLE=-2,PLACEMENT_BUSY=-3};
 struct PlacementViolation {int vm_id,peer_vm_id;string code;};
 VMGroupRoles _roles;
 VMGroupRule::rule_set affined,anti;
 map<int,int> current;
 int check_consistency(string&){return 0;}
 int get_rules(VMGroupPolicy policy,VMGroupRule::rule_set& rules,string&){
  rules=policy==VMGroupPolicy::AFFINED?affined:anti;return 0;
 }
 int peer_placements(int vid,map<int,int>& out,string&,bool){
  out=current;out.erase(vid);return 0;
 }
 int check_placement(int,int,const string&,string&,int=-1,bool=true,
                      const map<int,int>* =nullptr,vector<PlacementViolation>* =nullptr);
};
GUARD_BODY
int checks=0;
void check(bool ok,const char* reason){if(!ok)throw runtime_error(reason);++checks;cout<<"PASS "<<reason<<"\n";}
int main(){
 auto& n=Nebula::instance();
 for(auto id:{1,2,3,4}){n.hosts.rows[id].id=id;n.hosts.rows[id].cluster=7;}
 n.hosts.rows[1].scalar["RACK"]={{"rack-a"}};
 n.hosts.rows[2].scalar["RACK"]={{"rack-a"}};
 n.hosts.rows[3].scalar["RACK"]={{"rack-b"}};
 n.clusters.rows[7].id=7;
 auto& c=n.clusters.rows[7];
 VMGroupRole role{0,"replica",VMGroupPolicy::ANTI_AFFINED,{41,42}};
 VMGroup g;g._roles.roles={&role};g.current={{42,2}};
 string err;
 vector<VMGroup::PlacementViolation> findings;
 check(g.check_placement(41,1,"replica",err)==0,"ordinary host-only anti-affinity remains available");
 check(g.check_placement(41,2,"replica",err,-1,true,nullptr,&findings)==0&&findings.size()==1,"ordinary explicit host rule finding unchanged");
 c.vector["ONE_DRS"]={{{{"FAILURE_DOMAIN_SPREAD","YES"},{"REQUIRE_FAILURE_DOMAIN_LABELS","NO"}}}};
 check(g.check_placement(41,1,"replica",err)!=0,"current different host same rack rejected");
 check(g.check_placement(41,3,"replica",err)==0,"different rack accepted");
 check(g.check_placement(41,1,"replica",err,-1,true,nullptr,&findings)!=0,"host-rule waiver cannot bypass configured spread");
 const map<int,int> prefix={{42,3}};
 check(g.check_placement(41,1,"replica",err,-1,true,&prefix)==0,"prior native action moves peer into distinct rack");
 check(g.check_placement(41,3,"replica",err,-1,true,&prefix)!=0,"prior native action into target rack rejected");
 check(g.check_placement(41,4,"replica",err)==0,"unlabeled host fallback allowed by current policy");
 c.vector["ONE_DRS"][0].fields["REQUIRE_FAILURE_DOMAIN_LABELS"]="YES";
 check(g.check_placement(41,4,"replica",err)!=0,"explicit required label cannot use fallback");
 n.hosts.rows[2].scalar["RACK"]={{"rack-a"},{"rack-b"}};
 check(g.check_placement(41,3,"replica",err)!=0,"malformed current peer topology refused");
 n.hosts.rows[2].scalar["RACK"]={{"rack-a"}};
 c.vector["ONE_DRS"].push_back({});
 check(g.check_placement(41,3,"replica",err)!=0,"ambiguous cluster policy refused");
 c.vector["ONE_DRS"].pop_back();
 // Inter-role anti-affinity uses the same existing native compare lambda.
 VMGroupRole a{0,"a",VMGroupPolicy::NONE,{41}},b{1,"b",VMGroupPolicy::NONE,{42}};
 g._roles.roles={&a,&b};VMGroupRule rule;rule.ids.set(0);rule.ids.set(1);rule.policy=VMGroupPolicy::ANTI_AFFINED;g.anti={rule};
 check(g.check_placement(41,1,"a",err)!=0,"inter-role same-domain anti-affinity refused");
 check(g.check_placement(41,3,"a",err)==0,"inter-role different domain allowed");
 g.current[42]=-1;
 check(g.check_placement(41,3,"a",err)==0,"unplaced peer remains unplaced");
 cout<<"CHECKS "<<checks<<"\n";
}
'''
        with tempfile.TemporaryDirectory(prefix="r67-native-vmgroup-") as tmp:
            p=Path(tmp)
            (p/"Host.h").write_text(stub)
            (p/"Cluster.h").write_text('#include "Host.h"\n')
            (p/"OneDRSFailureDomain.h").write_bytes((ROOT/"include/OneDRSFailureDomain.h").read_bytes())
            (p/"test.cc").write_text(fixture.replace("GUARD_BODY",body))
            subprocess.run(["g++","-std=c++17","-Wall","-Wextra","-Werror","-I"+str(p),str(p/"test.cc"),"-o",str(p/"test")],check=True,timeout=45)
            subprocess.run([str(p/"test")],check=True,timeout=10)

    def test_original_execution_callers_preserve_guard(self):
        plan=(ROOT/"src/schedm/PlanManager.cc").read_text()
        self.assertIn("error, limit, true, &prefix, move ? &findings : nullptr)",plan)
        api=(ROOT/"src/rm/api/VirtualMachineAPI.cc").read_text()
        self.assertIn("get_vmgrouppool()->placement_guard(*vm, hid,",api)
        self.assertIn("group_pool->placement_guard(*vm, hid, enforce,",api)
        group=(ROOT/"src/vm_group/VMGroupPool.cc").read_text()
        self.assertIn("held_group->check_placement(vm.get_oid(), target_hid,",group)
        self.assertIn("error,max_group_migrations,true,nullptr,&findings)",group)

if __name__=="__main__":unittest.main(verbosity=2)
