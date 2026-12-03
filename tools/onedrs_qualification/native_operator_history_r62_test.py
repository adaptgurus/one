#!/usr/bin/env python3
"""Actual native history serialization block and material digest, private C++ fixtures."""
from pathlib import Path
import subprocess
import tempfile
import unittest

R=Path(__file__).resolve().parents[2]

class NativeOperatorHistory(unittest.TestCase):
    def test_original_read_and_write_use_one_digest(self):
        code=(R/"src/rm/xml-rpc/OneDRSOperatorXRPC.cc").read_text()
        info=code[code.index("        if (action == VMAction::INFO)\n        {"):code.index("        const string expected = params.getString(2);",code.index("        if (action == VMAction::INFO)\n        {"))]
        self.assertEqual(info.count("vmpool->get_ro(vid)"),1)
        self.assertLess(info.index("current_authorization(*current"),info.index("current->to_xml_operator(xml)"))
        self.assertIn("vm_digest(*current, material_sha",info)
        self.assertIn('tag("OPERATOR_SHA256", material_sha)',info)
        self.assertNotIn('project("vm_pool", xml',info)
        self.assertIn("before != after",info)
        cond=code[code.index("bool vm_condition("):code.index("enum class GroupAction")]
        self.assertIn("vm_digest(vm, actual",cond)

    def test_actual_history_projection_and_digest(self):
        source=(R/"src/vm/VirtualMachine.cc").read_text()
        start=source.index("    if ( hasHistory() && n_history > 0 )",source.index("string& VirtualMachine::to_xml_extended("))
        end=source.index("    oss <<",source.index('oss << "<HISTORY_RECORDS/>";',start)+len('oss << "<HISTORY_RECORDS/>";'))
        # Select only the native complete conditional block.
        block=source[start:source.index("\n    }",source.index('oss << "<HISTORY_RECORDS/>";',start))+6]
        self.assertIn("n_history == 2 && history && history->seq > 1",block)
        header=(R/"include/VirtualMachine.h").read_text()
        self.assertIn("return to_xml_extended(xml, 3, false);",header)
        op=(R/"src/rm/xml-rpc/OneDRSOperatorXRPC.cc").read_text()
        digest=op[op.index("bool vm_digest("):op.index("Request::ErrorCode current_authorization(")]
        fixture=r'''
#include "OneDRSMaterial.h"
#include <openssl/sha.h>
#include <iomanip>
#include <sstream>
#include <iostream>
#include <stdexcept>
using std::string; using std::ostringstream;
namespace fixture {
struct History {
    int seq; string body;
    string& to_xml(string& out) const {out=body;return out;}
};
int dumps=0;
struct Pool {
    void dump_history(string& out,int) {
        ++dumps;out="<HISTORY_RECORDS><HISTORY><SEQ>0</SEQ><HID>1</HID></HISTORY></HISTORY_RECORDS>";
    }
};
struct Nebula {
    static Nebula& instance(){static Nebula n;return n;}
    Pool* get_vmpool(){static Pool p;return &p;}
};
struct ObjectXML {
    string body;
    ObjectXML(const string& s):body(s){}
    void remove_nodes(const string&){}
    friend std::ostream& operator<<(std::ostream& out,const ObjectXML& x){return out<<x.body;}
};
struct VirtualMachine {
    History last{4,"<HISTORY><SEQ>4</SEQ><HID>2</HID><ETIME>0</ETIME></HISTORY>"};
    History prev{3,"<HISTORY><SEQ>3</SEQ><HID>1</HID><ETIME>7</ETIME></HISTORY>"};
    History* history=&last;
    History* previous_history=&prev;
    int oid=41;
    bool hasHistory()const{return history!=nullptr;}
    string body(int n_history)const{
        ostringstream oss;
        oss<<"<VM><ID>41</ID><STATE>3</STATE><TEMPLATE/><USER_TEMPLATE/>";
        HISTORY_BLOCK
        oss<<"</VM>";return oss.str();
    }
    string& to_xml(string& out)const{out=body(1);return out;}
    string& to_xml_operator(string& out)const{out=body(3);return out;}
};
namespace one_util {
string sha256_digest(const string& raw){
    unsigned char buf[SHA256_DIGEST_LENGTH];
    SHA256(reinterpret_cast<const unsigned char*>(raw.data()),raw.size(),buf);
    ostringstream out;
    for(unsigned char b:buf)out<<std::hex<<std::setw(2)<<std::setfill('0')<<int(b);
    return out.str();
}
}
bool digest(const string& raw){return raw.size()==64;}
DIGEST_FUNCTION
}
void check(bool ok,const char* why){if(!ok)throw std::runtime_error(why);}
int main(){
    fixture::VirtualMachine vm;
    string current,readback,material,error,sha;
    vm.to_xml(current);vm.to_xml_operator(readback);
    check(fixture::dumps==0,"operator history must use selected rows");
    check(readback.find("<SEQ>3</SEQ>")!=string::npos&&readback.find("<SEQ>4</SEQ>")!=string::npos,"operator retains current and previous");
    check(current.find("<SEQ>3</SEQ>")==string::npos,"CAS uses current history only");
    check(fixture::vm_digest(vm,sha,error),"original mutation digest unavailable");
    check(one_drs_material::project("vm_pool",readback,material,error),"extended projection unavailable");
    check(fixture::one_util::sha256_digest(material)!=sha,"R61 full-response digest mismatch reproduced");
    auto initial=sha;
    vm.prev.body="<HISTORY><SEQ>3</SEQ><HID>1</HID><ETIME>8</ETIME></HISTORY>";
    check(fixture::vm_digest(vm,sha,error)&&sha==initial,"historical-only change is not current CAS");
    vm.last.body="<HISTORY><SEQ>4</SEQ><HID>5</HID><ETIME>0</ETIME></HISTORY>";
    check(fixture::vm_digest(vm,sha,error)&&sha!=initial,"current placement change must change CAS");
    vm.body(2);check(fixture::dumps==1,"ordinary full info preserved");
    std::cout<<"PASS 7 native history/material checks\n";
}
'''
        fixture=fixture.replace("HISTORY_BLOCK",block).replace("DIGEST_FUNCTION",digest)
        with tempfile.TemporaryDirectory(prefix="onedrs-r62-operator-") as tmp:
            tmp=Path(tmp);cpp=tmp/"fixture.cc";exe=tmp/"fixture"
            cpp.write_text(fixture)
            flags=subprocess.check_output(["pkg-config","--cflags","--libs","libxml-2.0"],text=True).split()
            subprocess.run(["g++","-std=c++17","-ffunction-sections","-fdata-sections","-Wl,--gc-sections",
                            "-I"+str(R/"include"),str(cpp),str(R/"src/schedm/OneDRSMaterial.cc"),
                            *flags,"-lcrypto","-o",str(exe)],check=True,timeout=45)
            subprocess.run([str(exe)],check=True,timeout=10)

if __name__=="__main__":unittest.main(verbosity=2)
