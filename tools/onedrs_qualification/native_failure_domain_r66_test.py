#!/usr/bin/env python3
"""Compile the exact native domain decoder with private typed template fixtures."""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT=Path(__file__).resolve().parents[2]

class FailureDomain(unittest.TestCase):
    def test_exact_native_header(self):
        stub=r'''
#pragma once
#include <map>
#include <string>
#include <vector>
struct SingleAttribute {
 std::string text;
 const std::string& value()const{return text;}
};
struct VectorAttribute {
 std::map<std::string,std::string> fields;
 const auto& value()const{return fields;}
};
struct Host {
 int get_oid()const{return 41;}
 std::map<std::string,std::vector<SingleAttribute>> scalar;
 std::map<std::string,std::vector<VectorAttribute>> vector;
 void get_template_attribute(const std::string& name,std::vector<const SingleAttribute*>& out)const{
  auto it=scalar.find(name);
  if(it!=scalar.end())for(const auto& item:it->second)out.push_back(&item);
 }
 void get_template_attribute(const std::string& name,std::vector<const VectorAttribute*>& out)const{
  auto it=vector.find(name);
  if(it!=vector.end())for(const auto& item:it->second)out.push_back(&item);
 }
};
'''
        fixture=r'''
#include "OneDRSFailureDomain.h"
#include <iostream>
#include <stdexcept>
using namespace one_drs_failure_domain;
int checks=0;
void check(bool ok,const char* label){if(!ok)throw std::runtime_error(label);++checks;std::cout<<"PASS "<<label<<"\n";}
int main(){
 Host h;
 std::string value;
 bool explicit_label=false;
 check(read(h,value,explicit_label)&&value=="host:41"&&!explicit_label,"ordinary host fallback");
 h.scalar["ZONE"]={{"zone-a"}};h.scalar["RACK"]={{"rack-b"}};
 check(read(h,value,explicit_label)&&value=="zone-a"&&explicit_label,"existing zone precedence");
 h.scalar["FAILURE_DOMAIN"]={{" rack-a "}};
 check(read(h,value,explicit_label)&&value=="rack-a"&&explicit_label,"explicit domain precedence");
 h.scalar["LAYERSENTRY_FAILURE_DOMAIN"]={{""}};
 check(read(h,value,explicit_label)&&value=="rack-a","empty higher alias retains lower domain");
 h.scalar["RACK"]={{"rack-a"},{"rack-a"}};
 check(!read(h,value,explicit_label)&&value.empty()&&!explicit_label,"duplicate identical lower alias rejected");
 h.scalar["RACK"]={{"rack-a"},{"rack-b"}};
 check(!read(h,value,explicit_label),"duplicate conflicting lower alias rejected");
 h.scalar["RACK"]={{"rack-a"}};
 h.vector["RACK"]={{}};
 check(!read(h,value,explicit_label),"mixed scalar and vector rejected");
 h.scalar.erase("RACK");
 check(!read(h,value,explicit_label),"vector-only alias rejected");
 h.vector.clear();
 h.scalar["RACK"]={{std::string(257,'a')}};
 check(!read(h,value,explicit_label),"oversize lower alias rejected");
 h.scalar["RACK"]={{"rack\tbad"}};
 check(!read(h,value,explicit_label),"interior control rejected");
 h.scalar.clear();
 h.scalar["RACK"]={{"rack-á"}};
 check(read(h,value,explicit_label)&&value=="rack-á","exact multibyte identity retained");
 h.scalar["RACK"]={{std::string(256,'a')}};
 check(read(h,value,explicit_label)&&value.size()==256,"maximum byte boundary accepted");
 Cluster cluster;
 bool spread=false, required=false;
 check(policy(cluster,spread,required)&&!spread&&!required,"legacy absent policy unchanged");
 cluster.vector["ONE_DRS"]={{{{"FAILURE_DOMAIN_SPREAD","YES"},{"REQUIRE_FAILURE_DOMAIN_LABELS","NO"}}}};
 check(policy(cluster,spread,required)&&spread&&!required,"explicit domain policy");
 cluster.vector["ONE_DRS"].push_back({});
 check(!policy(cluster,spread,required),"ambiguous cluster policy refused");
 cluster.vector["ONE_DRS"].pop_back();
 cluster.vector["ONE_DRS"][0].fields["REQUIRE_FAILURE_DOMAIN_LABELS"]="unknown";
 check(!policy(cluster,spread,required),"invalid policy flag refused");
 cluster.vector["ONE_DRS"][0].fields["REQUIRE_FAILURE_DOMAIN_LABELS"]="YES";
 check(policy(cluster,spread,required)&&spread&&required,"explicit labels requested");
 Host peer;
 h.scalar.clear();h.scalar["RACK"]={{"rack-a"}};
 peer.scalar["RACK"]={{"rack-a"}};
 check(!separate(h,peer,true),"same rack across hosts refused");
 peer.scalar["RACK"]={{"rack-b"}};
 check(separate(h,peer,true),"distinct rack admitted");
 peer.scalar.clear();
 check(!separate(h,peer,true),"missing required peer label refused");
 check(separate(h,peer,false),"ordinary host fallback retained");
 peer.scalar["RACK"]={{"rack-b"},{"rack-c"}};
 check(!separate(h,peer,false),"malformed peer never becomes distinct domain");
 std::cout<<"CHECKS "<<checks<<"\n";
}
'''
        with tempfile.TemporaryDirectory(prefix="r66-native-domain-") as tmp:
            p=Path(tmp)
            (p/"OneDRSFailureDomain.h").write_bytes((ROOT/"include/OneDRSFailureDomain.h").read_bytes())
            (p/"Host.h").write_text(stub)
            (p/"Cluster.h").write_text('#include "Host.h"\nstruct Cluster:Host {};\n')
            (p/"test.cc").write_text(fixture)
            subprocess.run(["g++","-std=c++17","-Wall","-Wextra","-Werror","-I"+str(p),str(p/"test.cc"),"-o",str(p/"test")],check=True,timeout=45)
            subprocess.run([str(p/"test")],check=True,timeout=10)

    def test_actual_compliance_uses_exact_decoder(self):
        s=(ROOT/"src/schedm/OneDRSCompliance.cc").read_text()
        self.assertIn("one_drs_failure_domain::read(*host,fact.domain,explicit_label)",s)
        self.assertIn('fact.unknown = "FAILURE_DOMAIN_LABEL_INVALID"',s)
        self.assertIn("one_drs_failure_domain::policy(*cluster,spread,require_labels)",s)
        self.assertIn("if (fact.unknown.empty()) domains.emplace",s)

if __name__=="__main__":unittest.main(verbosity=2)
