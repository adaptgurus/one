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

#include "VMGroupPool.h"
#include "VirtualMachine.h"
#include "AuthRequest.h"
#include "Nebula.h"
#include "ClusterPool.h"
#include "OneDRSMove.h"

using namespace std;

int VMGroupPool::allocate(int uid, int gid, const string& uname,
                          const string& gname, int umask, unique_ptr<Template> vmgroup_template,
                          int * oid, string& error_str)
{
    VMGroup vmgrp {uid, gid, uname, gname, umask, move(vmgroup_template)};

    string name;
    vmgrp.get_template_attribute("NAME", name);

    *oid = -1;

    if ( !PoolObjectSQL::name_is_valid(name, error_str) )
    {
        return *oid;
    }

    const auto db_oid = exist(name, uid);

    if( db_oid != -1 )
    {
        ostringstream os;

        os << "NAME is already taken by VMGroup " << db_oid << ".";
        error_str = os.str();

        return *oid;
    }

    *oid = PoolSQL::allocate(vmgrp, error_str);

    return *oid;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

std::unique_ptr<VMGroup> VMGroupPool::get_from_attribute(
        const VectorAttribute *va, int _uid)
{
    std::unique_ptr<VMGroup> vmgroup;

    const string& vmg_name = va->vector_value("VMGROUP_NAME");
    int vmg_id;

    if ( !vmg_name.empty() )
    {
        int vmg_uid;

        if ( va->vector_value("VMGROUP_UID", vmg_uid) == -1 )
        {
            vmg_uid = _uid;
        }

        vmgroup = get(vmg_name, vmg_uid);
    }
    else if ( va->vector_value("VMGROUP_ID", vmg_id) == 0 )
    {
        vmgroup = get(vmg_id);
    }

    return vmgroup;
}

/* -------------------------------------------------------------------------- */

int VMGroupPool::vmgroup_attribute(VectorAttribute * va, int uid, int vid,
                                   string& error)
{
    string vmg_role = va->vector_value("ROLE");

    if ( vmg_role.empty() )
    {
        error = "Missing role name in VM Group definition";
        return -1;
    }

    auto vmgroup = get_from_attribute(va, uid);

    if ( vmgroup == nullptr )
    {
        error = "Cannot find VM Group to associate the VM";
        return -1;
    }

    // Allocation and dynamic registration share the native group lock with
    // placement admission. Do not change membership around an unresolved peer.
    int rc = vmgroup->check_membership_change(vid, error);
    if (rc != 0) return rc;

    va->replace("VMGROUP_ID", vmgroup->get_oid());

    rc = vmgroup->add_vm(vmg_role, vid);

    if ( rc != 0 )
    {
        error = "Role does not exist in VM Group";
    }
    else if (update(vmgroup.get()) != 0)
    {
        error = "Cannot persist native VMGroup membership";
        return VMGroup::PLACEMENT_UNAVAILABLE;
    }

    return rc;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

void VMGroupPool::del_vm(const VectorAttribute * va, int vid)
{
    int vmg_id;

    if ( va->vector_value("VMGROUP_ID", vmg_id) == -1 )
    {
        return;
    }

    const string& vmg_role = va->vector_value("ROLE");

    if ( vmg_role.empty() )
    {
        return;
    }

    if ( auto vmgroup = get(vmg_id) )
    {
        vmgroup->del_vm(vmg_role, vid);

        update(vmgroup.get());
    }
}


/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

void VMGroupPool::authorize(const VectorAttribute * va, int uid, AuthRequest* ar)
{
    if ( auto vmgroup = get_from_attribute(va, uid) )
    {
        PoolObjectAuth perm;

        vmgroup->get_permissions(perm);

        ar->add_auth(AuthRequest::USE, perm);
    }
}


int VMGroupPool::placement_guard(VirtualMachine& vm, int target_hid, bool enforce,
                                  unique_ptr<VMGroup>& held_group, string& error,
                                  int max_group_migrations,const string& explicit_move_nonce)
{
    if (held_group)
    {
        error = "Native VMGroup placement guard is already held";
        return VMGroup::PLACEMENT_INVALID;
    }
    auto membership = vm.get_template_attribute("VMGROUP");
    if (!membership)
    {
        error.clear();
        return 0;
    }
    int gid = -1;
    if (membership->vector_value("VMGROUP_ID", gid) != 0 || gid < 0)
    {
        error = enforce ? "Native VMGroup identity is invalid" : "";
        return enforce ? VMGroup::PLACEMENT_INVALID : 0;
    }
    held_group = get(gid);
    if (!held_group)
    {
        error = enforce ? "Native VMGroup is unavailable" : "";
        return enforce ? VMGroup::PLACEMENT_UNAVAILABLE : 0;
    }
    // Manual force is still an explicit native bypass, but it serializes with
    // enforced placement and publishes its history under the same group lock.
    if (!enforce)
    {
        error.clear();
        return 0;
    }
    std::set<std::string> waived;
    if(!one_drs_move::placement_waivers(vm,target_hid,*held_group,explicit_move_nonce,waived,error))
        return VMGroup::PLACEMENT_INVALID;
    if(waived.empty())return held_group->check_placement(vm.get_oid(), target_hid,
        membership->vector_value("ROLE"), error, max_group_migrations);
    std::vector<VMGroup::PlacementViolation> findings;
    const int rc=held_group->check_placement(vm.get_oid(),target_hid,membership->vector_value("ROLE"),
                                            error,max_group_migrations,true,nullptr,&findings);
    if(rc!=0)return rc; // Identity, busy and disruption limits are never waived.
    std::set<std::string> actual;
    for(const auto& finding:findings)
        actual.insert(one_drs_move::violation_id(*held_group,vm.get_oid(),target_hid,
                                                finding.code,finding.peer_vm_id));
    if(actual!=waived)
    {error="Native placement findings differ from the exact original waiver set";return VMGroup::PLACEMENT_INVALID;}
    return 0;
}

int VMGroupPool::migration_limit(int cluster_id, int& limit, string& error)
{
    limit = -1;
    auto cluster = Nebula::instance().get_clpool()->get_ro(cluster_id);
    if (!cluster)
    {
        error = "Native OneDRS migration policy is unavailable";
        return VMGroup::PLACEMENT_UNAVAILABLE;
    }
    auto policy = cluster->get_template_attribute("ONE_DRS");
    if (policy && !policy->vector_value("MAX_GROUP_MIGRATIONS").empty() &&
        (policy->vector_value("MAX_GROUP_MIGRATIONS", limit) != 0 || limit < -1))
    {
        error = "Native MAX_GROUP_MIGRATIONS is invalid";
        return VMGroup::PLACEMENT_INVALID;
    }
    return 0;
}

int VMGroupPool::drop(PoolObjectSQL* object, string& error)
{
    auto group = static_cast<VMGroup*>(object);
    const int rc = group->check_membership_change(-1, error);
    if (rc != 0) return rc;
    if (group->roles().vm_size() != 0)
    {
        error = "Remove native VMGroup memberships before deleting the group";
        return VMGroup::PLACEMENT_INVALID;
    }
    return PoolSQL::drop(object, error);
}
