#include "Nebula.h"
#include "OneDRSAdmission.h"
#include "OneDRSMove.h"
#include "OneDRSOperatorJournal.h"
#include "NebulaUtil.h"
#include "SqliteDB.h"
#include <filesystem>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <thread>

namespace one_drs_admission
{
bool test_poisoned();
bool test_custody(int, long long, const std::string&, const std::string&, std::string&);
}
using namespace one_drs_move;
namespace
{
int checks=0;
void check(bool value,const char* label)
{if(!value)throw std::runtime_error(label);++checks;std::cout<<"PASS "<<label<<std::endl;}

// Real SystemDB and real SqliteDB. Only the final Raft transport is replaced by
// an isolated local database; the exact production admission raw-write body is
// still called. These tests do not claim daemon or consensus qualification.
class ObservedDB : public SqliteDB
{
public:
    explicit ObservedDB(const std::string& path):SqliteDB(path,1000){}
    int writes=0,hot_inserts=0,archive_inserts=0,hot_updates=0,quota_writes=0;
    bool lose_compound_open_ack=false,lose_compound_close_ack=false;
    bool lose_hot_ack=false,lose_archive_read=false,read_fault=false,lose_operator_ack=false,lose_custody_ack=false;
    int exec_wr(std::ostringstream& cmd) override
    {
        return one_drs_admission::raw_write(this,cmd,[&]
        {
            const auto sql=cmd.str();
            const bool move=sql.find("ONE_DRS_MOVE_V1_")!=std::string::npos;
            const bool archive=move&&sql.find("_NONCE_")!=std::string::npos;
            const bool insert=sql.rfind("INSERT INTO",0)==0;
            ++writes;
            if(sql.rfind("INSERT INTO user_quotas",0)==0)++quota_writes;
            const bool state_update=sql.rfind("UPDATE system_attributes SET body='",0)==0 &&
                sql.find("WHERE name='ONE_DRS_MATERIAL_ADMISSION_V1'")!=std::string::npos;
            const auto proposed=state_update ? sql.substr(0,sql.find(" WHERE name=")) : "";
            if(move&&insert){if(archive)++archive_inserts;else ++hot_inserts;}
            if(move&&!archive&&sql.rfind("UPDATE",0)==0)++hot_updates;
            const int rc=SqliteDB::exec_wr(cmd);
            if(rc==0&&lose_compound_open_ack&&state_update&&
               proposed.find("<PHASE><![CDATA[UPDATING]]></PHASE>")!=std::string::npos)
            {lose_compound_open_ack=false;return -1;}
            if(rc==0&&lose_compound_close_ack&&state_update&&
               proposed.find("<PHASE><![CDATA[STABLE]]></PHASE>")!=std::string::npos)
            {lose_compound_close_ack=false;return -1;}
            if(rc==0&&archive&&lose_archive_read){read_fault=true;lose_archive_read=false;}
            if(rc==0&&move&&!archive&&lose_hot_ack){lose_hot_ack=false;return -1;}
            if(rc==0&&lose_operator_ack&&sql.find("ONE_DRS_OPERATOR_PUBLICATIONS_V1")!=std::string::npos&&
               sql.rfind("INSERT INTO system_attributes(name,body) SELECT",0)==0)
            {lose_operator_ack=false;return -1;}
            if(rc==0&&lose_custody_ack&&sql.find("ONE_DRS_SHARED_SECURITY_V1_53_1800000000")!=std::string::npos&&
               sql.rfind("INSERT INTO system_attributes(name,body) SELECT",0)==0)
            {lose_custody_ack=false;return -1;}
            return rc;
        });
    }
    int exec_rd(std::ostringstream& cmd,Callbackable* callback) override
    {
        if(read_fault&&cmd.str().find("_NONCE_")!=std::string::npos)
        {read_fault=false;return -1;}
        return SqliteDB::exec_rd(cmd,callback);
    }
    void fixture_sql(const std::string& value)
    {std::ostringstream sql(value);if(SqliteDB::exec_local_wr(sql)!=0)throw std::runtime_error("fixture SQL failed");}
};

one_drs_operator::Publication operator_sample()
{
    one_drs_operator::Publication p;
    p.vm_id=53;p.group_id=23;p.actor_uid=12;p.authority=std::string(64,'1');
    p.nonce=std::string(64,'2');p.action="VMGROUP_MEMBER_ADD";p.reason="Original operator's reviewed reason";p.role="app";
    p.vm_before=std::string(64,'a');p.vm_after=std::string(64,'b');
    p.group_before=std::string(64,'c');p.group_after=std::string(64,'d');
    return p;
}
Record sample(int vid=42,const std::string& salt="original")
{
    Record r;auto& s=r.snapshot;auto& q=r.request;
    s.vm_id=vid;s.uid=2;s.gid=100;s.source=0;s.target=1;s.cluster=100;s.datastore=0;s.sequence=3;
    s.state=s.lcm=3;s.expires_at=1800000300;s.realm="f3b67d7a-0afc-4b25-926d-8163a4bd5b60";
    s.resource="native-move-sql-fixture";s.tenant="1234567890abcdef";s.grant=std::string(64,'a');
    s.vm_sha=std::string(64,'b');s.sha=std::string(64,'c');
    q.target=s.target;q.resource=s.resource;q.tenant=s.tenant;q.operation="16388a4f-d61b-4dd4-aef2-1635b6a49f6d";
    q.nonce=one_util::sha256_digest(salt);q.actor="3";q.reason="Operator's exact & retained reason";
    r.caller_uid=2;r.caller_gid=100;r.term=7;r.generation=std::string(64,'e');r.instance=std::string(64,'f');
    r.compatibility_proof_sha=std::string(64,'1');r.request_sha=one_util::sha256_digest(q.to_xml());return r;
}
Refusal refusal(int vid,int index)
{
    const auto r=sample(vid,"refusal-"+std::to_string(index));Refusal f;
    f.vm_id=vid;f.request=r.request;f.snapshot_sha=r.snapshot.sha;f.request_sha=r.request_sha;
    f.caller_uid=2;f.caller_gid=100;f.realm=r.snapshot.realm;f.code="STALE_REVIEW";
    f.refused_at=1800000301;f.proof=f.proof_sha();return f;
}
std::string name(int vid){return "ONE_DRS_MOVE_V1_"+std::to_string(vid);}
std::string read(const std::string& key)
{std::string value;if(Nebula::instance().select_sys_attribute(key,value)!=0)throw std::runtime_error("native metadata read failed");return value;}
std::string token()
{std::string value;if(!one_drs_admission::read_only_snapshot_token(value))throw std::runtime_error("native source token unavailable");return value;}
std::string completed_archive()
{auto r=sample(43);r.phase="SETTLED";r.exercised=true;r.terminal_proof=std::string(64,'5');return r.to_xml();}
std::string full_hot()
{
    std::string out="<ONEDRS_MOVE_JOURNAL><VERSION>1</VERSION>"+completed_archive();
    for(int i=0;i<255;++i)out+=refusal(43,i).to_xml();
    return out+"</ONEDRS_MOVE_JOURNAL>";
}
void seed_full()
{
    check(one_drs_admission::persist_move_journal(43,"","",full_hot()),"full valid hot history seeded through actual SystemDB");
    Journal journal(43);check(journal.ready()&&journal.idle(),"actual SystemDB hot history has256 terminal entries");
}
void reject_trigger(ObservedDB& db,const std::string& operation,const std::string& condition)
{db.fixture_sql("CREATE TRIGGER journal_fault BEFORE "+operation+" ON system_attributes WHEN "+condition+" BEGIN SELECT RAISE(ABORT,'injected journal storage refusal'); END");}

std::string state_body()
{return read("ONE_DRS_MATERIAL_ADMISSION_V1");}
void replace_once(std::string& body,const std::string& before,const std::string& after)
{
    const auto at=body.find(before);
    if(at==std::string::npos || body.find(before,at+before.size())!=std::string::npos)
        throw std::runtime_error("fixture state field absent or ambiguous");
    body.replace(at,before.size(),after);
}
void seed_owned_uncertainty(ObservedDB& db)
{
    // Canonical state bytes with a retained invalid original lease and a
    // recovery-required action. This fixture does not represent physical proof.
    auto state=state_body();
    replace_once(state,"<PHASE><![CDATA[STABLE]]></PHASE>","<PHASE><![CDATA[UNKNOWN]]></PHASE>");
    replace_once(state,"<UNCERTAINTY><![CDATA[NONE]]></UNCERTAINTY>","<UNCERTAINTY><![CDATA[OWNED]]></UNCERTAINTY>");
    replace_once(state,"<LEASE><STATE><![CDATA[NONE]]></STATE>","<LEASE><STATE><![CDATA[INVALID]]></STATE>");
    replace_once(state,"<PLAN_ID><![CDATA[-2]]></PLAN_ID>","<PLAN_ID><![CDATA[100]]></PLAN_ID>");
    replace_once(state,"<GENERATION><![CDATA[]]></GENERATION>","<GENERATION><![CDATA["+std::string(64,'a')+"]]></GENERATION>");
    replace_once(state,"<INPUT_SHA256><![CDATA[]]></INPUT_SHA256>","<INPUT_SHA256><![CDATA["+std::string(64,'b')+"]]></INPUT_SHA256>");
    replace_once(state,"<OUTCOME_SHA256><![CDATA[]]></OUTCOME_SHA256>","<OUTCOME_SHA256><![CDATA["+std::string(64,'c')+"]]></OUTCOME_SHA256>");
    replace_once(state,"<PROTECTION><![CDATA[]]></PROTECTION>","<PROTECTION><![CDATA[PROTECTED]]></PROTECTION>");
    replace_once(state,"<STEPS><![CDATA[0]]></STEPS>","<STEPS><![CDATA[1]]></STEPS>");
    replace_once(state,"<ACTION><STATE><![CDATA[NONE]]></STATE><ID><![CDATA[-1]]></ID>","<ACTION><STATE><![CDATA[RECOVERY_REQUIRED]]></STATE><ID><![CDATA[0]]></ID>");
    replace_once(state,"<VM_ID><![CDATA[-1]]></VM_ID>","<VM_ID><![CDATA[42]]></VM_ID>");
    replace_once(state,"<SOURCE_HOST_ID><![CDATA[-1]]></SOURCE_HOST_ID>","<SOURCE_HOST_ID><![CDATA[0]]></SOURCE_HOST_ID>");
    replace_once(state,"<TARGET_HOST_ID><![CDATA[-1]]></TARGET_HOST_ID>","<TARGET_HOST_ID><![CDATA[1]]></TARGET_HOST_ID>");
    replace_once(state,"<DATASTORE_ID><![CDATA[-1]]></DATASTORE_ID>","<DATASTORE_ID><![CDATA[0]]></DATASTORE_ID>");
    replace_once(state,"<OPERATION><![CDATA[]]></OPERATION><CPU>","<OPERATION><![CDATA[migrate]]></OPERATION><CPU>");
    db.fixture_sql("UPDATE system_attributes SET body='"+state+"' WHERE name='ONE_DRS_MATERIAL_ADMISSION_V1'");
}
int quota_write(ObservedDB& db,int id)
{
    std::ostringstream sql;
    sql<<"INSERT INTO user_quotas(user_oid,body) VALUES("<<id<<",'<QUOTAS/>')";
    return db.exec_wr(sql);
}
}

int main(int argc,char** argv)
{
try
{
    check(argc==3,"exact source-SQL mode and owned database supplied");
    const std::string mode=argv[1],path=argv[2];
    const bool fresh=!std::filesystem::exists(path);
    ObservedDB db(path);
    if(fresh)
    {
        db.fixture_sql("CREATE TABLE system_attributes (name VARCHAR(128) PRIMARY KEY, body MEDIUMTEXT)");
        db.fixture_sql("CREATE TABLE user_quotas (user_oid INTEGER PRIMARY KEY, body MEDIUMTEXT)");
        db.fixture_sql("CREATE TABLE group_quotas (group_oid INTEGER PRIMARY KEY, body MEDIUMTEXT)");
    }
    Nebula::instance().bind(&db);
    one_drs_admission::enable(&db);
    std::string error,epoch;
    const int opening=one_drs_admission::capture_start(epoch,error);
    if(fresh)
        check(opening==one_drs_admission::OK,"actual admission state initializes in real SQLite");
    else
    {
        check(opening==one_drs_admission::STALE,"a new process must reload after native reconciliation");
        const int reopened=one_drs_admission::capture_start(epoch,error);
        if(mode=="unrelated_fallback_restart"||mode=="compound_boundary_restart")
        {
            check(reopened==one_drs_admission::STALE,"restart retains the unrelated material hold");
            const auto persisted=state_body();
            check(persisted.find("<PHASE><![CDATA[UNKNOWN]]></PHASE>")!=std::string::npos &&
                  persisted.find("<UNCERTAINTY><![CDATA[UNRELATED]]></UNCERTAINTY>")!=std::string::npos,
                  "durable unrelated classification survives process restart");
            Nebula::instance().unbind();
            std::cout<<"SOURCE_SQL_CHECKS "<<checks<<std::endl;
            return 0;
        }
        check(reopened==one_drs_admission::OK,"reloaded source admission becomes coherent");
    }
    const auto initial=token();auto original=sample();
    if(mode=="first")
    {
        check(fresh&&read(name(42)).empty(),"first native hot journal is absent");
        Journal journal(42);
        check(journal.prepare(original,error),"first hot journal inserts through native SystemDB");
        check(db.hot_inserts==1&&!read(name(42)).empty(),"first native journal is physically stored once");
        check(token()==initial,"accepted first journal metadata preserves native admission token");
        check(journal.transition(original.request.nonce,"PREPARED","AUTHORIZED",false,"",error),"later native claim transition updates existing hot row");
        check(journal.transition(original.request.nonce,"AUTHORIZED","DISPATCH_PENDING",false,"",error),"pre-History API authorization is durable");
        check(journal.transition(original.request.nonce,"DISPATCH_PENDING","DISPATCHING",false,"",error),"History intent is durable before any hypothetical driver");
        check(journal.transition(original.request.nonce,"DISPATCHING","UNKNOWN",false,"",error),"UNKNOWN original lineage persists through actual SQL");
        check(db.hot_updates==4&&token()==initial,"journal transitions do not invalidate their own material authority");
    }
    else if(mode=="restart_unknown")
    {
        check(!fresh,"restart reopens the same actual SQLite file");
        const int before=db.writes;Journal journal(42);
        check(journal.ready()&&!journal.idle()&&journal.find(original.request.nonce)->phase=="UNKNOWN","separate process reloads exact UNKNOWN original claim");
        check(!journal.prepare(original,error)&&!journal.prepare(sample(42,"second"),error),"restart and nonce replay cannot obtain another claim");
        check(db.writes==before,"UNKNOWN and replay reads do not publish metadata");
        check(!journal.transition(original.request.nonce,"UNKNOWN","SETTLED",true,"",error),"UNKNOWN cannot settle without terminal proof");
        check(journal.transition(original.request.nonce,"UNKNOWN","SETTLED",true,"",error,std::string(64,'5')),"source journal requires exact terminal proof for ownership release");
    }
    else if(mode=="restart_settled")
    {
        Journal journal(42);check(journal.ready()&&journal.idle()&&journal.find(original.request.nonce)->terminal_proof==std::string(64,'5'),"separate restart preserves immutable terminal receipt");
        check(!journal.prepare(original,error),"terminal original nonce cannot be replayed after restart");
        const auto old=read(name(42));
        check(!one_drs_admission::persist_move_journal(42,"","stale-body",old)&&read(name(42))==old,"stale hot-row comparison cannot overwrite durable history");
        check(!one_drs_admission::persist_move_journal(-1,"","",old)&&!one_drs_admission::persist_move_journal(42,"not-a-nonce","",old),"typed metadata key rejects invalid VM and archive identity");
        check(!one_drs_admission::persist_move_journal(42,"",old,"<DEFAULT_USER_QUOTAS/>"),"typed move metadata refuses a generic attribute body");
        const auto before=token();
        check(Nebula::instance().update_sys_attribute(name(42),old,error)==0&&token()!=before,"generic SystemDB write to same key still invalidates material authority");
        const auto next=token();
        check(Nebula::instance().insert_sys_attribute("DEFAULT_USER_QUOTAS","<QUOTAS/>",error)==0&&token()!=next,"unrelated system attributes retain the ordinary material guard");
    }
    else if(mode=="archive")
    {
        seed_full();const auto before=token();
        {Journal journal(43);check(journal.prepare(sample(43,"next"),error),"first terminal archive is inserted before hot history retirement");}
        const auto key=name(43)+"_NONCE_"+sample(43).request.nonce;
        check(db.archive_inserts==1&&read(key)==completed_archive(),"first archive has exact immutable bytes in actual SQLite");
        check(token()==before,"archive and hot compaction preserve native material token");
        const int writes=db.writes;
        check(one_drs_admission::persist_move_journal(43,sample(43).request.nonce,"",completed_archive())&&db.writes==writes,"existing identical immutable archive is never rewritten");
        auto different=sample(43);different.phase="REJECTED";different.no_dispatch_proof=std::string(64,'6');
        check(!one_drs_admission::persist_move_journal(43,sample(43).request.nonce,"",different.to_xml())&&read(key)==completed_archive(),"conflicting archive bytes are never overwritten");
    }
    else if(mode=="archive_restart")
    {
        Journal journal(43);const auto archived=journal.find(sample(43).request.nonce);
        check(journal.ready()&&archived&&archived->to_xml()==completed_archive(),"separate process reads original terminal nonce from real archive");
        check(!journal.prepare(sample(43),error)&&journal.unresolved()->request.nonce==sample(43,"next").request.nonce,"archived replay and unresolved replacement remain blocked");
    }
    else if(mode=="insert_fail")
    {
        reject_trigger(db,"INSERT","NEW.name='ONE_DRS_MOVE_V1_42'");
        Journal journal(42);check(!journal.prepare(original,error)&&!journal.ready(),"actual SQLite first-insert failure cannot authorize a claim");
        check(read(name(42)).empty()&&one_drs_admission::test_poisoned(),"missing failed insert remains absent and process admission closes");
    }
    else if(mode=="lost_ack")
    {
        db.lose_hot_ack=true;Journal journal(42);
        check(!journal.prepare(original,error)&&!journal.ready()&&one_drs_admission::test_poisoned(),"committed journal with lost acknowledgement remains uncertain");
        check(!read(name(42)).empty(),"lost response does not erase actual persisted claim");
    }
    else if(mode=="lost_ack_restart")
    {
        Journal journal(42);
        check(journal.ready()&&!journal.idle()&&journal.find(original.request.nonce)->phase=="PREPARED","restart recovers the actual unacknowledged PREPARED claim");
        check(!journal.prepare(original,error)&&!journal.prepare(sample(42,"replacement"),error),"uncertain persisted claim fences replay and replacement");
    }
    else if(mode=="archive_fail"||mode=="archive_readback_fail"||mode=="hot_update_fail")
    {
        seed_full();
        if(mode=="archive_fail")reject_trigger(db,"INSERT","NEW.name LIKE 'ONE_DRS_MOVE_V1_43_NONCE_%'");
        else if(mode=="hot_update_fail")reject_trigger(db,"UPDATE","NEW.name='ONE_DRS_MOVE_V1_43'");
        else db.lose_archive_read=true;
        {Journal journal(43);check(!journal.prepare(sample(43,"failed-next"),error)&&!journal.ready(),"archive or hot-index fault refuses next native claim");}
        check(read(name(43))==full_hot(),"archive fault retains complete hot history without pruning");
        const auto stored=read(name(43)+"_NONCE_"+sample(43).request.nonce);
        check(mode=="archive_fail"?stored.empty():stored==completed_archive(),"actual archive presence matches the precise storage failure point");
        check(one_drs_admission::test_poisoned(),"uncertain archive storage closes this admission process");
    }
    else if(mode=="archive_fault_restart")
    {
        db.fixture_sql("DROP TRIGGER IF EXISTS journal_fault");
        const auto prior=read(name(43)+"_NONCE_"+sample(43).request.nonce);
        {Journal journal(43);check(journal.ready()&&journal.prepare(sample(43,"fresh-review-after-fault"),error),"separate recovered process verifies archive before a newly reviewed claim");}
        check(prior.empty()?db.archive_inserts==1:db.archive_inserts==0,"recovery inserts only an absent archive and never rewrites a committed one");
        {Journal journal(43);check(journal.find(sample(43).request.nonce)->to_xml()==completed_archive(),"original archived receipt survives actual storage-fault recovery");}
    }
    else if(mode=="custody_first"||mode=="custody_lost_ack")
    {
        const std::string body=R"({"attempts":[],"schema":"onedrs.shared-security-record/v1","vm_id":53,"vm_stime":1800000000})";
        db.lose_custody_ack=mode=="custody_lost_ack";
        const bool saved=one_drs_admission::test_custody(53,1800000000,"",body,error);
        check(saved==(mode=="custody_first"),"canonical JSON custody acknowledges only a certain native database write");
        check(read("ONE_DRS_SHARED_SECURITY_V1_53_1800000000")==body,"canonical custody JSON is stored without the XML-only SystemDB validator");
        if(saved)check(token()!=initial,"enrollment changes material and invalidates the earlier snapshot");
        else check(one_drs_admission::test_poisoned(),"lost custody acknowledgement retains its exact recovery intent");
    }
    else if(mode=="custody_restart"||mode=="custody_lost_ack_restart")
    {
        const auto before=read("ONE_DRS_SHARED_SECURITY_V1_53_1800000000");
        const std::string after=R"({"attempts":[],"schema":"onedrs.shared-security-record/v1","vm_id":53,"vm_stime":1800000000,"test_observation":1})";
        check(!before.empty(),"restart preserves the exact original JSON custody row");
        check(!one_drs_admission::test_custody(53,1800000000,"",after,error),"restarting custody cannot replace a previously enrolled original with another first insert");
        check(one_drs_admission::test_custody(53,1800000000,before,after,error),"fresh exact original custody CAS can persist a subsequent observation");
        check(read("ONE_DRS_SHARED_SECURITY_V1_53_1800000000")==after,"subsequent custody observation has exact durable bytes");
    }
    else if(mode=="operator_first")
    {
        check(read("ONE_DRS_OPERATOR_PUBLICATIONS_V1").empty(),"operator journal starts with genuine absence");
        one_drs_operator::Journal journal;
        const auto prepared=journal.prepare(operator_sample(),error);
        if(!prepared)std::cerr<<"operator prepare: "<<error<<std::endl;
        check(prepared,"first operator prepare inserts an actual durable SystemDB row");
        const auto canonical=journal.persisted_body();
        check(!one_drs_admission::persist_operator_journal(canonical,
            "<ONE_DRS_OPERATOR_PUBLICATIONS><VERSION>1</VERSION><!-- injected --></ONE_DRS_OPERATOR_PUBLICATIONS>"),
            "operator persistence refuses non-CDATA XML directives");
        check(read("ONE_DRS_OPERATOR_PUBLICATIONS_V1")==canonical,
              "refused foreign XML directive leaves original journal intact");
        check(read("ONE_DRS_OPERATOR_PUBLICATIONS_V1")==journal.persisted_body(),"operator readback preserves the exact original journal bytes");
        check(token()==initial,"operator metadata alone does not invalidate reviewed material");
    }
    else if(mode=="operator_restart"||mode=="operator_lost_ack_restart")
    {
        one_drs_operator::Journal journal;
        const auto record=journal.for_vm(53);
        check(record&&record->to_xml()==operator_sample().to_xml(),"restart reloads the exact original operator publication");
        check(!journal.prepare(operator_sample(),error),"an existing original publication cannot be replayed");
        check(journal.acknowledge(record->nonce,std::string(64,'3'),"Independent original row review",error),"reloaded journal accepts a distinct reviewed reconciliation acknowledgement");
        check(token()==initial,"acknowledged operator metadata preserves this fresh native epoch");
    }
    else if(mode=="operator_insert_fail")
    {
        reject_trigger(db,"INSERT","NEW.name='ONE_DRS_OPERATOR_PUBLICATIONS_V1'");
        one_drs_operator::Journal journal;
        check(!journal.prepare(operator_sample(),error)&&!journal.ready(),"actual operator insert refusal never permits canonical membership writes");
        check(read("ONE_DRS_OPERATOR_PUBLICATIONS_V1").empty()&&one_drs_admission::test_poisoned(),"failed operator insert remains absent behind its exact uncertain intent");
    }
    else if(mode=="operator_insert_restart")
    {
        db.fixture_sql("DROP TRIGGER journal_fault");
        one_drs_operator::Journal journal;
        check(journal.ready()&&journal.idle(53,23),"restart proves an uncommitted operator insert absent");
        check(journal.prepare(operator_sample(),error),"new canonical owner can persist after absent-intent reconciliation");
    }
    else if(mode=="operator_lost_ack")
    {
        db.lose_operator_ack=true;
        one_drs_operator::Journal journal;
        check(!journal.prepare(operator_sample(),error)&&!journal.ready(),"committed operator insert with lost acknowledgement closes the caller");
        check(!read("ONE_DRS_OPERATOR_PUBLICATIONS_V1").empty()&&one_drs_admission::test_poisoned(),"unacknowledged original operator record survives in real SQLite");
    }
    else if(mode=="operator_cas")
    {
        one_drs_operator::Journal journal;
        check(journal.prepare(operator_sample(),error),"original operator intent exists before stale-writer check");
        const auto original=journal.persisted_body();
        const auto changed="<ONE_DRS_OPERATOR_PUBLICATIONS><VERSION>1</VERSION></ONE_DRS_OPERATOR_PUBLICATIONS>";
        db.fixture_sql(std::string("UPDATE system_attributes SET body='")+changed+"' WHERE name='ONE_DRS_OPERATOR_PUBLICATIONS_V1'");
        check(!journal.erase(operator_sample().nonce,error),"stale operator writer is refused before it can erase newer canonical bytes");
        check(read("ONE_DRS_OPERATOR_PUBLICATIONS_V1")==changed,"newer original journal bytes survive stale CAS refusal");
        check(!one_drs_admission::persist_operator_journal(original,"<QUOTAS/>"),"typed operator persistence refuses a foreign record root");
    }
    else if(mode=="operator_nonce_custody")
    {
        auto a=operator_sample(), b=a;
        b.vm_id=54;b.group_id=24;b.nonce=std::string(64,'3');
        a.reason="Literal <!DOCTYPE> and <?data?> stay inside CDATA";
        const auto ack=std::string(64,'4');
        {
            one_drs_operator::Journal journal;
            check(journal.prepare(a,error)&&journal.prepare(b,error),"independent publications retain literal CDATA data");
            const auto prepared=journal.persisted_body();
            const auto writes=db.writes;
            check(!journal.acknowledge(a.nonce,b.nonce,"collision",error)&&journal.ready(),"publication nonce cannot acknowledge another publication");
            check(!journal.acknowledge(a.nonce,ack,"]]><FORGED/>",error)&&journal.ready(),"invalid acknowledgement cannot poison a valid journal");
            check(db.writes==writes&&journal.persisted_body()==prepared,"refused acknowledgements issue no SQL writes");
            check(journal.acknowledge(a.nonce,ack,"Reviewed first publication",error),"independent reconciliation acknowledged");
            const auto acknowledged=journal.persisted_body();
            const auto later_writes=db.writes;
            check(!journal.acknowledge(b.nonce,ack,"duplicate acknowledgement",error)&&journal.ready(),"retained acknowledgement nonce cannot be reused");
            auto forged_a=a,forged_b=b;
            forged_a.state="COMPLETE";forged_a.acknowledgement_nonce=ack;forged_a.acknowledgement_reason="Reviewed first publication";
            forged_b.state="COMPLETE";forged_b.acknowledgement_nonce=ack;forged_b.acknowledgement_reason="duplicate acknowledgement";
            const std::string open="<ONE_DRS_OPERATOR_PUBLICATIONS><VERSION>1</VERSION>",close="</ONE_DRS_OPERATOR_PUBLICATIONS>";
            check(!one_drs_admission::persist_operator_journal(acknowledged,open+forged_a.to_xml()+forged_b.to_xml()+close),"direct persistence refuses duplicate retained acknowledgement custody");
            check(!one_drs_admission::persist_operator_journal(acknowledged,open+"<OPERATOR_PUBLICATION><FORGED/></OPERATOR_PUBLICATION>"+close),"direct persistence refuses malformed nested publication");
            check(db.writes==later_writes&&read("ONE_DRS_OPERATOR_PUBLICATIONS_V1")==acknowledged,"malformed proposed rows cannot overwrite original custody");
        }
        {
            one_drs_operator::Journal journal;
            check(journal.ready()&&journal.for_group(a.group_id)&&journal.for_group(a.group_id)->acknowledgement_nonce==ack&&journal.for_vm(b.vm_id),"reader reloads exact retained nonces and pending publication");
            check(journal.acknowledge(b.nonce,std::string(64,'5'),"Reviewed second publication",error),"distinct nonce can complete second publication");
        }
        check(token()==initial,"nonce validation preserves reviewed material epoch");
    }
    else if(mode=="compound_open_refused"||mode=="compound_open_ack"||
            mode=="compound_open_restart"||mode=="compound_close_refused"||
            mode=="compound_close_ack")
    {
        const bool opening=mode.find("compound_open_")==0;
        const bool refused=mode.find("_refused")!=std::string::npos;
        const bool restart=mode=="compound_open_restart";
        if(refused)
            reject_trigger(db,"UPDATE",std::string("NEW.name='ONE_DRS_MATERIAL_ADMISSION_V1' AND ")+
                (opening ? "NEW.body LIKE '%<PHASE><![CDATA[UPDATING]]></PHASE>%'" :
                 "OLD.body LIKE '%<PHASE><![CDATA[UPDATING]]></PHASE>%' AND NEW.body LIKE '%<PHASE><![CDATA[STABLE]]></PHASE>%'"));
        else if(opening)db.lose_compound_open_ack=true;
        else db.lose_compound_close_ack=true;
        check(quota_write(db,7)!=0,"failed compound boundary never acknowledges original caller");
        check(db.quota_writes==(opening?0:1),"first intent failure dispatches no material and close failure dispatches only original row");
        check(one_drs_admission::test_poisoned(),"local boundary acknowledgement remains held");
        const int prior=db.writes;
        check(!one_drs_admission::read_only_snapshot_token(epoch),"unresolved boundary grants no review token");
        check(db.writes==prior,"read-only snapshot does not retry a boundary");
        if(refused)db.fixture_sql("DROP TRIGGER journal_fault");
        if(restart)
        {
            check(state_body().find("<PHASE><![CDATA[UPDATING]]></PHASE>")!=std::string::npos,
                  "original interrupted intent remains durable without local reconstruction");
        }
        else
        {
            check(one_drs_admission::capture_start(epoch,error)==one_drs_admission::STALE,
                  "ordered acknowledgement reconciliation requires original object reload");
            check(one_drs_admission::capture_start(epoch,error)==one_drs_admission::OK,
                  "exact local before/after boundary becomes coherent");
            check(!one_drs_admission::test_poisoned()&&token()!=initial,
                  "reconciled boundary never reuses the old review token");
            check(db.quota_writes==(opening?0:1),"reconciliation does not replay canonical material");
        }
    }
    else if(mode=="compound_failure")
    {
        one_drs_admission::MutationScope outer;
        check(outer.ready()&&quota_write(db,7)==0,"first compound row persists under its material intent");
        {
            one_drs_admission::MutationScope failed;
            check(failed.ready()&&failed.finish(-1)!=0,"nested failure is retained by the compound owner");
        }
        {
            one_drs_admission::MutationScope next;
            check(!next.ready(),"later nested scope cannot conceal an earlier compound failure");
            const auto before=db.writes;
            check(quota_write(db,8)!=0&&db.writes==before,"later raw write never reaches the database");
            check(next.finish(0)!=0,"later nested finish cannot acknowledge the failed compound scope");
        }
        check(outer.finish(0)!=0,"compound owner cannot report success");
        check(state_body().find("<PHASE><![CDATA[UNKNOWN]]></PHASE>")!=std::string::npos,
              "first committed row remains behind durable unresolved material");
    }
    else if(mode=="unrelated_fallback"||mode=="fallback_marker_refused")
    {
        seed_owned_uncertainty(db);
        const auto before=state_body();
        if(mode=="fallback_marker_refused")
        {
            reject_trigger(db,"UPDATE","NEW.name='ONE_DRS_MATERIAL_ADMISSION_V1'");
            check(quota_write(db,7)!=0,"unacknowledged uncertainty marker forbids the fallback write");
            check(state_body()==before,"failed marker cannot clear or rewrite the original owned uncertainty");
        }
        else
        {
            check(quota_write(db,7)==0,"legacy fallback may proceed only behind a durable unrelated hold");
            const auto after=state_body();
            check(after.find("<PHASE><![CDATA[UNKNOWN]]></PHASE>")!=std::string::npos &&
                  after.find("<UNCERTAINTY><![CDATA[UNRELATED]]></UNCERTAINTY>")!=std::string::npos &&
                  after.find("<CLEANUP_FORBIDDEN><![CDATA[1]]></CLEANUP_FORBIDDEN>")!=std::string::npos,
                  "unrelated write cannot masquerade as the original recoverable owned failure");
            check(one_drs_admission::test_poisoned(),"fallback never grants a coherent new placement epoch");
        }
    }
    else if(mode=="compound_finish_cas")
    {
        one_drs_admission::MutationScope outer;
        check(outer.ready()&&quota_write(db,7)==0,"compound row persists before terminal CAS fixture");
        auto intervening=state_body();
        replace_once(intervening,"<CAUSE><![CDATA[MATERIAL_DRIFT:user_quotas:-1]]></CAUSE>",
            "<CAUSE><![CDATA[FIXTURE_INTERVENING_INTENT]]></CAUSE>");
        db.fixture_sql("UPDATE system_attributes SET body='"+intervening+
                       "' WHERE name='ONE_DRS_MATERIAL_ADMISSION_V1'");
        check(outer.finish(0)!=0,"terminal scope refuses to overwrite an intervening durable intent");
        check(state_body()==intervening,"intervening original bytes remain intact");
    }
    else if(mode=="raw_plan_guard")
    {
        std::ostringstream command("UPDATE PLAN_POOL SET state=2 WHERE cid=0");
        bool invoked=false;
        check(one_drs_admission::raw_write(&db,command,[&](){invoked=true;return 0;})!=0 &&
              !invoked,"uppercase raw plan table cannot bypass the typed plan writer");
        check(token()==initial,"refused plan-table command does not change the original epoch");
    }
    else if(mode=="compound_invalidation")
    {
        one_drs_admission::MutationScope outer;
        check(outer.ready(),"initial compound owner ready");
        one_drs_admission::invalidate("FIXTURE_FORCE_INVALIDATION",true);
        check(outer.ready()&&quota_write(db,7)==0,
              "same-scope explicit invalidation is synchronized before canonical row write");
        check(outer.finish(0)==0,"exact compound intent closes after acknowledged write");
        check(token()!=initial,"prior reviewed epoch cannot be restored");
    }
    else if(mode=="legacy_guard")
    {
        {
            one_drs_admission::MutationScope material;
            check(material.ready()&&one_drs_admission::legacy_admin_sql_allowed(error),
                  "empty unmanaged stable fixture permits legacy SQL");
            check(material.finish(0)==0,"legacy observation does not mutate material");
        }
        Nebula::instance().set_test_realm("managed-test-realm");
        {
            one_drs_admission::MutationScope material;
            check(!one_drs_admission::legacy_admin_sql_allowed(error),
                  "managed realm refuses arbitrary SQL before custody creation");
            material.finish(0);
        }
        Nebula::instance().set_test_realm("");
        for(const auto table: {"user_quotas","group_quotas"})
        {
            const std::string body="<QUOTAS><ONEDRS_RUNNING_RELEASES><ID>"+std::string(64,'a')+
                "</ID></ONEDRS_RUNNING_RELEASES></QUOTAS>";
            db.fixture_sql(std::string("INSERT INTO ")+table+" VALUES(7,'"+body+"')");
            {
                one_drs_admission::MutationScope material;
                check(material.ready()&&!one_drs_admission::legacy_admin_sql_allowed(error),
                      "standalone quota receipt refuses arbitrary SQL even without realm or move custody");
                material.finish(0);
            }
            db.fixture_sql(std::string("DELETE FROM ")+table);
        }
        {Journal journal(42);check(journal.prepare(original,error),"original move custody is durable");}
        {
            one_drs_admission::MutationScope material;
            check(!one_drs_admission::legacy_admin_sql_allowed(error),
                  "durable native custody refuses arbitrary SQL even without a realm setting");
            material.finish(0);
        }
    }
    else if(mode=="concurrent")
    {
        bool admitted[2]={false,false};
        std::thread a([&]{std::string e;Journal j(42);admitted[0]=j.prepare(original,e);});
        std::thread b([&]{std::string e;Journal j(42);admitted[1]=j.prepare(original,e);});
        a.join();b.join();
        check(admitted[0]!=admitted[1]&&db.hot_inserts==1,"concurrent real-SQL original nonce is durably inserted exactly once");
        Journal j(42);check(!j.idle()&&j.unresolved()->request.nonce==original.request.nonce,"concurrent loser leaves the exact original unresolved claim");
    }
    else throw std::runtime_error("unknown finite source-SQL test mode");
    Nebula::instance().unbind();
    std::cout<<"SOURCE_SQL_CHECKS "<<checks<<std::endl;return 0;
}
catch(const std::exception& e){std::cerr<<"FAIL "<<e.what()<<std::endl;return 1;}
}
