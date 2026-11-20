#include "OneDRSOperatorJournal.h"
#include "Nebula.h"
#include "ObjectXML.h"
#include "NebulaUtil.h"
#include <algorithm>
#include <set>
#include <sstream>

namespace one_drs_operator
{
namespace
{
constexpr const char* RECORD = "ONE_DRS_OPERATOR_PUBLICATIONS_V1";
bool sha(const std::string& v)
{ return v.size()==64 && std::all_of(v.begin(),v.end(),[](unsigned char c){return (c>='0'&&c<='9')||(c>='a'&&c<='f');}); }
std::string tag(const std::string& key,const std::string& value)
{ return '<'+key+'>'+one_util::escape_xml(value)+"</"+key+'>'; }
std::string tag(const std::string& key,int value){return tag(key,std::to_string(value));}
JournalBackend native_backend()
{
    return {
        [](std::string& body) { body.clear(); return Nebula::instance().select_sys_attribute(RECORD,body)==0; },
        [](const std::string& body) {
            std::string error, actual;
            const int rc=Nebula::instance().update_sys_attribute(RECORD,body,error);
            return rc==0 && Nebula::instance().select_sys_attribute(RECORD,actual)==0 && actual==body;
        }
    };
}
std::string serialize(const std::vector<Publication>& entries)
{
    std::string out="<ONE_DRS_OPERATOR_PUBLICATIONS><VERSION>1</VERSION>";
    for(const auto& p:entries) out+=p.to_xml();
    return out+"</ONE_DRS_OPERATOR_PUBLICATIONS>";
}
}
std::mutex Journal::mutex;
std::string Publication::to_xml() const
{
    return "<OPERATOR_PUBLICATION>"+tag("VM_ID",vm_id)+tag("GROUP_ID",group_id)+
      tag("ACTOR_UID",actor_uid)+tag("AUTHORITY_SHA256",authority)+tag("NONCE",nonce)+
      tag("ACTION",action)+tag("REASON",reason)+tag("ROLE",role)+
      tag("VM_BEFORE_SHA256",vm_before)+tag("VM_AFTER_SHA256",vm_after)+
      tag("GROUP_BEFORE_SHA256",group_before)+tag("GROUP_AFTER_SHA256",group_after)+
      tag("STATE",state)+tag("ACKNOWLEDGEMENT_NONCE",acknowledgement_nonce)+
      tag("ACKNOWLEDGEMENT_REASON",acknowledgement_reason)+"</OPERATOR_PUBLICATION>";
}
bool Publication::from_xml(const std::string& body)
{
    ObjectXML xml;
    if(body.size()>16384 || xml.update_from_str(body)!=0 || xml.count_nodes("/OPERATOR_PUBLICATION/*")!=15)return false;
    const std::string root="/OPERATOR_PUBLICATION/";
    int rc=0;
    rc+=xml.xpath(vm_id,(root+"VM_ID").c_str(),-1);
    rc+=xml.xpath(group_id,(root+"GROUP_ID").c_str(),-1);
    rc+=xml.xpath(actor_uid,(root+"ACTOR_UID").c_str(),-1);
    for(auto field:std::vector<std::pair<const char*,std::string*>>{
        {"AUTHORITY_SHA256",&authority},{"NONCE",&nonce},{"ACTION",&action},
        {"REASON",&reason},{"ROLE",&role},{"VM_BEFORE_SHA256",&vm_before},
        {"VM_AFTER_SHA256",&vm_after},{"GROUP_BEFORE_SHA256",&group_before},
        {"GROUP_AFTER_SHA256",&group_after},{"STATE",&state},
        {"ACKNOWLEDGEMENT_NONCE",&acknowledgement_nonce},{"ACKNOWLEDGEMENT_REASON",&acknowledgement_reason}})
    {
        if(xml.count_nodes(root+field.first)!=1)return false;
        rc+=xml.xpath(*field.second,(root+field.first).c_str(),"");
    }
    if(rc||vm_id<0||group_id<0||actor_uid<0||!sha(authority)||!sha(nonce)||
       !sha(vm_before)||!sha(vm_after)||!sha(group_before)||!sha(group_after)||
       vm_before==vm_after||group_before==group_after||
       (action!="VMGROUP_MEMBER_ADD"&&action!="VMGROUP_MEMBER_REMOVE")||
       reason.empty()||reason.size()>2048||role.empty()||role.size()>128||
       (state!="PREPARED"&&state!="COMPLETE"))return false;
    if(state=="PREPARED"&&(!acknowledgement_nonce.empty()||!acknowledgement_reason.empty()))return false;
    if(state=="COMPLETE"&&(!sha(acknowledgement_nonce)||acknowledgement_nonce==nonce||
       acknowledgement_reason.empty()||acknowledgement_reason.size()>2048))return false;
    return true;
}
Journal::Journal():Journal(native_backend()){}
Journal::Journal(JournalBackend b):lock(mutex),backend(std::move(b))
{
    std::string body;
    if(!backend.read||!backend.write||!backend.read(body))return;
    if(body.empty()){valid=true;return;}
    if(body.size()>4*1024*1024)return;
    ObjectXML xml;
    if(xml.update_from_str(body)!=0||xml.count_nodes("/ONE_DRS_OPERATOR_PUBLICATIONS/VERSION")!=1||
       xml.count_nodes("/ONE_DRS_OPERATOR_PUBLICATIONS/*[not(self::VERSION or self::OPERATOR_PUBLICATION)]")!=0||
       xml.count_nodes("/ONE_DRS_OPERATOR_PUBLICATIONS/OPERATOR_PUBLICATION")>256)return;
    int version=-1;if(xml.xpath(version,"/ONE_DRS_OPERATOR_PUBLICATIONS/VERSION",-1)||version!=1)return;
    std::vector<xmlNodePtr> nodes;
    xml.get_nodes("/ONE_DRS_OPERATOR_PUBLICATIONS/OPERATOR_PUBLICATION",nodes);
    bool ok=true;std::set<int> groups,active_vms;std::set<std::string> nonces;
    for(auto node:nodes)
    {
        ObjectXML child(node);std::ostringstream stream;stream << child;Publication p;
        if(!p.from_xml(stream.str())||!groups.insert(p.group_id).second||!nonces.insert(p.nonce).second||
           (p.state=="PREPARED"&&!active_vms.insert(p.vm_id).second)){ok=false;break;}
        entries.push_back(std::move(p));
    }
    ObjectXML::free_nodes(nodes);
    valid=ok&&serialize(entries)==body;
}
const Publication* Journal::for_group(int id) const
{ for(const auto& p:entries)if(p.group_id==id)return &p;return nullptr; }
const Publication* Journal::for_vm(int id) const
{ for(const auto& p:entries)if(p.vm_id==id&&p.state=="PREPARED")return &p;return nullptr; }
bool Journal::idle(int vid,int gid) const
{
    if(!valid)return false;
    const auto g=for_group(gid);
    return !for_vm(vid)&&(!g||g->state!="PREPARED");
}
bool Journal::save(std::string& error)
{
    const auto body=serialize(entries);
    if(!valid||!backend.write(body)){valid=false;error="Native membership journal persistence is unresolved";return false;}
    return true;
}
bool Journal::prepare(const Publication& p,std::string& error)
{
    Publication checked;
    if(!valid||!checked.from_xml(p.to_xml())||p.state!="PREPARED"||!idle(p.vm_id,p.group_id))
    {error="Native membership publication is invalid or another publication remains unresolved";return false;}
    for(const auto& old:entries)if(old.nonce==p.nonce||old.acknowledgement_nonce==p.nonce)
    {error="Native membership publication nonce was already recorded";return false;}
    entries.erase(std::remove_if(entries.begin(),entries.end(),[&](const auto& old){return old.group_id==p.group_id&&old.state=="COMPLETE";}),entries.end());
    while(entries.size()>=256)
    {
        auto old=std::find_if(entries.begin(),entries.end(),[](const auto& x){return x.state=="COMPLETE";});
        if(old==entries.end()){error="Native membership reconciliation limit reached";return false;}
        entries.erase(old);
    }
    entries.push_back(p);
    return save(error);
}
bool Journal::erase(const std::string& nonce,std::string& error)
{
    const auto found=std::find_if(entries.begin(),entries.end(),[&](const auto& p){return p.nonce==nonce&&p.state=="PREPARED";});
    if(!valid||found==entries.end()){error="Native membership publication identity is missing";return false;}
    entries.erase(found);return save(error);
}
bool Journal::acknowledge(const std::string& nonce,const std::string& acknowledgement,const std::string& reason,std::string& error)
{
    auto found=std::find_if(entries.begin(),entries.end(),[&](const auto& p){return p.nonce==nonce&&p.state=="PREPARED";});
    if(!valid||found==entries.end()||!sha(acknowledgement)||acknowledgement==nonce||reason.empty()||reason.size()>2048)
    {error="Native reconciliation identity is invalid";return false;}
    found->state="COMPLETE";found->acknowledgement_nonce=acknowledgement;found->acknowledgement_reason=reason;
    return save(error);
}
}
