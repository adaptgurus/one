/* -------------------------------------------------------------------------- */
/* Copyright 2002-2026, OpenNebula Project, OpenNebula Systems                */
/*                                                                            */
/* Licensed under the Apache License, Version 2.0 (the "License"); you may    */
/* not use this file except in compliance with the License. You may obtain    */
/* a copy of the License at                                                   */
/*                                                                            */
/* http://www.apache.org/licenses/LICENSE-2.0                                 */
/*                                                                            */
/* Unless required by applicable law or agreed to in writing, software        */
/* distributed under the License is distributed on an "AS IS" BASIS,          */
/* WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.   */
/* See the License for the specific language governing permissions and        */
/* limitations under the License.                                             */
/* -------------------------------------------------------------------------- */
#ifndef NATIVE_GPU_CREATE_JOURNAL_H_
#define NATIVE_GPU_CREATE_JOURNAL_H_

#include "NativeGPUReleaseSeal.h"

#include <sstream>
#include <string>

// Native zone-local journal. The original oned database is the only
// reservation authority; a process-local lock or VM-name query is not one.
struct NativeGPUCreateClaim
{
    int uid = -1;
    int gid = -1;
    std::string create_id;
    std::string request_hash;

    bool valid() const
    {
        return uid >= 0 && gid >= 0 && native_gpu_hex(create_id,32) &&
               native_gpu_hex(request_hash,64);
    }
};

enum class NativeGPUCreateAdmission { ACQUIRED, REPLAY, CONFLICT, UNKNOWN };

inline constexpr const char* native_gpu_create_schema =
    "CREATE TABLE IF NOT EXISTS ls_v7_gpu_create_claims ("
    "uid INTEGER NOT NULL, gid INTEGER NOT NULL, "
    "create_id CHAR(32) NOT NULL, request_hash CHAR(64) NOT NULL, "
    "vm_id INTEGER NOT NULL, PRIMARY KEY(uid,create_id))";

inline std::string native_gpu_request_bytes(int uid, int gid, int template_id,
        const std::string& name, const std::string& extra)
{
    std::string out = "layersentry-native-gpu-create/v1";
    for (const auto& field : {std::to_string(uid),std::to_string(gid),
             std::to_string(template_id),name,extra})
    {
        native_gpu_field(out,field);
    }
    return out;
}

// Only fixed table/column names, bounded canonical hex and integers enter
// these SQL statements. Invalid input cannot produce an executable query.
inline std::string native_gpu_claim_where(const NativeGPUCreateClaim& claim)
{
    if (!claim.valid()) return {};
    // A user changing primary groups must not replay the same key into a
    // second allocation. GID is still part of the exact request binding.
    return "uid=" + std::to_string(claim.uid) + " AND create_id='" + claim.create_id + "'";
}

inline std::string native_gpu_claim_select(const NativeGPUCreateClaim& claim)
{
    const auto where = native_gpu_claim_where(claim);
    if (where.empty()) return {};
    return "SELECT gid,request_hash,vm_id FROM ls_v7_gpu_create_claims WHERE " + where;
}

inline std::string native_gpu_claim_insert(const NativeGPUCreateClaim& claim)
{
    if (!claim.valid()) return {};
    return "INSERT INTO ls_v7_gpu_create_claims "
        "(uid,gid,create_id,request_hash,vm_id) VALUES (" +
        std::to_string(claim.uid) + "," + std::to_string(claim.gid) +
        ",'" + claim.create_id + "','" + claim.request_hash + "',-1)";
}

inline std::string native_gpu_claim_finish(const NativeGPUCreateClaim& claim, int vm_id)
{
    const auto where = native_gpu_claim_where(claim);
    if (where.empty() || vm_id < 0) return {};
    return "UPDATE ls_v7_gpu_create_claims SET vm_id=" + std::to_string(vm_id) +
        " WHERE " + where + " AND gid=" + std::to_string(claim.gid) +
        " AND request_hash='" + claim.request_hash +
        "' AND vm_id=-1";
}

// Narrow, bounded candidate discovery only. The original native VM object
// must still be locked and its typed TEMPLATE attributes and seal checked.
// The XML body is not interpreted as authorization, and LIKE cannot insert
// caller-supplied SQL metacharacters because both tokens are exact hex.
inline std::string native_gpu_claim_candidate_where(const NativeGPUCreateClaim& claim)
{
    if (!claim.valid()) return {};
    return "uid=" + std::to_string(claim.uid) + " AND gid=" +
        std::to_string(claim.gid) + " AND body LIKE '%" + claim.create_id +
        "%' AND body LIKE '%" + claim.request_hash + "%' ORDER BY oid LIMIT 2";
}

// Persisted pending is not permission to repeat an external effect.
// Only the caller receiving the successful unique INSERT can allocate.
inline NativeGPUCreateAdmission native_gpu_existing_claim(
        const NativeGPUCreateClaim& claim, int gid, const std::string& hash, int vm_id)
{
    if (!claim.valid() || !native_gpu_hex(hash,64) || vm_id < -1)
    {
        return NativeGPUCreateAdmission::UNKNOWN;
    }
    if (claim.gid != gid || claim.request_hash != hash) return NativeGPUCreateAdmission::CONFLICT;
    return vm_id >= 0 ? NativeGPUCreateAdmission::REPLAY :
                        NativeGPUCreateAdmission::UNKNOWN;
}
#endif
