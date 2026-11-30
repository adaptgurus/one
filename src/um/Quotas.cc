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

#include "Quotas.h"
#include "Nebula.h"
#include "ImagePool.h"
#include "ObjectXML.h"
#include "LogDB.h"
#include "OneDB.h"

using namespace std;


int Quotas::set(Template *tmpl, string& error)
{
    vector<VectorAttribute *> vquotas;

    if ( tmpl->get(datastore_quota.get_quota_name(), vquotas) > 0 )
    {
        if ( datastore_quota.set(&vquotas, error) != 0 )
        {
            return -1;
        }

        vquotas.clear();
    }

    if ( tmpl->get(network_quota.get_quota_name(), vquotas) > 0 )
    {
        if ( network_quota.set(&vquotas, error) != 0 )
        {
            return -1;
        }

        vquotas.clear();
    }

    if ( tmpl->get(image_quota.get_quota_name(), vquotas) > 0 )
    {
        if ( image_quota.set(&vquotas, error) != 0 )
        {
            return -1;
        }

        vquotas.clear();
    }

    if ( tmpl->get(vm_quota.get_quota_name(), vquotas) > 0 )
    {
        if ( vm_quota.set(&vquotas, error) != 0 )
        {
            return -1;
        }

        vquotas.clear();
    }

    return 0;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

string& Quotas::to_xml(string& xml) const
{
    ostringstream oss;

    string ds_quota_xml;
    string net_quota_xml;
    string vm_quota_xml;
    string image_quota_xml;

    oss << datastore_quota.to_xml(ds_quota_xml)
        << network_quota.to_xml(net_quota_xml)
        << vm_quota.to_xml(vm_quota_xml)
        << image_quota.to_xml(image_quota_xml);

    xml = oss.str();

    return xml;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

int Quotas::from_xml(ObjectXML * object_xml)
{
    vector<xmlNodePtr> content;
    int                rc = 0;

    object_xml->get_nodes(ds_xpath, content);

    if (!content.empty())
    {
        rc += datastore_quota.from_xml_node(content[0]);
    }

    object_xml->free_nodes(content);

    object_xml->get_nodes(net_xpath, content);

    if (!content.empty())
    {
        rc += network_quota.from_xml_node(content[0]);
    }

    object_xml->free_nodes(content);

    object_xml->get_nodes(vm_xpath, content);

    if (!content.empty())
    {
        rc += vm_quota.from_xml_node(content[0]);
    }

    object_xml->free_nodes(content);

    object_xml->get_nodes(img_xpath, content);

    if (!content.empty())
    {
        rc += image_quota.from_xml_node(content[0]);
    }

    object_xml->free_nodes(content);

    return rc;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

void Quotas::vm_add(int uid, int gid, Template * tmpl)
{
    Nebula&     nd    = Nebula::instance();
    UserPool *  upool = nd.get_upool();
    GroupPool * gpool = nd.get_gpool();

    if ( uid != UserPool::ONEADMIN_ID )
    {
        if ( auto user = upool->get(uid) )
        {
            user->quota.vm_add(tmpl);

            upool->update_quotas(user.get());
        }
    }

    if ( gid != GroupPool::ONEADMIN_ID )
    {
        if ( auto group = gpool->get(gid) )
        {
            group->quota.vm_add(tmpl);

            gpool->update_quotas(group.get());
        }
    }
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

void Quotas::quota_del(QuotaType type, Template *tmpl)
{
    switch (type)
    {
        case DATASTORE:
            datastore_quota.del(tmpl);
            break;

        case NETWORK:
            network_quota.del(tmpl);
            break;

        case IMAGE:
            image_quota.del(tmpl);
            break;

        case VM:
            vm_quota.del(tmpl);
            break;

        case VIRTUALMACHINE:
            network_quota.del(tmpl);
            vm_quota.del(tmpl);
            image_quota.del(tmpl);
            break;

        case VIRTUALROUTER:
            QuotaNetworkVirtualRouter vr_net_quota(&network_quota);
            vr_net_quota.del(tmpl);
            break;
    }
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

bool Quotas::quota_check(QuotaType  type,
                         Template    *tmpl,
                         Quotas      &default_quotas,
                         string      &error_str)
{
    switch (type)
    {
        case DATASTORE:
            return datastore_quota.check(tmpl, default_quotas, error_str);

        case NETWORK:
            return network_quota.check(tmpl, default_quotas, error_str);

        case IMAGE:
            return image_quota.check(tmpl, default_quotas, error_str);

        case VM:
            return vm_quota.check(tmpl, default_quotas, error_str);
        case VIRTUALMACHINE:
            if ( network_quota.check(tmpl, default_quotas, error_str) == false )
            {
                return false;
            }

            if ( vm_quota.check(tmpl, default_quotas, error_str) == false )
            {
                network_quota.del(tmpl);
                return false;
            }

            if ( image_quota.check(tmpl, default_quotas, error_str) == false )
            {
                network_quota.del(tmpl);
                vm_quota.del(tmpl);
                return false;
            }

            return true;

        case VIRTUALROUTER:
            QuotaNetworkVirtualRouter vr_net_quota(&network_quota);
            return vr_net_quota.check(tmpl, default_quotas, error_str);
    }

    return false;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

bool Quotas::quota_update(QuotaType  type,
                          Template    *tmpl,
                          Quotas      &default_quotas,
                          string      &error_str)
{
    switch (type)
    {
        // This is an internal check, should never get in here.
        case DATASTORE:
        case NETWORK:
        case IMAGE:
        case VIRTUALMACHINE:
        case VIRTUALROUTER:
            error_str = "Cannot update quota. Not implemented";
            return false;

        case VM:
            return vm_quota.update(tmpl, default_quotas, error_str);
    }

    return false;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

bool Quotas::release_running(Template* tmpl)
{
    return vm_quota.release_running(tmpl);
}

bool Quotas::release_running_once(int uid, int gid, Template* tmpl,
                                  const std::string& identity)
{
    auto& nd = Nebula::instance();
    if (uid < 0 || gid < 0) return false;
    if (uid != UserPool::ONEADMIN_ID)
    {
        auto pool = nd.get_upool();
        auto user = pool->get(uid);
        if (!user || !user->quota.durable_row()) return false;
        if (!user->quota.has_running_release(identity) &&
            (!user->quota.stage_running_release(identity, tmpl) ||
             pool->update_quotas(user.get()) != 0)) return false;
    }
    if (gid != GroupPool::ONEADMIN_ID)
    {
        auto pool = nd.get_gpool();
        auto group = pool->get(gid);
        if (!group || !group->quota.durable_row()) return false;
        if (!group->quota.has_running_release(identity) &&
            (!group->quota.stage_running_release(identity, tmpl) ||
             pool->update_quotas(group.get()) != 0)) return false;
    }
    return true;
}

namespace
{
// An owner may have been deleted after an earlier successful receipt removal.
// A null Pool::get alone cannot distinguish deletion from corrupt quota XML
// or a database error. Both canonical rows must be positively absent. Only
// the already reconciled original closure may use this terminal exception.
bool retired_owner_absent(bool user, int id)
{
    auto db = Nebula::instance().get_logdb();
    if (!db || id < 0) return false;
    const char* owners = user ? one_db::user_table : one_db::group_table;
    const char* quotas = user ? one_db::user_quotas_db_table : one_db::group_quotas_db_table;
    const char* column = user ? one_db::user_quotas_db_oid_column : one_db::group_quotas_db_oid_column;
    std::ostringstream sql;
    sql << "SELECT (SELECT COUNT(*) FROM " << owners << " WHERE oid=" << id
        << ") + (SELECT COUNT(*) FROM " << quotas << " WHERE " << column << '=' << id << ')';
    int count = -1;
    single_cb<int> cb;
    cb.set_callback(&count);
    const int rc = db->get_local_db()->exec_rd(sql, &cb);
    const bool observed = cb.get_affected_rows() == 1;
    cb.unset_callback();
    return rc == 0 && observed && count == 0;
}
}

bool Quotas::retire_running_release(int uid, int gid, const std::string& identity)
{
    auto& nd = Nebula::instance();
    if (uid < 0 || gid < 0) return false;
    if (uid != UserPool::ONEADMIN_ID)
    {
        auto pool = nd.get_upool();
        auto user = pool->get(uid);
        if (!user)
        {
            if (!retired_owner_absent(true, uid)) return false;
        }
        else if (!user->quota.durable_row() || (user->quota.forget_running_release(identity) &&
                 pool->update_quotas(user.get()) != 0)) return false;
    }
    if (gid != GroupPool::ONEADMIN_ID)
    {
        auto pool = nd.get_gpool();
        auto group = pool->get(gid);
        if (!group)
        {
            if (!retired_owner_absent(false, gid)) return false;
        }
        else if (!group->quota.durable_row() || (group->quota.forget_running_release(identity) &&
                 pool->update_quotas(group.get()) != 0)) return false;
    }
    return true;
}

void Quotas::quota_del(QuotaType type, int uid, int gid, Template * tmpl)
{
    Nebula&     nd    = Nebula::instance();
    UserPool *  upool = nd.get_upool();
    GroupPool * gpool = nd.get_gpool();

    if ( uid != UserPool::ONEADMIN_ID )
    {
        if ( auto user = upool->get(uid) )
        {
            user->quota.quota_del(type, tmpl);

            upool->update_quotas(user.get());
        }
    }

    if ( gid != GroupPool::ONEADMIN_ID )
    {
        if ( auto group = gpool->get(gid) )
        {
            group->quota.quota_del(type, tmpl);

            gpool->update_quotas(group.get());
        }
    }
}

bool Quotas::quota_check(QuotaType type, int uid, int gid, Template * tmpl,
                         string& error)
{
    Nebula&     nd    = Nebula::instance();
    UserPool *  upool = nd.get_upool();
    GroupPool * gpool = nd.get_gpool();

    bool user_quota_updated = false;

    if ( uid != UserPool::ONEADMIN_ID )
    {
        if ( auto user = upool->get(uid) )
        {
            DefaultQuotas defaultq = nd.get_default_user_quota();

            if ( user->quota.quota_check(type, tmpl, defaultq, error) )
            {
                if (upool->update_quotas(user.get()) != 0)
                {
                    error = "User quota persistence is unresolved";
                    return false;
                }
                user_quota_updated = true;
            }
            else
            {
                ostringstream oss;

                oss << "User [" << uid << "] " << error;

                error = oss.str();

                return false;
            }
        }
    }

    if ( gid != GroupPool::ONEADMIN_ID )
    {
        bool group_quota_exceeded = false;

        if ( auto group = gpool->get(gid) )
        {
            DefaultQuotas defaultq = nd.get_default_group_quota();

            if ( group->quota.quota_check(type, tmpl, defaultq, error) )
            {
                if (gpool->update_quotas(group.get()) != 0)
                {
                    // An uncertain write can still be committed by Raft.
                    // Do not authorize work or blindly reverse that write.
                    error = "Group quota persistence is unresolved";
                    return false;
                }
            }
            else
            {
                ostringstream oss;

                oss << "Group [" << gid << "] " << error;

                error = oss.str();
                group_quota_exceeded = true;
            }
        }

        if ( group_quota_exceeded )
        {
            if ( user_quota_updated )
            {
                if ( auto user = upool->get(uid) )
                {
                    user->quota.quota_del(type, tmpl);

                    upool->update_quotas(user.get());
                }
            }

            return false;
        }
    }

    return true;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

void Quotas::ds_del_recreate(int uid, int gid, vector<Template *>& ds_quotas)
{
    Nebula&     nd    = Nebula::instance();
    ImagePool * ipool = nd.get_ipool();

    for (auto tmpl : ds_quotas)
    {
        int        image_id = -1;

        bool vm_owner, img_owner;

        tmpl->get("IMAGE_ID", image_id);
        tmpl->get("VM_QUOTA", vm_owner);
        tmpl->get("IMG_QUOTA", img_owner);

        if ( img_owner )
        {
            if (auto img = ipool->get_ro(image_id))
            {
                int img_uid = img->get_uid();
                int img_gid = img->get_gid();

                img.reset();

                quota_del(DATASTORE, img_uid, img_gid, tmpl);
            }
        }

        if ( vm_owner )
        {
            quota_del(DATASTORE, uid, gid, tmpl);
        }

        delete tmpl;
    }
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */
