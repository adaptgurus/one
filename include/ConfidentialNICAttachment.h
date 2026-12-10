/* SPDX-License-Identifier: Apache-2.0 */
#ifndef CONFIDENTIAL_NIC_ATTACHMENT_H
#define CONFIDENTIAL_NIC_ATTACHMENT_H
#include "ConfidentialHeldDestruction.h"
#include "AcceleratorAdmission.h"
#include "MemoryEncryptionProfile.h"
#include "VirtualMachine.h"

namespace confidential_network
{
struct AttachGrant
{
    int network_id = -1;
    std::string binding, identity, settlement, issued, expires, signature;
};

inline bool signature(int vid, const AttachGrant& g)
{
#ifdef EVP_PKEY_ED25519
    using namespace confidential_destruction;
    std::array<unsigned char,32> key{}, digest{};
    std::array<unsigned char,64> sig{};
    long long start=0,end=0;
    const auto now=static_cast<long long>(std::time(nullptr));
    if (vid<0 || g.network_id<0 || g.binding.size()!=265 ||
        g.identity.empty() || g.identity.size()>256 ||
        !hex(g.settlement,digest.data(),digest.size()) ||
        !std::any_of(digest.begin(),digest.end(),[](unsigned char b){return b!=0;}) ||
        !time_value(g.issued,start) || !time_value(g.expires,end) ||
        start>now || end<=now || end<=start || end-start>60 ||
        !hex(g.signature,sig.data(),sig.size()) ||
        !read_key(key,"layersentry-confidential-network.pub"))
        return false;
    const std::string msg="layersentry/confidential-nic-attach/v1\n"+
        std::to_string(vid)+"\n"+std::to_string(g.network_id)+"\n"+
        g.binding+"\n"+g.identity+"\n"+g.settlement+"\n"+g.issued+"\n"+g.expires+"\n";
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

inline bool base(const VirtualMachine& vm,const AttachGrant& g,bool queued)
{
    using memory_encryption::Profile;
    const auto p=memory_encryption::from_vm(vm);
    std::string binding;
    if (!vm.has_confidential_recovery_marker() ||
        (p!=Profile::SEV && p!=Profile::SEV_ES) || vm.get_state()!=VirtualMachine::ACTIVE ||
        vm.get_lcm_state()!=(queued?VirtualMachine::HOTPLUG_NIC:VirtualMachine::RUNNING) ||
        !vm.hasHistory() || !vm.is_history_open() || vm.get_vmm_mad()!="kvm" ||
        vm.get_lock_state()!=PoolObjectSQL::ST_NONE || accelerator_admission::enrolled(vm) ||
        !vm.confidential_recovery_start_binding(binding) || binding!=g.binding)
        return false;
    const auto identity=vm.confidential_recovery_terminal_identity();
    if (queued)
    {
        if (vm.confidential_action_sequence()!=2 || !vm.confidential_action_matches("ATTACH_NIC") ||
            vm.confidential_launch_generation().empty() ||
            vm.confidential_action_result("SUCCESS") || vm.confidential_action_result("UNKNOWN") ||
            vm.confidential_action_result("NO_EFFECT") ||
            identity.size()<2 || identity.substr(identity.size()-2)!=":2" ||
            identity.substr(0,identity.size()-1)+"1"!=g.identity)
            return false;
    }
    else if (vm.confidential_action_pending() || vm.confidential_action_sequence()!=1 ||
             identity.empty() || identity!=g.identity)
        return false;
    const accelerator_admission::NativeTemplateView<VirtualMachine> native{vm};
    for (const auto* field:{"NIC_ALIAS","PCI","CONTEXT","RAW","VROUTER","NIC_DEFAULT"})
        if (accelerator_admission::present(native,field)) return false;
    return signature(vm.get_oid(),g);
}

inline bool initial(const VirtualMachine& vm,const AttachGrant& g)
{
    return base(vm,g,false) &&
        !accelerator_admission::present(accelerator_admission::NativeTemplateView<VirtualMachine>{vm},"NIC");
}

inline bool assigned(const VirtualMachine& vm,const AttachGrant& g)
{
    if (!base(vm,g,true)) return false;
    std::vector<const VectorAttribute*> nics;
    std::vector<const SingleAttribute*> scalars;
    vm.get_template_attribute("NIC",nics);
    vm.get_template_attribute("NIC",scalars);
    if (nics.size()!=1 || !scalars.empty()) return false;
    const auto& n=*nics.front();
    if (n.vector_value("NETWORK_ID")!=std::to_string(g.network_id) ||
        n.vector_value("NIC_ID")!="0" || n.vector_value("ATTACH")!="YES" ||
        n.vector_value("VN_MAD")!="layersentry_ovn" || n.vector_value("BRIDGE")!="br-int" ||
        n.vector_value("BRIDGE_TYPE")!="openvswitch" || n.vector_value("MODEL")!="virtio" ||
        n.vector_value("MAC").empty() || n.vector_value("TARGET").empty()) return false;
    for (const auto* field:{"SCRIPT","FILTER","VLAN_ID","PHYDEV","VROUTER_IP","VROUTER_MAC","FLOATING_IP",
                            "NETWORK_MODE","ORDER","VIRTIO_QUEUES","INBOUND_AVG_BW","INBOUND_PEAK_BW",
                            "INBOUND_PEAK_KB","OUTBOUND_AVG_BW","OUTBOUND_PEAK_BW","OUTBOUND_PEAK_KB"})
        if (!n.vector_value(field).empty()) return false;
    return true;
}
}
#endif
