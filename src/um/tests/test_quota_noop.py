"""Compile the quota persistence method with a counting SQL test double."""

from pathlib import Path
import subprocess
import tempfile
import unittest


STUBS = r"""
#include <cassert>
#include <cstring>
#include <cstdlib>
#include <sstream>
#include <string>
using namespace std;
struct ObjectXML { static int validate_xml(const char*) { return 0; } };
template<class T> struct single_cb {
    T* output = nullptr;
    int count = 0;
    void set_callback(T* target) { output=target; }
    void unset_callback() { output=nullptr; }
    int get_affected_rows() const { return count; }
};
struct SqlDB {
    string row = "original";
    int rows = 1, reads = 0, writes = 0, releases = 0;
    char* escape_str(const string& body) { return strdup(body.c_str()); }
    void free_str(char* data) { free(data); }
    int exec_wr(ostringstream&) { ++writes; return 0; }
    int exec_rd(ostringstream&, single_cb<string>* cb) {
        ++reads; cb->count=rows; *cb->output=row; return 0;
    }
};
namespace one_drs_admission {
int write_poweroff_quota(SqlDB* db, ostringstream&, string, int, string, string, string)
{ ++db->releases; return 0; }
}
struct QuotasSQL {
    string previous_body="original", exact_release_write, desired="original";
    int oid=1;
    void to_xml_db(string& out) { out=desired; }
    string table() const { return "group_quotas"; }
    string table_names() const { return "group_oid,body"; }
    string table_oid_column() const { return "group_oid"; }
    int insert_replace(SqlDB*, bool, string&);
};
"""

TEST = r"""
int main() {
    QuotasSQL quota;
    SqlDB db;
    string error;
    assert(quota.insert_replace(&db,true,error)==0);
    assert(db.writes==0 && db.reads==1);
    for (int n: {0,2}) {
        db.rows=n;
        assert(quota.insert_replace(&db,true,error)!=0);
    }
    db.rows=1;
    db.row="modified";
    assert(quota.insert_replace(&db,true,error)!=0);
    assert(db.writes==0 && db.reads==4 && quota.previous_body=="original");
    db.row="original";
    quota.exact_release_write="named";
    assert(quota.insert_replace(&db,true,error)==0);
    assert(db.releases==1 && db.writes==0 && db.reads==5);
    quota.desired="modified";
    assert(quota.insert_replace(&db,true,error)!=0);
    assert(db.writes==1 && db.reads==6 && quota.previous_body=="original");
    db.row=quota.desired;
    assert(quota.insert_replace(&db,true,error)==0);
    assert(db.writes==2 && quota.previous_body=="modified");
    assert(quota.insert_replace(&db,false,error)==0);
    assert(db.writes==3);
    quota.previous_body.clear();
    assert(quota.insert_replace(&db,true,error)==0);
    assert(db.writes==4 && db.releases==1);
}
"""


class QuotaUpdate(unittest.TestCase):
    def test_exact_readback_and_write_routing(self):
        code = (Path(__file__).resolve().parents[1] / "QuotasSQL.cc").read_text()
        start = code.index("int QuotasSQL::insert_replace(")
        body = code[start:code.index("\n}", start) + 2]
        with tempfile.TemporaryDirectory() as tmp:
            binary = Path(tmp) / "quota_update"
            subprocess.run(["c++", "-std=c++17", "-x", "c++", "-", "-o", binary],
                           input=STUBS + body + TEST, text=True, check=True)
            subprocess.run([binary], check=True)


if __name__ == "__main__":
    unittest.main()
