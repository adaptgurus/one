#!/usr/bin/python3
"""Execute exact native lifecycle bodies with explicit storage/leadership doubles.

This is source-level control-flow/locking evidence. It does not qualify SQL,
Raft, a running daemon, physical capacity, or a hypervisor. The private native
runtime gate must independently prove idle startup against the built artifact.
"""
from pathlib import Path
import argparse
import hashlib
import json
import subprocess
import sys
import time


def function(text, signature):
    start = text.index(signature)
    end = text.index('\n}\n', start) + 3
    return text[start:end]


PREAMBLE = r'''
#include <algorithm>
#include <atomic>
#include <chrono>
#include <ctime>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <openssl/sha.h>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

struct RaftManager
{
    bool leader=true, solo=false;
    unsigned long long term=7;
    bool is_leader() const {return leader;}
    bool is_solo() const {return solo;}
    unsigned long long get_term() const {return term;}
};
struct VirtualMachinePool
{
    int reads=0;
    std::vector<int> pending;
    void get_pending(std::vector<int>& out) {++reads;out=pending;}
};
RaftManager test_raft;
VirtualMachinePool test_pool;
struct Nebula
{
    static Nebula& instance() {static Nebula singleton;return singleton;}
    RaftManager* get_raftm() {return &test_raft;}
    VirtualMachinePool* get_vmpool() {return &test_pool;}
};
namespace one_util
{
std::string sha256_digest(const std::string& value)
{
    unsigned char output[SHA256_DIGEST_LENGTH];
    SHA256(reinterpret_cast<const unsigned char*>(value.data()),value.size(),output);
    std::ostringstream out;
    for(auto byte:output)out<<std::hex<<std::setfill('0')<<std::setw(2)<<static_cast<int>(byte);
    return out.str();
}
}
namespace one_drs_admission
{
constexpr int OK=0, STORAGE_ERROR=-1, STALE=-2, BUSY=-3;
std::recursive_mutex guard;
void* database=reinterpret_cast<void*>(1);
std::atomic<bool> enabled{true};
bool poisoned=false;
const std::string instance(64,'a');
int nonces=0,reads=0,writes=0;
bool present=true,readable=true,writable=true;
bool exact_pending_local=false, control_compound_boundary=false;
std::string control_before,control_after,exact_body;
int barriers=0;
bool barrier_available=true,exact_readable=true;
bool same_term(unsigned long long term)
{return (test_raft.is_leader()||test_raft.is_solo())&&test_raft.get_term()==term;}
bool material_barrier(unsigned long long term)
{++barriers;return barrier_available&&same_term(term);}
struct ExactWrite
{
    std::string before_sha,after_sha;
    bool present() const {return !before_sha.empty();}
};
bool exact_row(const ExactWrite&,std::string& out)
{out=exact_body;return exact_readable;}
bool sha(const std::string& s)
{return s.size()==64&&std::all_of(s.begin(),s.end(),[](char c){return(c>='0'&&c<='9')||(c>='a'&&c<='f');});}
std::string nonce()
{std::ostringstream s;s<<std::hex<<std::setfill('0')<<std::setw(64)<<++nonces;return s.str();}
// Explicit persistence double: all fields changed by the actual current()
// body are retained. Production XML/SQL validation is a separate runtime gate.
struct State
{
    std::string process,epoch,phase="UNKNOWN",cause,uncertainty="NONE";
    unsigned long long term=0;
    std::string lease_state="NONE",action_state="NONE",cleanup_state="NONE";
    bool cleanup_forbidden=false;
    std::string generation,request_binding;
    int vm_id=-1;
    ExactWrite exact;
    std::string to_xml() const
    {
        std::ostringstream s;
        s<<process<<'|'<<term<<'|'<<epoch<<'|'<<phase<<'|'<<cause<<'|'<<uncertainty<<'|'
         <<lease_state<<'|'<<action_state<<'|'<<cleanup_state<<'|'<<cleanup_forbidden<<'|'
         <<generation<<'|'<<request_binding<<'|'<<vm_id<<'|'<<exact.before_sha<<'|'<<exact.after_sha;
        return s.str();
    }
};
State stored;
bool load_state(State& state,bool& found)
{++reads;found=present;if(!readable)return false;state=stored;return true;}
bool save_state(const State& state,bool insert=false,const std::string& expected="")
{
    ++writes;
    if(!writable||(insert?present:(!present||stored.to_xml()!=expected)))
    {poisoned=true;return false;}
    stored=state;present=true;return true;
}
'''

TIMER_SCAFFOLD = r'''
}
namespace one_drs_fenced_recovery
{
    int calls=0;
    bool repaired=false;
    // Explicit terminal-recovery fixture; no physical operation is performed.
    bool reconcile_pending(){++calls;return repaired;}
}
struct Log {enum {INFO};};
struct NebulaLog
{
    static void log(const char*,int,const char*) {}
    template<class F> static void ddebug(const char*,F) {}
};
struct SchedulerDriver
{
    int calls=0;
    void place() {++calls;}
};
SchedulerDriver test_driver;
struct SchedulerManager
{
    static constexpr int timer_period=1;
    std::mutex wnd_mtx;
    time_t wnd_start=0,last_place=time(nullptr),max_wnd_time=5,retry_time=5;
    unsigned int wnd_length=0,max_wnd_length=50;
    int driver_lookups=0;
    SchedulerDriver* get() {++driver_lookups;return &test_driver;}
    void timer_action();
};
'''

TESTS = r'''
namespace
{
int checks=0;
void check(bool ok,const char* name)
{if(!ok)throw std::runtime_error(name);++checks;std::cout<<"PASS "<<name<<'\n';}
void reset(bool previous_process=true)
{
    using namespace one_drs_admission;
    test_raft={};test_pool={};test_driver={};stored={};
    stored.process=previous_process?std::string(64,'b'):instance;
    stored.epoch=std::string(64,'c');stored.term=test_raft.term;stored.phase="STABLE";
    stored.cause="PRIOR_PERSISTED_NATIVE_STATE";
    present=readable=writable=true;poisoned=false;enabled=true;
    database=reinterpret_cast<void*>(1);reads=writes=nonces=barriers=0;
    exact_pending_local=control_compound_boundary=false;
    control_before.clear();control_after.clear();exact_body.clear();
    barrier_available=exact_readable=true;
    one_drs_fenced_recovery::calls=0;one_drs_fenced_recovery::repaired=false;
}
}
int main()
{
try
{
    using namespace one_drs_admission;
    std::string token,error,epoch;
    reset();
    check(!read_only_snapshot_token(token)&&writes==0,"read-only snapshot never initializes stale process authority");
    const auto old_epoch=stored.epoch;
    SchedulerManager idle;
    idle.timer_action();
    check(writes==1&&barriers==1&&stored.process==instance&&stored.term==test_raft.term&&stored.epoch!=old_epoch,
          "idle leader tick orders and publishes exactly its new process epoch");
    check(test_pool.reads==0&&one_drs_fenced_recovery::calls==0,
          "epoch reconciliation requires reload before scheduler work");
    check(stored.phase=="STABLE"&&stored.uncertainty=="NONE"&&stored.lease_state=="NONE"&&
          stored.cause=="LEADER_OR_PROCESS_CHANGED","idle process transition retains stable unowned facts");
    check(test_pool.pending.empty()&&idle.driver_lookups==0&&test_driver.calls==0,
          "idle epoch initialization does not create planning or workload activity");
    check(read_only_snapshot_token(token)&&writes==1,"fresh read-only snapshot sees actual initialized authority");
    const auto first_token=token,first_state=stored.to_xml();
    idle.timer_action();idle.timer_action();
    check(writes==1&&stored.to_xml()==first_state&&read_only_snapshot_token(token)&&token==first_token,
          "same-process idle ticks preserve epoch and do not rewrite authority");

    reset(false);present=false;SchedulerManager fresh;fresh.timer_action();
    check(writes==1&&present&&stored.cause=="INITIALIZED"&&stored.phase=="STABLE"&&read_only_snapshot_token(token),
          "new empty idle leader uses normal initialization");

    reset(false);read_only_snapshot_token(token);const auto previous_term_token=token;
    ++test_raft.term;SchedulerManager new_term;new_term.timer_action();
    check(writes==1&&stored.term==test_raft.term&&read_only_snapshot_token(token)&&token!=previous_term_token,
          "new leader term invalidates old coherent token through normal lifecycle");

    reset();test_raft.leader=false;const auto follower_before=stored.to_xml();
    SchedulerManager follower;follower.timer_action();
    check(reads==0&&writes==0&&stored.to_xml()==follower_before&&test_pool.reads==0,
          "follower timer does not read or mutate admission metadata");
    check(!read_only_snapshot_token(token)&&writes==0,"follower cannot publish a coherent leader token");
    test_raft.leader=true;++test_raft.term;follower.timer_action();
    check(writes==1&&stored.process==instance&&stored.term==test_raft.term&&read_only_snapshot_token(token),
          "follower becoming idle leader initializes through the same timer owner");

    reset();test_raft.leader=false;test_raft.solo=true;SchedulerManager solo;solo.timer_action();
    check(writes==1&&read_only_snapshot_token(token),"solo mode follows the existing legitimate leader guard");

    reset(false);stored.phase="UNKNOWN";stored.uncertainty="UNRELATED";
    const auto unresolved=stored.to_xml();SchedulerManager unknown;unknown.timer_action();
    check(writes==0&&stored.to_xml()==unresolved&&!read_only_snapshot_token(token)&&test_pool.reads==0,
          "same-process unresolved mutation remains closed without rewrite");
    reset();stored.phase="UPDATING";stored.uncertainty="OWNED";
    SchedulerManager interrupted;interrupted.timer_action();
    check(writes==1&&stored.phase=="UNKNOWN"&&stored.uncertainty=="OWNED"&&!read_only_snapshot_token(token),
          "process change preserves interrupted mutation uncertainty");
    const auto interrupted_state=stored.to_xml();interrupted.timer_action();
    check(writes==1&&stored.to_xml()==interrupted_state&&test_driver.calls==0,
          "later timer ticks cannot heal an unresolved mutation");

    reset(false);stored.lease_state="ACTIVE";stored.action_state="DISPATCH_AUTHORIZED";
    stored.generation=std::string(64,'d');stored.request_binding="original-request";stored.vm_id=42;
    const auto active=stored.to_xml();test_pool.pending={123};SchedulerManager owner;owner.timer_action();
    check(writes==0&&stored.to_xml()==active&&capture_start(epoch,error)==BUSY&&test_pool.reads==0&&test_driver.calls==0,
          "active same-process owner is neither rewritten nor bypassed by pending work");
    check(one_drs_fenced_recovery::calls==1,
          "terminal recovery remains reachable while new placement is busy");
    reset();stored.lease_state="ACTIVE";stored.action_state="DISPATCH_AUTHORIZED";stored.cleanup_state="DISPATCHED";
    stored.generation=std::string(64,'d');stored.request_binding="original-request";stored.vm_id=42;
    SchedulerManager old_owner;old_owner.timer_action();
    check(writes==1&&stored.lease_state=="INVALID"&&stored.action_state=="RECOVERY_REQUIRED"&&
          stored.cleanup_state=="INVALID"&&stored.cleanup_forbidden&&stored.vm_id==42&&
          stored.generation==std::string(64,'d')&&stored.request_binding=="original-request",
          "restart invalidates prior lease but retains exact unresolved owner lineage");
    check(capture_start(epoch,error)==BUSY&&test_driver.calls==0&&test_pool.reads==0,
          "invalidated prior active owner remains unavailable for new planning");

    reset(false);poisoned=true;SchedulerManager poison;poison.timer_action();
    check(writes==0&&!read_only_snapshot_token(token)&&test_driver.calls==0,
          "same-process ambiguous persistence is not cleared by idle timer");
    reset();readable=false;SchedulerManager unreadable;unreadable.timer_action();
    check(poisoned&&writes==0&&!read_only_snapshot_token(token),"unreadable admission state fails closed");
    reset();writable=false;const auto failed_before=stored.to_xml();SchedulerManager unwritable;unwritable.timer_action();
    check(poisoned&&writes==1&&stored.to_xml()==failed_before&&!read_only_snapshot_token(token)&&test_driver.calls==0,
          "failed process-epoch publication cannot create readiness");

    reset();std::vector<std::thread> workers;std::atomic<int> admitted{0},stale{0};
    for(int i=0;i<12;++i)workers.emplace_back([&]{
        std::string e,err;const int rc=capture_start(e,err);
        if(rc==OK)++admitted;else if(rc==STALE)++stale;
    });
    for(auto& worker:workers)worker.join();
    check(admitted==11&&stale==1&&writes==1&&barriers==1&&read_only_snapshot_token(token),
          "concurrent captures publish one epoch and force the reconciling caller to reload");

    reset();barrier_available=false;SchedulerManager no_barrier;no_barrier.timer_action();
    check(poisoned&&writes==0&&barriers==1&&test_pool.reads==0&&!read_only_snapshot_token(token),
          "failed ordering barrier prevents epoch publication and placement");

    reset(false);stored.exact.before_sha=one_util::sha256_digest("before");
    stored.exact.after_sha=one_util::sha256_digest("after");
    stored.phase="UPDATING";exact_body="after";
    SchedulerManager exact;exact.timer_action();
    check(writes==1&&barriers==1&&stored.phase=="STABLE"&&!stored.exact.present()&&
          stored.cause=="EXACT_NATIVE_WRITE_COMMITTED"&&test_pool.reads==0,
          "exact after-image acknowledgement reconciles once but requires reload");
    check(read_only_snapshot_token(token)&&capture_start(epoch,error)==OK,
          "reloaded exact reconciliation exposes a coherent new epoch");

    reset(false);stored.exact.before_sha=one_util::sha256_digest("before");
    stored.exact.after_sha=one_util::sha256_digest("after");
    stored.phase="UPDATING";exact_body="foreign";
    SchedulerManager foreign;foreign.timer_action();
    check(writes==0&&poisoned&&stored.exact.present()&&test_pool.reads==0,
          "foreign original row cannot clear an exact recovery marker");

    reset(false);control_before=stored.to_xml();stored.cause="AFTER";
    control_after=stored.to_xml();SchedulerManager control;control.timer_action();
    check(writes==1&&stored.cause=="CONTROL_ACK_RECONCILED_RELOAD_REQUIRED"&&
          control_before.empty()&&control_after.empty()&&test_pool.reads==0,
          "exact control acknowledgement is reconciled with reload required");

    reset();test_pool.pending={123};SchedulerManager pending;pending.last_place=0;pending.timer_action();
    check(writes==1&&pending.driver_lookups==0&&test_driver.calls==0,
          "pending work waits through initial authority reconciliation");
    pending.timer_action();
    check(writes==1&&pending.driver_lookups==1&&test_driver.calls==1,
          "ordinary pending-work placement reaches its existing driver after reload");
    std::cout<<"SOURCE_ONLY_CHECKS "<<checks<<'\n';return 0;
}
catch(const std::exception& error){std::cerr<<"FAIL "<<error.what()<<'\n';return 1;}
}
'''


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--source', required=True)
    parser.add_argument('--scheduler-source')
    parser.add_argument('--out', required=True)
    args = parser.parse_args()
    source = Path(args.source).resolve()
    admission = source / 'src/schedm/OneDRSAdmission.cc'
    scheduler = Path(args.scheduler_source).resolve() if args.scheduler_source else source / 'src/schedm/SchedulerManager.cc'
    texts = {str(p): p.read_text() for p in (admission, scheduler)}
    parts = [function(texts[str(admission)], name) for name in
             ('int current(', 'int capture_start(', 'bool read_only_snapshot_token(')]
    timer = function(texts[str(scheduler)], 'void SchedulerManager::timer_action()')
    out = Path(args.out).resolve()
    out.mkdir(mode=0o700, parents=False)
    generated = out / 'native_idle_admission_source_test.cc'
    generated.write_text(PREAMBLE + '\n'.join(parts) + TIMER_SCAFFOLD + timer + TESTS)
    binary = out / 'source-test'
    compile_args = ['g++', '-std=c++17', '-O1', '-Wall', '-Wextra', '-pthread', str(generated), '-lcrypto', '-o', str(binary)]
    started = time.time()
    build = subprocess.run(compile_args, capture_output=True, text=True, timeout=60)
    (out / 'compile.stdout').write_text(build.stdout)
    (out / 'compile.stderr').write_text(build.stderr)
    result = {'scope': 'EXACT_SOURCE_CONTROL_FLOW_WITH_EXPLICIT_IN_MEMORY_IO_AND_LEADERSHIP_DOUBLES',
              'actual_native_runtime_credit': False, 'physical_compatibility_credit': False,
              'source_files': [{'path': p, 'sha256': hashlib.sha256(text.encode()).hexdigest()} for p, text in texts.items()],
              'exact_function_sha256': [hashlib.sha256(x.encode()).hexdigest() for x in parts + [timer]],
              'generated_sha256': hashlib.sha256(generated.read_bytes()).hexdigest(),
              'harness_sha256': hashlib.sha256(Path(__file__).read_bytes()).hexdigest(),
              'compile_args': compile_args, 'compile_exit': build.returncode,
              'started_epoch': started, 'status': 'FAIL_RETAINED'}
    if build.returncode == 0:
        run = subprocess.run([str(binary)], capture_output=True, text=True, timeout=20)
        (out / 'run.stdout').write_text(run.stdout)
        (out / 'run.stderr').write_text(run.stderr)
        result.update(run_exit=run.returncode, checks=sum(x.startswith('PASS ') for x in run.stdout.splitlines()),
                      failure=run.stderr.strip())
        if run.returncode == 0:
            result['status'] = 'PASS_SOURCE_ONLY'
    result['elapsed_seconds'] = round(time.time() - started, 3)
    path = out / 'result.json'
    path.write_text(json.dumps(result, indent=2, sort_keys=True) + '\n')
    print(json.dumps({'path': str(path), 'sha256': hashlib.sha256(path.read_bytes()).hexdigest(), **result}, sort_keys=True))
    return 0 if result['status'] == 'PASS_SOURCE_ONLY' else 1


if __name__ == '__main__':
    sys.exit(main())
