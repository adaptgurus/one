#include "OneDRSMove.h"
#include "OneDRSMoveCPU.h"
#include "NebulaUtil.h"
#include <algorithm>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <thread>
using namespace one_drs_move;
namespace
{
int checks=0;
void check(bool value,const char* label)
{if(!value)throw std::runtime_error(label);++checks;std::cout<<"PASS "<<label<<'\n';}
std::string change(std::string value,const std::string& before,const std::string& after)
{const auto pos=value.find(before);if(pos==std::string::npos)throw std::runtime_error("missing test token");value.replace(pos,before.size(),after);return value;}
Record sample()
{
    Record r;auto& s=r.snapshot;auto& q=r.request;
    s.vm_id=42;s.uid=2;s.gid=100;s.source=0;s.target=1;s.cluster=100;s.datastore=0;s.sequence=3;
    s.state=3;s.lcm=3;s.expires_at=1800000300;s.realm="f3b67d7a-0afc-4b25-926d-8163a4bd5b60";
    s.resource="ls-onedrs-rc-app-01";s.tenant="1234567890abcdef";s.grant=std::string(64,'a');
    s.vm_sha=std::string(64,'b');s.sha=std::string(64,'c');
    q.target=s.target;q.resource=s.resource;q.tenant=s.tenant;q.operation="16388a4f-d61b-4dd4-aef2-1635b6a49f6d";
    q.nonce=std::string(64,'d');q.actor="3";q.reason="Reviewed & recorded\nsecond line";
    r.caller_uid=2;r.caller_gid=100;r.term=246;r.generation=std::string(64,'e');r.instance=std::string(64,'f');
    r.compatibility_proof_sha=std::string(64,'1');r.request_sha=one_util::sha256_digest(q.to_xml());return r;
}
Refusal refused()
{
    const auto r=sample();Refusal p;p.vm_id=r.snapshot.vm_id;p.request=r.request;p.snapshot_sha=r.snapshot.sha;
    p.request_sha=r.request_sha;p.caller_uid=r.caller_uid;p.caller_gid=r.caller_gid;p.realm=r.snapshot.realm;
    p.code="CACHE_UNAVAILABLE";p.refused_at=1800000301;p.proof=p.proof_sha();return p;
}
}
int main(int argc,char** argv)
{
try
{
    std::string error;Record original=sample(),parsed;MoveRequest input;
    check(input.from_xml(original.request.to_xml(),error)&&input.to_xml()==original.request.to_xml(),"closed move XML preserves original actor and reason");
    for(const auto& malformed:std::vector<std::string>{
        change(original.request.to_xml(),"<LIVE>0</LIVE>","<LIVE>2</LIVE>"),
        change(original.request.to_xml(),"<TARGET_HOST_ID>1</TARGET_HOST_ID>","<TARGET_HOST_ID>01</TARGET_HOST_ID>"),
        change(original.request.to_xml(),"<TARGET_HOST_ID>1</TARGET_HOST_ID>","<TARGET_HOST_ID>2147483648</TARGET_HOST_ID>"),
        change(original.request.to_xml(),"<WAIVE></WAIVE>","<WAIVE><ID>bad</ID></WAIVE>"),
        change(original.request.to_xml(),"<LIVE>0</LIVE>","<LIVE>0</LIVE><LIVE>0</LIVE>"),
        change(original.request.to_xml(),"<LIVE>0</LIVE>","<LIVE/><INJECT>0</INJECT>"),
        change(original.request.to_xml(),"<ONEDRS_MOVE_REQUEST>","<ONEDRS_MOVE_REQUEST xmlns='urn:foreign'>"),
        change(original.request.to_xml(),"<ACTOR_ID>3</ACTOR_ID>","<ACTOR_ID><X>3</X></ACTOR_ID>"),
        change(original.request.to_xml(),"<OVERRIDE_EXPIRES_AT>0</OVERRIDE_EXPIRES_AT>","<OVERRIDE_EXPIRES_AT>1800000100</OVERRIDE_EXPIRES_AT>"),
        change(original.request.to_xml(),original.request.operation,"not-an-immutable-intent-uuid"),
        "<!DOCTYPE ONEDRS_MOVE_REQUEST [<!ENTITY x 'x'>]>"+original.request.to_xml(),
        original.request.to_xml()+"<ONEDRS_MOVE_REQUEST/>"})
        check(!input.from_xml(malformed,error),"ambiguous or injected move request refused");
    check(parsed.from_xml(original.to_xml())&&parsed.to_xml()==original.to_xml(),"original native move claim canonical roundtrip");
    check(parsed.from_xml(change(original.to_xml(),"<GROUP_SHA256></GROUP_SHA256>","<GROUP_SHA256/>")),"native XML empty-tag normalization preserves exact closed schema");
    check(!parsed.from_xml(change(original.to_xml(),"<GROUP_SHA256></GROUP_SHA256>","<GROUP_SHA256/><FORGED/>")),"canonical XML comparison still rejects unknown native fields");
    auto bad=original;bad.snapshot.realm=std::string(36,'a');check(!parsed.from_xml(bad.to_xml()),"noncanonical realm refused");
    bad=original;bad.snapshot.uid=0;check(!parsed.from_xml(bad.to_xml()),"unadopted administrator-owned VM refused");
    bad=original;bad.phase="SETTLED";check(!parsed.from_xml(bad.to_xml()),"unexercised settled claim refused");
    bad=original;bad.request.live=true;bad.snapshot.live=true;bad.request_sha=one_util::sha256_digest(bad.request.to_xml());bad.compatibility_proof_sha.clear();
    check(!parsed.from_xml(bad.to_xml()),"LIVE without native CPU/network proof refused");
    bad.compatibility_proof_sha=std::string(64,'1');check(parsed.from_xml(bad.to_xml()),"LIVE retains native CPU proof digest");
    bad=original;bad.phase="REJECTED";check(!parsed.from_xml(bad.to_xml()),"rejected claim without native no-dispatch proof refused");
    bad.no_dispatch_proof=std::string(64,'1');check(parsed.from_xml(bad.to_xml()),"zero-effect rejection retains immutable proof");
    bad.exercised=true;check(!parsed.from_xml(bad.to_xml()),"exercised request cannot claim no-dispatch");
    auto refusal=refused();Refusal rp;
    check(rp.from_xml(refusal.to_xml())&&rp.to_xml()==refusal.to_xml(),"pre-claim refusal contains exact separate durable lineage");
    check(!rp.from_xml(change(refusal.to_xml(),"CACHE_UNAVAILABLE","STALE_REVIEW")),"refusal reason change invalidates native proof");
    check(!rp.from_xml(change(refusal.to_xml(),"<VM_ID>42</VM_ID>","<VM_ID>43</VM_ID>")),"refusal cannot cross VM identity");
    std::string body;bool writable=true,readable=true,ambiguous=false;int writes=0;
    std::map<std::string,std::string> archive;bool archive_writable=true,archive_readable=true,archive_readback=true;int archive_writes=0;
    JournalBackend backend{[&](std::string& out){out=body;return readable;},
        [&](const std::string& value){++writes;if(writable||ambiguous)body=value;return writable;},
        [&](const std::string& nonce,std::string& out){out=archive.count(nonce)?archive.at(nonce):"";return archive_readable&&(archive_readback||out.empty());},
        [&](const std::string& nonce,const std::string& value){++archive_writes;if(!archive_writable)return false;auto found=archive.find(nonce);if(found!=archive.end())return found->second==value;archive.emplace(nonce,value);return true;}};
    {
        Journal journal(42,backend);check(journal.ready()&&journal.idle(),"empty native journal is read-only and idle");
        check(writes==0,"journal reads do not publish authority");
        check(journal.prepare(original,error),"original PREPARED claim persists before any authorization");
        check(!journal.idle()&&!journal.prepare(original,error),"same VM and original nonce cannot double dispatch");
        check(!journal.refuse(refusal,error),"existing move claim cannot be reclassified as pre-claim refusal");
        check(!journal.transition(original.request.nonce,"PREPARED","DISPATCHED",false,"",error),"skipping native authorization and dispatch is refused");
        check(journal.transition(original.request.nonce,"PREPARED","AUTHORIZED",false,"",error),"exact original plan authorization persists");
        check(!journal.transition(original.request.nonce,"AUTHORIZED","DISPATCHING",false,"",error),"final History intent cannot skip pre-History authorization");
        check(journal.transition(original.request.nonce,"AUTHORIZED","DISPATCH_PENDING",false,"",error),"pre-History API authorization is persisted");
        check(!journal.transition(original.request.nonce,"AUTHORIZED","DISPATCH_PENDING",false,"",error),"API authorization cannot be replayed");
        check(!journal.transition(original.request.nonce,"DISPATCH_PENDING","DISPATCHED",true,"",error),"API authorization alone cannot report dispatch");
        check(journal.transition(original.request.nonce,"DISPATCH_PENDING","DISPATCHING",false,"",error),"final History intent is persisted once");
        check(!journal.transition(original.request.nonce,"DISPATCHING","REJECTED",false,std::string(64,'3'),error),"History intent cannot directly release the nonce on refusal");
    }
    {
        Journal journal(42,backend);check(journal.ready()&&journal.find(original.request.nonce)->phase=="DISPATCHING","original dispatch claim survives process-local cache loss");
        check(journal.transition(original.request.nonce,"DISPATCHING","UNKNOWN",false,"",error),"uncertain native dispatch retains UNKNOWN claim");
        auto second=original;second.request.nonce=std::string(64,'2');second.request_sha=one_util::sha256_digest(second.request.to_xml());
        check(!journal.prepare(second,error),"UNKNOWN blocks another move of the exact native VM");
        check(!journal.transition(original.request.nonce,"UNKNOWN","AUTHORIZED",false,"",error),"readback cannot redispatch uncertain work");
        check(!journal.transition(original.request.nonce,"UNKNOWN","SETTLED",true,"",error),"settlement without actual original terminal proof is refused");
        check(journal.transition(original.request.nonce,"UNKNOWN","SETTLED",true,"",error,std::string(64,'5')),"proven original native completion settles exact lineage");
        check(journal.idle()&&!journal.prepare(original,error),"settlement permits a fresh nonce but never reuses original");
        check(journal.prepare(second,error),"fresh reviewed request obtains next exact VM claim");
        check(journal.transition(second.request.nonce,"PREPARED","AUTHORIZED",false,"",error),"next original authorization persists");
        check(!journal.transition(second.request.nonce,"AUTHORIZED","REJECTED",false,"",error),"no-effect rejection requires immutable proof");
        check(journal.transition(second.request.nonce,"AUTHORIZED","REJECTED",false,std::string(64,'3'),error),"pre-dispatch causal zero-effect evidence can retire original claim");
    }
    body.clear();
    {
        Journal journal(42,backend);
        check(journal.prepare(original,error),"new pre-History recovery fixture");
        check(journal.transition(original.request.nonce,"PREPARED","AUTHORIZED",false,"",error),"original authorization");
        check(journal.transition(original.request.nonce,"AUTHORIZED","DISPATCH_PENDING",false,"",error),"original pending API entry");
        check(journal.transition(original.request.nonce,"DISPATCH_PENDING","DISPATCHING",false,"",error),"original History intent");
        check(journal.transition(original.request.nonce,"DISPATCHING","API_REFUSED",false,"",error),"observed API refusal is nonterminal");
        check(!journal.idle(),"observed API refusal retains original nonce");
        check(!journal.transition(original.request.nonce,"API_REFUSED","DISPATCHING",false,"",error),"API refusal never permits replay");
        check(!journal.transition(original.request.nonce,"API_REFUSED","REJECTED",false,"",error),"terminal refusal needs original canonical proof");
        check(journal.transition(original.request.nonce,"API_REFUSED","REJECTED",false,std::string(64,'3'),error),"terminal original no-effect proof releases claim");
    }
    body.clear();
    {
        Journal journal(42,backend);check(journal.refuse(refusal,error),"expired/lost preflight durably consumes original refused nonce");
        check(journal.idle()&&!journal.prepare(original,error),"refusal blocks nonce replay without inventing active migration");
        check(!journal.refuse(refusal,error),"same pre-claim refusal is not written twice");
    }
    {
        Journal journal(42,backend);check(journal.ready()&&journal.refusal(refusal.request.nonce)&&journal.refusal(refusal.request.nonce)->proof==refusal.proof,"readback recovers exact refusal after lost response");
        const int before=writes;check(journal.refusal(refusal.request.nonce)&&writes==before,"refusal readback has no publication side effect");
    }
    body.clear();writable=false;ambiguous=true;
    {Journal journal(42,backend);check(!journal.prepare(original,error)&&!journal.ready(),"uncertain native claim write never authorizes provider dispatch");}
    writable=true;ambiguous=false;
    {Journal journal(42,backend);check(journal.ready()&&!journal.idle(),"stored uncertain PREPARED remains held after restart");}
    body.clear();writable=false;ambiguous=true;
    {Journal journal(42,backend);check(!journal.refuse(refusal,error)&&!journal.ready(),"uncertain refusal write never emits definite no-effect status");}
    writable=true;ambiguous=false;
    {Journal journal(42,backend);check(journal.ready()&&journal.refusal(refusal.request.nonce),"stored refusal can be reconciled by later read-only request");}
    body=change(body,refusal.proof,std::string(64,'0'));
    {Journal journal(42,backend);check(!journal.ready(),"tampered journal refuses overwrite");}
    readable=false;
    {Journal journal(42,backend);check(!journal.ready(),"unavailable journal fails closed");}
    readable=true;body.clear();archive.clear();
    bool admitted[2]={false,false};
    std::thread first([&]{std::string detail;Journal journal(42,backend);admitted[0]=journal.prepare(original,detail);});
    std::thread second([&]{std::string detail;Journal journal(42,backend);admitted[1]=journal.prepare(original,detail);});
    first.join();second.join();
    check(admitted[0]!=admitted[1],"concurrent replay produces exactly one durable original claim");
    auto completed=original;completed.phase="SETTLED";completed.exercised=true;completed.terminal_proof=std::string(64,'5');
    std::string full="<ONEDRS_MOVE_JOURNAL><VERSION>1</VERSION>"+completed.to_xml();
    for(int i=0;i<255;++i)
    {
        auto entry=refusal;entry.request.nonce=one_util::sha256_digest("refused-nonce-"+std::to_string(i));
        entry.request_sha=one_util::sha256_digest(entry.request.to_xml());entry.proof=entry.proof_sha();full+=entry.to_xml();
    }
    full+="</ONEDRS_MOVE_JOURNAL>";body=full;
    auto fresh=original;fresh.request.nonce=one_util::sha256_digest("new-reviewed-native-move");fresh.request_sha=one_util::sha256_digest(fresh.request.to_xml());
    archive_writable=false;
    {Journal journal(42,backend);check(journal.ready()&&!journal.prepare(fresh,error)&&!journal.ready(),"archive write failure blocks hot-history retirement and next move");}
    check(body==full&&archive.empty(),"failed archive preserves exact complete hot history");
    archive_writable=true;archive_readback=false;
    {Journal journal(42,backend);check(!journal.prepare(fresh,error)&&!journal.ready(),"archive readback failure refuses continuation");}
    check(body==full&&archive.count(original.request.nonce),"archive uncertainty leaves hot record intact");
    archive_readback=true;writable=false;
    {Journal journal(42,backend);check(!journal.prepare(fresh,error)&&!journal.ready(),"crash after archive before hot update remains unresolved");}
    check(body==full&&archive.at(original.request.nonce)==completed.to_xml(),"archive-before-index crash retains byte-identical copies");
    writable=true;const int archived_before=archive_writes;
    {Journal journal(42,backend);check(journal.prepare(fresh,error),"verified immutable archive permits ongoing work beyond hot capacity");}
    check(archive_writes==archived_before,"crash recovery never rewrites an existing immutable archive");
    {
        Journal journal(42,backend);
        check(journal.find(original.request.nonce)&&journal.find(original.request.nonce)->to_xml()==completed.to_xml(),"old exact nonce readback retrieves preserved terminal history");
        check(!journal.prepare(original,error),"archived nonce can never obtain another native dispatch claim");
        check(journal.unresolved()&&journal.unresolved()->request.nonce==fresh.request.nonce,"only current original move retains unresolved authority");
    }
    const auto held=body;const int before_hold_archive=archive_writes;
    auto another=fresh;another.request.nonce=one_util::sha256_digest("blocked-by-original-claim");another.request_sha=one_util::sha256_digest(another.request.to_xml());
    {Journal journal(42,backend);check(!journal.prepare(another,error),"unresolved claim cannot be archived to admit a second move");}
    check(body==held&&archive_writes==before_hold_archive,"unresolved record and archive remain unchanged");
    body.clear();archive_readable=false;
    {Journal journal(42,backend);check(!journal.prepare(another,error)&&!journal.ready(),"missing archive read authority never permits old-nonce replay");}
    archive_readable=true;archive[another.request.nonce]=change(completed.to_xml(),"<CALLER_UID>2</CALLER_UID>","<CALLER_UID>9</CALLER_UID>");
    {Journal journal(42,backend);check(!journal.prepare(another,error)&&!journal.ready(),"archive with wrong original nonce identity fails closed");}
    // Large valid placement receipts reach the byte bound before 256 entries.
    // Preserve every retired nonce and leave room for a terminal-proof update.
    body.clear();archive.clear();archive_readable=true;
    auto large=completed;large.group_sha=std::string(64,'6');large.request.expires_at=1800000200;
    for(int i=0;i<56;++i)
        large.snapshot.violations.push_back({one_util::sha256_digest("large-constraint-"+std::to_string(i)),"ROLE_AFFINITY",std::string(2000,'x')});
    large.request.waive=large.snapshot.violation_ids();large.request_sha=one_util::sha256_digest(large.request.to_xml());
    check(parsed.from_xml(large.to_xml()),"large immutable placement receipt remains valid bounded native XML");
    const size_t byte_limit=16*1024*1024;
    const std::string journal_start="<ONEDRS_MOVE_JOURNAL><VERSION>1</VERSION>",journal_end="</ONEDRS_MOVE_JOURNAL>";
    std::string byte_history=journal_start,first_large_nonce;int byte_entries=0;
    while(byte_history.size()+large.to_xml().size()+journal_end.size()<=byte_limit)
    {
        large.request.nonce=one_util::sha256_digest("large-terminal-"+std::to_string(byte_entries));
        large.request_sha=one_util::sha256_digest(large.request.to_xml());
        if(byte_entries==0)first_large_nonce=large.request.nonce;
        byte_history+=large.to_xml();++byte_entries;
    }
    body=byte_history+journal_end;
    auto large_next=large;large_next.phase="PREPARED";large_next.exercised=false;large_next.terminal_proof.clear();
    large_next.request.nonce=one_util::sha256_digest("large-next-original");large_next.request_sha=one_util::sha256_digest(large_next.request.to_xml());
    check(byte_entries<256&&body.size()+large_next.to_xml().size()>byte_limit,"byte-capacity fixture reaches bytes before record count");
    {Journal journal(42,backend);check(journal.ready()&&journal.prepare(large_next,error),"byte-bound archival admits next original claim without losing old receipts");}
    check(body.size()<=byte_limit&&archive.count(first_large_nonce),"hot history remains bounded and original terminal nonce is archived");
    {Journal journal(42,backend);check(journal.ready()&&journal.find(first_large_nonce)&&journal.unresolved(),"byte-bound compacted journal reloads and retains both nonce lineages");}
    // Build an exact near-full journal with an unresolved original claim. Its
    // proof must become durable even when adding 64 bytes requires archival.
    archive.clear();auto pending=original;pending.phase="UNKNOWN";
    std::vector<std::string> sized_records;size_t used=journal_start.size()+journal_end.size()+pending.to_xml().size();
    while(used+large.to_xml().size()<=byte_limit)
    {
        large.request.nonce=one_util::sha256_digest("proof-capacity-terminal-"+std::to_string(sized_records.size()));
        large.request_sha=one_util::sha256_digest(large.request.to_xml());
        sized_records.push_back(large.to_xml());used+=sized_records.back().size();
    }
    auto filler=completed;filler.request.nonce=one_util::sha256_digest("proof-capacity-filler");filler.request.reason="F";
    filler.request_sha=one_util::sha256_digest(filler.request.to_xml());
    if(byte_limit-used<filler.to_xml().size()+8){used-=sized_records.back().size();sized_records.pop_back();}
    const size_t filler_size=byte_limit-used-8;
    while(filler.to_xml().size()+filler.snapshot.violations.size()*1999<filler_size)
    {
        const auto id=one_util::sha256_digest("filler-constraint-"+std::to_string(filler.snapshot.violations.size()));
        filler.snapshot.violations.push_back({id,"ROLE_AFFINITY","x"});filler.request.waive.insert(id);
        filler.group_sha=std::string(64,'6');filler.request.expires_at=1800000200;
    }
    size_t padding=filler_size-filler.to_xml().size();
    for(auto& finding:filler.snapshot.violations)
    {const auto add=std::min<size_t>(padding,1999);finding.detail.append(add,'x');padding-=add;}
    filler.request_sha=one_util::sha256_digest(filler.request.to_xml());
    check(padding==0&&filler.to_xml().size()==filler_size&&parsed.from_xml(filler.to_xml()),"terminal-growth fixture contains only valid closed native receipts");
    body=journal_start+pending.to_xml();for(const auto& value:sized_records)body+=value;body+=filler.to_xml()+journal_end;
    check(body.size()==byte_limit-8&&sized_records.size()+2<256,"terminal-growth fixture has eight bytes of remaining capacity");
    {Journal journal(42,backend);check(journal.ready()&&journal.transition(pending.request.nonce,"UNKNOWN","SETTLED",true,"",error,std::string(64,'5')),"original terminal proof is persisted after byte-bound archival");}
    {Journal journal(42,backend);check(journal.ready()&&journal.idle()&&journal.find(pending.request.nonce)->terminal_proof==std::string(64,'5'),"proof-capacity recovery retains durable terminal ownership release");}
    check(argc==3,"LIVE and COLD CPU/network fixture files provided");
    std::ifstream file(argv[1]);std::string proof((std::istreambuf_iterator<char>(file)),{}),digest;
    one_drs_move_cpu::Request cpu;cpu.vm_id=42;cpu.source_id=0;cpu.target_id=1;cpu.challenge=std::string(64,'a');
    cpu.realm=original.snapshot.realm;cpu.vm_uuid="4211853b-501c-4a48-94fe-2692ead8fd17";cpu.deploy_id=cpu.vm_uuid;
    cpu.domain_name="one-42";cpu.source="rc01.candidate-lab.internal";cpu.target="rc02.candidate-lab.internal";
    check(cpu.nic_material_sha256()=="a473703fa16c6101d4bb06024d32deae4276be768caba52cf1f3b2770b8992b6","C++ independently verifies the empty native NIC inventory digest");
    cpu.live=true;cpu.nics={{0,100,1450,"02:00:00:00:00:42","br-rc-guest","dummy"}};
    check(cpu.nic_material_sha256()=="97373c778e895a98921b34d54a8a61143a7d8c5cc66e876834ef0f9ee2a9cf70","C++ independently verifies Python NIC material framing");
    check(one_drs_move_cpu::verify(cpu,proof,1800000000,1800000001,digest,error)&&digest=="6990b6612163a082a6b3e2a27403ff968d813229ed90e54e35476ce9dd73d101","C++ independently verifies Python LIVE CPU/network semantic framing fixture");
    for(const auto& malformed:std::vector<std::string>{
        change(proof,"<COMPATIBLE>1</COMPATIBLE>","<COMPATIBLE>0</COMPATIBLE>"),
        change(proof,"<NETWORK_COMPATIBLE>1</NETWORK_COMPATIBLE>","<NETWORK_COMPATIBLE>0</NETWORK_COMPATIBLE>"),
        change(proof,"<CPU_CHECKED>1</CPU_CHECKED>","<CPU_CHECKED>0</CPU_CHECKED>"),
        change(proof,"<NIC_MATERIAL_SHA256>"+cpu.nic_material_sha256()+"</NIC_MATERIAL_SHA256>","<NIC_MATERIAL_SHA256>"+std::string(64,'0')+"</NIC_MATERIAL_SHA256>"),
        change(proof,"<CPU_MODE>custom</CPU_MODE>","<CPU_MODE>host-passthrough</CPU_MODE>"),
        change(proof,"<TARGET_HOST_ID>1</TARGET_HOST_ID>","<TARGET_HOST_ID>2</TARGET_HOST_ID>"),
        change(proof,"<DEPLOY_ID>"+cpu.vm_uuid+"</DEPLOY_ID>","<DEPLOY_ID>one-42</DEPLOY_ID>"),
        change(proof,"<DOMAIN_NAME>one-42</DOMAIN_NAME>","<DOMAIN_NAME>one-43</DOMAIN_NAME>"),
        change(proof,"<ISSUED_AT>1800000000</ISSUED_AT>","<ISSUED_AT>1799999999</ISSUED_AT>"),
        change(proof,"<ISSUED_AT>1800000000</ISSUED_AT>","<ISSUED_AT>1800000002</ISSUED_AT>"),
        change(proof,"<SOURCE_BOOT_ID>4b93df34-344a-4e93-8772-a0850d7c91df</SOURCE_BOOT_ID>","<SOURCE_BOOT_ID>4b93df34-344a-4e93-8772-a0850d7c91de</SOURCE_BOOT_ID>"),
        change(proof,"<TARGET_QEMU_VERSION>10.1.0</TARGET_QEMU_VERSION>","<TARGET_QEMU_VERSION>10.2.0</TARGET_QEMU_VERSION>"),
        change(proof,"<EMULATOR>/usr/libexec/qemu-kvm</EMULATOR>","<EMULATOR>/tmp/fake</EMULATOR>"),
        change(proof,"<COMPATIBLE>1</COMPATIBLE>","<COMPATIBLE>1</COMPATIBLE><COMPATIBLE>1</COMPATIBLE>"),
        change(proof,"<ONEDRS_CPU_PROOF>","<ONEDRS_CPU_PROOF xmlns='foreign'>"),
        "<!DOCTYPE ONEDRS_CPU_PROOF>"+proof})
        check(!one_drs_move_cpu::verify(cpu,malformed,1800000000,1800000001,digest,error),"invalid or changed actual CPU/network evidence refused");
    std::ifstream cold_file(argv[2]);std::string cold_proof((std::istreambuf_iterator<char>(cold_file)),{});
    auto cold=cpu;cold.live=false;
    check(one_drs_move_cpu::verify(cold,cold_proof,1800000000,1800000001,digest,error)&&digest=="3f8c723b67e3ce32988d5299e633ce19cf96f870f4bc459ba8769c3259feb282","COLD independently proves actual custom CPU and network compatibility");
    // This is the original well-framed V2 cold receipt, including its valid
    // semantic digest. It must no longer qualify merely because LIVE is zero.
    auto unchecked_cold=change(cold_proof,"<CPU_CHECKED>1</CPU_CHECKED>","<CPU_CHECKED>0</CPU_CHECKED>");
    unchecked_cold=change(unchecked_cold,"<COMPARE_SHA256>9fb343362f49de36b7db13d02f8ccf84829565ed73ca70929d5c1cab5fd10ea7</COMPARE_SHA256>","<COMPARE_SHA256></COMPARE_SHA256>");
    unchecked_cold=change(unchecked_cold,"<SEMANTIC_SHA256>3f8c723b67e3ce32988d5299e633ce19cf96f870f4bc459ba8769c3259feb282</SEMANTIC_SHA256>","<SEMANTIC_SHA256>121ad1ed3d03589e0bcb1035f1b5ff01bb552cd782cb3a1022a48de2731d05e4</SEMANTIC_SHA256>");
    check(!one_drs_move_cpu::verify(cold,unchecked_cold,1800000000,1800000001,digest,error),"COLD requires CPU comparison even for the original valid unchecked receipt digest");
    check(!one_drs_move_cpu::verify(cpu,cold_proof,1800000000,1800000001,digest,error),"COLD compatibility evidence cannot authorize LIVE dispatch");
    check(!one_drs_move_cpu::verify(cold,proof,1800000000,1800000001,digest,error),"LIVE receipt cannot substitute for an exact COLD request");
    auto invalid_bridge=cpu;invalid_bridge.nics[0].bridge="_invalid";
    check(!invalid_bridge.valid(),"native bridge framing uses the collector's exact constrained name grammar");
    auto foreign=cpu;foreign.deploy_id="one-42";check(!foreign.valid(),"deploy UUID is distinct from libvirt domain name");
    foreign=cpu;foreign.source="-oProxyCommand=bad";check(!foreign.valid(),"native host input cannot become SSH options");
    foreign=cpu;foreign.challenge=std::string(64,'b');check(!one_drs_move_cpu::verify(foreign,proof,1800000000,1800000001,digest,error),"CPU receipt binds fresh native challenge");
    check(!one_drs_move_cpu::verify(cpu,proof,1800000000,1800000031,digest,error),"unbounded collector elapsed time refuses");
    const std::string native_vm="<VM><ID>42</ID><TEMPLATE><NIC><NIC_ID>0</NIC_ID><NETWORK_ID>7</NETWORK_ID>"
        "<AR_ID>0</AR_ID><MAC>52:54:00:ce:20:65</MAC><BRIDGE>br-rc-guest</BRIDGE><BRIDGE_TYPE>linux</BRIDGE_TYPE>"
        "<VN_MAD>dummy</VN_MAD><MTU>1450</MTU><IP>10.247.20.101</IP></NIC></TEMPLATE></VM>";
    const std::string native_network="<VNET><ID>7</ID><STATE>1</STATE><CLUSTERS><ID>100</ID></CLUSTERS>"
        "<BRIDGE>br-rc-guest</BRIDGE><BRIDGE_TYPE>linux</BRIDGE_TYPE><VN_MAD>dummy</VN_MAD><VLAN_ID/><OUTER_VLAN_ID/><PHYDEV/>"
        "<TEMPLATE><MTU>1450</MTU></TEMPLATE><AR_POOL><AR><AR_ID>0</AR_ID><LEASES><LEASE>"
        "<VM>42</VM><MAC>52:54:00:ce:20:65</MAC><IP>10.247.20.101</IP></LEASE></LEASES></AR></AR_POOL></VNET>";
    auto bound=cpu;int native_reads=0;
    const auto network_reader=[&](int id,std::string& xml){++native_reads;if(id!=7)return false;xml=native_network;return true;};
    check(one_drs_move_cpu::bind_nics(native_vm,100,network_reader,bound,error)&&native_reads==1&&bound.nics.size()==1&&
          bound.nics[0].network_id==7&&bound.nics[0].bridge=="br-rc-guest"&&bound.nics[0].mtu==1450,
          "collector NIC inventory comes from exact native VM VNET and allocated lease");
    for(const auto& changed:std::vector<std::string>{
        change(native_vm,"<NETWORK_ID>7</NETWORK_ID>","<NETWORK_ID>8</NETWORK_ID>"),
        change(native_vm,"<NIC_ID>0</NIC_ID>","<NIC_ID>0</NIC_ID><NIC_ID>1</NIC_ID>"),
        change(native_vm,"<AR_ID>0</AR_ID>",""),
        change(native_vm,"<BRIDGE>br-rc-guest</BRIDGE>","<BRIDGE>foreign</BRIDGE>"),
        change(native_vm,"<VN_MAD>dummy</VN_MAD>","<VN_MAD>802.1Q</VN_MAD>"),
        change(native_vm,"<MAC>52:54:00:ce:20:65</MAC>","<MAC>52:54:00:ce:20:66</MAC>"),
        change(native_vm,"<IP>10.247.20.101</IP>","<IP>10.247.20.102</IP>"),
        change(native_vm,"<MTU>1450</MTU>","<MTU>1500</MTU>"),
        change(native_vm,"</TEMPLATE>","<NIC_ALIAS/></TEMPLATE>"),
        change(native_vm,"</TEMPLATE>","<PCI/></TEMPLATE>")})
        check(!one_drs_move_cpu::bind_nics(changed,100,network_reader,bound,error),"changed or unsupported native NIC custody is nonwaivable");
    for(const auto& changed:std::vector<std::string>{
        change(native_network,"<STATE>1</STATE>","<STATE>6</STATE>"),
        change(native_network,"<ID>100</ID>","<ID>101</ID>"),
        change(native_network,"<BRIDGE_TYPE>linux</BRIDGE_TYPE>","<BRIDGE_TYPE>openvswitch</BRIDGE_TYPE>"),
        change(native_network,"<VLAN_ID/>","<VLAN_ID>123</VLAN_ID>"),
        change(native_network,"<VM>42</VM>","<VM>43</VM>"),
        change(native_network,"<MAC>52:54:00:ce:20:65</MAC>","<MAC>52:54:00:ce:20:66</MAC>"),
        change(native_network,"<MTU>1450</MTU>","<MTU>1500</MTU>")})
    {
        const auto changed_reader=[&](int id,std::string& xml){if(id!=7)return false;xml=changed;return true;};
        check(!one_drs_move_cpu::bind_nics(native_vm,100,changed_reader,bound,error),"actual native VNET state cluster bridge or lease mismatch refuses");
    }
    const auto unavailable=[](int,std::string&){return false;};
    check(!one_drs_move_cpu::bind_nics(native_vm,100,unavailable,bound,error),"unavailable authoritative VNET is not a generic bridge readiness pass");
    check(one_drs_move_cpu::bind_nics("<VM><ID>42</ID><TEMPLATE/></VM>",100,unavailable,bound,error)&&bound.nics.empty(),
          "actual native absence of NICs has an exact empty inventory");
    auto no_network_proof=original;no_network_proof.compatibility_proof_sha.clear();
    check(!parsed.from_xml(no_network_proof.to_xml()),"cold move without authoritative network proof cannot become a durable claim");

    std::cout<<"TOTAL "<<checks<<" PASS_SOURCE_ONLY\n";return 0;
}
catch(const std::exception& error){std::cerr<<"FAIL "<<error.what()<<'\n';return 1;}
}
