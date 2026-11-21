#ifndef ONE_DRS_MOVE_CPU_H_
#define ONE_DRS_MOVE_CPU_H_

#include <functional>
#include <string>
#include <vector>

namespace one_drs_move_cpu
{
constexpr const char* SCHEMA="NATIVE_LIBVIRT_CPU_NETWORK_COMPARE_V2";
constexpr const char* COLLECTOR="/usr/libexec/onedrs_cpu_preflight";

struct Nic
{
    int nic_id=-1,network_id=-1,mtu=0;
    std::string mac,bridge,driver;
};

// All fields come from the locked/native VM and native Host records. No caller
// command, path, XML, compatibility assertion or SSH authority is accepted.
struct Request
{
    int vm_id=-1,source_id=-1,target_id=-1;
    bool live=false;
    std::string challenge,realm,vm_uuid,deploy_id,domain_name,source,target;
    std::vector<Nic> nics;
    bool valid() const;
    std::string nic_material_sha256() const;
    std::string to_xml() const;
};

// The callback reads only exact native VNET IDs found in the actual VM. It must
// return current native VNET XML including that VM's real allocated leases.
// No caller-supplied NIC inventory or compatibility assertion reaches this API.
bool bind_nics(const std::string& native_vm_xml,int cluster_id,
               const std::function<bool(int,std::string&)>& native_network_reader,
               Request&,std::string& error);

// The parser independently validates every scalar and the length-framed
// semantic digest. It does not invoke the collector (fixture-test boundary).
bool verify(const Request&,const std::string& proof,long long started_at,
            long long finished_at,std::string& semantic_sha,std::string& error);
bool observe(const Request&,std::string& semantic_sha,std::string& error);
}
#endif
