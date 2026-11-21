#!/usr/bin/python3
"""Execute exact native response/correlation bodies against real SQLite.

No daemon, RPC, live VM, consensus, release signature or production runtime is
qualified here. Leadership, locked cluster/pool access and the current runtime
qualification result are explicit test doubles. The selected admission state,
SQL, proof, hashing, one-shot correlation, SchedulerManager::_optimize,
PlanManager::finish_generate and Plan::generation_error bodies are unchanged
source bytes, with hashes retained in each result.
"""
from pathlib import Path
import argparse
import datetime
import hashlib
import json
import os
import subprocess
import time


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def function(text, signature):
    start = text.index(signature)
    return text[start:text.index("\n}\n", start) + 3]


LOG = r'''
#ifndef ONEDRS_RESPONSE_TEST_LOG_H
#define ONEDRS_RESPONSE_TEST_LOG_H
#include <sstream>
#include <string>
#include <unistd.h>
#include <csignal>
struct Log { enum MessageType { INFO, ERROR, DDEBUG, WARNING }; };
struct NebulaLog
{
    template<class T> static void log(const char*, Log::MessageType, const T&) {}
    template<class T> static void error(const char*, const T&) {}
};
#endif
'''

ENV = r'''
#ifndef ONEDRS_RESPONSE_TEST_ENV_H
#define ONEDRS_RESPONSE_TEST_ENV_H
#include "OneDRSAdmission.h"
#include "ObjectXML.h"
#include "NebulaLog.h"
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

// Pool/plan shape doubles are deliberately separate from the exact selected
// production correlation and response functions. No fake native receipt is
// published as live evidence.
enum class PlanState { NONE, READY };
struct Action
{
    int vm=42,host=2,ds=0;
    std::string op="migrate", eligibility;
    std::vector<std::pair<int,int>> networks;
    int vm_id() const { return vm; }
    int host_id() const { return host; }
    int ds_id() const { return ds; }
    const std::string& operation() const { return op; }
    const std::string& eligibility_sha256() const { return eligibility; }
    const auto& nics() const { return networks; }
};
struct Request
{
    std::string nonce,state="GENERATING",template_sha256,error,plan_generation;
};
class Plan
{
public:
    int cluster=100;
    std::vector<Action> _actions;
    PlanState _state=PlanState::NONE;
    bool _checked_execution=false;
    std::string _generation,policy,reply_nonce;
    Request _request;
    one_drs_admission::Proof proof;
    int cid() const { return cluster; }
    const auto& actions() const { return _actions; }
    const auto& admission_proof() const { return proof; }
    const std::string& response_nonce() const { return reply_nonce; }
    const std::string& template_sha256() const { return policy; }
    const Request& request() const { return _request; }
    bool generating() const { return !_request.nonce.empty() && _request.state=="GENERATING"; }
    void generation_error(const std::string& reason);
    bool accept_generated(const Plan&) { throw std::runtime_error("unexpected no-op publication in failure fixture"); }
    int from_xml(const std::string& raw)
    {
        ObjectXML xml;
        if (xml.update_from_str(raw)!=0 || xml.xpath(cluster,"/PLAN/ID",-2)!=0) return -1;
        xml.xpath(reply_nonce,"/PLAN/REQUEST_NONCE","");
        xml.xpath(policy,"/PLAN/TEMPLATE_SHA256","");
        _actions.clear(); proof={};
        if (xml.count_nodes("/PLAN/ACTION")) _actions.push_back(Action{});
        std::vector<xmlNodePtr> nodes; xml.get_nodes("/PLAN/ADMISSION_PROOF",nodes);
        if (nodes.size()>1) { ObjectXML::free_nodes(nodes); return -1; }
        if (!nodes.empty())
        {
            ObjectXML object(nodes.front()); std::ostringstream body; body<<object;
            std::string error; bool valid=proof.from_xml(body.str(),error);
            ObjectXML::free_nodes(nodes); if(!valid)return -1;
        }
        return 0;
    }
};
struct Cluster
{
    bool available=true,current=true;
    int locks=0,checks=0;
    std::string qualification( );
    std::string record=std::string(64,'a'),policy=std::string(64,'b');
    bool optimizer_qualification_context(std::string& xml,std::string& digest,std::string& error)
    {
        if(locks<=0)throw std::runtime_error("qualification callback lacks original cluster lock");
        ++checks; xml.clear();digest.clear();
        if(!current){error="explicit current runtime/config/policy test refusal";return false;}
        digest=record;error.clear();return true;
    }
    bool recommendations_qualified(std::string& error)
    {error.clear();return current;}
    const std::string& template_sha256()const{return policy;}
};
template<class T> class Locked
{
    T* value;
    int* count;
public:
    Locked(T* v,int* c=nullptr):value(v),count(c){if(value&&count)++*count;}
    Locked(Locked&& other):value(other.value),count(other.count){other.value=nullptr;}
    Locked(const Locked&)=delete;
    ~Locked(){if(value&&count)--*count;}
    explicit operator bool()const{return value!=nullptr;}
    T* operator->()const{return value;}
    T* get()const{return value;}
};
struct ClusterPool
{
    std::map<int,Cluster> entries;
    Locked<Cluster> get(int cid)
    {auto it=entries.find(cid);return it==entries.end()||!it->second.available?
        Locked<Cluster>(nullptr):Locked<Cluster>(&it->second,&it->second.locks);}
};
struct PlanPool
{
    std::map<int,Plan> entries;
    int updates=0;
    Locked<Plan> get(int cid)
    {auto it=entries.find(cid);return Locked<Plan>(it==entries.end()?nullptr:&it->second);}
    int update(Plan*){++updates;return 0;}
};
class PlanManager
{
public:
    ClusterPool* cluster_pool=nullptr;
    PlanPool* plan_pool=nullptr;
    int handoffs=0;
    void add_plan(const std::string&){++handoffs;}
    void finish_generate(int cid,const std::string& nonce,bool noop,const std::string& error);
};
struct RaftManager
{
    bool leader=true,solo=false;
    unsigned long long term=7;
    bool is_leader()const{return leader;}
    bool is_solo()const{return solo;}
    unsigned long long get_term()const{return term;}
};
class Nebula
{
public:
    RaftManager raft;
    ClusterPool clusters;
    PlanPool plans;
    PlanManager manager;
    Nebula(){manager.cluster_pool=&clusters;manager.plan_pool=&plans;}
    static Nebula& instance(){static Nebula n;return n;}
    RaftManager* get_raftm(){return &raft;}
    ClusterPool* get_clpool(){return &clusters;}
    PlanManager* get_planm(){return &manager;}
};
struct scheduler_msg_t
{
    int id;
    std::string state,body;
    int oid()const{return id;}
    const std::string& status()const{return state;}
    const std::string& payload()const{return body;}
};
namespace one_drs_move
{
extern bool handled;
inline bool scheduler_response(const std::string&,int){return handled;}
}
class SchedulerManager
{
public:
    void log_msg(scheduler_msg_t*){}
    void _optimize(std::unique_ptr<scheduler_msg_t> msg);
};
#endif
'''

PREAMBLE = r'''
#include "OneDRSAdmission.h"
#include "Nebula.h"
#include "NebulaUtil.h"
#include "Callbackable.h"
#include "ObjectXML.h"
#include "SqlDB.h"
#include <openssl/rand.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <climits>
#include <cctype>
#include <map>
#include <mutex>
#include <regex>
#include <set>
#include <vector>
namespace one_drs_admission
{
namespace
{
'''

TESTS = r'''
#include "Nebula.h"
#include "SqliteDB.h"
#include "NebulaUtil.h"
#include <iostream>
#include <stdexcept>
#include <thread>
namespace one_drs_admission
{
size_t test_pending_count();
bool test_pending(const std::string&);
void test_expire(const std::string&);
}
namespace one_drs_move { bool handled=false; }
namespace
{
int checks=0;
void check(bool value,const char* label)
{if(!value)throw std::runtime_error(label);++checks;std::cout<<"PASS "<<label<<'\n';}
const std::string Q(64,'a'),P(64,'b'),REQUEST(64,'c');
one_drs_admission::Proof mint(int cid=100,const std::string& qualification=Q,const std::string& mode="OPTIMIZE")
{
    using namespace one_drs_admission;
    std::string epoch,error;check(capture_start(epoch,error)==OK,"actual native epoch captured");
    InputBinding input;
    check(bind_input(mode,cid,epoch,"<SYNTHETIC_NATIVE_INPUT/>",input,error,qualification)==OK,
          "actual native original input minted");
    Plan plan;plan.cluster=cid;plan._actions.push_back(Action{});
    Proof proof;proof.input=input;proof.protection="UNPROTECTED";proof.steps=1;
    proof.outcome_sha256=outcome_sha256(plan);proof.automation_qualification_sha256=qualification;
    return proof;
}
std::string wire(const one_drs_admission::Proof* proof,int cid=100,const std::string& nonce="")
{
    return "<PLAN><ID>"+std::to_string(cid)+"</ID><TEMPLATE_SHA256>"+P+
        "</TEMPLATE_SHA256>"+(nonce.empty()?std::string():"<REQUEST_NONCE>"+nonce+"</REQUEST_NONCE>")+
        "<ACTION><VM_ID>42</VM_ID><HOST_ID>2</HOST_ID><DS_ID>0</DS_ID><OPERATION>migrate</OPERATION></ACTION>"+
        (proof?proof->to_xml():std::string())+"</PLAN>";
}
void send(const std::string& body,int cid=100,const std::string& status="SUCCESS")
{SchedulerManager scheduler;scheduler._optimize(std::unique_ptr<scheduler_msg_t>(new scheduler_msg_t{cid,status,body}));}
void checked_request()
{
    auto& p=Nebula::instance().plans.entries[100];p._request.nonce=REQUEST;p._request.state="GENERATING";
    p._request.template_sha256=P;p._generation=std::string(64,'d');p._actions.push_back(Action{});
}
}
int main(int argc,char** argv)
{
try
{
    using namespace one_drs_admission;
    check(argc==3,"finite source case and owned SQLite path supplied");
    const std::string mode=argv[1];
    SqliteDB db(argv[2],1000);
    std::ostringstream create("CREATE TABLE system_attributes (name VARCHAR(128) PRIMARY KEY, body MEDIUMTEXT)");
    check(db.exec_local_wr(create)==0,"real SQLite admission table created");enable(&db);
    auto& n=Nebula::instance();n.clusters.entries[100]={};n.clusters.entries[101]={};
    auto& cluster=n.clusters.entries[100];auto& manager=n.manager;
    std::string error;
    if(mode=="qualified")
    {
        auto p=mint();send(wire(&p));
        check(manager.handoffs==1,"exact native bound result reaches plan-manager handoff once");
        check(cluster.checks==1&&cluster.locks==0,"current qualification was checked with cluster lock and released");
        send(wire(&p));check(manager.handoffs==1,"accepted native original nonce cannot replay");
    }
    else if(mode=="missing"||mode=="missing_manual")
    {
        auto p=mint();if(mode=="missing_manual")cluster.record.clear();send(wire(nullptr));
        check(manager.handoffs==0,"missing proof cannot downgrade original qualified input");
        check(test_pending(p.input.nonce),"ambiguous original is retained rather than guessed or erased");
    }
    else if(mode=="late"||mode=="unknown_nonce"||mode=="failure"||mode=="malformed")
    {
        auto p=mint();auto concurrent=mint();
        if(mode=="late")send(wire(nullptr));
        else if(mode=="unknown_nonce"){auto wrong=p;wrong.input.nonce=std::string(64,'f');send(wire(&wrong));}
        else if(mode=="failure")send("original error has no trustworthy input nonce",100,"FAILURE");
        else send("<PLAN><ID>100</ID><ADMISSION_PROOF>bad</ADMISSION_PROOF></PLAN>");
        manager.handoffs=0;
        check(test_pending(p.input.nonce)&&test_pending(concurrent.input.nonce),"uncorrelated failure preserves both original identities");
        send(wire(&p));send(wire(&concurrent));
        check(manager.handoffs==0,"late exact replies cannot publish after ambiguous qualified response");
        check(!test_pending(p.input.nonce)&&!test_pending(concurrent.input.nonce),"each retained failed reply consumes only its own identity");
    }
    else if(mode=="runtime"||mode=="manual"||mode=="different_record"||mode=="legacy_upgrade")
    {
        auto p=mint(100,mode=="legacy_upgrade"?std::string():Q);
        if(mode=="runtime")cluster.current=false;
        else if(mode=="manual")cluster.record.clear();
        else if(mode=="different_record")cluster.record=std::string(64,'e');
        send(wire(&p));check(manager.handoffs==0,"current qualification mismatch cannot reach plan publication");
        check(!test_pending(p.input.nonce),"failed current verifier consumes original response once");
        cluster.current=true;cluster.record=p.automation_qualification_sha256;
        send(wire(&p));check(manager.handoffs==0,"restored current state cannot revive failed original response");
    }
    else if(mode=="scoping")
    {
        auto a=mint(),b=mint(),other=mint(101),fixed=mint(100,""),place=mint(-1,"","PLACE");
        send(wire(nullptr));check(test_pending_count()==5,"ambiguity does not broadly erase pending records");
        auto fresh=mint();send(wire(&fresh));send(wire(&other,101),101);
        check(manager.handoffs==2,"newly minted and other-cluster originals remain independently usable");
        check(accept_response("OPTIMIZE",100,fixed,fixed.outcome_sha256,error)==OK,
              "original empty-qualification fixed-move path remains unchanged");
        check(accept_response("PLACE",-1,place,place.outcome_sha256,error)==OK,"generic PLACE signature remains unchanged");
        send(wire(&a));send(wire(&b));check(manager.handoffs==2,"all older ambiguous qualified identities remain unpublishable");
    }
    else if(mode=="cross_scope")
    {
        auto own=mint(),other=mint(101);send(wire(&other,100));
        check(test_pending(other.input.nonce),"wrong transport resource cannot consume another cluster original");
        send(wire(&other,101),101);check(manager.handoffs==1,"correct other-cluster response still succeeds");
        send(wire(&own));check(manager.handoffs==1,"uncorrelated target-cluster response remains closed");
    }
    else if(mode=="checked_exact"||mode=="checked_ambiguous")
    {
        checked_request();auto p=mint();
        send(wire(nullptr,100,mode=="checked_exact"?REQUEST:std::string()));
        auto& plan=n.plans.entries[100];
        check(manager.handoffs==0,"unproved checked response never reaches plan acceptance");
        if(mode=="checked_exact")
        {
            check(plan._request.state=="ERROR"&&n.plans.updates==1,"exact native finish_generate closes only matching request");
            check(plan._actions.empty()&&plan._generation.empty(),"actual generation_error removes unproved proposal identity");
        }
        else check(plan.generating()&&n.plans.updates==0,"ambiguous checked request remains for existing timeout recovery");
        send(wire(&p,100,REQUEST));check(manager.handoffs==0,"late checked reply cannot revive failed input");
    }
    else if(mode=="legacy")
    {
        cluster.record.clear();auto p=mint(100,"");send(wire(&p));
        check(manager.handoffs==1&&cluster.checks==1,"legacy four-field ordinary proof remains valid only with empty current qualification");
    }
    else if(mode=="no_verifier")
    {
        auto p=mint();check(accept_response("OPTIMIZE",100,p,p.outcome_sha256,error)!=OK,
                           "original production input cannot use a legacy caller without verifier");
        check(!test_pending(p.input.nonce),"missing required verifier consumes failed original once");
    }
    else if(mode=="expired")
    {
        auto p=mint();test_expire(p.input.nonce);send(wire(&p));
        check(manager.handoffs==0&&!test_pending(p.input.nonce),"expired exact response is consumed and refused");
    }
    else if(mode=="fixed_route")
    {
        auto p=mint();one_drs_move::handled=true;send(wire(nullptr));one_drs_move::handled=false;
        send(wire(&p));check(manager.handoffs==1,"fixed-move routing still owns its envelope before ordinary ambiguity guard");
    }
    else throw std::runtime_error("unknown finite source lifecycle case");
    std::cout<<"SOURCE_NATIVE_SQL_CHECKS "<<checks<<'\n';return 0;
}
catch(const std::exception& error){std::cerr<<"FAIL "<<error.what()<<'\n';return 1;}
}
'''


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--source", type=Path, required=True)
    ap.add_argument("--out", type=Path, required=True)
    args = ap.parse_args()
    source, out = args.source.resolve(), args.out.resolve()
    assert not out.exists() and out.parent.is_dir()
    assert os.statvfs(out.parent).f_bavail * os.statvfs(out.parent).f_frsize > 15 * 1024**3
    out.mkdir(mode=0o700)
    stub = out / "explicit-test-doubles"; stub.mkdir(mode=0o700)
    (stub / "Nebula.h").write_text(ENV)
    (stub / "NebulaLog.h").write_text(LOG)
    a = (source / "src/schedm/OneDRSAdmission.cc").read_text()
    s = (source / "src/schedm/SchedulerManager.cc").read_text()
    pm = (source / "src/schedm/PlanManager.cc").read_text()
    plan = (source / "src/schedm/Plan.cc").read_text()
    selected = [a[a.index("constexpr const char* RECORD"):a.index("bool same_action(")],
                a[a.index("struct PendingInput"):a.index("\n}\n", a.index("struct PendingInput"))]]
    body = PREAMBLE + "\n".join(selected) + "\n}\n"
    signatures = ["void enable(", "std::string InputBinding::to_xml(", "std::string Proof::to_xml(",
                  "bool Proof::from_xml(", "int capture_start(", "int bind_input(",
                  "void abandon_input("]
    if "void reject_unbound_qualified_optimizer_response(" in a:
        signatures.append("void reject_unbound_qualified_optimizer_response(")
    signatures += ["int accept_response(", "std::string outcome_sha256("]
    functions = [function(a, sig) for sig in signatures]
    body += "\n".join(functions)
    body += "\nsize_t test_pending_count(){return inputs.size();}\n"
    body += "bool test_pending(const std::string& value){return inputs.count(value)==1;}\n"
    body += "void test_expire(const std::string& value){inputs.at(value).created-=std::chrono::minutes(16);}\n}\n"
    body += "\n".join([function(plan, "void Plan::generation_error("),
                         function(pm, "void PlanManager::finish_generate("),
                         function(s, "void SchedulerManager::_optimize(")])
    generated = out / "selected_native_response.cc"; generated.write_text(body)
    test = out / "native_response_test.cc"; test.write_text(TESTS)
    paths = [source / x for x in ["include/OneDRSAdmission.h", "src/schedm/OneDRSAdmission.cc",
             "src/schedm/SchedulerManager.cc", "src/schedm/PlanManager.cc", "src/schedm/Plan.cc",
             "src/sql/SqlDB.cc", "src/sql/SqliteDB.cc", "src/xml/ObjectXML.cc",
             "src/common/NebulaUtil.cc", "src/common/SSLUtil.cc"]]
    pins = {str(p): sha(p) for p in paths}
    result = {"schema": "onedrs.native-response-sql-source-qualification/v1",
              "started_utc": datetime.datetime.now(datetime.timezone.utc).isoformat(),
              "status": "FAIL_RETAINED", "source_pins": pins,
              "selected_function_sha256": [hashlib.sha256(x.encode()).hexdigest() for x in selected + functions],
              "harness_sha256": sha(__file__), "generated_sha256": sha(generated),
              "scope": "EXACT_SELECTED_NATIVE_RESPONSE_CORRELATION_AND_REAL_SQLITE_WITH_EXPLICIT_POOL_LEADERSHIP_AND_QUALIFICATION_DOUBLES",
              "daemon_execution": False, "full_runtime_witness_execution": False,
              "replicated_raft_credit": False, "native_rpc_calls": 0, "live_acceptance_credit": False,
              "production_ready": False, "steps": [], "cases": []}

    def run(name, argv, timeout, required=True):
        start = time.monotonic()
        with (out / (name + ".stdout")).open("xb") as stdout, (out / (name + ".stderr")).open("xb") as stderr:
            proc = subprocess.run(argv, stdout=stdout, stderr=stderr, timeout=timeout,
                                  env=dict(os.environ, LC_ALL="C", TZ="UTC"))
        row = {"name": name, "argv": [str(x) for x in argv], "exit_code": proc.returncode,
               "seconds": round(time.monotonic() - start, 3),
               "stdout_sha256": sha(out / (name + ".stdout")),
               "stderr_sha256": sha(out / (name + ".stderr"))}
        result["steps"].append(row)
        if required and proc.returncode: raise RuntimeError(name + " failed; original log retained")
        return row

    try:
        flags = ["g++", "-std=c++17", "-pthread", "-DSQLITE_DB", '-DGITVERSION="response-source-test"',
                 "-O0", "-ffunction-sections", "-fdata-sections", "-I" + str(source / "include"),
                 "-I" + str(source / "src/parsers"), "-I/usr/include/libxml2"]
        units = [("response", generated, True), ("sqldb", source / "src/sql/SqlDB.cc", True),
                 ("sqlite", source / "src/sql/SqliteDB.cc", True), ("xml", source / "src/xml/ObjectXML.cc", False),
                 ("util", source / "src/common/NebulaUtil.cc", False),
                 ("ssl", source / "src/common/SSLUtil.cc", False), ("test", test, True)]
        objects = []
        for name, path, doubles in units:
            obj = out / (name + ".o"); command = flags[:]
            if doubles: command.insert(1, "-I" + str(stub))
            run("compile-" + name, command + ["-c", str(path), "-o", str(obj)], 55)
            objects.append(str(obj))
        binary = out / "native-response-source-test"
        run("link", ["g++", "-pthread", *objects, "-Wl,--gc-sections", "-lxml2", "-lsqlite3",
                     "-lcrypto", "-lssl", "-lcrypt", "-lz", "-o", str(binary)], 30)
        cases = ["qualified", "missing", "missing_manual", "late", "unknown_nonce", "failure", "malformed",
                 "runtime", "manual", "different_record", "legacy_upgrade", "scoping", "cross_scope",
                 "checked_exact", "checked_ambiguous", "legacy", "no_verifier", "expired", "fixed_route"]
        for name in cases:
            row = run("case-" + name, [str(binary), name, str(out / (name + ".sqlite"))], 20, False)
            text = (out / ("case-" + name + ".stdout")).read_text()
            result["cases"].append({"name": name, "exit_code": row["exit_code"],
                                    "passed_checks": sum(x.startswith("PASS ") for x in text.splitlines()),
                                    "database_sha256": sha(out / (name + ".sqlite"))})
        result["status"] = "PASS_SOURCE_SQL_ONLY" if all(x["exit_code"] == 0 for x in result["cases"]) else "FAIL_SOURCE_CASES_RETAINED"
    except Exception as error:
        result["error"] = str(error)
    finally:
        result["source_unchanged"] = all(sha(p) == h for p, h in pins.items())
        if not result["source_unchanged"]: result["status"] = "FAIL_SOURCE_CHANGED"
        result["completed_utc"] = datetime.datetime.now(datetime.timezone.utc).isoformat()
        result["passed_cases"] = sum(x["exit_code"] == 0 for x in result["cases"])
        result["failed_cases"] = sum(x["exit_code"] != 0 for x in result["cases"])
        result["passed_checks"] = sum(x["passed_checks"] for x in result["cases"])
        p = out / "result.json"; p.write_text(json.dumps(result, indent=2, sort_keys=True) + "\n")
        print(json.dumps({"path": str(p), "sha256": sha(p), "status": result["status"],
                          "passed_cases": result["passed_cases"], "failed_cases": result["failed_cases"],
                          "passed_checks": result["passed_checks"], "error": result.get("error")}), flush=True)
    return 0 if result["status"].startswith("PASS_") else 1


if __name__ == "__main__":
    raise SystemExit(main())
