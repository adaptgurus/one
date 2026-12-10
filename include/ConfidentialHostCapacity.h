/* SPDX-License-Identifier: Apache-2.0 */
#ifndef CONFIDENTIAL_HOST_CAPACITY_H
#define CONFIDENTIAL_HOST_CAPACITY_H

#include "ConfidentialHeldDestruction.h"
#include "HostShareCapacity.h"
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <locale>
#include <vector>

namespace confidential_host_capacity
{
struct Entry
{
    std::string binding;
    long long cpu=0,vcpu=0,mem=0,expires=0;
};

enum class Read { ABSENT, PRESENT, INVALID };

// The independently enrolled resource owner publishes the complete native
// exclusive host policy. An unavailable/malformed existing policy never
// becomes ordinary capacity. No request supplies the path or public key.
inline Read read_policy_file(const std::string& name,std::string& out)
{
    if (name.empty() || name.size()>128 || name.find('/')!=std::string::npos)
        return Read::INVALID;
    int fd=open("/",O_RDONLY|O_DIRECTORY|O_CLOEXEC);
    if (fd<0) return Read::INVALID;
    for (const char* component:{"etc","one"})
    {
        int next=openat(fd,component,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
        close(fd);
        if (next<0) return Read::INVALID;
        struct stat st{};
        if (fstat(next,&st)!=0 || st.st_uid!=0 || (st.st_mode&022)!=0)
        {close(next);return Read::INVALID;}
        fd=next;
    }
    int file=openat(fd,name.c_str(),O_RDONLY|O_NOFOLLOW|O_NONBLOCK|O_CLOEXEC);
    const int saved=errno;
    close(fd);
    if (file<0) return saved==ENOENT?Read::ABSENT:Read::INVALID;
    struct stat before{},after{};
    constexpr size_t limit=256*1024;
    if (fstat(file,&before)!=0 || !S_ISREG(before.st_mode) || before.st_uid!=0 ||
        (before.st_mode&022)!=0 || before.st_nlink!=1 || before.st_size<=0 ||
        static_cast<unsigned long long>(before.st_size)>limit)
    {close(file);return Read::INVALID;}
    std::string raw(static_cast<size_t>(before.st_size),'\0');
    size_t pos=0;
    while (pos<raw.size())
    {
        const auto n=::read(file,&raw[pos],raw.size()-pos);
        if (n<0 && errno==EINTR) continue;
        if (n<=0) {close(file);return Read::INVALID;}
        pos+=static_cast<size_t>(n);
    }
    char extra;
    const auto n=::read(file,&extra,1);
    const bool same=fstat(file,&after)==0 && before.st_dev==after.st_dev &&
        before.st_ino==after.st_ino && before.st_size==after.st_size &&
        before.st_mtim.tv_sec==after.st_mtim.tv_sec && before.st_mtim.tv_nsec==after.st_mtim.tv_nsec &&
        before.st_ctim.tv_sec==after.st_ctim.tv_sec && before.st_ctim.tv_nsec==after.st_ctim.tv_nsec &&
        after.st_uid==0 && (after.st_mode&022)==0 && after.st_nlink==1;
    close(file);
    if (n!=0 || !same || raw.find('\0')!=std::string::npos) return Read::INVALID;
    out=std::move(raw);
    return Read::PRESENT;
}

inline Read read(int host,std::string& out)
{
    if (host<0) return Read::INVALID;
    return read_policy_file("layersentry-confidential-host-"+std::to_string(host)+".policy",out);
}

inline bool number(const std::string& text,long long maximum,long long& result)
{
    if (text.empty() || text.size()>19 || (text.size()>1 && text[0]=='0')) return false;
    result=0;
    for (char c:text)
    {
        if (c<'0' || c>'9' || result>(maximum-(c-'0'))/10) return false;
        result=result*10+c-'0';
    }
    return result<=maximum;
}
inline bool binding(const std::string& text)
{
    if (text.size()!=265 || text.compare(0,6,"CCRS1:")!=0) return false;
    for (size_t i=0;i<4;++i)
    {
        const size_t p=6+i*65;
        std::array<unsigned char,32> bytes{};
        if (!confidential_destruction::hex(text.substr(p,64),bytes.data(),bytes.size()) ||
            !std::any_of(bytes.begin(),bytes.end(),[](unsigned char b){return b!=0;}) ||
            (i<3 && text[p+64]!=':')) return false;
    }
    return true;
}

inline bool decode(int host,const std::string& raw,std::map<int,Entry>& entries)
{
#ifndef EVP_PKEY_ED25519
    return false;
#else
    const std::string prefix="LSCC-HOST-CAPACITY-V1\nhost "+std::to_string(host)+"\n";
    constexpr size_t trailer=10+128+1; // signature SPACE + hex + LF
    if (raw.size()<prefix.size()+trailer || raw.compare(0,prefix.size(),prefix)!=0 ||
        raw.compare(raw.size()-trailer,10,"signature ")!=0 || raw.back()!='\n')
        return false;
    const std::string body=raw.substr(0,raw.size()-trailer);
    if (body.empty() || body.back()!='\n') return false;
    std::array<unsigned char,32> key{};
    std::array<unsigned char,64> sig{};
    if (!confidential_destruction::read_key(key,"layersentry-confidential-physical.pub") ||
        !confidential_destruction::hex(raw.substr(raw.size()-trailer+10,128),sig.data(),sig.size()))
        return false;
    std::unique_ptr<EVP_PKEY,decltype(&EVP_PKEY_free)> pk(
        EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519,nullptr,key.data(),key.size()),EVP_PKEY_free);
    std::unique_ptr<EVP_MD_CTX,decltype(&EVP_MD_CTX_free)> md(EVP_MD_CTX_new(),EVP_MD_CTX_free);
    if (!pk || !md || EVP_DigestVerifyInit(md.get(),nullptr,nullptr,nullptr,pk.get())!=1 ||
        EVP_DigestVerify(md.get(),sig.data(),sig.size(),
          reinterpret_cast<const unsigned char*>(body.data()),body.size())!=1) return false;
    std::istringstream in(body.substr(prefix.size()));
    in.imbue(std::locale::classic());
    std::string line;
    int previous=-1;
    std::set<std::string> bindings;
    while (std::getline(in,line))
    {
        std::istringstream row(line);
        row.imbue(std::locale::classic());
        std::string tag,id,b,c,v,m,e,extra;
        long long vm=0;
        Entry entry;
        if (!(row>>tag>>id>>b>>c>>v>>m>>e) || row>>extra || tag!="vm" ||
            !number(id,2147483647LL,vm) || vm<=previous || !binding(b) ||
            !number(c,2147483647LL,entry.cpu) || !number(v,21474836LL,entry.vcpu) ||
            !number(m,1LL<<50,entry.mem) || !number(e,999999999999LL,entry.expires) ||
            entry.vcpu<=0 || entry.cpu<entry.vcpu*100 || entry.mem<=0 || entry.expires<=0 ||
            line!="vm "+id+" "+b+" "+c+" "+v+" "+m+" "+e ||
            !bindings.insert(b).second || entries.size()>=512)
            return false;
        entry.binding=b;
        entries.emplace(static_cast<int>(vm),entry);
        previous=static_cast<int>(vm);
    }
    return true;
#endif
}

// The enrolled host is exclusive. Even an expired grant retains its
// reserved charge; expiry only prevents a new native allocation. All
// existing native consumers must belong to this same signed policy.
// CPU reservations count at least one physical CPU per vCPU.
inline bool allows(int host,const HostShareCapacity& sr,const std::set<int>& existing,
                   long long max_cpu,long long max_mem,std::string& error)
{
    std::string raw;
    const auto state=read(host,raw);
    if (state==Read::ABSENT && !sr.confidential_recovery) return true;
    if (state!=Read::PRESENT || !sr.confidential_recovery ||
        !binding(sr.confidential_recovery_binding))
    {
        error="Original exclusive confidential host capacity policy unavailable";
        return false;
    }
    std::map<int,Entry> entries;
    if (!decode(host,raw,entries))
    {
        error="Independent confidential host capacity policy is invalid";
        return false;
    }
    long long cpu=0,mem=0;
    constexpr auto overhead=memory_encryption::LEGACY_OVERHEAD_KIB;
    for (const auto& pair:entries)
    {
        const auto& e=pair.second;
        if (max_cpu<=0 || max_mem<=0 || e.cpu>max_cpu-cpu ||
            e.mem>max_mem-mem || overhead>max_mem-mem-e.mem)
        {
            error="Signed confidential reservations exceed native physical capacity";
            return false;
        }
        cpu+=e.cpu;mem+=e.mem+overhead;
    }
    for (int vm:existing)
    {
        if (entries.count(vm)!=1)
        {
            error="Confidential host has a foreign native consumer";
            return false;
        }
    }
    const auto found=entries.find(sr.vmid);
    if (found==entries.end() || found->second.binding!=sr.confidential_recovery_binding ||
        found->second.vcpu!=sr.vcpu || sr.cpu<=0 || sr.cpu>found->second.cpu ||
        found->second.mem!=sr.mem ||
        (existing.count(sr.vmid)==0 && found->second.expires<=static_cast<long long>(std::time(nullptr))))
    {
        error="Original confidential VM capacity is not reserved";
        return false;
    }
    return true;
}
}
#endif
