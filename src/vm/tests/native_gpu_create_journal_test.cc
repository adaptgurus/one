#include "NativeGPUCreateJournal.h"
#include <cassert>
#include <iostream>

int main()
{
    NativeGPUCreateClaim claim{101,11,"0123456789abcdef0123456789abcdef",std::string(64,'a')};
    assert(claim.valid());
    assert(native_gpu_existing_claim(claim,11,claim.request_hash,-1)==NativeGPUCreateAdmission::UNKNOWN);
    assert(native_gpu_existing_claim(claim,11,claim.request_hash,0)==NativeGPUCreateAdmission::REPLAY);
    assert(native_gpu_existing_claim(claim,12,claim.request_hash,0)==NativeGPUCreateAdmission::CONFLICT);
    assert(native_gpu_existing_claim(claim,11,std::string(64,'b'),0)==NativeGPUCreateAdmission::CONFLICT);
    auto other=claim; other.gid=12;
    assert(native_gpu_claim_where(other)==native_gpu_claim_where(claim));
    assert(native_gpu_claim_finish(claim,-1).empty());
    other.create_id="invalid'input";
    assert(native_gpu_claim_insert(other).empty() && native_gpu_claim_select(other).empty());
    assert(native_gpu_claim_candidate_where(other).empty());
    assert(native_gpu_claim_candidate_where(claim).find("LIMIT 2") != std::string::npos);
    other=claim;
    other.request_hash=std::string(64,'b');
    assert(native_gpu_claim_candidate_where(other)!=native_gpu_claim_candidate_where(claim));
    std::cout << native_gpu_create_schema << "\n"
              << native_gpu_claim_insert(claim) << "\n"
              << native_gpu_claim_select(claim) << "\n"
              << native_gpu_claim_finish(claim,42) << "\n"
              << native_gpu_claim_finish(claim,99) << "\n"
              << native_gpu_request_bytes(101,11,0,"source-vm","fixture") << "\n"
              << "SELECT oid FROM vm_pool WHERE " << native_gpu_claim_candidate_where(claim) << "\n";
}
