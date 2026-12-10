/* SPDX-License-Identifier: Apache-2.0 */
#ifndef CONFIDENTIAL_DATASTORE_CAPACITY_H
#define CONFIDENTIAL_DATASTORE_CAPACITY_H

#include "ConfidentialHostCapacity.h"
#include "ConfidentialDependentDestruction.h"
#include "DatastorePool.h"
#include "VirtualMachine.h"
#include <openssl/sha.h>

namespace confidential_datastore
{
constexpr const char* marker="LAYERSENTRY_CONFIDENTIAL_DATASTORE";
constexpr const char* claim_prefix="LAYERSENTRY_CONFIDENTIAL_DS_CLAIM_";

struct Entry
{
    std::string kind,binding,id;
    long long mib=0,expires=0;
};

inline std::string name(int ds)
{
    return "layersentry-confidential-datastore-"+std::to_string(ds)+".policy";
}
inline std::string hash(const std::string& value)
{
    unsigned char raw[SHA256_DIGEST_LENGTH];
    if (!SHA256(reinterpret_cast<const unsigned char*>(value.data()),value.size(),raw)) return "";
    const char* hex="0123456789abcdef";
    std::string out;
    for (auto b:raw){out+=hex[b>>4];out+=hex[b&15];}
    return out;
}
inline bool dependent_binding(const std::string& value)
{
    if (value.compare(0,7,"CCDEP2:")!=0) return false;
    std::vector<std::string> parts;
    std::istringstream in(value);
    std::string part;
    while (std::getline(in,part,':')) parts.push_back(part);
    long long uid=0,gid=0;
    return parts.size()==6 && parts[0]=="CCDEP2" &&
        confidential_dependent::digest(parts[1]) && confidential_dependent::digest(parts[2]) &&
        confidential_dependent::digest(parts[3]) &&
        confidential_host_capacity::number(parts[4],2147483647LL,uid) && uid>0 &&
        confidential_host_capacity::number(parts[5],2147483647LL,gid);
}
inline bool decode(int ds,const std::string& enrollment,const std::string& raw,
                   std::map<std::string,Entry>& entries,long long& limit)
{
#ifndef EVP_PKEY_ED25519
    return false;
#else
    using confidential_host_capacity::number;
    const std::string prefix="LSCC-DATASTORE-V1\ndatastore "+std::to_string(ds)+"\nenrollment "+enrollment+"\n";
    constexpr size_t trailer=139;
    if (!confidential_dependent::digest(enrollment)||raw.size()<prefix.size()+trailer||
        raw.compare(0,prefix.size(),prefix)!=0||
        raw.compare(raw.size()-trailer,10,"signature ")!=0||raw.back()!='\n')return false;
    const auto body=raw.substr(0,raw.size()-trailer);
    if (body.back()!='\n')return false;
    std::array<unsigned char,32> key{};
    std::array<unsigned char,64> sig{};
    if (!confidential_destruction::read_key(key,"layersentry-confidential-physical.pub")||
        !confidential_destruction::hex(raw.substr(raw.size()-trailer+10,128),sig.data(),sig.size()))return false;
    std::unique_ptr<EVP_PKEY,decltype(&EVP_PKEY_free)> pk(
        EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519,nullptr,key.data(),key.size()),EVP_PKEY_free);
    std::unique_ptr<EVP_MD_CTX,decltype(&EVP_MD_CTX_free)> md(EVP_MD_CTX_new(),EVP_MD_CTX_free);
    if (!pk||!md||EVP_DigestVerifyInit(md.get(),nullptr,nullptr,nullptr,pk.get())!=1||
        EVP_DigestVerify(md.get(),sig.data(),sig.size(),
          reinterpret_cast<const unsigned char*>(body.data()),body.size())!=1)return false;
    std::istringstream in(body.substr(prefix.size()));
    in.imbue(std::locale::classic());
    std::string line;
    if (!std::getline(in,line)||line.compare(0,6,"limit ")!=0||
        !number(line.substr(6),1LL<<40,limit)||limit<=0)return false;
    long long charged=0;
    std::string previous;
    std::set<std::string> bindings;
    while(std::getline(in,line))
    {
        std::istringstream row(line);
        row.imbue(std::locale::classic());
        std::string tag,k,kind,b,id,mib,expiry,extra;
        Entry e;
        long long vid=0;
        if (!(row>>tag>>k>>kind>>b>>id>>mib>>expiry)||row>>extra||tag!="entry"||
            !confidential_dependent::digest(k)||k<=previous||
            !number(mib,1LL<<40,e.mib)||e.mib<=0||e.mib>limit-charged||
            !number(expiry,999999999999LL,e.expires)||e.expires<=0||
            !bindings.insert(b).second||entries.size()>=512||
            line!="entry "+k+" "+kind+" "+b+" "+id+" "+mib+" "+expiry)return false;
        if (kind=="image")
        {
            if (id!="-"||!dependent_binding(b))return false;
        }
        else if (kind=="vm")
        {
            if (!confidential_host_capacity::binding(b)||!number(id,2147483647LL,vid))return false;
        }
        else return false;
        e.kind=kind;e.binding=b;e.id=id;
        entries.emplace(k,e);previous=k;charged+=e.mib;
    }
    return true;
#endif
}

// A persistent enrollment marker prevents missing policy files from
// restoring ordinary placement on an already dedicated datastore.
inline bool managed(const PoolObjectSQL& obj)
{
    std::string raw;
    return confidential_dependent::present(obj,marker) ||
        confidential_host_capacity::read_policy_file(name(obj.get_oid()),raw)!=confidential_host_capacity::Read::ABSENT;
}
inline bool ordinary(DatastorePool* pool,int id)
{
    if (!pool||id<0)return false;
    auto ds=pool->get_ro(id);
    return ds&&!managed(*ds);
}

// Exact per-slot allocation claim, written to the original datastore SQL
// row before ImagePool/VM deployment dispatch. Claims are never cleared
// on an uncertain result. Independently signed policy entries are capped
// by the whole dedicated datastore limit, even before a native object ID
// exists. The physical backend must separately enforce its own capacity.
inline bool claim(DatastorePool* pool,int ds_id,bool protected_resource,
                  const std::string& scope,const std::string& slot,
                  const std::string& kind,const std::string& binding,
                  const std::string& id,long long size,std::string& error)
{
    error="Original confidential datastore reservation unavailable or already consumed";
    if (!pool||ds_id<0)return false;
    auto ds=pool->get(ds_id);
    if (!ds)return false;
    std::string raw,enrollment;
    const auto state=confidential_host_capacity::read_policy_file(name(ds_id),raw);
    const bool marked=confidential_dependent::present(*ds,marker);
    if (!marked&&state==confidential_host_capacity::Read::ABSENT&&!protected_resource)
    {error.clear();return true;}
    if (!marked||state!=confidential_host_capacity::Read::PRESENT||!protected_resource||
        !confidential_dependent::scalar_digest(*ds,marker,enrollment)||
        !confidential_dependent::digest(scope)||slot.empty()||slot.size()>128||
        slot.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_.:-")!=std::string::npos||
        size<0)return false;
    if (kind=="image"&&ds->get_type()!=Datastore::IMAGE_DS)return false;
    if (kind=="vm"&&ds->get_type()!=Datastore::SYSTEM_DS)return false;
    std::map<std::string,Entry> entries;
    long long limit=0,avail=0;
    if (!decode(ds_id,enrollment,raw,entries,limit)||!ds->is_monitored()||
        !ds->get_avail_mb(avail))return false;
    const auto key=hash(scope+":"+slot);
    const auto found=entries.find(key);
    if (found==entries.end()||found->second.kind!=kind||found->second.binding!=binding||
        found->second.id!=id||found->second.expires<=static_cast<long long>(std::time(nullptr))||
        size>found->second.mib||(kind=="image"&&size!=found->second.mib)||
        avail<size)return false;
    const auto attr=std::string(claim_prefix)+key;
    if (confidential_dependent::present(*ds,attr.c_str()))return false;
    // Never remove this claim on a failed native allocation. A different
    // request or renewed policy cannot reuse its slot.
    ds->replace_template_attribute(attr,binding);
    if (pool->update(ds.get())!=0)return false;
    if (found->second.expires<=static_cast<long long>(std::time(nullptr)))return false;
    error.clear();
    return true;
}
}
#endif
