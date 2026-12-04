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
struct VectorAttribute {};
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
 std::cout<<"CHECKS "<<checks<<"\n";
}
'''
        with tempfile.TemporaryDirectory(prefix="r66-native-domain-") as tmp:
            p=Path(tmp)
            (p/"OneDRSFailureDomain.h").write_bytes((ROOT/"include/OneDRSFailureDomain.h").read_bytes())
            (p/"Host.h").write_text(stub)
            (p/"test.cc").write_text(fixture)
            subprocess.run(["g++","-std=c++17","-Wall","-Wextra","-Werror","-I"+str(p),str(p/"test.cc"),"-o",str(p/"test")],check=True,timeout=45)
            subprocess.run([str(p/"test")],check=True,timeout=10)

    def test_actual_compliance_uses_exact_decoder(self):
        s=(ROOT/"src/schedm/OneDRSCompliance.cc").read_text()
        self.assertIn("one_drs_failure_domain::read(*host,fact.domain,explicit_label)",s)
        self.assertIn('fact.unknown = "FAILURE_DOMAIN_LABEL_INVALID"',s)
        self.assertIn("!malformed.empty() || policies.size() > 1",s)
        self.assertIn("if (fact.unknown.empty()) domains.emplace",s)

if __name__=="__main__":unittest.main(verbosity=2)
