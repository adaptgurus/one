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

#include "QuotasSQL.h"
#include "OneDRSAdmission.h"
#include "Nebula.h"

#include "ObjectXML.h"
#include <algorithm>

using namespace std;

namespace
{
constexpr size_t MAX_RUNNING_RELEASES = 4096;
bool release_id(const string& id)
{
    return id.size() == 64 && std::all_of(id.begin(), id.end(), [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}
}

bool QuotasSQL::stage_running_release(const string& id, Template* tmpl)
{
    if (!release_id(id) || previous_body.empty()) return false;
    if (has_running_release(id)) return true;
    if (running_releases.size() >= MAX_RUNNING_RELEASES || !release_running(tmpl)) return false;
    running_releases.insert(id);
    exact_release_write = id;
    return true;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

string& QuotasSQL::to_xml_db(string& xml) const
{
    ostringstream oss;

    oss << "<QUOTAS>"
        << "<ID>" << oid << "</ID>"
        << Quotas::to_xml(xml);
    if (!running_releases.empty())
    {
        oss << "<ONEDRS_RUNNING_RELEASES>";
        for (const auto& id : running_releases) oss << "<ID>" << id << "</ID>";
        oss << "</ONEDRS_RUNNING_RELEASES>";
    }
    oss << "</QUOTAS>";

    xml = oss.str();

    return xml;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

int QuotasSQL::from_xml(const string& xml)
{
    ObjectXML obj_xml(xml);

    int rc = Quotas::from_xml(&obj_xml);

    obj_xml.xpath(oid, "/QUOTAS/ID", -1);
    vector<string> ids;
    obj_xml.xpaths(ids, "/QUOTAS/ONEDRS_RUNNING_RELEASES/ID");
    running_releases.clear();
    const auto receipt_nodes = obj_xml.count_nodes("/QUOTAS/ONEDRS_RUNNING_RELEASES");
    if (ids.size() > MAX_RUNNING_RELEASES || receipt_nodes > 1 ||
        (receipt_nodes == 1 && ids.empty()) ||
        obj_xml.count_nodes("/QUOTAS/ONEDRS_RUNNING_RELEASES/*") != static_cast<int>(ids.size()) ||
        obj_xml.count_nodes("/QUOTAS/ONEDRS_RUNNING_RELEASES/ID/*") != 0) return -1;
    for (const auto& id : ids)
        if (!release_id(id) || !running_releases.insert(id).second) return -1;
    return rc;
}


/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

int QuotasSQL::select(SqlDB * db)
{
    ostringstream   oss;
    int             rc;

    previous_body.clear();
    exact_release_write.clear();
    running_releases.clear();
    set_callback(static_cast<Callbackable::Callback>(&QuotasSQL::select_cb));

    oss << "SELECT body FROM " << table()
        << " WHERE " << table_oid_column() << " = " << oid;

    rc = db->exec_rd(oss, this);

    unset_callback();

    if (rc != 0)
    {
        goto error_id;
    }

    return 0;

error_id:
    oss.str("");
    oss << "Error getting quotas for user/group " << oid;

    NebulaLog::log("ONE", Log::ERROR, oss);
    return -1;
}

/* -------------------------------------------------------------------------- */

int QuotasSQL::select_cb(void *nil, int num, char **values, char **names)
{
    if (num != 1 || !values || !values[0])
    {
        return -1;
    }

    const int expected_oid = oid;
    if (from_xml(values[0]) != 0 || oid != expected_oid) return -1;
    previous_body = values[0];
    return 0;
};

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

int QuotasSQL::insert_replace(SqlDB *db, bool replace, string& error_str)
{
    ostringstream oss;
    string xml_quota;
    to_xml_db(xml_quota);
    if (ObjectXML::validate_xml(xml_quota.c_str()) != 0)
    {
        error_str = "Error transforming the Quotas to XML.";
        return -1;
    }
    char* escaped = db->escape_str(xml_quota);
    if (!escaped) return -1;
    if (replace && !previous_body.empty())
    {
        char* prior = db->escape_str(previous_body);
        if (!prior) { db->free_str(escaped); return -1; }
        // Compare exact bytes, not the database's text collation. An old
        // Raft entry can never overwrite a newer owner row or its receipt.
        oss << "UPDATE " << table() << " SET body = '" << escaped
            << "' WHERE " << table_oid_column() << " = " << oid
            << " AND HEX(body) = HEX('" << prior << "')";
        db->free_str(prior);
    }
    else
    {
        oss << "INSERT INTO " << table() << " (" << table_names() << ") VALUES ("
            << oid << ",'" << escaped << "')";
    }
    db->free_str(escaped);
    // First placement can check a cluster with no cluster-specific quota.
    // A redundant UPDATE would invalidate the scheduler's current proof.
    // Never fold a named release into this path. Even an unchanged ordinary
    // replacement must pass the exact, single-row readback below.
    const bool unchanged = replace && !previous_body.empty() &&
                           exact_release_write.empty() && previous_body == xml_quota;
    if (!unchanged)
    {
        const int write_rc = exact_release_write.empty() ? db->exec_wr(oss) :
            (replace && !previous_body.empty() ?
                one_drs_admission::write_poweroff_quota(db, oss, table(), oid,
                    previous_body, xml_quota, exact_release_write) : -1);
        if (write_rc != 0) return -1;
    }
    // UPDATE can match no rows and still report SQL success. Verify the
    // committed complete XML before acknowledging this owner's mutation.
    ostringstream read;
    string actual;
    single_cb<string> cb;
    cb.set_callback(&actual);
    read << "SELECT body FROM " << table() << " WHERE " << table_oid_column() << " = " << oid;
    const int rc = db->exec_rd(read, &cb);
    const bool one_row = cb.get_affected_rows() == 1;
    cb.unset_callback();
    if (rc != 0 || !one_row || actual != xml_quota)
    {
        error_str = "Quota row persistence is unresolved; reload the original owner";
        return -1;
    }
    previous_body = actual;
    exact_release_write.clear();
    return 0;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

int QuotasSQL::drop(SqlDB *db)
{
    ostringstream oss;
    int rc;

    oss << "DELETE FROM " << table()
        << " WHERE " << table_oid_column() << " = " << oid;

    rc = db->exec_wr(oss);

    return rc;
}
