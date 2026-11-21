#include "OneDRSMoveCPU.h"
#include "OneDRSMoveXML.h"
#include "NebulaUtil.h"
#include "ObjectXML.h"
#include <libxml/parser.h>
#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstdint>
#include <fcntl.h>
#include <map>
#include <memory>
#include <poll.h>
#include <regex>
#include <signal.h>
#include <set>
#include <spawn.h>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace one_drs_move_cpu
{
namespace
{
const std::vector<std::string> INPUT={"SCHEMA","CHALLENGE","REALM_UUID","VM_ID","VM_UUID","DEPLOY_ID","DOMAIN_NAME",
    "SOURCE_HOST_ID","SOURCE_HOST","TARGET_HOST_ID","TARGET_HOST","LIVE","NIC_MATERIAL_SHA256"};
const std::vector<std::string> SEMANTIC={"SCHEMA","REALM_UUID","VM_ID","VM_UUID","DEPLOY_ID","DOMAIN_NAME",
    "SOURCE_HOST_ID","SOURCE_HOST","TARGET_HOST_ID","TARGET_HOST","LIVE","NIC_MATERIAL_SHA256","SOURCE_BOOT_ID","TARGET_BOOT_ID",
    "SOURCE_DOMAIN_ID","SOURCE_DOMAIN_SHA256","SOURCE_CPU_SHA256","TARGET_CAPABILITIES_SHA256",
    "EMULATOR","ARCH","MACHINE","CPU_MODE","SOURCE_QEMU_VERSION","SOURCE_QEMU_PACKAGE",
    "TARGET_QEMU_VERSION","TARGET_QEMU_PACKAGE","SOURCE_LIBVIRT_VERSION","TARGET_LIBVIRT_VERSION",
    "COMPARE_SHA256","SOURCE_NETWORK_SHA256","TARGET_NETWORK_SHA256","NETWORK_COMPATIBLE","CPU_CHECKED","COMPATIBLE"};
bool hex(const std::string& value,size_t size)
{return value.size()==size&&value.find_first_not_of("0123456789abcdef")==std::string::npos;}
bool uuid(const std::string& value)
{
    if(value.size()!=36||value=="00000000-0000-0000-0000-000000000000")return false;
    for(size_t i=0;i<value.size();++i)
        if(i==8||i==13||i==18||i==23){if(value[i]!='-')return false;}
        else if(!((value[i]>='0'&&value[i]<='9')||(value[i]>='a'&&value[i]<='f')))return false;
    return true;
}
bool hostname(const std::string& value)
{
    if(value.size()>253||value.find('.')==std::string::npos)return false;
    static const std::regex label("[a-z0-9]([a-z0-9-]{0,61}[a-z0-9])?");
    size_t start=0;
    do
    {
        const auto end=value.find('.',start);
        if(!std::regex_match(value.substr(start,end==std::string::npos?end:end-start),label))return false;
        if(end==std::string::npos)return true;
        start=end+1;
    }while(start<value.size());
    return false;
}
bool scalar(const std::string& value)
{return value.size()<=1024&&std::all_of(value.begin(),value.end(),[](unsigned char c){return c>=32&&c!=127;});}
bool integer(const std::string& value,long long& number)
{
    if(value.empty()||value.size()>19||(value.size()>1&&value[0]=='0')||
       value.find_first_not_of("0123456789")!=std::string::npos)return false;
    try{number=std::stoll(value);}catch(...){return false;}
    return number>=0;
}
std::map<std::string,std::string> request_values(const Request& r)
{
    return {{"SCHEMA",SCHEMA},{"CHALLENGE",r.challenge},{"REALM_UUID",r.realm},
        {"VM_ID",std::to_string(r.vm_id)},{"VM_UUID",r.vm_uuid},{"DEPLOY_ID",r.deploy_id},
        {"DOMAIN_NAME",r.domain_name},{"SOURCE_HOST_ID",std::to_string(r.source_id)},
        {"SOURCE_HOST",r.source},{"TARGET_HOST_ID",std::to_string(r.target_id)},{"TARGET_HOST",r.target},
        {"LIVE",r.live?"1":"0"},{"NIC_MATERIAL_SHA256",r.nic_material_sha256()}};
}
void frame(std::string& out,const std::string& value)
{
    const auto length=static_cast<uint32_t>(value.size());
    for(int shift:{24,16,8,0})out.push_back(static_cast<char>((length>>shift)&0xff));
    out+=value;
}
bool executable_custody()
{
    std::string path=COLLECTOR;struct stat status{};
    if(lstat(path.c_str(),&status)!=0||!S_ISREG(status.st_mode)||status.st_uid!=0||
       status.st_gid!=0||(status.st_mode&07777)!=0755)return false;
    for(;;)
    {
        const auto slash=path.rfind('/');path=slash==0?"/":path.substr(0,slash);
        if(lstat(path.c_str(),&status)!=0||!S_ISDIR(status.st_mode)||status.st_uid!=0||
           (status.st_mode&0022)!=0)return false;
        if(path=="/")break;
    }
    return true;
}
struct Pipe
{
    int first=-1,second=-1;
    ~Pipe(){close_first();close_second();}
    void close_first(){if(first>=0){close(first);first=-1;}}
    void close_second(){if(second>=0){close(second);second=-1;}}
    bool create(bool socket=false)
    {
        int pair[2];
        if((socket?socketpair(AF_UNIX,SOCK_STREAM|SOCK_CLOEXEC,0,pair):pipe2(pair,O_CLOEXEC))!=0)return false;
        first=pair[0];second=pair[1];return true;
    }
};
bool run(const std::string& input,std::string& output)
{
    if(!executable_custody())return false;
    Pipe in,out,err;
    if(!in.create(true)||!out.create()||!err.create())return false;
    posix_spawn_file_actions_t actions;posix_spawnattr_t attributes;
    if(posix_spawn_file_actions_init(&actions)!=0)return false;
    if(posix_spawnattr_init(&attributes)!=0){posix_spawn_file_actions_destroy(&actions);return false;}
    int rc=posix_spawn_file_actions_adddup2(&actions,in.second,STDIN_FILENO);
    rc|=posix_spawn_file_actions_adddup2(&actions,out.second,STDOUT_FILENO);
    rc|=posix_spawn_file_actions_adddup2(&actions,err.second,STDERR_FILENO);
    // No inherited native database/listener/authority descriptors in the probe.
    rc|=posix_spawn_file_actions_addclosefrom_np(&actions,3);
    sigset_t empty,defaults;sigemptyset(&empty);sigemptyset(&defaults);
    for(int signal:{SIGPIPE,SIGINT,SIGTERM,SIGHUP})sigaddset(&defaults,signal);
    rc|=posix_spawnattr_setsigmask(&attributes,&empty);
    rc|=posix_spawnattr_setsigdefault(&attributes,&defaults);
    rc|=posix_spawnattr_setpgroup(&attributes,0);
    rc|=posix_spawnattr_setflags(&attributes,POSIX_SPAWN_SETPGROUP|POSIX_SPAWN_SETSIGMASK|POSIX_SPAWN_SETSIGDEF);
    char* argv[]={const_cast<char*>(COLLECTOR),nullptr};
    char* env[]={const_cast<char*>("PATH=/usr/bin:/bin"),const_cast<char*>("LANG=C"),
        const_cast<char*>("LC_ALL=C"),const_cast<char*>("PYTHONDONTWRITEBYTECODE=1"),nullptr};
    pid_t pid=-1;
    if(rc==0)rc=posix_spawn(&pid,COLLECTOR,&actions,&attributes,argv,env);
    posix_spawn_file_actions_destroy(&actions);posix_spawnattr_destroy(&attributes);
    if(rc!=0||pid<=0)return false;
    in.close_second();out.close_second();err.close_second();
    const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(27);
    bool ok=fcntl(out.first,F_SETFL,O_NONBLOCK)==0&&fcntl(err.first,F_SETFL,O_NONBLOCK)==0;
    size_t sent=0;std::string diagnostic;output.clear();
    while(ok&&(in.first>=0||out.first>=0||err.first>=0))
    {
        if(std::chrono::steady_clock::now()>=deadline){ok=false;break;}
        std::array<pollfd,3> descriptors={{{in.first,POLLOUT,0},{out.first,POLLIN,0},{err.first,POLLIN,0}}};
        const int ready=poll(descriptors.data(),descriptors.size(),100);
        if(ready<0){if(errno==EINTR)continue;ok=false;break;}
        if(in.first>=0&&descriptors[0].revents)
        {
            const auto n=send(in.first,input.data()+sent,input.size()-sent,MSG_NOSIGNAL|MSG_DONTWAIT);
            if(n>0)sent+=static_cast<size_t>(n);
            else if(n<0&&errno!=EINTR&&errno!=EAGAIN&&errno!=EWOULDBLOCK){ok=false;break;}
            if(sent==input.size())in.close_first();
        }
        for(size_t i=1;i<3&&ok;++i)
        {
            auto& pipe=i==1?out:err;auto& buffer=i==1?output:diagnostic;
            if(pipe.first<0||!descriptors[i].revents)continue;
            for(;;)
            {
                char bytes[4096];const auto n=read(pipe.first,bytes,sizeof(bytes));
                if(n>0){buffer.append(bytes,static_cast<size_t>(n));if(buffer.size()>(i==1?65536:8192)){ok=false;break;}}
                else if(n==0){pipe.close_first();break;}
                else if(errno==EINTR)continue;
                else {if(errno!=EAGAIN&&errno!=EWOULDBLOCK)ok=false;break;}
            }
        }
    }
    int status=0;pid_t waited=0;
    while(ok&&(waited=waitpid(pid,&status,WNOHANG))==0)
    {
        if(std::chrono::steady_clock::now()>=deadline){ok=false;break;}
        poll(nullptr,0,10);
    }
    if(!ok||waited!=pid)
    {
        kill(-pid,SIGKILL);
        while(waitpid(pid,&status,0)<0&&errno==EINTR){}
        return false;
    }
    return WIFEXITED(status)&&WEXITSTATUS(status)==0&&sent==input.size();
}
}

std::string Request::nic_material_sha256() const
{
    if(nics.size()>32)return "";
    static const std::regex mac("[0-9a-f]{2}(:[0-9a-f]{2}){5}"),bridge("[A-Za-z0-9][A-Za-z0-9_.-]{0,14}");
    int previous=-1;std::set<std::string> macs;
    std::string material="ONEDRS_NIC_MATERIAL_V1";material.push_back('\0');
    const auto count=static_cast<uint32_t>(nics.size());
    for(int shift:{24,16,8,0})material.push_back(static_cast<char>((count>>shift)&0xff));
    for(const auto& nic:nics)
    {
        if(nic.nic_id<=previous||nic.network_id<0||nic.driver!="dummy"||
           !std::regex_match(nic.mac,mac)||nic.mac=="00:00:00:00:00:00"||
           (std::stoi(nic.mac.substr(0,2),nullptr,16)&1)||!macs.insert(nic.mac).second||
           !std::regex_match(nic.bridge,bridge)||(nic.mtu!=0&&(nic.mtu<68||nic.mtu>65535)))return "";
        previous=nic.nic_id;
        const std::vector<std::pair<std::string,std::string>> fields={
            {"NIC_ID",std::to_string(nic.nic_id)},{"NETWORK_ID",std::to_string(nic.network_id)},
            {"MAC",nic.mac},{"BRIDGE",nic.bridge},{"VN_MAD",nic.driver},{"MTU",std::to_string(nic.mtu)}};
        for(const auto& field:fields){frame(material,field.first);frame(material,field.second);}
    }
    return one_util::sha256_digest(material);
}
bool bind_nics(const std::string& vm_xml,int cluster,
               const std::function<bool(int,std::string&)>& read_network,
               Request& request,std::string& error)
{
    request.nics.clear();error="Exact native VM NIC, network, lease or Linux bridge custody is unavailable";
    if(vm_xml.empty()||vm_xml.size()>2*1024*1024||cluster<0||!read_network)return false;
    ObjectXML vm;
    if(vm.update_from_str(vm_xml)!=0||vm.count_nodes("/VM")!=1||
       vm.count_nodes("/VM/TEMPLATE")!=1||vm.count_nodes("/VM/TEMPLATE/NIC_ALIAS")!=0||
       vm.count_nodes("/VM/TEMPLATE/PCI")!=0||vm.count_nodes("/VM/TEMPLATE/NIC")>32)return false;
    const auto value=[](ObjectXML& xml,const std::string& path,std::string& out,bool optional=false)
    {
        const int count=xml.count_nodes(path);out.clear();
        if(optional&&count==0)return true;
        return count==1&&xml.count_nodes(path+"/*")==0&&xml.xpath(out,path.c_str(),"")==0;
    };
    const auto numeric=[&](ObjectXML& xml,const std::string& path,int& out)
    {
        std::string raw;long long n=-1;
        if(!value(xml,path,raw)||!integer(raw,n)||n>INT_MAX)return false;
        out=static_cast<int>(n);return true;
    };
    int vid=-1;if(!numeric(vm,"/VM/ID",vid)||vid!=request.vm_id)return false;
    std::vector<Nic> inventory;
    for(int index=1;index<=vm.count_nodes("/VM/TEMPLATE/NIC");++index)
    {
        const auto base="/VM/TEMPLATE/NIC["+std::to_string(index)+"]/";
        Nic nic;int ar=-1;std::string mode,bridge_type,mtu;
        if(!numeric(vm,base+"NIC_ID",nic.nic_id)||!numeric(vm,base+"NETWORK_ID",nic.network_id)||
           !numeric(vm,base+"AR_ID",ar)||!value(vm,base+"MAC",nic.mac)||
           !value(vm,base+"BRIDGE",nic.bridge)||!value(vm,base+"VN_MAD",nic.driver)||
           !value(vm,base+"BRIDGE_TYPE",bridge_type)||bridge_type!="linux"||
           !value(vm,base+"NETWORK_MODE",mode,true)||(mode!=""&&mode!="AUTO")||
           !value(vm,base+"MTU",mtu,true))return false;
        if(!mtu.empty()){long long n=-1;if(!integer(mtu,n)||n>65535)return false;nic.mtu=static_cast<int>(n);}
        for(const auto* field:{"VLAN_ID","OUTER_VLAN_ID","VLAN_TAGGED_ID","PHYDEV"})
        {std::string unsupported;if(!value(vm,base+field,unsupported,true)||!unsupported.empty())return false;}
        Request validate=request;validate.nics={nic};if(validate.nic_material_sha256().empty())return false;
        std::string body;if(!read_network(nic.network_id,body)||body.empty()||body.size()>2*1024*1024)return false;
        ObjectXML net;if(net.update_from_str(body)!=0||net.count_nodes("/VNET")!=1)return false;
        int id=-1,state=-1;
        if(!numeric(net,"/VNET/ID",id)||id!=nic.network_id||!numeric(net,"/VNET/STATE",state)||state!=1||
           net.count_nodes("/VNET/CLUSTERS/ID[.="+std::to_string(cluster)+"]")!=1)return false;
        std::string actual;
        for(const auto& field:std::vector<std::pair<std::string,std::string>>{
            {"BRIDGE",nic.bridge},{"BRIDGE_TYPE","linux"},{"VN_MAD",nic.driver}})
            if(!value(net,"/VNET/"+field.first,actual)||actual!=field.second)return false;
        for(const auto* field:{"VLAN_ID","OUTER_VLAN_ID","PHYDEV"})
            if(!value(net,std::string("/VNET/")+field,actual,true)||!actual.empty())return false;
        const auto range="/VNET/AR_POOL/AR[AR_ID="+std::to_string(ar)+"]";
        if(net.count_nodes(range)!=1)return false;
        std::string network_mtu;
        if(net.count_nodes(range+"/MTU"))
        {if(!value(net,range+"/MTU",network_mtu))return false;}
        else if(!value(net,"/VNET/TEMPLATE/MTU",network_mtu,true))return false;
        int effective_mtu=0;
        if(!network_mtu.empty()){long long n=-1;if(!integer(network_mtu,n)||n>65535)return false;effective_mtu=static_cast<int>(n);}
        if(effective_mtu!=nic.mtu)return false;
        const auto leases=range+"/LEASES/LEASE";const int count=net.count_nodes(leases);
        if(count<1||count>32)return false;
        int matches=0;
        for(int i=1;i<=count;++i)
        {
            const auto lease=leases+"["+std::to_string(i)+"]/";int owner=-1;std::string mac;
            if(!numeric(net,lease+"VM",owner)||owner!=vid||!value(net,lease+"MAC",mac))return false;
            if(mac!=nic.mac)continue;
            for(const auto* address:{"IP","IP6","IP6_LINK","IP6_ULA","IP6_GLOBAL"})
            {
                std::string wanted,leased;
                if(!value(vm,base+address,wanted,true))return false;
                if(!wanted.empty()&&(!value(net,lease+address,leased)||leased!=wanted))return false;
            }
            ++matches;
        }
        if(matches!=1)return false;
        inventory.push_back(std::move(nic));
    }
    std::sort(inventory.begin(),inventory.end(),[](const auto& left,const auto& right){return left.nic_id<right.nic_id;});
    request.nics=std::move(inventory);
    if(request.nic_material_sha256().empty()){request.nics.clear();return false;}
    error.clear();return true;
}
bool Request::valid() const
{
    return vm_id>=0&&source_id>=0&&target_id>=0&&source_id!=target_id&&hex(challenge,64)&&uuid(realm)&&
        uuid(vm_uuid)&&deploy_id==vm_uuid&&domain_name=="one-"+std::to_string(vm_id)&&
        hostname(source)&&hostname(target)&&source!=target&&!nic_material_sha256().empty();
}
std::string Request::to_xml() const
{
    const auto fields=request_values(*this);std::string out="<ONEDRS_CPU_REQUEST>";
    for(const auto& key:INPUT)out+='<'+key+'>'+one_drs_move_xml::escape(fields.at(key))+"</"+key+'>';
    out+="<NICS>";
    for(const auto& nic:nics)
    {
        out+="<NIC>";
        const std::vector<std::pair<std::string,std::string>> fields={
            {"NIC_ID",std::to_string(nic.nic_id)},{"NETWORK_ID",std::to_string(nic.network_id)},
            {"MAC",nic.mac},{"BRIDGE",nic.bridge},{"VN_MAD",nic.driver},{"MTU",std::to_string(nic.mtu)}};
        for(const auto& field:fields)out+='<'+field.first+'>'+one_drs_move_xml::escape(field.second)+"</"+field.first+'>';
        out+="</NIC>";
    }
    return out+"</NICS></ONEDRS_CPU_REQUEST>";
}

bool verify(const Request& request,const std::string& proof,long long started,long long finished,
            std::string& semantic_sha,std::string& error)
{
    semantic_sha.clear();error="Native source-domain and target CPU/network proof is unavailable or invalid";
    if(!request.valid()||started<=0||finished<started||finished-started>30||proof.empty()||proof.size()>65536||
       proof.find("<!")!=std::string::npos||proof.find("<?")!=std::string::npos)return false;
    std::unique_ptr<xmlDoc,decltype(&xmlFreeDoc)> doc(xmlReadMemory(proof.data(),static_cast<int>(proof.size()),
        nullptr,nullptr,XML_PARSE_NONET|XML_PARSE_NOBLANKS|XML_PARSE_NOERROR|XML_PARSE_NOWARNING),xmlFreeDoc);
    if(!doc||doc->intSubset||doc->extSubset)return false;
    auto root=xmlDocGetRootElement(doc.get());
    if(!root||root->ns||root->properties||std::string(reinterpret_cast<const char*>(root->name))!="ONEDRS_CPU_PROOF")return false;
    auto order=INPUT;
    for(const auto& key:SEMANTIC)if(std::find(INPUT.begin(),INPUT.end(),key)==INPUT.end())order.push_back(key);
    order.push_back("ISSUED_AT");order.push_back("SEMANTIC_SHA256");
    size_t index=0;std::map<std::string,std::string> fields;
    for(auto node=root->children;node;node=node->next)
    {
        if(node->type!=XML_ELEMENT_NODE||node->ns||node->properties||index>=order.size()||
           order[index++]!=reinterpret_cast<const char*>(node->name))return false;
        std::string value;
        for(auto child=node->children;child;child=child->next)
        {
            if(child->type!=XML_TEXT_NODE)return false;
            if(child->content)value+=reinterpret_cast<const char*>(child->content);
        }
        if(!scalar(value))return false;
        fields.emplace(reinterpret_cast<const char*>(node->name),std::move(value));
    }
    if(index!=order.size())return false;
    for(const auto& pair:request_values(request))if(fields[pair.first]!=pair.second)return false;
    long long issued=-1,domain=-1;
    if(!integer(fields["ISSUED_AT"],issued)||issued<started||issued>finished||
       !integer(fields["SOURCE_DOMAIN_ID"],domain)||domain<=0||
       !uuid(fields["SOURCE_BOOT_ID"])||!uuid(fields["TARGET_BOOT_ID"])||
       fields["CPU_MODE"]!="custom"||fields["COMPATIBLE"]!="1"||
       fields["NETWORK_COMPATIBLE"]!="1"||fields["CPU_CHECKED"]!="1"||
       (fields["ARCH"]!="x86_64"&&fields["ARCH"]!="aarch64"))return false;
    for(const auto& field:{"SOURCE_DOMAIN_SHA256","SOURCE_CPU_SHA256","TARGET_CAPABILITIES_SHA256","SOURCE_NETWORK_SHA256","TARGET_NETWORK_SHA256","SEMANTIC_SHA256"})
        if(!hex(fields[field],64))return false;
    // The native cold path does not rewrite the VM's custom CPU. Version and
    // machine identity alone cannot authorize that CPU on another hypervisor.
    if(!hex(fields["COMPARE_SHA256"],64))return false;
    const auto& emulator=fields["EMULATOR"];
    if(emulator!="/usr/libexec/qemu-kvm"&&emulator!="/usr/bin/qemu-kvm"&&
       emulator!="/usr/bin/qemu-system-x86_64"&&emulator!="/usr/bin/qemu-system-aarch64")return false;
    static const std::regex token("[A-Za-z0-9_.+-]{1,128}"),version("[0-9]+\\.[0-9]+\\.[0-9]+");
    if(!std::regex_match(fields["MACHINE"],token)||
       !std::regex_match(fields["SOURCE_QEMU_VERSION"],version)||!std::regex_match(fields["SOURCE_LIBVIRT_VERSION"],version)||
       fields["SOURCE_QEMU_VERSION"]!=fields["TARGET_QEMU_VERSION"]||
       fields["SOURCE_QEMU_PACKAGE"]!=fields["TARGET_QEMU_PACKAGE"]||
       fields["SOURCE_LIBVIRT_VERSION"]!=fields["TARGET_LIBVIRT_VERSION"])return false;
    std::string material="ONEDRS_CPU_NETWORK_SEMANTIC_V2";material.push_back('\0');
    for(const auto& key:SEMANTIC){frame(material,key);frame(material,fields[key]);}
    semantic_sha=one_util::sha256_digest(material);
    if(semantic_sha!=fields["SEMANTIC_SHA256"]){semantic_sha.clear();return false;}
    error.clear();return true;
}
bool observe(const Request& request,std::string& semantic_sha,std::string& error)
{
    semantic_sha.clear();error="Native CPU/network collector is unavailable or refused the exact domain/target";
    if(!request.valid())return false;
    const auto start=static_cast<long long>(time(nullptr));std::string proof;
    if(!run(request.to_xml(),proof))return false;
    return verify(request,proof,start,static_cast<long long>(time(nullptr)),semantic_sha,error);
}
}
