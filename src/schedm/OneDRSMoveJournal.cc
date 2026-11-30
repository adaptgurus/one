#include "OneDRSMove.h"
#include "OneDRSMoveXML.h"
#include "OneDRSAdmission.h"
#include "Nebula.h"
#include "NebulaUtil.h"
#include "ObjectXML.h"
#include <libxml/parser.h>
#include <algorithm>
#include <climits>
#include <cctype>
#include <map>
#include <memory>
#include <sstream>

namespace one_drs_move
{
namespace
{
bool hex(const std::string& value, size_t size)
{
    return value.size()==size && std::all_of(value.begin(),value.end(),[](unsigned char c)
    {return (c>='0'&&c<='9')||(c>='a'&&c<='f');});
}
bool identifier(const std::string& value)
{
    const auto alnum=[](unsigned char c){return (c>='A'&&c<='Z')||(c>='a'&&c<='z')||(c>='0'&&c<='9');};
    return !value.empty()&&value.size()<=128&&alnum(value.front())&&
        std::all_of(value.begin(),value.end(),[&](unsigned char c)
        {return alnum(c)||c=='_'||c=='.'||c==':'||c=='-';});
}
bool uuid(const std::string& value)
{
    if(value.size()!=36||value=="00000000-0000-0000-0000-000000000000")return false;
    for(size_t i=0;i<value.size();++i)
        if(i==8||i==13||i==18||i==23){if(value[i]!='-')return false;}
        else if(!((value[i]>='0'&&value[i]<='9')||(value[i]>='a'&&value[i]<='f')))return false;
    return true;
}
bool text(const std::string& value,size_t limit)
{
    return !value.empty()&&value.size()<=limit &&
        !isspace(static_cast<unsigned char>(value.front())) &&
        !isspace(static_cast<unsigned char>(value.back())) &&
        std::all_of(value.begin(),value.end(),[](unsigned char c){return c>=32||c=='\n'||c=='\t';});
}
bool number(const std::string& value,long long& result)
{
    if(value.empty()||(value.size()>1&&value[0]=='0')||value.size()>19||
       value.find_first_not_of("0123456789")!=std::string::npos)return false;
    try{result=std::stoll(value);}catch(...){return false;}
    return result>=0;
}
std::string tag(const std::string& name,const std::string& value)
{return '<'+name+'>'+one_drs_move_xml::escape(value)+"</"+name+'>';}
template<typename T>std::string tag(const std::string& name,T value)
{return tag(name,std::to_string(value));}
std::string ids(const std::string& name,const std::set<std::string>& values)
{
    std::string out='<'+name+'>';
    for(const auto& value:values)out+=tag("ID",value);
    return out+"</"+name+'>';
}
bool native_xml(const std::string& body,ObjectXML& xml,size_t limit)
{
    return body.size()<=limit && body.find("<!")==std::string::npos &&
        xml.update_from_str(body)==0;
}
std::string serialize(const std::vector<Record>& records,const std::vector<Refusal>& refusals)
{
    std::string out="<ONEDRS_MOVE_JOURNAL><VERSION>1</VERSION>";
    for(const auto& record:records)out+=record.to_xml();
    for(const auto& refusal:refusals)out+=refusal.to_xml();
    return out+"</ONEDRS_MOVE_JOURNAL>";
}
JournalBackend native_backend(int vid)
{
    const auto name="ONE_DRS_MOVE_V1_"+std::to_string(vid);
    const auto observed=std::make_shared<std::string>();
    return {
        [name,observed](std::string& out)
        {
            out.clear();
            if(Nebula::instance().select_sys_attribute(name,out)!=0)return false;
            *observed=out;return true;
        },
        [vid,observed](const std::string& body)
        {
            if(!one_drs_admission::persist_move_journal(vid,"",*observed,body))return false;
            *observed=body;return true;
        },
        [name](const std::string& nonce,std::string& out)
        {
            out.clear();return hex(nonce,64)&&
                Nebula::instance().select_sys_attribute(name+"_NONCE_"+nonce,out)==0;
        },
        [vid](const std::string& nonce,const std::string& body)
        {
            return hex(nonce,64)&&one_drs_admission::persist_move_journal(vid,nonce,"",body);
        }
    };
}
}

std::set<std::string> Snapshot::violation_ids() const
{
    std::set<std::string> out;
    for(const auto& item:violations)out.insert(item.id);
    return out;
}
std::string Snapshot::to_xml() const
{
    std::string out="<ONEDRS_MOVE>"+tag("CAPABILITY",std::string(CAPABILITY))+
        tag("VM_ID",vm_id)+tag("UID",uid)+tag("GID",gid)+tag("VM_SHA256",vm_sha)+
        tag("SOURCE_HOST_ID",source)+tag("TARGET_HOST_ID",target)+tag("CLUSTER_ID",cluster)+
        tag("DATASTORE_ID",datastore)+tag("HISTORY_SEQ",sequence)+tag("LIVE",live?1:0)+
        tag("STATE",state)+tag("LCM_STATE",lcm)+tag("REALM_UUID",realm)+
        tag("RESOURCE_ID",resource)+tag("TENANT_HASH",tenant)+tag("ADOPTION_GRANT_SHA256",grant)+
        tag("SNAPSHOT_SHA256",sha)+tag("PREFLIGHT_EXPIRES_AT",expires_at)+"<NONWAIVABLE_BLOCKS>";
    for(const auto& item:blocks)out+="<BLOCK>"+tag("CODE",item.code)+tag("DETAIL",item.detail)+"</BLOCK>";
    out+="</NONWAIVABLE_BLOCKS><PLACEMENT_VIOLATIONS>";
    for(const auto& item:violations)out+="<VIOLATION>"+tag("ID",item.id)+tag("CODE",item.code)+tag("DETAIL",item.detail)+"</VIOLATION>";
    return out+"</PLACEMENT_VIOLATIONS></ONEDRS_MOVE>";
}
bool Snapshot::from_xml(const std::string& body)
{
    ObjectXML xml;
    if(!native_xml(body,xml,131072))return false;
    const std::string base="/ONEDRS_MOVE/";
    std::string capability;
    int live_value=-1,rc=xml.xpath(capability,(base+"CAPABILITY").c_str(),"");
    for(auto item:std::vector<std::pair<const char*,int*>>{
        {"VM_ID",&vm_id},{"UID",&uid},{"GID",&gid},{"SOURCE_HOST_ID",&source},
        {"TARGET_HOST_ID",&target},{"CLUSTER_ID",&cluster},{"DATASTORE_ID",&datastore},
        {"HISTORY_SEQ",&sequence},{"STATE",&state},{"LCM_STATE",&lcm},{"LIVE",&live_value}})
        rc+=xml.xpath(*item.second,(base+item.first).c_str(),-1);
    for(auto item:std::vector<std::pair<const char*,std::string*>>{
        {"REALM_UUID",&realm},{"RESOURCE_ID",&resource},{"TENANT_HASH",&tenant},
        {"ADOPTION_GRANT_SHA256",&grant},{"VM_SHA256",&vm_sha},{"SNAPSHOT_SHA256",&sha}})
        rc+=xml.xpath(*item.second,(base+item.first).c_str(),"");
    rc+=xml.xpath(expires_at,(base+"PREFLIGHT_EXPIRES_AT").c_str(),0LL);
    if(rc||capability!=CAPABILITY||vm_id<0||uid<=0||gid<=0||source<0||target<0||source==target||cluster<0||datastore<0||
       sequence<0||state<0||lcm<0||(live_value!=0&&live_value!=1)||expires_at<=0||
       !uuid(realm)||!identifier(resource)||!hex(tenant,16)||!hex(grant,64)||!hex(vm_sha,64)||!hex(sha,64))return false;
    live=live_value==1;blocks.clear();violations.clear();
    for(bool violation:{false,true})
    {
        std::vector<xmlNodePtr> nodes;
        xml.get_nodes(base+(violation?"PLACEMENT_VIOLATIONS/VIOLATION":"NONWAIVABLE_BLOCKS/BLOCK"),nodes);
        bool ok=nodes.size()<=512;
        for(auto node:nodes)
        {
            ObjectXML item(node);Finding finding;
            const std::string root=violation?"/VIOLATION/":"/BLOCK/";
            ok=ok&&item.xpath(finding.code,(root+"CODE").c_str(),"")==0&&
                item.xpath(finding.detail,(root+"DETAIL").c_str(),"")==0&&
                identifier(finding.code)&&text(finding.detail,2048);
            if(violation)ok=ok&&item.xpath(finding.id,(root+"ID").c_str(),"")==0&&hex(finding.id,64);
            (violation?violations:blocks).push_back(std::move(finding));
        }
        ObjectXML::free_nodes(nodes);if(!ok)return false;
    }
    return violation_ids().size()==violations.size()&&one_drs_move_xml::equivalent(body,to_xml());
}

std::string MoveRequest::to_xml() const
{
    return "<ONEDRS_MOVE_REQUEST>"+tag("TARGET_HOST_ID",target)+tag("LIVE",live?1:0)+
        tag("OPERATION_ID",operation)+tag("NONCE",nonce)+tag("ACTOR_ID",actor)+
        tag("RESOURCE_ID",resource)+tag("TENANT_HASH",tenant)+tag("REASON",reason)+
        tag("OVERRIDE_EXPIRES_AT",expires_at)+ids("WAIVE",waive)+"</ONEDRS_MOVE_REQUEST>";
}
bool MoveRequest::from_xml(const std::string& body,std::string& error)
{
    error="Invalid bounded native move request";
    if(body.empty()||body.size()>32768||body.find("<!")!=std::string::npos)return false;
    std::unique_ptr<xmlDoc,decltype(&xmlFreeDoc)> doc(
        xmlReadMemory(body.data(),static_cast<int>(body.size()),nullptr,nullptr,
                      XML_PARSE_NONET|XML_PARSE_NOBLANKS|XML_PARSE_NOERROR|XML_PARSE_NOWARNING),xmlFreeDoc);
    if(!doc||doc->intSubset||doc->extSubset)return false;
    auto root=xmlDocGetRootElement(doc.get());
    if(!root||root->ns||root->properties||std::string(reinterpret_cast<const char*>(root->name))!="ONEDRS_MOVE_REQUEST")return false;
    const std::vector<std::string> order={"TARGET_HOST_ID","LIVE","OPERATION_ID","NONCE","ACTOR_ID","RESOURCE_ID","TENANT_HASH","REASON","OVERRIDE_EXPIRES_AT","WAIVE"};
    std::map<std::string,std::string> values;waive.clear();size_t index=0;
    for(auto node=root->children;node;node=node->next)
    {
        if(node->type!=XML_ELEMENT_NODE||node->ns||node->properties||index>=order.size()||
           order[index++]!=reinterpret_cast<const char*>(node->name))return false;
        const std::string name(reinterpret_cast<const char*>(node->name));
        const auto scalar=[](xmlNodePtr n,std::string& out)
        {
            out.clear();
            for(auto child=n->children;child;child=child->next)
            {
                if(child->type!=XML_TEXT_NODE&&child->type!=XML_CDATA_SECTION_NODE)return false;
                if(child->content)out+=reinterpret_cast<const char*>(child->content);
            }
            return true;
        };
        if(name=="WAIVE")
        {
            std::string previous;
            for(auto id=node->children;id;id=id->next)
            {
                std::string value;
                if(id->type!=XML_ELEMENT_NODE||id->ns||id->properties||
                   std::string(reinterpret_cast<const char*>(id->name))!="ID"||!scalar(id,value)||
                   !hex(value,64)||(!previous.empty()&&previous>=value)||waive.size()>=512)return false;
                previous=value;waive.insert(value);
            }
        }
        else if(!scalar(node,values[name]))return false;
    }
    long long target_value=-1;
    if(index!=order.size()||!number(values["TARGET_HOST_ID"],target_value)||target_value>INT_MAX||
       !number(values["OVERRIDE_EXPIRES_AT"],expires_at)||
       (values["LIVE"]!="0"&&values["LIVE"]!="1"))return false;
    target=static_cast<int>(target_value);live=values["LIVE"]=="1";
    operation=values["OPERATION_ID"];nonce=values["NONCE"];actor=values["ACTOR_ID"];
    resource=values["RESOURCE_ID"];tenant=values["TENANT_HASH"];reason=values["REASON"];
    if(!uuid(operation)||!hex(nonce,64)||!identifier(actor)||!identifier(resource)||
       !hex(tenant,16)||!text(reason,2048)||(waive.empty()&&expires_at!=0)||(!waive.empty()&&expires_at==0))return false;
    error.clear();return true;
}

std::string Record::to_xml() const
{
    return "<MOVE_RECORD>"+tag("SNAPSHOT_XML",snapshot.to_xml())+
        tag("REQUEST_XML",request.to_xml())+tag("REQUEST_SHA256",request_sha)+
        tag("CALLER_UID",caller_uid)+tag("CALLER_GID",caller_gid)+tag("TERM",term)+
        tag("GENERATION",generation)+tag("INSTANCE",instance)+tag("PHASE",phase)+
        tag("GROUP_SHA256",group_sha)+tag("CPU_NETWORK_PROOF_SHA256",compatibility_proof_sha)+
        tag("EXERCISED",exercised?1:0)+tag("NO_DISPATCH_PROOF_SHA256",no_dispatch_proof)+
        tag("TERMINAL_PROOF_SHA256",terminal_proof)+"</MOVE_RECORD>";
}
bool Record::from_xml(const std::string& body)
{
    ObjectXML xml;std::string snap,req,error;int active=-1;
    if(!native_xml(body,xml,262144))return false;
    int rc=0;
    for(auto item:std::vector<std::pair<const char*,std::string*>>{
        {"SNAPSHOT_XML",&snap},{"REQUEST_XML",&req},{"REQUEST_SHA256",&request_sha},
        {"GENERATION",&generation},{"INSTANCE",&instance},{"PHASE",&phase},
        {"GROUP_SHA256",&group_sha},{"CPU_NETWORK_PROOF_SHA256",&compatibility_proof_sha},{"NO_DISPATCH_PROOF_SHA256",&no_dispatch_proof},
        {"TERMINAL_PROOF_SHA256",&terminal_proof}})
        rc+=xml.xpath(*item.second,(std::string("/MOVE_RECORD/")+item.first).c_str(),"");
    rc+=xml.xpath(caller_uid,"/MOVE_RECORD/CALLER_UID",-1);
    rc+=xml.xpath(caller_gid,"/MOVE_RECORD/CALLER_GID",-1);
    std::string term_value;long long parsed_term=-1;
    rc+=xml.xpath(term_value,"/MOVE_RECORD/TERM","");
    rc+=xml.xpath(active,"/MOVE_RECORD/EXERCISED",-1);
    if(rc||!number(term_value,parsed_term)||caller_uid<0||caller_gid<0||
       (active!=0&&active!=1)||!snapshot.from_xml(snap)||!request.from_xml(req,error)||
       request.target!=snapshot.target||request.live!=snapshot.live||request.resource!=snapshot.resource||
       request.tenant!=snapshot.tenant||request.waive!=snapshot.violation_ids()||
       !snapshot.blocks.empty()||!hex(request_sha,64)||request_sha!=one_util::sha256_digest(request.to_xml())||
       !hex(generation,64)||!hex(instance,64)||
       (!group_sha.empty()&&!hex(group_sha,64))||(!request.waive.empty()&&!hex(group_sha,64))||
       !hex(compatibility_proof_sha,64)||
       !std::set<std::string>{"PREPARED","AUTHORIZED","DISPATCH_PENDING","DISPATCHING","API_REFUSED","DISPATCHED","UNKNOWN","SETTLED","REJECTED","PHYSICALLY_CLOSED"}.count(phase))return false;
    term=static_cast<unsigned long long>(parsed_term);exercised=active==1;
    if((phase=="REJECTED")!=!no_dispatch_proof.empty()||
       (!no_dispatch_proof.empty()&&!hex(no_dispatch_proof,64))||
       ((phase=="PREPARED"||phase=="AUTHORIZED"||phase=="DISPATCH_PENDING"||phase=="API_REFUSED"||phase=="REJECTED")&&exercised)||((phase=="SETTLED"||phase=="PHYSICALLY_CLOSED")&&(!exercised||!hex(terminal_proof,64)))||
       (phase!="SETTLED"&&phase!="PHYSICALLY_CLOSED"&&!terminal_proof.empty()))return false;
    return one_drs_move_xml::equivalent(body,to_xml());
}

std::string Refusal::to_xml() const
{
    return "<ONEDRS_MOVE_REFUSAL>"+tag("CAPABILITY",std::string(CAPABILITY))+tag("VM_ID",vm_id)+
        tag("NONCE",request.nonce)+tag("STATUS",std::string("REJECTED_BEFORE_CLAIM"))+
        tag("SNAPSHOT_SHA256",snapshot_sha)+tag("REQUEST_SHA256",request_sha)+
        tag("NATIVE_CALLER_UID",caller_uid)+tag("NATIVE_CALLER_GID",caller_gid)+tag("REALM_UUID",realm)+
        tag("RESOURCE_ID",request.resource)+tag("TENANT_HASH",request.tenant)+tag("OPERATION_ID",request.operation)+
        tag("ACTOR_ID",request.actor)+tag("REASON",request.reason)+tag("TARGET_HOST_ID",request.target)+
        tag("LIVE",request.live?1:0)+tag("OVERRIDE_EXPIRES_AT",request.expires_at)+ids("WAIVE",request.waive)+
        tag("REFUSAL_CODE",code)+tag("REFUSED_AT",refused_at)+tag("NO_DISPATCH_PROOF_SHA256",proof)+"</ONEDRS_MOVE_REFUSAL>";
}
std::string Refusal::proof_sha() const
{
    auto copy=*this;copy.proof.clear();std::string material="one-drs-preclaim-refusal-v1";
    material.push_back('\0');material+=copy.to_xml();return one_util::sha256_digest(material);
}
bool Refusal::from_xml(const std::string& body)
{
    ObjectXML xml;const std::string base="/ONEDRS_MOVE_REFUSAL/";
    if(!native_xml(body,xml,65536))return false;
    std::string capability,status;int live=-1,rc=0;
    for(auto item:std::vector<std::pair<const char*,std::string*>>{
        {"CAPABILITY",&capability},{"STATUS",&status},{"NONCE",&request.nonce},
        {"SNAPSHOT_SHA256",&snapshot_sha},{"REQUEST_SHA256",&request_sha},{"REALM_UUID",&realm},
        {"RESOURCE_ID",&request.resource},{"TENANT_HASH",&request.tenant},{"OPERATION_ID",&request.operation},
        {"ACTOR_ID",&request.actor},{"REASON",&request.reason},{"REFUSAL_CODE",&code},{"NO_DISPATCH_PROOF_SHA256",&proof}})
        rc+=xml.xpath(*item.second,(base+item.first).c_str(),"");
    for(auto item:std::vector<std::pair<const char*,int*>>{
        {"VM_ID",&vm_id},{"NATIVE_CALLER_UID",&caller_uid},{"NATIVE_CALLER_GID",&caller_gid},
        {"TARGET_HOST_ID",&request.target},{"LIVE",&live}})
        rc+=xml.xpath(*item.second,(base+item.first).c_str(),-1);
    rc+=xml.xpath(request.expires_at,(base+"OVERRIDE_EXPIRES_AT").c_str(),0LL);
    rc+=xml.xpath(refused_at,(base+"REFUSED_AT").c_str(),0LL);
    request.waive.clear();std::vector<xmlNodePtr> nodes;xml.get_nodes(base+"WAIVE/ID",nodes);
    bool valid=nodes.size()<=512;
    for(auto node:nodes)
    {ObjectXML item(node);std::string id;valid=valid&&item.xpath(id,"/ID","")==0&&hex(id,64)&&request.waive.insert(id).second;}
    ObjectXML::free_nodes(nodes);
    if(!valid||rc||capability!=CAPABILITY||status!="REJECTED_BEFORE_CLAIM"||vm_id<0||caller_uid<0||caller_gid<0||
       !uuid(realm)||!hex(snapshot_sha,64)||!hex(request_sha,64)||!hex(proof,64)||refused_at<=0||
       (live!=0&&live!=1)||(code!="CACHE_UNAVAILABLE"&&code!="STALE_REVIEW"))return false;
    request.live=live==1;MoveRequest checked;std::string error;
    return checked.from_xml(request.to_xml(),error)&&request_sha==one_util::sha256_digest(request.to_xml())&&
        proof==proof_sha()&&one_drs_move_xml::equivalent(body,to_xml());
}

std::mutex Journal::mutex;
Journal::Journal(int vid):Journal(vid,native_backend(vid)){}
Journal::Journal(int vid,JournalBackend b):lock(mutex),backend(std::move(b)),vm_id(vid)
{
    std::string body;
    if(vid<0||!backend.read||!backend.write||!backend.read(body))return;
    if(body.empty()){valid=true;return;}
    ObjectXML xml;
    if(!native_xml(body,xml,16*1024*1024)||
       xml.count_nodes("/ONEDRS_MOVE_JOURNAL/MOVE_RECORD|/ONEDRS_MOVE_JOURNAL/ONEDRS_MOVE_REFUSAL")>256)return;
    int version=-1;if(xml.xpath(version,"/ONEDRS_MOVE_JOURNAL/VERSION",-1)||version!=1)return;
    std::vector<xmlNodePtr> nodes;xml.get_nodes("/ONEDRS_MOVE_JOURNAL/MOVE_RECORD",nodes);
    bool ok=true;std::set<std::string> nonces;int unresolved_count=0;
    for(auto node:nodes)
    {
        ObjectXML child(node);std::ostringstream out;out<<child;Record record;
        if(!record.from_xml(out.str())||record.snapshot.vm_id!=vm_id||!nonces.insert(record.request.nonce).second)
        {ok=false;break;}
        if(record.phase!="SETTLED"&&record.phase!="REJECTED"&&record.phase!="PHYSICALLY_CLOSED")++unresolved_count;
        records.push_back(std::move(record));
    }
    ObjectXML::free_nodes(nodes);
    nodes.clear();xml.get_nodes("/ONEDRS_MOVE_JOURNAL/ONEDRS_MOVE_REFUSAL",nodes);
    for(auto node:nodes)
    {
        ObjectXML child(node);std::ostringstream out;out<<child;Refusal refusal;
        if(!refusal.from_xml(out.str())||refusal.vm_id!=vm_id||!nonces.insert(refusal.request.nonce).second)
        {ok=false;break;}
        refusals.push_back(std::move(refusal));
    }
    ObjectXML::free_nodes(nodes);
    valid=ok&&unresolved_count<=1&&serialize(records,refusals)==body;
}
bool Journal::load_archive(const std::string& nonce)
{
    if(!valid||!hex(nonce,64))return false;
    if(archive_reads.count(nonce))return true;
    std::string body;
    if(!backend.read_archive||!backend.read_archive(nonce,body)){valid=false;return false;}
    if(!body.empty())
    {
        Record record;Refusal refusal;
        if(record.from_xml(body)&&record.snapshot.vm_id==vm_id&&record.request.nonce==nonce&&
           (record.phase=="SETTLED"||record.phase=="REJECTED"||record.phase=="PHYSICALLY_CLOSED"))archived_records.emplace(nonce,std::move(record));
        else if(refusal.from_xml(body)&&refusal.vm_id==vm_id&&refusal.request.nonce==nonce)
            archived_refusals.emplace(nonce,std::move(refusal));
        else {valid=false;return false;}
    }
    archive_reads.insert(nonce);return true;
}
const Record* Journal::find(const std::string& nonce)
{
    for(const auto& record:records)if(record.request.nonce==nonce)return &record;
    for(const auto& refusal:refusals)if(refusal.request.nonce==nonce)return nullptr;
    if(!load_archive(nonce))return nullptr;
    const auto found=archived_records.find(nonce);return found==archived_records.end()?nullptr:&found->second;
}
const Refusal* Journal::refusal(const std::string& nonce)
{
    for(const auto& refusal:refusals)if(refusal.request.nonce==nonce)return &refusal;
    for(const auto& record:records)if(record.request.nonce==nonce)return nullptr;
    if(!load_archive(nonce))return nullptr;
    const auto found=archived_refusals.find(nonce);return found==archived_refusals.end()?nullptr:&found->second;
}
const Record* Journal::unresolved() const
{for(const auto& record:records)if(record.phase!="SETTLED"&&record.phase!="REJECTED"&&record.phase!="PHYSICALLY_CLOSED")return &record;return nullptr;}
bool Journal::idle() const{return valid&&!unresolved();}
bool Journal::save(std::string& error)
{
    const auto body=serialize(records,refusals);
    if(!valid||body.size()>16*1024*1024||!backend.write(body))
    {valid=false;error="Native move journal persistence is unresolved; read the original nonce";return false;}
    return true;
}
bool Journal::make_room(size_t incoming,std::string& error)
{
    bool changed=false;
    while(records.size()+refusals.size()>=256||serialize(records,refusals).size()+incoming>16*1024*1024)
    {
        const auto completed=std::find_if(records.begin(),records.end(),[](const auto& r)
            {return r.phase=="SETTLED"||r.phase=="REJECTED"||r.phase=="PHYSICALLY_CLOSED";});
        std::string nonce,body;
        if(completed!=records.end()){nonce=completed->request.nonce;body=completed->to_xml();}
        else if(!refusals.empty()){nonce=refusals.front().request.nonce;body=refusals.front().to_xml();}
        else {error="Native unresolved history cannot be archived";return false;}
        std::string previous,actual;
        if(!backend.read_archive||!backend.write_archive||!backend.read_archive(nonce,previous)||
           (!previous.empty()&&previous!=body)||
           (previous.empty()&&!backend.write_archive(nonce,body))||
           !backend.read_archive(nonce,actual)||actual!=body)
        {valid=false;error="Native immutable nonce archive is unresolved; hot history retained";return false;}
        // A crash before this index update leaves the same complete row in both
        // places. The next attempt verifies byte equality; it never overwrites
        // the archive. Active/uncertain claims are never archive candidates.
        if(completed!=records.end())records.erase(completed);else refusals.erase(refusals.begin());
        archive_reads.erase(nonce);archived_records.erase(nonce);archived_refusals.erase(nonce);changed=true;
    }
    return !changed||save(error);
}
bool Journal::prepare(const Record& record,std::string& error)
{
    Record checked;
    if(!idle()||record.snapshot.vm_id!=vm_id||record.phase!="PREPARED"||
       !checked.from_xml(record.to_xml())||find(record.request.nonce)||refusal(record.request.nonce))
    {error="Native move lineage is invalid, exhausted, reused or unresolved";return false;}
    if(!valid||!make_room(record.to_xml().size(),error))return false;
    records.push_back(record);return save(error);
}
bool Journal::refuse(const Refusal& value,std::string& error)
{
    Refusal checked;
    if(!valid||value.vm_id!=vm_id||
       !checked.from_xml(value.to_xml())||find(value.request.nonce)||refusal(value.request.nonce))
    {error="Original nonce already exists or native refusal persistence is unavailable";return false;}
    if(!valid||!make_room(value.to_xml().size(),error))return false;
    refusals.push_back(value);return save(error);
}
bool Journal::transition(const std::string& nonce,const std::string& expected,
                         const std::string& next,bool exercised,
                         const std::string& no_dispatch_proof,std::string& error,const std::string& terminal_proof)
{
    auto found=std::find_if(records.begin(),records.end(),[&](const auto& record){return record.request.nonce==nonce;});
    const std::set<std::pair<std::string,std::string>> edges={
        {"PREPARED","AUTHORIZED"},{"PREPARED","REJECTED"},
        {"AUTHORIZED","DISPATCH_PENDING"},{"AUTHORIZED","REJECTED"},
        {"DISPATCH_PENDING","DISPATCHING"},{"DISPATCH_PENDING","REJECTED"},
        {"DISPATCHING","API_REFUSED"},{"API_REFUSED","REJECTED"},
        {"DISPATCHING","DISPATCHED"},{"DISPATCHING","UNKNOWN"},{"DISPATCHING","SETTLED"},
        {"DISPATCHED","SETTLED"},{"DISPATCHED","UNKNOWN"},{"UNKNOWN","SETTLED"},
        {"DISPATCHING","PHYSICALLY_CLOSED"},{"DISPATCHED","PHYSICALLY_CLOSED"},{"UNKNOWN","PHYSICALLY_CLOSED"}};
    if(!valid||found==records.end()||found->phase!=expected||!edges.count({expected,next})||
       (found->exercised&&!exercised))
    {error="Native move transition does not own the original one-shot claim";return false;}
    auto updated=*found;updated.phase=next;updated.exercised=exercised;updated.no_dispatch_proof=no_dispatch_proof;
    updated.terminal_proof=terminal_proof;
    Record checked;
    if(!checked.from_xml(updated.to_xml())){error="Invalid native move transition evidence";return false;}
    const auto previous_bytes=found->to_xml().size(),next_bytes=updated.to_xml().size();
    if(next_bytes>previous_bytes&&!make_room(next_bytes-previous_bytes,error))return false;
    // Archiving completed history can invalidate vector iterators, never the
    // unresolved original nonce. Reacquire that exact claim after compaction.
    found=std::find_if(records.begin(),records.end(),[&](const auto& record){return record.request.nonce==nonce;});
    if(found==records.end()){valid=false;error="Original move claim lost during immutable archival";return false;}
    *found=std::move(updated);return save(error);
}
}
