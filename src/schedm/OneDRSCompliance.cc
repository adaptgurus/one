#include "OneDRSCompliance.h"
#include "OneDRSAdmission.h"
#include "OneDRSMaterial.h"
#include "Nebula.h"
#include "ClusterPool.h"
#include "HostPool.h"
#include "VirtualMachinePool.h"
#include "VMGroupPool.h"
#include "UserPool.h"
#include "GroupPool.h"
#include <algorithm>
#include <ctime>
#include <map>
#include <set>
#include <vector>

namespace one_drs_compliance
{
namespace
{
constexpr size_t MAX_VMS = 4096, MAX_GROUPS = 256, MAX_GROUP_MEMBERS = 512;
std::string tag(const std::string& name, const std::string& value)
{ return '<' + name + '>' + one_util::escape_xml(value) + "</" + name + '>'; }
template<typename T> std::string tag(const std::string& name, T value)
{ return tag(name, std::to_string(value)); }
std::string trim(std::string value)
{
    const auto first = value.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return "";
    return value.substr(first, value.find_last_not_of(" \t\r\n") - first + 1);
}
bool plain_text(const std::string& value)
{
    return std::none_of(value.begin(), value.end(), [](unsigned char c)
    { return c < 0x20 || c == 0x7f; });
}
bool flag(const VectorAttribute* policy, const std::string& key, bool& value)
{
    value = false;
    if (!policy) return true;
    auto raw = trim(policy->vector_value(key));
    if (raw.empty()) return true;
    one_util::toupper(raw);
    if (raw != "YES" && raw != "NO") return false;
    value = raw == "YES";
    return true;
}
std::string material_sha(const std::string& table, const std::string& xml)
{
    std::string material, error;
    return one_drs_material::project(table, xml, material, error) ?
        one_util::sha256_digest(material) : "";
}
struct HostFact
{
    std::string sha, domain, domain_source, unknown;
};
struct Member
{
    int id = -1, host = -1, history_host = -1, previous_host = -1, sequence = -1;
    int state = -1, lcm = -1, uid = -1, gid = -1;
    bool driver_pending = false, capacity_pending = false, cleanup_pending = false;
    std::string material, placement = "UNKNOWN", unknown;
    HostFact host_fact;
    std::vector<VMGroup::PlacementViolation> violations;
};
struct Role
{
    int id;
    std::string name, policy;
    std::vector<Member> members;
};
struct Group
{
    int id;
    std::string sha, unknown;
    std::vector<Role> roles;
};
std::string relation(const std::string& code)
{
    if (code == "HOST_AFFINITY") return "HOST_ALLOWED_BY_ROLE";
    if (code == "FAILURE_DOMAIN_ANTI_AFFINITY") return "DIFFERENT_FAILURE_DOMAIN";
    if (code == "ROLE_AFFINITY" || code == "GROUP_AFFINITY") return "SAME_HOST";
    return "DIFFERENT_HOST";
}
Member member_fact(const VirtualMachine& vm, const std::map<int, HostFact>& hosts,
                   std::map<int, bool>& owner_users, std::map<int, bool>& owner_groups)
{
    Member member;
    member.id = vm.get_oid(); member.sequence = vm.history_sequence();
    member.history_host = vm.hasHistory() ? vm.get_hid() : -1;
    member.previous_host = vm.hasPreviousHistory() ? vm.get_previous_hid() : -1;
    member.state = static_cast<int>(vm.get_state());
    member.lcm = static_cast<int>(vm.get_lcm_state());
    member.uid = vm.get_uid(); member.gid = vm.get_gid();
    member.driver_pending = vm.driver_request_pending();
    member.capacity_pending = vm.capacity_admission_pending();
    member.cleanup_pending = vm.cleanup_pending();
    std::string body, error;
    vm.to_xml(body);
    member.material = material_sha("vm_pool", body);
    const int rc = VMGroup::placement_host(vm, member.host, error);
    if (!owner_users.count(member.uid))
        owner_users[member.uid] = static_cast<bool>(Nebula::instance().get_upool()->get_ro(member.uid));
    if (!owner_groups.count(member.gid))
        owner_groups[member.gid] = static_cast<bool>(Nebula::instance().get_gpool()->get_ro(member.gid));
    if (member.material.empty()) member.unknown = "VM_MATERIAL_UNAVAILABLE";
    else if (!owner_users.at(member.uid) || !owner_groups.at(member.gid)) member.unknown = "VM_OWNER_UNAVAILABLE";
    else if (rc != 0) member.unknown = "NATIVE_PLACEMENT_UNRESOLVED";
    else if (member.host < 0)
    {
        member.placement = "UNPLACED";
        member.unknown = "NO_CURRENT_PLACEMENT";
    }
    else
    {
        member.placement = "SETTLED";
        auto host = hosts.find(member.host);
        if (host == hosts.end()) member.unknown = "HOST_OUTSIDE_BOUND_CLUSTER";
        else
        {
            member.host_fact = host->second;
            member.unknown = host->second.unknown;
        }
    }
    return member;
}
std::string member_xml(const Member& m, const std::string& group_unknown)
{
    const auto unknown = m.unknown.empty() ? group_unknown : m.unknown;
    const auto state = !unknown.empty() ? "UNKNOWN" :
        (m.violations.empty() ? "COMPLIANT" : "VIOLATING");
    std::string xml = "<MEMBER>" + tag("VM_ID", m.id) + tag("STATE", std::string(state)) +
        tag("UNKNOWN_REASON", unknown) + tag("PLACEMENT_STATE", m.placement) +
        tag("ACTUAL_HOST_ID", m.host) + tag("HISTORY_HOST_ID", m.history_host) +
        tag("PREVIOUS_HOST_ID", m.previous_host) + tag("HISTORY_SEQUENCE", m.sequence) +
        tag("VM_STATE", m.state) + tag("LCM_STATE", m.lcm) + tag("OWNER_UID", m.uid) + tag("OWNER_GID", m.gid) +
        tag("DRIVER_PENDING", m.driver_pending ? 1 : 0) +
        tag("CAPACITY_PENDING", m.capacity_pending ? 1 : 0) + tag("CLEANUP_PENDING", m.cleanup_pending ? 1 : 0);
    if (!m.material.empty()) xml += tag("MATERIAL_SHA256", m.material);
    if (!m.host_fact.sha.empty()) xml += tag("HOST_SHA256", m.host_fact.sha);
    xml += tag("FAILURE_DOMAIN", m.host_fact.domain) + tag("FAILURE_DOMAIN_SOURCE", m.host_fact.domain_source) + "<VIOLATIONS>";
    for (const auto& violation : m.violations)
    {
        xml += "<VIOLATION>" + tag("CODE", violation.code) + tag("EXPECTED_RELATION", relation(violation.code));
        if (violation.peer_vm_id >= 0) xml += tag("PEER_VM_ID", violation.peer_vm_id);
        xml += "</VIOLATION>";
    }
    return xml + "</VIOLATIONS></MEMBER>";
}
}

bool observe(int cluster_id, std::string& xml)
{
    auto& nd = Nebula::instance();
    std::string before, after, global_unknown;
    const bool started = one_drs_admission::read_only_snapshot_token(before);
    auto cluster = nd.get_clpool()->get_ro(cluster_id);
    if (!cluster) return false;
    const auto template_sha = cluster->template_sha256();
    const auto observed_at = static_cast<long long>(std::time(nullptr));
    std::map<int, HostFact> hosts;
    std::map<int, std::string> domains;
    std::vector<int> residents;
    std::set<int> resident_ids, group_ids;
    std::vector<Group> groups;
    std::map<int, std::unique_ptr<VirtualMachine>> vm_snapshot;
    std::map<int, const VirtualMachine*> reverse_membership;
    std::map<int, bool> owner_users, owner_groups;
    size_t material_bytes = 0, inspected_members = 0;
    bool spread = false, require_labels = false;
    const auto policy = cluster->get_template_attribute("ONE_DRS");
    if (!started) global_unknown = "NATIVE_SNAPSHOT_UNAVAILABLE";
    else if (!flag(policy, "FAILURE_DOMAIN_SPREAD", spread) ||
             !flag(policy, "REQUIRE_FAILURE_DOMAIN_LABELS", require_labels))
        global_unknown = "NATIVE_POLICY_INVALID";
    else if (cluster->get_host_ids().size() > MAX_VMS ||
             nd.get_vmpool()->get_cluster_vms(-1, -1, cluster_id, residents) != 0)
        global_unknown = "NATIVE_INVENTORY_UNAVAILABLE";
    else if (residents.size() > MAX_VMS) global_unknown = "SNAPSHOT_LIMIT_EXCEEDED";

    if (global_unknown.empty())
    {
        for (int hid : cluster->get_host_ids())
        {
            HostFact fact;
            auto host = nd.get_hpool()->get_ro(hid);
            if (!host || host->get_cluster_id() != cluster_id) fact.unknown = "HOST_IDENTITY_UNAVAILABLE";
            else
            {
                std::string body;
                host->to_xml(body);
                material_bytes += body.size();
                if (material_bytes > 32 * 1024 * 1024)
                { global_unknown = "SNAPSHOT_LIMIT_EXCEEDED"; break; }
                fact.sha = material_sha("host_pool", body);
                if (fact.sha.empty()) fact.unknown = "HOST_MATERIAL_UNAVAILABLE";
                for (const auto key : {"LAYERSENTRY_FAILURE_DOMAIN", "FAILURE_DOMAIN", "ZONE", "RACK"})
                {
                    std::string value;
                    host->get_template_attribute(key, value);
                    value = trim(value);
                    if (!value.empty()) { fact.domain = value; fact.domain_source = "EXPLICIT"; break; }
                }
                if (fact.domain.empty())
                {
                    if (require_labels) fact.unknown = "FAILURE_DOMAIN_LABEL_MISSING";
                    else { fact.domain = "host:" + std::to_string(hid); fact.domain_source = "HOST_FALLBACK"; }
                }
                if (fact.domain.size() > 256 || !plain_text(fact.domain))
                { fact.unknown = "FAILURE_DOMAIN_LABEL_INVALID"; fact.domain.clear(); fact.domain_source.clear(); }
                if (fact.unknown.empty()) domains.emplace(hid, fact.domain);
            }
            hosts.emplace(hid, std::move(fact));
        }
        for (int vid : residents)
        {
            if (!global_unknown.empty()) break;
            auto vm = nd.get_vmpool()->get_ro(vid);
            if (!vm || !vm->hasHistory() || vm->get_cid() != cluster_id)
            { global_unknown = "VM_CLUSTER_IDENTITY_UNAVAILABLE"; break; }
            resident_ids.insert(vid);
            const auto membership = vm->get_template_attribute("VMGROUP");
            if (!membership) continue;
            int gid = -1;
            if (membership->vector_value("VMGROUP_ID", gid) != 0 || gid < 0)
            { global_unknown = "VMGROUP_MEMBERSHIP_INVALID"; break; }
            group_ids.insert(gid);
        }
        if (group_ids.size() > MAX_GROUPS) global_unknown = "SNAPSHOT_LIMIT_EXCEEDED";
    }

    if (global_unknown.empty() && !group_ids.empty())
    {
        std::vector<int> candidates;
        if (nd.get_vmpool()->search(candidates, "state <> 6 AND body LIKE '%<VMGROUP>%'") != 0)
            global_unknown = "NATIVE_REVERSE_MEMBERSHIP_UNAVAILABLE";
        else if (candidates.size() > MAX_VMS) global_unknown = "SNAPSHOT_LIMIT_EXCEEDED";
        else for (int vid : candidates)
        {
            auto vm = nd.get_vmpool()->get_ro(vid);
            if (!vm) { global_unknown = "NATIVE_REVERSE_MEMBERSHIP_UNAVAILABLE"; break; }
            if (!vm->get_template_attribute("VMGROUP")) continue;
            std::string body;
            vm->to_xml(body);
            material_bytes += body.size();
            if (material_bytes > 32 * 1024 * 1024)
            { global_unknown = "SNAPSHOT_LIMIT_EXCEEDED"; break; }
            reverse_membership.emplace(vid, vm.get());
            vm_snapshot.emplace(vid, std::move(vm));
        }
    }

    if (global_unknown.empty()) for (int gid : group_ids)
    {
        Group result{gid, "", "", {}};
        auto group = nd.get_vmgrouppool()->get_ro(gid);
        if (!group) result.unknown = "NATIVE_GROUP_UNAVAILABLE";
        else if (group->roles().vm_size() > static_cast<int>(MAX_GROUP_MEMBERS) ||
                 inspected_members + group->roles().vm_size() > MAX_VMS)
            result.unknown = "SNAPSHOT_LIMIT_EXCEEDED";
        else
        {
            inspected_members += group->roles().vm_size();
            std::string group_body;
            group->to_xml(group_body);
            material_bytes += group_body.size();
            if (material_bytes > 32 * 1024 * 1024)
            { global_unknown = "SNAPSHOT_LIMIT_EXCEEDED"; groups.clear(); break; }
            result.sha = group->placement_sha256();
            std::set<int> scoped_members;
            for (auto role : group->roles())
            {
                Role item{role->id(), role->name(), "NONE", {}};
                if (role->policy() == VMGroupPolicy::AFFINED) item.policy = "AFFINED";
                else if (role->policy() == VMGroupPolicy::ANTI_AFFINED) item.policy = "ANTI_AFFINED";
                if (item.id < 0 || item.id >= VMGroupRoles::MAX_ROLES || item.name.empty() || item.name.size() > 128 || !plain_text(item.name))
                { result.unknown = "NATIVE_ROLE_IDENTITY_INVALID"; continue; }
                for (int vid : role->get_vms())
                {
                    const auto entry = reverse_membership.find(vid);
                    const auto vm = entry == reverse_membership.end() ? nullptr : entry->second;
                    if (!vm || !vm->hasHistory() || vm->get_cid() != cluster_id || !resident_ids.count(vid))
                    { result.unknown = "GROUP_DEPENDENCY_OUTSIDE_CLUSTER_OR_UNAVAILABLE"; continue; }
                    if (!scoped_members.insert(vid).second)
                    { result.unknown = "NATIVE_MEMBERSHIP_INCONSISTENT"; continue; }
                    auto member = member_fact(*vm, hosts, owner_users, owner_groups);
                    if (!member.unknown.empty() && result.unknown.empty()) result.unknown = member.unknown;
                    item.members.push_back(std::move(member));
                }
                if (!item.members.empty()) result.roles.push_back(std::move(item));
            }
            std::map<int, int> placements;
            std::vector<VMGroup::PlacementViolation> violations;
            std::string error;
            if (result.unknown.empty())
            {
                const int rc = group->observe_placement(placements, violations, error, reverse_membership, spread ? &domains : nullptr);
                if (rc != 0) result.unknown = rc == VMGroup::PLACEMENT_BUSY ?
                    "NATIVE_GROUP_UNRESOLVED" : "NATIVE_GROUP_CONTEXT_INVALID";
                else for (auto& role : result.roles) for (auto& member : role.members)
                {
                    if (!placements.count(member.id) || placements.at(member.id) != member.host)
                    { result.unknown = "PLACEMENT_SNAPSHOT_MISMATCH"; continue; }
                    for (const auto& violation : violations)
                        if (violation.vm_id == member.id &&
                            (violation.peer_vm_id < 0 || scoped_members.count(violation.peer_vm_id)))
                            member.violations.push_back(violation);
                }
            }
        }
        groups.push_back(std::move(result));
    }

    // No low guard is held while acquiring any pool object. This final token is
    // a seqlock-style check over native canonical material, not admission power.
    if (!one_drs_admission::read_only_snapshot_token(after) || !started || before != after)
    {
        global_unknown = started ? "NATIVE_SNAPSHOT_CHANGED" : "NATIVE_SNAPSHOT_UNAVAILABLE";
        groups.clear();
    }
    size_t violations = 0, members = 0, unknown_members = 0;
    std::string group_xml = "<GROUPS>";
    for (const auto& group : groups)
    {
        size_t group_violations = 0;
        for (const auto& role : group.roles) for (const auto& member : role.members)
            group_violations += member.violations.size();
        const auto state = !group.unknown.empty() ? "UNKNOWN" : (group_violations ? "VIOLATING" : "COMPLIANT");
        if (!group.unknown.empty() && global_unknown.empty()) global_unknown = group.unknown;
        group_xml += "<GROUP>" + tag("ID", group.id);
        if (!group.sha.empty()) group_xml += tag("DEFINITION_SHA256", group.sha);
        group_xml += tag("STATE", std::string(state)) + tag("UNKNOWN_REASON", group.unknown) + "<ROLES>";
        for (const auto& role : group.roles)
        {
            group_xml += "<ROLE>" + tag("ID", role.id) + tag("NAME", role.name) + tag("POLICY", role.policy) + "<MEMBERS>";
            for (const auto& member : role.members)
            {
                ++members;
                if (!member.unknown.empty() || !group.unknown.empty()) ++unknown_members;
                group_xml += member_xml(member, group.unknown);
            }
            group_xml += "</MEMBERS></ROLE>";
        }
        violations += group_violations;
        group_xml += "</ROLES></GROUP>";
    }
    group_xml += "</GROUPS>";
    if (group_xml.size() + 2048 > 8 * 1024 * 1024)
    {
        global_unknown = "SNAPSHOT_LIMIT_EXCEEDED";
        groups.clear(); group_xml = "<GROUPS/>";
        violations = members = unknown_members = 0;
    }
    const auto state = !global_unknown.empty() ? "UNKNOWN" : (violations ? "VIOLATING" : "COMPLIANT");
    const std::string body = "<VERSION>1</VERSION>" + tag("CLUSTER_ID", cluster_id) +
        tag("TEMPLATE_SHA256", template_sha) + tag("OBSERVED_AT", observed_at) +
        tag("STATE", std::string(state)) + tag("UNKNOWN_REASON", global_unknown) +
        "<SCOPE>NATIVE_VMGROUP_CURRENT_PLACEMENT</SCOPE>" +
        "<HEALING>NATIVE_CHECKED_GENERATE_REVIEW_APPLY</HEALING>" +
        tag("OBSERVED_VM_COUNT", residents.size()) + tag("GROUP_COUNT", groups.size()) +
        tag("EVALUATED_MEMBER_COUNT", members) + tag("UNKNOWN_MEMBER_COUNT", unknown_members) +
        tag("VIOLATION_COUNT", violations) + group_xml;
    xml = "<ONE_DRS_COMPLIANCE>" + tag("SNAPSHOT_SHA256", one_util::sha256_digest(before + body)) + body + "</ONE_DRS_COMPLIANCE>";
    return true;
}
}
