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
/* ------------------------------------------------------------------------ */

#include "OneDRSAdmission.h"
#include "Cluster.h"
#include "OneDRSAutomation.h"
#include "OneDRSAutomationPolicy.h"
#include "OneDRSBenefitPolicy.h"
#include "OneDRSProduction.h"
#include "GroupPool.h"
#include "Nebula.h"
#include "OneDB.h"
#include "DatastorePool.h"
#include "PlanPool.h"
#include "HostPool.h"
#include "VirtualMachinePool.h"
#include "OneDRSEligibility.h"
#include "VMGroupPool.h"

#include <sstream>

using namespace std;

/* ************************************************************************** */
/* Cluster :: Constructor/Destructor                                          */
/* ************************************************************************** */

Cluster::Cluster(
        int id,
        const string& name,
        std::unique_ptr<ClusterTemplate>  cl_template,
        const VectorAttribute& vnc_conf):
    PoolObjectSQL(id, CLUSTER, name, -1, -1, "", "", one_db::cluster_table),
    hosts("HOSTS"),
    datastores("DATASTORES"),
    vnets("VNETS"),
    vnc_bitmap(vnc_conf, id, one_db::cluster_bitmap_table)
{
    if (cl_template)
    {
        obj_template = std::move(cl_template);
    }
    else
    {
        obj_template = make_unique<ClusterTemplate>();
    }

    add_template_attribute("RESERVED_CPU", "");
    add_template_attribute("RESERVED_MEM", "");
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

int Cluster::check_drop(string& error_msg)
{
    ostringstream oss;

    if ( hosts.size() > 0 )
    {
        oss << "Cluster " << oid << " is not empty, it contains "
            << hosts.size() << " hosts.";

        goto error_common;
    }

    if ( datastores.size() > 0 )
    {
        oss << "Cluster " << oid << " is not empty, it contains "
            << datastores.size() << " datastores.";

        goto error_common;
    }

    if ( vnets.size() > 0 )
    {
        oss << "Cluster " << oid << " is not empty, it contains "
            << vnets.size() << " vnets.";

        goto error_common;
    }

    return 0;

error_common:
    error_msg = oss.str();

    return -1;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

int Cluster::get_default_system_ds(const set<int>& ds_set)
{
    Nebula& nd = Nebula::instance();

    DatastorePool*  dspool = nd.get_dspool();

    for (auto dsid : ds_set)
    {
        if ( auto ds = dspool->get_ro(dsid) )
        {
            if (ds->get_type() == Datastore::SYSTEM_DS)
            {
                return dsid;
            }
        }
    }

    return -1;
}

/* ************************************************************************** */
/* Cluster :: Database Access Functions                                       */
/* ************************************************************************** */


int Cluster::post_update_template(std::string& error, Template *_old_tmpl)
{
    std::vector<VectorAttribute*> one_drs_attrs;

    std::vector<VectorAttribute*> previous_attrs;
    if (_old_tmpl) _old_tmpl->get("ONE_DRS", previous_attrs);
    const bool previous_benefit_enabled = previous_attrs.size() == 1 &&
        one_drs_benefit::enabled(one_util::trim(previous_attrs.front()->vector_value("BENEFIT_GATE_ENABLED")));

    const auto one_drs_num = obj_template->get("ONE_DRS", one_drs_attrs);

    if (one_drs_num <= 0)
    {
        if (previous_benefit_enabled)
        {
            error = "Removing an enabled native benefit gate requires an explicit policy change first";
            return -1;
        }
        return 0;
    }

    if (one_drs_num != 1)
    {
        error = "Error cluster template must contain exactly one ONE_DRS vector";
        return -1;
    }

    auto* one_drs = one_drs_attrs.front();

    std::map<std::string, std::string> benefit_fields;
    for (const auto& name : {"BENEFIT_GATE_ENABLED", "BALANCE_MIN_IMPROVEMENT",
                             "PACK_MIN_HOST_REDUCTION", "METRICS_MAX_AGE_SECONDS"})
    {
        const auto found = one_drs->value().find(name);
        if (found != one_drs->value().end())
            benefit_fields[name] = one_util::trim(found->second);
    }
    if (!one_drs_benefit::validate(benefit_fields, previous_benefit_enabled, error))
        return -1;
    if (!benefit_fields["BENEFIT_GATE_ENABLED"].empty())
    {
        auto flag = benefit_fields["BENEFIT_GATE_ENABLED"];
        one_util::tolower(flag);
        one_drs->replace("BENEFIT_GATE_ENABLED", flag);
    }

    const auto validate_field = [&](const std::string& field_name, const std::regex& pattern)
    {
        std::string value = one_util::trim(one_drs->vector_value(field_name));

        one_util::tolower(value);

        if (!std::regex_match(value, pattern))
        {
            error = "Error cluster template contains invalid " + field_name ;
            return false;
        }

        if (!value.empty())
        {
            // Store normalized value
            one_drs->replace(field_name, value);
        }

        return true;
    };

    if (!validate_field("POLICY", std::regex("^(pack|balance)$")))
    {
        return -1;
    }

    if (!validate_field("AUTOMATION", std::regex("^(manual|partial|full)$")))
    {
        return -1;
    }
    const auto mode = one_drs->vector_value("AUTOMATION");
    if (mode != "manual")
    {
        std::string enabled = one_util::trim(one_drs->vector_value("ENABLED"));
        one_util::toupper(enabled);
        if (enabled != "YES")
        {
            error = "Qualified automation requires an explicitly enabled native reserve policy";
            return -1;
        }
    }

    if (!validate_field("MIGRATION_THRESHOLD", std::regex(R"(^(-1||\d+)$)")))
    {
        return -1;
    }

    if (!validate_field("HOST_MIGRATION_THRESHOLD", std::regex(R"(^(-1||\d+)$)")))
    {
        return -1;
    }

    if (!validate_field("DS_MIGRATION_THRESHOLD", std::regex(R"(^(-1||\d+)$)")))
    {
        return -1;
    }

    // LayerSentry OneDRS resilience fields are consumed by the native
    // one_drs optimizer. Validate them at the cluster API boundary so a
    // malformed policy cannot be persisted and fail later in the scheduler.
    // Absent production selection is legacy-compatible; an explicit empty
    // or malformed selector must never silently disable a production policy.
    if (one_drs->value().count("PRODUCTION_ONLY") &&
        !validate_field("PRODUCTION_ONLY", std::regex(R"(^(yes|no)$)")))
    {
        return -1;
    }

    static const std::vector<std::string> resilience_boolean_attr = {
        "ENABLED",
        "FAILURE_DOMAIN_SPREAD",
        "REQUIRE_FAILURE_DOMAIN_LABELS",
        "COMBINED_FAILURE_MODES"
    };

    for (const auto& field : resilience_boolean_attr)
    {
        if (!validate_field(field, std::regex(R"(^(|yes|no)$)")))
        {
            return -1;
        }
    }

    static const std::vector<std::string> resilience_nonnegative_int_attr = {
        "HOST_FAILURE_TOLERANCE",
        "FAILURE_DOMAIN_TOLERANCE",
        "MIGRATION_COOLDOWN_SECONDS"
    };

    for (const auto& field : resilience_nonnegative_int_attr)
    {
        if (!validate_field(field, std::regex(R"(^(|\d+)$)")))
        {
            return -1;
        }
    }

    static const std::vector<std::string> resilience_positive_int_attr = {
        "MIN_HEALTHY_HOSTS",
        "MAX_FAILURE_SCENARIOS"
    };

    for (const auto& field : resilience_positive_int_attr)
    {
        if (!validate_field(field, std::regex(R"(^(|[1-9]\d*)$)")))
        {
            return -1;
        }
    }

    if (!validate_field("MAX_GROUP_MIGRATIONS", std::regex(R"(^(-1||\d+)$)")))
    {
        return -1;
    }

    if (!validate_field("ALLOW_PLACEMENT_OVERRIDE", std::regex(R"(^(|yes|no)$)")) ||
        !validate_field("MAX_PLACEMENT_OVERRIDE_SECONDS", std::regex(R"(^(|[1-9]\d{0,3})$)")))
        return -1;
    const auto override_maximum = one_drs->vector_value("MAX_PLACEMENT_OVERRIDE_SECONDS");
    int override_seconds = 0;
    if ((!override_maximum.empty() &&
         (one_drs->vector_value("MAX_PLACEMENT_OVERRIDE_SECONDS", override_seconds) != 0 || override_seconds > 3600)) ||
        (one_drs->vector_value("ALLOW_PLACEMENT_OVERRIDE") == "yes" && override_maximum.empty()))
    {
        error = "Native placement override requires an explicit finite maximum from 1 to 3600 seconds";
        return -1;
    }

    static const std::vector<std::string> resilience_percent_attr = {
        "CPU_RESERVE_PERCENT",
        "MEMORY_RESERVE_PERCENT"
    };

    for (const auto& field : resilience_percent_attr)
    {
        if (!validate_field(
                field,
                std::regex(R"(^(|([0-9]|[1-9][0-9])(\.\d+)?)$)")))
        {
            return -1;
        }
    }

    static std::vector<std::string> numeric_attr = {
        "CPU_USAGE_WEIGHT",
        "CPU_WEIGHT",
        "MEMORY_WEIGHT",
        "NET_WEIGHT",
        "DISK_WEIGHT",
        "PREDICTIVE"
    };

    for (const auto &i : numeric_attr)
    {
        if (!validate_field(i, std::regex(R"(^(\d+(\.\d+)?|)$)")))
        {
            return -1;
        }
    }

    if (!one_drs_automation::allowed(oid, mode, error,
            one_drs_automation_policy::sha256(one_drs),
            one_drs_automation_policy::benefit_enabled(one_drs))) return -1;

    // Check Cluster doesn't contains pinned hosts
    auto hpool = Nebula::instance().get_hpool();
    for (const auto& host_id : hosts.get_collection())
    {
        if (auto host = hpool->get_ro(host_id))
        {
            if (host->is_pinned())
            {
                error = "Error cluster contains pinned host " + std::to_string(host_id);
                return -1;
            }
        }
    }

    return 0;
}

int Cluster::insert_replace(SqlDB *db, bool replace, string& error_str)
{
    ostringstream   oss;

    int    rc;
    string xml_body;

    char * sql_name;
    char * sql_xml;

    // Set the owner and group to oneadmin
    set_user(0, "");
    set_group(GroupPool::ONEADMIN_ID, GroupPool::ONEADMIN_NAME);

    // Update the Cluster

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
        oss << "UPDATE " << one_db::cluster_table << " SET "
            << "name = '"   << sql_name << "', "
            << "body = '"   << sql_xml  << "', "
            << "uid =  "    << uid      << ", "
            << "gid =  "    << gid      << ", "
            << "owner_u = " << owner_u  << ", "
            << "group_u = " << group_u  << ", "
            << "other_u = " << other_u
            << " WHERE oid = " << oid;

    }
    else
    {
        oss << "INSERT INTO " << one_db::cluster_table
            << " (" << one_db::cluster_db_names << ") VALUES ("
            <<          oid                 << ","
            << "'" <<   sql_name            << "',"
            << "'" <<   sql_xml             << "',"
            <<          uid                 << ","
            <<          gid                 << ","
            <<          owner_u             << ","
            <<          group_u             << ","
            <<          other_u             << ")";
    }

    rc = one_drs_admission::write(db, oss, one_db::cluster_table, oid, xml_body);

    db->free_str(sql_name);
    db->free_str(sql_xml);

    return rc;

error_xml:
    db->free_str(sql_name);
    db->free_str(sql_xml);

    error_str = "Error transforming the Cluster to XML.";

    goto error_common;

error_body:
    db->free_str(sql_name);
    goto error_generic;

error_name:
    goto error_generic;

error_generic:
    error_str = "Error inserting Cluster in DB.";
error_common:
    return -1;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

int Cluster::bootstrap(SqlDB * db)
{
    int rc;
    ostringstream oss;

    oss.str(one_db::cluster_db_bootstrap);
    rc = db->exec_local_wr(oss);

    oss.str(one_db::cluster_datastore_db_bootstrap);
    rc += db->exec_local_wr(oss);

    oss.str(one_db::cluster_network_db_bootstrap);
    rc += db->exec_local_wr(oss);

    return rc;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

int Cluster::insert(SqlDB *db, std::string& error_str)
{
    int rc;

    rc = insert_replace(db, false, error_str);

    if ( rc != 0 )
    {
        return rc;
    }

    PlanPool * plpool = Nebula::instance().get_planpool();

    Plan plan(oid);

    if (plpool->insert(&plan) != 0)
    {
        return -1;
    }

    return vnc_bitmap.insert(oid, db);
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

string& Cluster::to_xml(string& xml) const
{
    ostringstream   oss;
    string          host_collection_xml;
    string          ds_collection_xml;
    string          vnet_collection_xml;
    string          template_xml;

    oss <<
        "<CLUSTER>"  <<
        "<ID>"       << oid  << "</ID>"      <<
        "<NAME>"     << name << "</NAME>"    <<
        hosts.to_xml(host_collection_xml)    <<
        datastores.to_xml(ds_collection_xml) <<
        vnets.to_xml(vnet_collection_xml)    <<
        obj_template->to_xml(template_xml)   <<
        "<TEMPLATE_SHA256>" << template_sha256() << "</TEMPLATE_SHA256>" <<
        "<ONE_DRS_CHECKED_CAPABILITIES><VERSION>4</VERSION>"
        "<MIGRATION>RUNNING_UNPINNED_NO_PCI_NATIVE_VMGROUP_SAME_DATASTORE_CROSS_HOST</MIGRATION>"
        "<CAPACITY>ATOMIC</CAPACITY><RECOVERY>PENDING_CANCEL</RECOVERY>"
        "<ELIGIBILITY>SOURCE_BOUND_CURRENT_OWNER_REQUIREMENTS</ELIGIBILITY>"
        "<GENERATE>REQUEST_NONCE_POLICY_PLAN_CAS</GENERATE>"
        "<REJECT>READY_GENERATION_POLICY_PLAN_CAS</REJECT>"
        "<VMGROUP>NATIVE_SERIALIZED_SINGLE_TRANSITION</VMGROUP>"
        "<RESERVE>NATIVE_EPOCH_OUTCOME_BOUND_SERIAL_ADMISSION</RESERVE>"
        "<DRIVER_CORRELATION>NATIVE_PERSISTED_REQUEST_TOKEN</DRIVER_CORRELATION>"
        "<FENCING>NATIVE_SIGNED_FENCED_RECOVERY</FENCING>"
        "<AUTOMATION>BINARY_BOUND_QUALIFICATION</AUTOMATION>"
        "</ONE_DRS_CHECKED_CAPABILITIES>"
        "<ONE_DRS_FENCED_RECOVERY_CAPABILITIES><VERSION>1</VERSION>"
        "<SECURITY_STATE>EXPLICIT_BIOS_NO_TPM_NO_RAW_ONLY</SECURITY_STATE>"
        "<DURABLE_SECURITY_STATE_RECOVERY>UNSUPPORTED</DURABLE_SECURITY_STATE_RECOVERY>"
        "</ONE_DRS_FENCED_RECOVERY_CAPABILITIES>"
        "<ONE_DRS_COMPLIANCE_CAPABILITIES><VERSION>1</VERSION>"
        "<SCOPE>NATIVE_VMGROUP_CURRENT_PLACEMENT</SCOPE>"
        "<HEALING>NATIVE_CHECKED_GENERATE_REVIEW_APPLY</HEALING>"
        "</ONE_DRS_COMPLIANCE_CAPABILITIES>" <<
        one_drs_production::capability_xml() <<
        one_drs_benefit::capability_xml() <<
        one_drs_automation::status_xml(oid, automation_policy_sha256(),
            optimization_quality_enabled()) <<
        plan_xml                             <<
        "</CLUSTER>";

    xml = oss.str();

    return xml;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

std::string& Cluster::template_xml(std::string& xml) const
{
    ostringstream oss;

    obj_template->each_attribute([&oss](const Attribute * a){
        a->to_xml(oss);
    });

    xml = oss.str();

    return xml;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

std::string Cluster::template_sha256() const
{
    std::string xml;
    return one_util::sha256_digest(template_xml(xml));
}

int Cluster::replace_one_drs(const std::string& text, bool restricted, std::string& error,
                             const std::string& expected_qualification_sha256)
{
    Template incoming;
    if (incoming.parse_str_or_xml(text, error) != 0) return -1;
    size_t count = 0;
    incoming.each_attribute([&count](const Attribute*) { ++count; });
    const auto* policy = incoming.get("ONE_DRS");
    if (count != 1 || policy == nullptr)
    {
        error = "Checked update requires exactly one ONE_DRS vector and no other attributes";
        return -1;
    }
    std::string automation = one_util::trim(policy->vector_value("AUTOMATION"));
    one_util::tolower(automation);
    if (automation != "manual" || !expected_qualification_sha256.empty())
    {
        if (!one_drs_automation::authorize_change(oid, automation,
                expected_qualification_sha256, error,
                one_drs_automation_policy::sha256(policy),
                one_drs_automation_policy::benefit_enabled(policy))) return -1;
    }
    Template replacement(*obj_template);
    replacement.erase("ONE_DRS");
    replacement.set(policy->clone());
    std::string xml;
    return replace_template(replacement.to_xml(xml), restricted, error);
}

int Cluster::from_xml(const string& xml)
{
    int rc = 0;
    vector<xmlNodePtr> content;

    // Initialize the internal XML object
    update_from_str(xml);

    // Get class base attributes
    rc += xpath(oid,        "/CLUSTER/ID",          -1);
    rc += xpath(name,       "/CLUSTER/NAME",        "not_found");

    // Set oneadmin as the owner
    set_user(0, "");

    // Set the Cluster ID as the cluster it belongs to
    set_group(oid, name);

    // Get associated classes
    rc += hosts.from_xml(this, "/CLUSTER/");
    rc += datastores.from_xml(this, "/CLUSTER/");
    rc += vnets.from_xml(this, "/CLUSTER/");

    ObjectXML::get_nodes("/CLUSTER/TEMPLATE", content);

    if (content.empty())
    {
        return -1;
    }

    rc += obj_template->from_xml_node(content[0]);

    ObjectXML::free_nodes(content);

    if (rc != 0)
    {
        return -1;
    }

    return 0;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

void Cluster::set_error_message(const char *mod, const string& name, const string& message)
{
    static const int MAX_ERROR_MSG_LENGTH = 100;

    SingleAttribute * attr;
    ostringstream     error_value;

    error_value << one_util::log_time() << ": " << message.substr(0, MAX_ERROR_MSG_LENGTH);

    if (message.length() >= MAX_ERROR_MSG_LENGTH)
    {
        error_value << "... see more details in oned.log";

        NebulaLog::error(mod, message);
    }

    attr = new SingleAttribute(name, error_value.str());

    obj_template->erase(name);
    obj_template->set(attr);
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

void Cluster::load_plan()
{
    auto plpool = Nebula::instance().get_planpool();
    plan_xml.clear();

    std::string eligibility_state = "NOT_READY";
    std::string eligibility_reason = "No READY native migration recommendation";
    if (auto plan = plpool->get_ro(oid))
    {
        if (plan->state() != PlanState::NONE || plan->has_request())
        {
            plan_xml = plan->to_xml() + "<PLAN_SHA256>" + plan->sha256() + "</PLAN_SHA256>";
        }
        std::string automation_error;
        if (plan->state() == PlanState::READY && !plan->actions().empty() &&
            recommendations_qualified(automation_error))
        {
            eligibility_state = "ELIGIBLE";
            eligibility_reason.clear();
            for (const auto& action : plan->actions())
            {
                if (action.operation() != "migrate" || action.state() != PlanState::READY)
                {
                    eligibility_state = "UNSUPPORTED";
                    eligibility_reason = "Native recommendation is outside checked migration scope";
                    break;
                }
                auto vm = Nebula::instance().get_vmpool()->get_ro(action.vm_id());
                auto host = Nebula::instance().get_hpool()->get_ro(action.host_id());
                if (!vm || !host)
                {
                    eligibility_state = "STALE";
                    eligibility_reason = "Native recommendation references an unavailable VM or host";
                    break;
                }
                std::unique_ptr<VMGroup> group;
                if (auto membership = vm->get_template_attribute("VMGROUP"))
                {
                    int gid = -1;
                    if (membership->vector_value("VMGROUP_ID", gid) == 0)
                        group = Nebula::instance().get_vmgrouppool()->get_ro(gid);
                }
                if (!one_drs_eligibility::validate(*vm, *host, *this,
                        action.eligibility_sha256(), false, eligibility_reason,
                        &eligibility_state, group.get())) break;
                if (!vm->checked_migration_supported(action.host_id(), oid, action.ds_id(), eligibility_reason))
                {
                    eligibility_state = "UNSUPPORTED";
                    break;
                }
            }
        }
    }
    plan_xml += "<ONE_DRS_PLAN_ELIGIBILITY><STATE>" + eligibility_state +
        "</STATE><REASON>" + one_util::escape_xml(eligibility_reason) +
        "</REASON><SCOPE>" + one_drs_eligibility::SCOPE + "</SCOPE></ONE_DRS_PLAN_ELIGIBILITY>";
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

Cluster::DrsAutomation Cluster::automation() const
{
    auto *vattr = obj_template->get("ONE_DRS");

    if (!vattr)
    {
        return DrsAutomation::MANUAL;
    }

    string str = vattr->vector_value("AUTOMATION");

    one_util::tolower(str);

    if ( str == "partial" )
    {
        return Cluster::PARTIAL;
    }
    else if ( str == "full" )
    {
        return Cluster::FULL;
    }

    return Cluster::MANUAL;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

int Cluster::drop(SqlDB *db)
{
    int rc;

    rc = vnc_bitmap.drop(db);

    if (rc != 0)
    {
        return rc;
    }

    return PoolObjectSQL::drop(db);
}

bool Cluster::automation_qualified(std::string& error) const
{
    const auto mode = automation();
    if (mode == MANUAL) { error.clear(); return true; }
    const auto* policy = obj_template->get("ONE_DRS");
    std::string enabled = policy ? one_util::trim(policy->vector_value("ENABLED")) : "";
    one_util::toupper(enabled);
    if (enabled != "YES")
    {
        error = "Qualified automation requires an explicitly enabled native reserve policy";
        return false;
    }
    return one_drs_automation::allowed(oid, mode == PARTIAL ? "partial" : "full", error,
        automation_policy_sha256(), optimization_quality_enabled());
}

std::string Cluster::automation_policy_sha256() const
{
    return one_drs_automation_policy::sha256(obj_template->get("ONE_DRS"));
}

bool Cluster::optimization_quality_enabled() const
{
    return one_drs_automation_policy::benefit_enabled(obj_template->get("ONE_DRS"));
}

bool Cluster::optimizer_qualification_context(std::string& xml,
        std::string& qualification_sha256, std::string& error) const
{
    const auto mode = automation();
    return one_drs_automation::optimizer_context(oid,
        mode == FULL ? "full" : mode == PARTIAL ? "partial" : "manual",
        automation_policy_sha256(), optimization_quality_enabled(),
        xml, qualification_sha256, error);
}

bool Cluster::recommendations_qualified(std::string& error) const
{
    if (automation() == FULL)
    {
        error = "Full automation owns native execution; manual plan mutation is unavailable";
        return false;
    }
    return automation_qualified(error);
}

