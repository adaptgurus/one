/* SPDX-License-Identifier: Apache-2.0 */
#ifndef CONFIDENTIAL_ACTIVE_TERMINATION_H
#define CONFIDENTIAL_ACTIVE_TERMINATION_H

#include "ConfidentialHeldDestruction.h"
#include "MemoryEncryptionProfile.h"
#include "VirtualMachine.h"

namespace confidential_destruction
{
// The independent settlement digest commits key revocation, traffic
// exclusion, writer fencing and retention of original capacity. This
// native RPC does not itself make those independent custody assertions.
struct ActiveTerminationGrant
{
    std::string binding, identity, settlement, issued, expires, signature;
    bool empty() const
    {
        return binding.empty() && identity.empty() && settlement.empty() &&
               issued.empty() && expires.empty() && signature.empty();
    }
};

inline bool verify_active_signature(int vid, const ActiveTerminationGrant& g)
{
#ifdef EVP_PKEY_ED25519
    if (vid < 0 || g.binding.size() != 265 || g.identity.empty() || g.identity.size() > 256)
        return false;
    std::array<unsigned char,32> key{}, proof{};
    std::array<unsigned char,64> sig{};
    long long start=0, end=0;
    const auto now = static_cast<long long>(std::time(nullptr));
    if (!hex(g.settlement,proof.data(),proof.size()) ||
        !std::any_of(proof.begin(),proof.end(),[](unsigned char c){return c!=0;}) ||
        !time_value(g.issued,start) || !time_value(g.expires,end) ||
        start > now || end <= now || end <= start || end-start > 60 ||
        !hex(g.signature,sig.data(),sig.size()) || !read_key(key))
        return false;

    const std::string message = "layersentry/confidential-active-terminate/v1\n" +
        std::to_string(vid)+"\n"+g.binding+"\n"+g.identity+"\n"+
        g.settlement+"\n"+g.issued+"\n"+g.expires+"\n";
    std::unique_ptr<EVP_PKEY,decltype(&EVP_PKEY_free)> public_key(
        EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519,nullptr,key.data(),key.size()), EVP_PKEY_free);
    std::unique_ptr<EVP_MD_CTX,decltype(&EVP_MD_CTX_free)> ctx(EVP_MD_CTX_new(),EVP_MD_CTX_free);
    return public_key && ctx &&
        EVP_DigestVerifyInit(ctx.get(),nullptr,nullptr,nullptr,public_key.get()) == 1 &&
        EVP_DigestVerify(ctx.get(),sig.data(),sig.size(),
            reinterpret_cast<const unsigned char*>(message.data()),message.size()) == 1 &&
        end > static_cast<long long>(std::time(nullptr));
#else
    return false;
#endif
}

inline bool verify_active(const VirtualMachine& vm, const ActiveTerminationGrant& g,
                          bool queued = false)
{
    using memory_encryption::Profile;
    const auto profile = memory_encryption::from_vm(vm);
    std::string original;
    const auto identity = vm.confidential_recovery_terminal_identity();
    if (!vm.has_confidential_recovery_marker() ||
        (profile != Profile::SEV && profile != Profile::SEV_ES) ||
        vm.get_state() != VirtualMachine::ACTIVE ||
        vm.get_lcm_state() != (queued ? VirtualMachine::SHUTDOWN : VirtualMachine::RUNNING) ||
        !vm.hasHistory() || !vm.is_history_open() ||
        (queued && vm.get_action() != VMActions::TERMINATE_ACTION) ||
        vm.get_vmm_mad() != "kvm" || vm.confidential_action_pending() ||
        vm.get_lock_state() != PoolObjectSQL::ST_NONE ||
        !vm.confidential_recovery_start_binding(original) ||
        original != g.binding || identity.empty() || g.identity != identity)
        return false;
    return verify_active_signature(vm.get_oid(), g);
}

}
#endif
