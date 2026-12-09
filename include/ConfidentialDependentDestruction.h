/* SPDX-License-Identifier: Apache-2.0 */
#ifndef CONFIDENTIAL_DEPENDENT_DESTRUCTION_H
#define CONFIDENTIAL_DEPENDENT_DESTRUCTION_H

#include "ConfidentialHeldDestruction.h"
#include "PoolObjectSQL.h"

namespace confidential_dependent
{
// Internal allocation context, never supplied by a disk attribute or RPC.
// It follows the original held VM allocation to the locked image owner.
struct RecoveryConsumer
{
    std::string scope,operation;
    int uid=-1,gid=-1;
};
struct Grant
{
    std::string binding, settlement, issued, expires, signature;
};

inline const char* marker(const std::string& kind)
{
    if (kind == "TEMPLATE") return "LAYERSENTRY_CONFIDENTIAL_STAGE";
    if (kind == "IMAGE") return "LAYERSENTRY_CONFIDENTIAL_IMAGE";
    return nullptr;
}

inline bool present(const PoolObjectSQL& obj, const char* field)
{
    std::vector<const SingleAttribute*> scalars;
    std::vector<const VectorAttribute*> vectors;
    obj.get_template_attribute(field, scalars);
    obj.get_template_attribute(field, vectors);
    return !scalars.empty() || !vectors.empty();
}

inline bool protected_object(const PoolObjectSQL& obj, const std::string& kind)
{
    const auto* field = marker(kind);
    return field && present(obj, field);
}

inline bool digest(const std::string& value)
{
    std::array<unsigned char,32> raw{};
    return confidential_destruction::hex(value,raw.data(),raw.size()) &&
        std::any_of(raw.begin(),raw.end(),[](unsigned char b){return b!=0;});
}

inline bool scalar_digest(const PoolObjectSQL& obj, const char* field, std::string& value)
{
    std::vector<const SingleAttribute*> scalars;
    std::vector<const VectorAttribute*> vectors;
    obj.get_template_attribute(field,scalars);
    obj.get_template_attribute(field,vectors);
    if (scalars.size()!=1 || !vectors.empty()) return false;
    value=scalars.front()->value();
    return digest(value);
}

// The original allocation metadata is checked while the native object lock
// is held. The signed settlement additionally commits the independent
// complete consumer census, writer exclusion, key custody and SQL receipts.
inline bool binding(const PoolObjectSQL& obj,const std::string& kind,std::string& out)
{
    const auto* field=marker(kind);
    std::string scope,request,proof;
    if (!field || obj.get_uid()<=0 || obj.get_gid()<0 ||
        !scalar_digest(obj,"LAYERSENTRY_RECOVERY_SCOPE",scope) ||
        !scalar_digest(obj,"LAYERSENTRY_RECOVERY_REQUEST",request) ||
        !scalar_digest(obj,field,proof)) return false;
    out="CCDEP2:"+scope+":"+request+":"+proof+":"+
        std::to_string(obj.get_uid())+":"+std::to_string(obj.get_gid());
    return true;
}

inline bool verify(const PoolObjectSQL& obj,const std::string& kind,const Grant& g)
{
#ifdef EVP_PKEY_ED25519
    using namespace confidential_destruction;
    std::string actual;
    std::array<unsigned char,32> key{};
    std::array<unsigned char,64> sig{};
    long long start=0,end=0;
    const auto now=static_cast<long long>(std::time(nullptr));
    if (obj.get_oid()<0 || obj.get_lock_state()!=PoolObjectSQL::ST_NONE ||
        !binding(obj,kind,actual) || actual!=g.binding ||
        !digest(g.settlement) || !time_value(g.issued,start) ||
        !time_value(g.expires,end) || start>now || end<=now ||
        end<=start || end-start>60 || !hex(g.signature,sig.data(),sig.size()) ||
        !read_key(key)) return false;
    const std::string msg="layersentry/confidential-dependent-destruction-native/v2\n"+
        kind+"\n"+std::to_string(obj.get_oid())+"\n"+actual+"\n"+
        g.settlement+"\n"+g.issued+"\n"+g.expires+"\n";
    std::unique_ptr<EVP_PKEY,decltype(&EVP_PKEY_free)> public_key(
        EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519,nullptr,key.data(),key.size()), EVP_PKEY_free);
    std::unique_ptr<EVP_MD_CTX,decltype(&EVP_MD_CTX_free)> ctx(EVP_MD_CTX_new(),EVP_MD_CTX_free);
    return public_key && ctx &&
        EVP_DigestVerifyInit(ctx.get(),nullptr,nullptr,nullptr,public_key.get())==1 &&
        EVP_DigestVerify(ctx.get(),sig.data(),sig.size(),
            reinterpret_cast<const unsigned char*>(msg.data()),msg.size())==1 &&
        end>static_cast<long long>(std::time(nullptr));
#else
    return false;
#endif
}
}
#endif
