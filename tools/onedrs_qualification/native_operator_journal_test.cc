#include "OneDRSOperatorInput.h"
#include "OneDRSOperatorJournal.h"
#include <iostream>
#include <stdexcept>
using namespace one_drs_operator;
namespace {
int checks=0;
void check(bool value,const char* label){if(!value)throw std::runtime_error(label);++checks;std::cout<<"PASS "<<label<<'\n';}
Publication sample(int vm=53,int group=23)
{
 Publication p;p.vm_id=vm;p.group_id=group;p.actor_uid=12;p.authority=std::string(64,'1');
 p.nonce=std::string(64,'2');p.action="VMGROUP_MEMBER_ADD";p.reason="Reviewed & recorded\nsecond line";p.role="app";
 p.vm_before=std::string(64,'a');p.vm_after=std::string(64,'b');p.group_before=std::string(64,'c');p.group_after=std::string(64,'d');
 return p;
}
}
int main()
{
 try{
 std::string error;
 const std::string role="<ROLE><NAME>app</NAME><POLICY>ANTI_AFFINED</POLICY><HOST_AFFINED>1,2</HOST_AFFINED><HOST_ANTI_AFFINED>2</HOST_ANTI_AFFINED></ROLE>";
 check(template_shape("<TEMPLATE><NAME>owned</NAME>"+role+"</TEMPLATE>",true,false,error),"closed create XML accepted");
 check(template_shape("<TEMPLATE>"+role+"</TEMPLATE>",false,true,error),"closed role XML accepts simultaneous allow and deny");
 check(template_shape("<TEMPLATE><DESCRIPTION>a &amp; b</DESCRIPTION></TEMPLATE>",false,false,error),"XML escaping preserved");
 for(const auto& bad:std::vector<std::string>{
  "<TEMPLATE><ROLE><NAME>a</NAME><NAME>b</NAME><POLICY>NONE</POLICY></ROLE></TEMPLATE>",
  "<TEMPLATE><ROLE><NAME>a</NAME><POLICY>NONE</POLICY><VMS>53</VMS></ROLE></TEMPLATE>",
  "<TEMPLATE><ROLE ID='0'><NAME>a</NAME><POLICY>NONE</POLICY></ROLE></TEMPLATE>",
  "<TEMPLATE xmlns='urn:foreign'>"+role+"</TEMPLATE>",
  "<TEMPLATE>"+role+"</TEMPLATE><TEMPLATE/>",
  "<!DOCTYPE TEMPLATE [<!ENTITY x 'bad'>]><TEMPLATE><ROLE><NAME>&x;</NAME><POLICY>NONE</POLICY></ROLE></TEMPLATE>",
  "<TEMPLATE><ROLE><NAME>a</NAME><POLICY>NONE</POLICY><HOST_AFFINED>1,1</HOST_AFFINED></ROLE></TEMPLATE>",
  "<TEMPLATE><ROLE><NAME>a</NAME><POLICY>NONE</POLICY><HOST_AFFINED>-1</HOST_AFFINED></ROLE></TEMPLATE>",
  "<TEMPLATE><ROLE><NAME>a</NAME><POLICY>NONE</POLICY><HOST_AFFINED>2147483648</HOST_AFFINED></ROLE></TEMPLATE>",
  "<TEMPLATE><ROLE><NAME>a</NAME><POLICY>NONE</POLICY><HOST_AFFINED>1,</HOST_AFFINED></ROLE></TEMPLATE>",
  "ROLE=[NAME=app,POLICY=NONE]",
  "<TEMPLATE><ROLE><NAME><INJECT>x</INJECT></NAME><POLICY>NONE</POLICY></ROLE></TEMPLATE>"
 })check(!template_shape(bad,false,true,error),"ambiguous or injected native input refused");
 Publication p=sample(),parsed;
 check(parsed.from_xml(p.to_xml())&&parsed.to_xml()==p.to_xml(),"publication exact native XML roundtrip");
 auto malformed=p;malformed.vm_after=malformed.vm_before;
 check(!parsed.from_xml(malformed.to_xml()),"no-op publication identity refused");
 malformed=p;malformed.action="VM_BLOCK";check(!parsed.from_xml(malformed.to_xml()),"unrelated operation refused");
 malformed=p;malformed.state="COMPLETE";check(!parsed.from_xml(malformed.to_xml()),"unacknowledged complete refused");
 std::string body;bool readable=true,writable=true,ambiguous=false;int writes=0;
 JournalBackend backend{
  [&](std::string& out){out=body;return readable;},
  [&](const std::string& expected,const std::string& in){++writes;if(body!=expected)return false;if(writable||ambiguous)body=in;return writable;}
 };
 {
  Journal journal(backend);check(journal.ready()&&journal.idle(53,23),"empty native journal has no active publication");
  check(journal.prepare(p,error),"original delta durably prepared before canonical writes");
  check(!journal.idle(53,99)&&!journal.idle(99,23),"same VM or group cannot start a second publication");
  auto reused=sample(54,24);check(!journal.prepare(reused,error),"duplicate nonce cannot poison a different group publication");
 }
 {
  Journal journal(backend);check(journal.ready(),"prepared journal survives new reader");
  const auto item=journal.for_group(23);check(item&&item->vm_id==53&&item->reason==p.reason,"original actor and reason retained");
  auto second=sample(54,23);second.nonce=std::string(64,'3');check(!journal.prepare(second,error),"pending publication cannot be overwritten");
  check(!journal.acknowledge(p.nonce,p.nonce,"new reason",error),"original nonce cannot acknowledge reconciliation");
  check(journal.acknowledge(p.nonce,std::string(64,'4'),"Reviewed exact missing row",error),"distinct reviewed reconciliation acknowledged");
 }
 {
  Journal journal(backend);check(journal.ready(),"acknowledged journal survives new reader");
  const auto item=journal.for_group(23);check(item&&item->state=="COMPLETE"&&item->acknowledgement_nonce==std::string(64,'4'),"completion identity remains queryable");
  check(journal.idle(53,23),"completion does not retain an active membership lock");
  check(!journal.acknowledge(p.nonce,std::string(64,'5'),"Replay",error),"completed publication cannot be reconciled twice");
  auto next=sample();next.nonce=std::string(64,'6');check(journal.prepare(next,error),"next reviewed change replaces only completed receipt");
  check(journal.erase(next.nonce,error),"acknowledged original two-row publication retires record");
 }
 {
  writable=false;ambiguous=true;Journal journal(backend);
  check(!journal.prepare(p,error)&&!journal.ready(),"ambiguous prepare never permits canonical continuation");
 }
 {
  writable=true;ambiguous=false;Journal journal(backend);
  check(journal.ready()&&journal.for_vm(53),"ambiguous stored intent is recoverable only as recorded pending publication");
  readable=false;
 }
 {Journal journal(backend);check(!journal.ready(),"unavailable native journal refuses new work");}
 readable=true;body="<ONE_DRS_OPERATOR_PUBLICATIONS><VERSION>1</VERSION><FORGED/></ONE_DRS_OPERATOR_PUBLICATIONS>";
 {Journal journal(backend);check(!journal.ready(),"malformed native journal refuses overwrite");}
 body.clear();writable=false;ambiguous=false;
 {Journal journal(backend);check(!journal.prepare(p,error),"failed prepare stays unacknowledged");}
 check(body.empty(),"failed prepare did not invent durable authority");
 writable=true;
 {
  Journal journal(backend);check(journal.prepare(p,error),"new reader persists the original absent journal");
  const auto original=body;body="externally changed canonical row";
  check(!journal.erase(p.nonce,error)&&body=="externally changed canonical row", "stale previous-body CAS cannot erase a changed journal");
  body=original;
 }
 {
  Journal journal(backend);check(journal.persisted_body()==body,"reloaded journal retains exact canonical bytes for row custody");
  check(journal.erase(p.nonce,error),"fresh canonical previous-body CAS retires original acknowledged journal");
 }
 std::cout<<"TOTAL "<<checks<<" PASS\n";return 0;
 }catch(const std::exception& e){std::cerr<<"FAIL "<<e.what()<<'\n';return 1;}
}
