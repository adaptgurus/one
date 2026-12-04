/* ------------------------------------------------------------------------ */
/* Copyright 2002-2026, OpenNebula Project, OpenNebula Systems              */
/*                                                                          */
/* Licensed under the Apache License, Version 2.0 (the "License"); you may  */
/* not use this file except in compliance with the License. You may obtain  */
/* a copy of the License at                                                 */
/*                                                                          */
/* http://www.apache.org/licenses/LICENSE-2.0                               */
/*                                                                          */
/* Unless required by applicable law or agreed to in writing, software      */
/* distributed under the License is distributed on an "AS IS" BASIS,        */
/* WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied. */
/* See the License for the specific language governing permissions and      */
/* limitations under the License.                                           */
/* -------------------------------------------------------------------------*/

#include "OneDRSAdmission.h"
#include "OneDRSFailureDomain.h"
#include "HostPool.h"
#include "ClusterPool.h"
#include "VMGroup.h"
#include "OneDRSFencedRecovery.h"
#include "VMGroupRole.h"
#include "VMGroupRule.h"
#include "OneDB.h"
#include "Nebula.h"
#include "VirtualMachinePool.h"
#include "VirtualMachine.h"
#include "NebulaUtil.h"

using namespace std;

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */
/*   VMGroup                                                                  */
/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

VMGroup::VMGroup(int _uid, int _gid, const string& _uname, const string& _gname,
                 int _umask, unique_ptr<Template> group_template):
    PoolObjectSQL(-1, VMGROUP, "", _uid, _gid, _uname, _gname, one_db::vm_group_table)
{
    if (group_template)
    {
        obj_template = move(group_template);
    }
    else
    {
        obj_template = make_unique<Template>();
    }

    set_umask(_umask);
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

string& VMGroup::to_xml(string& xml) const
{
    ostringstream   oss;
    string template_xml;
    string perms_xml;
    string roles_xml;
    string lock_str;

    oss <<
        "<VM_GROUP>"    <<
        "<ID>"      << oid      << "</ID>"     <<
        "<UID>"     << uid      << "</UID>"    <<
        "<GID>"     << gid      << "</GID>"    <<
        "<UNAME>"   << uname    << "</UNAME>"  <<
        "<GNAME>"   << gname    << "</GNAME>"  <<
        "<NAME>"    << name     << "</NAME>"   <<
        perms_to_xml(perms_xml)                <<
        lock_db_to_xml(lock_str)               <<
        _roles.to_xml(roles_xml)               <<
        obj_template->to_xml(template_xml)     <<
        "</VM_GROUP>";

    xml = oss.str();

    return xml;
}

/* -------------------------------------------------------------------------- */

int VMGroup::from_xml(const string &xml_str)
{
    vector<xmlNodePtr> content;
    int rc = 0;

    // Initialize the internal XML object
    update_from_str(xml_str);

    // Get class base attributes
    rc += xpath(oid,    "/VM_GROUP/ID",   -1);
    rc += xpath(uid,    "/VM_GROUP/UID",  -1);
    rc += xpath(gid,    "/VM_GROUP/GID",  -1);
    rc += xpath(uname,  "/VM_GROUP/UNAME", "not_found");
    rc += xpath(gname,  "/VM_GROUP/GNAME", "not_found");
    rc += xpath(name,   "/VM_GROUP/NAME", "not_found");

    // Permissions
    rc += perms_from_xml();

    // Lock
    rc += lock_db_from_xml();

    // Get associated template
    ObjectXML::get_nodes("/VM_GROUP/TEMPLATE", content);

    if (content.empty())
    {
        return -1;
    }

    rc += obj_template->from_xml_node(content[0]);

    ObjectXML::free_nodes(content);

    // VMGroup roles
    ObjectXML::get_nodes("/VM_GROUP/ROLES", content);

    if (!content.empty())
    {
        rc += _roles.from_xml_node(content[0]);
    }

    ObjectXML::free_nodes(content);

    if (rc != 0)
    {
        return -1;
    }

    return 0;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

int VMGroup::insert_replace(SqlDB *db, bool replace, string& error_str)
{
    ostringstream   oss;

    int    rc;
    string xml_body;

    char * sql_name;
    char * sql_xml;

    sql_name = db->escape_str(name);

    if ( sql_name == 0 )
    {
        goto error_name;
    }

    sql_xml = db->escape_str(to_xml(xml_body));

    if ( sql_xml == 0 )
    {
        goto error_body;
    }

    if ( validate_xml(sql_xml) != 0 )
    {
        goto error_xml;
    }

    if ( replace )
    {
        oss << "UPDATE " << one_db::vm_group_table << " SET "
            << "name = '"    <<  sql_name  << "', "
            << "body = '"    <<  sql_xml   << "', "
            << "uid = "      <<  uid       << ", "
            << "gid = "      <<  gid       << ", "
            << "owner_u = "  <<  owner_u   << ", "
            << "group_u = "  <<  group_u   << ", "
            << "other_u = "  <<  other_u
            << " WHERE oid = " << oid;
    }
    else
    {
        oss << "INSERT INTO " << one_db::vm_group_table
            << " (" << one_db::vm_group_db_names << ") VALUES ("
            <<          oid                 << ","
            << "'" <<   sql_name            << "',"
            << "'" <<   sql_xml             << "',"
            <<          uid                 << ","
            <<          gid                 << ","
            <<          owner_u             << ","
            <<          group_u             << ","
            <<          other_u             << ")";
    }

    rc = one_drs_admission::write(db, oss, one_db::vm_group_table, oid, xml_body);

    db->free_str(sql_name);
    db->free_str(sql_xml);

    return rc;

error_xml:
    db->free_str(sql_name);
    db->free_str(sql_xml);

    error_str = "Error transforming the VM group to XML.";

    goto error_common;

error_body:
    db->free_str(sql_name);
    goto error_generic;

error_name:
    goto error_generic;

error_generic:
    error_str = "Error inserting VM group in DB.";
error_common:
    return -1;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

int VMGroup::bootstrap(SqlDB * db)
{
    ostringstream oss(one_db::vm_group_db_bootstrap);

    return db->exec_local_wr(oss);
};

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

int VMGroup::check_rule_names(VMGroupPolicy policy, std::string& error)
{
    vector<const SingleAttribute *> affined;

    std::ostringstream oss;
    oss << policy;

    std::string aname = oss.str();

    obj_template->get(aname, affined);

    for ( auto sattr : affined )
    {
        std::set<int> id_set;

        if ( _roles.names_to_ids(sattr->value(), id_set) != 0 )
        {
            oss.str("");

            oss << "Some roles used in " << aname << " attribute ("
                << sattr->value() << ") are not defined";

            error = oss.str();

            return -1;
        }
    }

    return 0;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

int VMGroup::get_rules(VMGroupPolicy policy, VMGroupRule::rule_set& rules,
                       std::string& error_str)
{
    vector<const SingleAttribute *> affined;

    std::ostringstream oss;
    oss << policy;

    std::string aname = oss.str();

    obj_template->get(aname, affined);

    for ( auto sattr : affined )
    {
        std::set<int> id_set;

        _roles.names_to_ids(sattr->value(), id_set);

        VMGroupRule rule(policy, id_set);

        auto rc = rules.insert(rule);

        if ( rc.second == false )
        {
            oss.str("");

            oss << "Duplicated " << aname << " rule (" << sattr->value()
                << ") detected.";

            error_str = oss.str();

            return -1;
        }
    }

    return 0;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

int VMGroup::add_role(VectorAttribute * vrole, std::string& error)
{
    if (_roles.add_role(vrole, error) != 0)
    {
        return -1;
    }

    return check_consistency(error);
}


/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

int VMGroup::del_role(int role_id, std::string& error)
{
    auto role = _roles.get(role_id);

    if ( !role )
    {
        ostringstream oss;
        oss << "Unable to delete role " << role_id << ", the role doesn't exists";

        error = oss.str();

        return -1;
    }

    if (role->size_vms() > 0)
    {
        ostringstream oss;
        oss << "Unable to delete role " << role_id << ", the role has assigned VMs ";

        error = oss.str();

        return -1;
    }

    _roles.del_role(role_id);

    return check_consistency(error);
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

int VMGroup::update_role(int role_id, VectorAttribute * vrole, std::string& error)
{
    // Create method VMGroup::role_update and do all checks there
    auto role = _roles.get(role_id);

    if (!role)
    {
        ostringstream oss;
        oss << "VMGroup " << oid << " doesn't have role " << role_id;

        error = oss.str();

        return -1;
    }

    if (role->size_vms() > 0)
    {
        ostringstream oss;
        oss << "VMGroup " << oid << " Role " << role_id
            << " has VMs, unable to update";

        error = oss.str();

        return -1;
    }

    string new_name = vrole->vector_value("NAME");
    if (!new_name.empty() && new_name != role->name())
    {
        if (_roles.rename_role(role, new_name) != 0)
        {
            ostringstream oss;
            oss << "VMGroup " << oid << " Role " << role_id
                << " can not update name, role with name " << new_name
                << " already exists";

            error = oss.str();

            return -1;
        }
    }

    role->update(vrole);

    return check_consistency(error);
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

int VMGroup::check_consistency(std::string& error_str)
{
    if ( check_rule_names(VMGroupPolicy::AFFINED, error_str) == -1 )
    {
        return -1;
    }

    if ( check_rule_names(VMGroupPolicy::ANTI_AFFINED, error_str) == -1 )
    {
        return -1;
    }

    if ( check_rule_consistency(error_str) == -1 )
    {
        return -1;
    }

    return 0;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

int VMGroup::check_rule_consistency(std::string& error)
{
    VMGroupRule::rule_set affined, anti;

    VMGroupRule error_rule;

    if ( get_rules(VMGroupPolicy::AFFINED, affined, error) == -1 )
    {
        return -1;
    }

    for (const auto& rule : affined)
    {
        const VMGroupRule::role_bitset rs = rule.get_roles();

        for (int i = 0; i < VMGroupRoles::MAX_ROLES; ++i)
        {
            if ( rs[i] == 1 )
            {
                VMGroupRole * role = _roles.get(i);

                if ( role != 0 && role->policy() == VMGroupPolicy::ANTI_AFFINED )
                {
                    error = "Role " + role->name() + " is in an AFFINED rule "
                            "but the role policy is ANTI_AFFINED";

                    return -1;
                }
            }
        }
    }

    if ( get_rules(VMGroupPolicy::ANTI_AFFINED, anti, error) == -1 )
    {
        return -1;
    }

    if ( !VMGroupRule::compatible(affined, anti, error_rule) )
    {
        ostringstream oss;
        const VMGroupRule::role_bitset rs = error_rule.get_roles();

        oss << "Roles defined in AFFINED and ANTI_AFFINED rules:";

        for (int i = 0; i < VMGroupRoles::MAX_ROLES; ++i)
        {
            if ( rs[i] == 1 )
            {
                VMGroupRole * role = _roles.get(i);

                if ( role != 0 )
                {
                    oss << " " << role->name();
                }
            }
        }

        error = oss.str();
        return -1;
    }

    return 0;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

int VMGroup::insert(SqlDB *db, string& error_str)
{
    vector<Attribute*> va_roles;

    erase_template_attribute("NAME", name);

    if (name.empty())
    {
        error_str = "No NAME in template for VM group.";
        return -1;
    }

    int num_role = obj_template->remove("ROLE", va_roles);

    if ( num_role > VMGroupRoles::MAX_ROLES )
    {
        for ( auto attr : va_roles )
        {
            delete attr;
        }

        error_str = "Maximum number of roles in a VM Group reached";
    }

    bool error = false;

    for ( auto attr : va_roles )
    {
        VectorAttribute * vatt = dynamic_cast<VectorAttribute *>(attr);

        if (vatt == 0 || error)
        {
            delete attr;
            continue;
        }

        if ( _roles.add_role(vatt, error_str) == -1 )
        {
            delete attr;
            error = true;
        }
    }

    if ( error )
    {
        return -1;
    }

    if ( check_consistency(error_str) != 0)
    {
        return -1;
    }

    if ( insert_replace(db, false, error_str) != 0 )
    {
        return -1;
    }

    return 0;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

int VMGroup::post_update_template(string& error, Template *_old_tmpl)
{
    if (check_membership_change(-1, error) != 0) return -1;
    int vms = _roles.vm_size();

    if ( vms > 0 )
    {
        ostringstream oss;

        oss << "VM Group has " << vms << " VMs";
        error = oss.str();

        return -1;
    }

    obj_template->erase("ROLE");

    if ( check_consistency(error) != 0 )
    {
        return -1;
    }

    return 0;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

int VMGroup::check_affinity(int vmid, int my_hid, const string& role_name,
                            string& error)
{
    auto role = _roles.get(role_name);

    if ( !role )
    {
        error = "Role does not exist in VM Group";
        return -1;
    }

    VirtualMachinePool * vmpool = Nebula::instance().get_vmpool();

    // 1. Intra-role check
    const set<int>& role_vms = role->get_vms();
    VMGroupPolicy pol        = role->policy();

    for ( auto other_vmid : role_vms )
    {
        if ( other_vmid == vmid )
        {
            continue;
        }

        if ( auto other_vm = vmpool->get_ro(other_vmid) )
        {
            if ( other_vm->get_state() != VirtualMachine::ACTIVE )
            {
                continue;
            }

            int other_hid = other_vm->get_hid();

            if ( other_hid == -1 )
            {
                continue;
            }

            if ( pol == VMGroupPolicy::AFFINED && my_hid != other_hid )
            {
                ostringstream oss;
                oss << "VM " << vmid << " is on host " << my_hid
                    << " but role " << role_name << " is AFFINED and VM "
                    << other_vmid << " is on host " << other_hid;

                error = oss.str();
                return -1;
            }

            if ( pol == VMGroupPolicy::ANTI_AFFINED && my_hid == other_hid )
            {
                ostringstream oss;
                oss << "VM " << vmid << " is on host " << my_hid
                    << " but role " << role_name << " is ANTI_AFFINED and VM "
                    << other_vmid << " is on the same host";

                error = oss.str();
                return -1;
            }
        }
    }

    // 2. Inter-role check
    VMGroupRule::rule_set affined, anti;

    get_rules(VMGroupPolicy::AFFINED, affined, error);
    get_rules(VMGroupPolicy::ANTI_AFFINED, anti, error);

    int my_role_id = role->id();

    // Check AFFINED rules
    for ( const auto& rule : affined )
    {
        const VMGroupRule::role_bitset& rs = rule.get_roles();

        if ( !rs.test(my_role_id) )
        {
            continue;
        }
        for ( int i = 0; i < VMGroupRoles::MAX_ROLES; ++i )
        {
            if ( !rs.test(i) || i == my_role_id )
            {
                continue;
            }

            if ( auto other_role = _roles.get(i) )
            {
                for ( auto other_vmid : other_role->get_vms() )
                {
                    if ( auto other_vm = vmpool->get_ro(other_vmid) )
                    {
                        if ( other_vm->get_state() != VirtualMachine::ACTIVE )
                        {
                            continue;
                        }

                        int other_hid = other_vm->get_hid();

                        if ( other_hid != -1 && my_hid != other_hid )
                        {
                            ostringstream oss;
                            oss << "VM " << vmid << " is on host " << my_hid
                                << " but it is AFFINED with role "
                                << other_role->name() << " and VM " << other_vmid
                                << " is on host " << other_hid;

                            error = oss.str();
                            return -1;
                        }
                    }
                }
            }
        }
    }

    // Check ANTI_AFFINED rules
    for ( const auto& rule : anti )
    {
        const VMGroupRule::role_bitset& rs = rule.get_roles();

        if ( !rs.test(my_role_id) )
        {
            continue;
        }

        for ( int i = 0; i < VMGroupRoles::MAX_ROLES; ++i )
        {
            if ( !rs.test(i) || i == my_role_id )
            {
                continue;
            }

            if ( auto other_role = _roles.get(i) )
            {
                for ( auto other_vmid : other_role->get_vms() )
                {
                    if ( auto other_vm = vmpool->get_ro(other_vmid) )
                    {
                        if ( other_vm->get_state() != VirtualMachine::ACTIVE )
                        {
                            continue;
                        }

                        int other_hid = other_vm->get_hid();

                        if ( other_hid != -1 && my_hid == other_hid )
                        {
                            ostringstream oss;
                            oss << "VM " << vmid << " is on host " << my_hid
                                << " but it is ANTI_AFFINED with role "
                                << other_role->name() << " and VM " << other_vmid
                                << " is on the same host";

                            error = oss.str();
                            return -1;
                        }
                    }
                }
            }
        }
    }

    // 3. Host affinity check
    if ( !role->check_host_affinity(my_hid) )
    {
        ostringstream oss;
        oss << "VM " << vmid << " is on host " << my_hid
            << " but role " << role_name << " has HOST_AFFINED/HOST_ANTI_AFFINED "
            << "rules that are violated by this host";

        error = oss.str();
        return -1;
    }

    return 0;
}


/* -------------------------------------------------------------------------- */
/* Native serialized placement admission                                      */
/* -------------------------------------------------------------------------- */

namespace
{
// A proposed target is not a settled placement. In particular, cold migration
// may close its source history before a failure can restore that source.
// Therefore history openness alone is insufficient: all nonstable ACTIVE
// states remain unresolved. Genuine unplaced peers do not block initial boot.
int settled_group_host(const VirtualMachine& vm, int& hid, bool allow_fenced_source = false)
{
    hid = -1;
    if (vm.capacity_admission_pending() || vm.driver_request_pending() || vm.cleanup_pending() ||
        vm.is_previous_history_open() || vm.get_lcm_state() == VirtualMachine::CHECKED_MIGRATE_PENDING)
    {
        return VMGroup::PLACEMENT_BUSY;
    }

    switch (vm.get_state())
    {
        case VirtualMachine::ACTIVE:
            if (allow_fenced_source && vm.get_lcm_state() == VirtualMachine::UNKNOWN)
            {
                std::string error;
                // A current V3 physical hold proves this exact incarnation
                // cannot execute. Its source commitment is retained by the
                // reserve ledger, but it is not active affinity occupancy.
                // Membership is untouched and every later boot still passes
                // this same serialized native group admission.
                one_drs_fence_proof::Proof proof;
                if (one_drs_fenced_recovery::known_source(vm, hid, error, -1, &proof) ==
                        one_drs_fenced_recovery::KNOWN && hid == vm.get_hid())
                {
                    if (proof.survivor_scope) hid = -1;
                    return 0;
                }
                return VMGroup::PLACEMENT_BUSY;
            }
            if (vm.get_lcm_state() != VirtualMachine::RUNNING)
                return VMGroup::PLACEMENT_BUSY;
            break;
        case VirtualMachine::POWEROFF:
        case VirtualMachine::SUSPENDED:
            if (vm.get_lcm_state() != VirtualMachine::LCM_INIT)
                return VMGroup::PLACEMENT_BUSY;
            break;
        case VirtualMachine::INIT:
        case VirtualMachine::PENDING:
        case VirtualMachine::HOLD:
        case VirtualMachine::STOPPED:
        case VirtualMachine::UNDEPLOYED:
        case VirtualMachine::DONE:
        case VirtualMachine::CLONING:
        case VirtualMachine::CLONING_FAILURE:
            return vm.is_history_open() ? VMGroup::PLACEMENT_BUSY : 0;
        default:
            return VMGroup::PLACEMENT_INVALID;
    }

    if (!vm.hasHistory() || vm.get_hid() < 0)
        return VMGroup::PLACEMENT_INVALID;
    hid = vm.get_hid();
    return 0;
}
}

int VMGroup::placement_host(const VirtualMachine& vm, int& hid, string& error)
{
    const int rc = settled_group_host(vm, hid);
    if (rc != 0)
        error = "Native VMGroup membership requires a settled or unplaced VM";
    return rc;
}

int VMGroup::peer_placements(int excluding_vmid, map<int, int>& placements,
                              string& error, bool allow_fenced_source)
{
    auto vmpool = Nebula::instance().get_vmpool();
    set<int> seen;
    placements.clear();
    for (auto role : _roles)
    {
        if (role->id() < 0 || role->id() >= VMGroupRoles::MAX_ROLES)
        {
            error = "Native VMGroup has an invalid role identity";
            return PLACEMENT_INVALID;
        }
        for (int vmid : role->get_vms())
        {
            if (vmid < 0 || !seen.insert(vmid).second)
            {
                error = "Native VMGroup membership is inconsistent";
                return PLACEMENT_INVALID;
            }
            if (vmid == excluding_vmid) continue;
            // Never acquire another VM's mutable object lock under this group.
            auto vm = vmpool->get_ro(vmid);
            if (!vm)
            {
                error = "Native VMGroup member " + to_string(vmid) + " is unavailable";
                return PLACEMENT_UNAVAILABLE;
            }
            auto membership = vm->get_template_attribute("VMGROUP");
            int gid = -1;
            if (!membership || membership->vector_value("VMGROUP_ID", gid) != 0 ||
                gid != get_oid() || membership->vector_value("ROLE") != role->name())
            {
                error = "Native VMGroup member " + to_string(vmid) + " has inconsistent membership";
                return PLACEMENT_INVALID;
            }
            int hid = -1;
            const int rc = settled_group_host(*vm, hid, allow_fenced_source);
            if (rc != 0)
            {
                error = "Native VMGroup member " + to_string(vmid) +
                    (rc == PLACEMENT_BUSY ? " has an unresolved placement transition" :
                                           " has no trustworthy settled placement");
                return rc;
            }
            placements[vmid] = hid;
        }
    }
    // A membership removal can persist its group row and then fail the VM
    // row. Detect that inverse inconsistency before admitting another member.
    // PoolSQL::search is complete (no LIMIT); inspect current TEMPLATE only,
    // since archived VM_INFO may contain earlier membership. Numeric values
    // can use CDATA, so the SQL prefilter deliberately does not parse the ID.
    vector<int> candidates;
    if (vmpool->search(candidates, "state <> 6 AND body LIKE '%<VMGROUP>%'") != 0)
    {
        error = "Cannot read complete native VMGroup reverse membership";
        return PLACEMENT_UNAVAILABLE;
    }
    for (int vmid : candidates)
    {
        if (vmid == excluding_vmid) continue;
        auto vm = vmpool->get_ro(vmid);
        if (!vm)
        {
            error = "Native VMGroup reverse member is unavailable";
            return PLACEMENT_UNAVAILABLE;
        }
        auto membership = vm->get_template_attribute("VMGROUP");
        if (!membership) continue;
        int gid = -1;
        if (membership->vector_value("VMGROUP_ID", gid) != 0 || gid < 0)
        {
            error = "Native VMGroup reverse membership identity is malformed";
            return PLACEMENT_INVALID;
        }
        if (gid != get_oid()) continue;
        auto role = _roles.get(membership->vector_value("ROLE"));
        if (!role || seen.count(vmid) == 0 || role->get_vms().count(vmid) == 0)
        {
            error = "Native VMGroup reverse member " + to_string(vmid) + " is not in its canonical role";
            return PLACEMENT_INVALID;
        }
    }
    error.clear();
    return 0;
}

int VMGroup::check_membership_change(int excluding_vmid, string& error)
{
    map<int, int> placements;
    return peer_placements(excluding_vmid, placements, error);
}

string VMGroup::placement_sha256() const
{
    string xml;
    to_xml(xml);
    return one_util::sha256_digest(xml);
}

int VMGroup::check_placement(int vmid, int hid, const string& role_name,
                              string& error, int max_group_migrations,
                              bool require_member, const map<int, int>* prior_targets,
                              vector<PlacementViolation>* placement_findings)
{
    if (placement_findings) placement_findings->clear();
    auto role = _roles.get(role_name);
    if (vmid < 0 || hid < 0 || !role || max_group_migrations < -1 ||
        (require_member && role->get_vms().count(vmid) == 0))
    {
        error = "Native VMGroup placement identity is invalid or no longer a member";
        return PLACEMENT_INVALID;
    }
    for (auto item : _roles)
    {
        if (item->name() != role_name && item->get_vms().count(vmid) != 0)
        {
            error = "Native VMGroup VM belongs to a different role";
            return PLACEMENT_INVALID;
        }
        if (item->id() < 0 || item->id() >= VMGroupRoles::MAX_ROLES)
        {
            error = "Native VMGroup has an invalid role identity";
            return PLACEMENT_INVALID;
        }
    }
    if (check_consistency(error) != 0) return PLACEMENT_INVALID;
    if (!role->check_host_affinity(hid))
    {
        error = "Target violates native VMGroup HOST_AFFINED/HOST_ANTI_AFFINED rules";
        if (!placement_findings) return PLACEMENT_INVALID;
        placement_findings->push_back({vmid, -1, "HOST_AFFINITY"});
    }

    VMGroupRule::rule_set affined, anti, reduced;
    if (get_rules(VMGroupPolicy::AFFINED, affined, error) != 0 ||
        get_rules(VMGroupPolicy::ANTI_AFFINED, anti, error) != 0)
        return PLACEMENT_INVALID;
    VMGroupRule::reduce(affined, reduced);

    const int my_role_id = role->id();
    bool anti_affined_member = role->policy() == VMGroupPolicy::ANTI_AFFINED;
    for (const auto& rule : anti)
    {
        const auto& roles = rule.get_roles();
        if (!roles.test(my_role_id)) continue;
        for (int id = 0; id < VMGroupRoles::MAX_ROLES; ++id)
        {
            auto other = _roles.get(id);
            if (id != my_role_id && roles.test(id) && other && other->size_vms() > 0)
                anti_affined_member = true;
        }
    }
    if (max_group_migrations == 0 && anti_affined_member)
    {
        error = "Native MAX_GROUP_MIGRATIONS=0 freezes anti-affined replica migration";
        return PLACEMENT_INVALID;
    }

    map<int, int> placements;
    const int rc = peer_placements(vmid, placements, error, true);
    if (rc != 0) return rc;

    // Prefix substitutions follow validated native action order, only after
    // complete canonical settled/reverse consistency. API/LCM pass no overrides.
    if (prior_targets)
    {
        for (const auto& target : *prior_targets)
        {
            auto found = placements.find(target.first);
            if (target.first == vmid || target.second < 0 || found == placements.end())
            {
                error = "Native VMGroup plan prefix contains an unknown or repeated member";
                return PLACEMENT_INVALID;
            }
            found->second = target.second;
        }
    }

    // Reuse the original VMGroup serialization and peer snapshot for
    // domain anti-affinity, including checked plan prefix substitutions.
    // Read current target cluster policy; do not treat ordinary host-level
    // anti-affinity or a requested host-level waiver as a domain waiver.
    bool spread=false, require_labels=false;
    std::unique_ptr<Host> target_host;
    if (anti_affined_member)
    {
        auto& nd=Nebula::instance();
        target_host=nd.get_hpool()->get_ro(hid);
        auto cluster=target_host ? nd.get_clpool()->get_ro(target_host->get_cluster_id()) : nullptr;
        if (!cluster || !one_drs_failure_domain::policy(*cluster,spread,require_labels))
        {
            error="Native failure-domain placement policy unavailable or ambiguous";
            return PLACEMENT_UNAVAILABLE;
        }
        if (spread)
        {
            std::string domain;
            bool explicit_label=false;
            if (!one_drs_failure_domain::read(*target_host,domain,explicit_label) ||
                (require_labels && !explicit_label))
            {
                error="Native failure-domain destination label unavailable or ambiguous";
                return PLACEMENT_INVALID;
            }
        }
    }

    const auto compatible = [&](VMGroupRole* peer_role, VMGroupPolicy policy, const string& code)
    {
        for (int peer : peer_role->get_vms())
        {
            if (peer == vmid) continue;
            const auto found = placements.find(peer);
            if (found == placements.end())
            {
                error = "Native VMGroup peer placement snapshot is incomplete";
                return false;
            }
            if (found->second < 0) continue;
            if (spread && policy == VMGroupPolicy::ANTI_AFFINED)
            {
                auto peer_host=Nebula::instance().get_hpool()->get_ro(found->second);
                if (!peer_host || !one_drs_failure_domain::separate(*target_host,*peer_host,require_labels))
                {
                    error="Native failure-domain anti-affinity is violated or unavailable against VM "+to_string(peer);
                    return false;
                }
            }
            if ((policy == VMGroupPolicy::AFFINED && found->second != hid) ||
                (policy == VMGroupPolicy::ANTI_AFFINED && found->second == hid))
            {
                error = "Target violates native VMGroup role placement against VM " + to_string(peer);
                if (!placement_findings) return false;
                placement_findings->push_back({vmid, peer, code});
            }
        }
        return true;
    };
    if (!compatible(role, role->policy(), role->policy() == VMGroupPolicy::AFFINED ?
                    "ROLE_AFFINITY" : "ROLE_ANTI_AFFINITY")) return PLACEMENT_INVALID;
    for (const auto* rules : {&reduced, &anti})
    {
        for (const auto& rule : *rules)
        {
            const auto& roles = rule.get_roles();
            if (!roles.test(my_role_id)) continue;
            for (int id = 0; id < VMGroupRoles::MAX_ROLES; ++id)
            {
                if (id == my_role_id || !roles.test(id)) continue;
                auto other = _roles.get(id);
                if (!other || !compatible(other, rule.get_policy(), rule.get_policy() == VMGroupPolicy::AFFINED ?
                                          "GROUP_AFFINITY" : "GROUP_ANTI_AFFINITY")) return PLACEMENT_INVALID;
            }
        }
    }
    error.clear();
    return 0;
}

int VMGroup::observe_placement(map<int, int>& placements,
                                vector<PlacementViolation>& violations,
                                string& error,
                                const map<int, const VirtualMachine*>& snapshot,
                                const map<int, string>* host_domains)
{
    violations.clear();
    placements.clear();
    if (check_consistency(error) != 0) return PLACEMENT_INVALID;
    std::set<int> seen;
    for (auto role : _roles)
    {
        if (role->id() < 0 || role->id() >= VMGroupRoles::MAX_ROLES)
            return PLACEMENT_INVALID;
        for (int vid : role->get_vms())
        {
            if (vid < 0 || !seen.insert(vid).second) return PLACEMENT_INVALID;
            const auto entry = snapshot.find(vid);
            if (entry == snapshot.end() || !entry->second) return PLACEMENT_UNAVAILABLE;
            const auto& vm = *entry->second;
            const auto membership = vm.get_template_attribute("VMGROUP");
            int gid = -1;
            if (!membership || membership->vector_value("VMGROUP_ID", gid) != 0 ||
                gid != get_oid() || membership->vector_value("ROLE") != role->name())
                return PLACEMENT_INVALID;
            int hid = -1;
            // Observe the same physically excluded occupancy as admission.
            // This remains read-only; policy/membership edits still use the
            // stricter settled-only classifier above.
            const int rc = settled_group_host(vm, hid, true);
            if (rc != 0) return rc;
            placements.emplace(vid, hid);
        }
    }
    // The native observer passes one complete, material-token-bound reverse
    // inventory, avoiding a full global SQL rescan for every reported group.
    for (const auto& entry : snapshot)
    {
        const auto membership = entry.second->get_template_attribute("VMGROUP");
        if (!membership) continue;
        int gid = -1;
        if (membership->vector_value("VMGROUP_ID", gid) != 0 || gid < 0)
            return PLACEMENT_INVALID;
        if (gid != get_oid()) continue;
        const auto role = _roles.get(membership->vector_value("ROLE"));
        if (!role || !seen.count(entry.first) || !role->get_vms().count(entry.first))
            return PLACEMENT_INVALID;
    }
    VMGroupRule::rule_set affined, anti, reduced;
    if (get_rules(VMGroupPolicy::AFFINED, affined, error) != 0 ||
        get_rules(VMGroupPolicy::ANTI_AFFINED, anti, error) != 0)
        return PLACEMENT_INVALID;
    VMGroupRule::reduce(affined, reduced);

    // One concrete peer per violated relation bounds the response while still
    // identifying every violating member. All membership remains in the digest.
    map<pair<int, string>, int> findings;
    const auto compare = [&](int a, int b, VMGroupPolicy policy, const string& code)
    {
        if (a == b || policy == VMGroupPolicy::NONE) return;
        const int ha = placements.at(a), hb = placements.at(b);
        if (ha < 0 || hb < 0) return;
        if ((policy == VMGroupPolicy::AFFINED && ha != hb) ||
            (policy == VMGroupPolicy::ANTI_AFFINED && ha == hb))
        {
            findings.emplace(make_pair(a, code), b);
            findings.emplace(make_pair(b, code), a);
        }
        if (policy == VMGroupPolicy::ANTI_AFFINED && host_domains &&
            host_domains->count(ha) && host_domains->count(hb) &&
            host_domains->at(ha) == host_domains->at(hb))
        {
            findings.emplace(make_pair(a, "FAILURE_DOMAIN_ANTI_AFFINITY"), b);
            findings.emplace(make_pair(b, "FAILURE_DOMAIN_ANTI_AFFINITY"), a);
        }
    };
    for (auto role : _roles)
    {
        const auto policy = role->policy();
        for (int vid : role->get_vms())
        {
            const int hid = placements.at(vid);
            if (hid >= 0 && !role->check_host_affinity(hid))
                findings.emplace(make_pair(vid, "HOST_AFFINITY"), -1);
            for (int peer : role->get_vms())
                if (vid < peer) compare(vid, peer, policy,
                    policy == VMGroupPolicy::AFFINED ? "ROLE_AFFINITY" : "ROLE_ANTI_AFFINITY");
        }
    }
    for (const auto* rules : {&reduced, &anti})
    {
        for (const auto& rule : *rules)
        {
            const auto& ids = rule.get_roles();
            for (int a = 0; a < VMGroupRoles::MAX_ROLES; ++a)
            {
                if (!ids.test(a)) continue;
                auto left = _roles.get(a);
                if (!left) return PLACEMENT_INVALID;
                for (int b = a + 1; b < VMGroupRoles::MAX_ROLES; ++b)
                {
                    if (!ids.test(b)) continue;
                    auto right = _roles.get(b);
                    if (!right) return PLACEMENT_INVALID;
                    for (int va : left->get_vms())
                        for (int vb : right->get_vms())
                            compare(va, vb, rule.get_policy(),
                                rule.get_policy() == VMGroupPolicy::AFFINED ?
                                "GROUP_AFFINITY" : "GROUP_ANTI_AFFINITY");
                }
            }
        }
    }
    for (const auto& item : findings)
        violations.push_back({item.first.first, item.second, item.first.second});
    error.clear();
    return 0;
}
