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
#include "OneDRSFenceProof.h"
#include "Host.h"
#include "MemoryEncryptionProfile.h"
#include "HostPool.h"
#include "Nebula.h"
#include "ClusterPool.h"
#include "InformationManager.h"
#include "VirtualMachinePool.h"

#include <sstream>

using namespace std;

/* ************************************************************************ */
/* Host :: Constructor/Destructor                                           */
/* ************************************************************************ */

Host::Host(
        int id,
        const string& _hostname,
        const string& _im_mad_name,
        const string& _vmm_mad_name,
        int           _cluster_id,
        const string& _cluster_name):
    PoolObjectSQL(id, HOST, _hostname, -1, -1, "", "", one_db::host_table),
    ClusterableSingle(_cluster_id, _cluster_name),
    state(INIT),
    prev_state(INIT),
    im_mad_name(_im_mad_name),
    vmm_mad_name(_vmm_mad_name),
    vm_collection("VMS")
{
    obj_template = make_unique<HostTemplate>();

    add_template_attribute("RESERVED_CPU", "");
    add_template_attribute("RESERVED_MEM", "");

    replace_template_attribute("IM_MAD", im_mad_name);
    replace_template_attribute("VM_MAD", vmm_mad_name);

    //-------------------- Init search xpath routes ---------------------------
    ObjectXML::paths =
    {
        "/HOST/TEMPLATE/",
        "/HOST/HOST_SHARE/",
        "/HOST/HOST_SHARE/DATASTORES/",
        "/HOST/MONITORING/CAPACITY/",
        "/HOST/MONITORING/SYSTEM/",
        "/HOST/",
        "/HOST/CLUSTER_TEMPLATE/"
    };
}

/* ------------------------------------------------------------------------ */
/* ------------------------------------------------------------------------ */

int Host::insert_replace(SqlDB *db, bool replace, string& error_str)
{
    if (fence_incarnation.empty())
        fence_incarnation = one_drs_fence_proof::random_identity();
    if (state == ERROR && fence_error_epoch.empty())
        fence_error_epoch = one_drs_fence_proof::random_identity();
    if (state != ERROR) fence_error_epoch.clear();
    // Entropy failure must not suppress native health publication. An empty
    // identity remains unpinnable and cannot grant fenced recovery authority.
    ostringstream   oss;

    int    rc;
    string xml_body;

    char * sql_hostname;
    char * sql_xml;

    // Set the owner and group to oneadmin
    set_user(0, "");
    set_group(GroupPool::ONEADMIN_ID, GroupPool::ONEADMIN_NAME);

    // Update the Host

    sql_hostname = db->escape_str(name);

    if ( sql_hostname == 0 )
    {
        goto error_hostname;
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

    if (replace)
    {
        oss << "UPDATE " << one_db::host_table << " SET "
            << "name = '" << sql_hostname << "', "
            << "body = '" << sql_xml << "', "
            << "state = " << state << ", "
            << "uid = " << uid << ", "
            << "gid = " << gid << ", "
            << "owner_u = " << owner_u << ", "
            << "group_u = " << group_u << ", "
            << "other_u = " << other_u << ", "
            << "cid = " << cluster_id
            << " WHERE oid = " << oid;
    }
    else
    {
        // Construct the SQL statement to Insert or Replace
        oss << "INSERT INTO "<< one_db::host_table
            <<" ("<< one_db::host_db_names <<") VALUES ("
            << oid << ","
            << "'" << sql_hostname << "',"
            << "'" << sql_xml << "',"
            <<  state << ","
            <<  uid << ","
            <<  gid << ","
            <<  owner_u << ","
            <<  group_u << ","
            <<  other_u << ","
            <<  cluster_id << ")";
    }

    rc = one_drs_admission::write(db, oss, one_db::host_table, oid, xml_body);

    db->free_str(sql_hostname);
    db->free_str(sql_xml);

    return rc;

error_xml:
    db->free_str(sql_hostname);
    db->free_str(sql_xml);

    error_str = "Error transforming the Host to XML.";

    goto error_common;

error_body:
    db->free_str(sql_hostname);
    goto error_generic;

error_hostname:
    goto error_generic;

error_generic:
    error_str = "Error inserting Host in DB.";
error_common:
    return -1;
}

/* ------------------------------------------------------------------------ */
/* ------------------------------------------------------------------------ */

int Host::update_info(Template &tmpl)
{
    if ( state == OFFLINE )
    {
        return -1;
    }

    // -------------------------------------------------------------------------
    // Remove expired information from current template
    // -------------------------------------------------------------------------
    clear_template_error_message();

    remove_template_attribute("VM");
    remove_template_attribute("VM_POLL");

    // These are observations from the native host system probe, not static
    // administrator settings. Missing fields invalidate older observations.
    for (const char* field : memory_encryption::HOST_OBSERVATION_FIELDS)
    {
        remove_template_attribute(field);
    }
    // Only the controller may assign its receipt timestamp.
    tmpl.erase("MEMORY_ENCRYPTION_RECEIVED_AT");

    // -------------------------------------------------------------------------
    // Copy monitor, extract share info & update state
    // -------------------------------------------------------------------------
    obj_template->merge(&tmpl);

    long long probed_at = 0;
    if (tmpl.get("MEMORY_ENCRYPTION_PROBED_AT", probed_at) && probed_at > 0)
    {
        replace_template_attribute("MEMORY_ENCRYPTION_RECEIVED_AT",
                                   std::to_string(std::time(nullptr)));
    }

    if ( state != OFFLINE && state != DISABLED )
    {
        state = MONITORED;
    }

    update_wilds();

    // Update host_share
    HostShareConf hconf = {-1, -1, "", "", "", ""};

    obj_template->get("TOTALCPU", hconf.total_cpu);
    obj_template->get("TOTALMEMORY", hconf.total_mem);

    if (host_share.get_total_cpu() == hconf.total_cpu &&
        host_share.get_total_mem() == hconf.total_mem)
    {
        hconf.total_cpu = -1;
        hconf.total_mem = -1;
    }
    else
    {
        // Total memory or cpu has changed, update reservation
        reserved_capacity(hconf.rcpu, hconf.rmem);
    }

    get_hostcluster_attr("PCI_FILTER", hconf.pci_filter);
    get_hostcluster_attr("PCI_SHORT_ADDRESS", hconf.pci_short_address);

    host_share.set_monitorization(*obj_template, hconf);

    return 0;
}

/* ------------------------------------------------------------------------ */
/* ------------------------------------------------------------------------ */

void Host::update_zombies(const set<int>& zombies)
{
    remove_template_attribute("ZOMBIES");
    remove_template_attribute("TOTAL_ZOMBIES");

    if (zombies.empty())
    {
        return;
    }

    ostringstream zombie_str;
    int num_zombies = 0;

    for (auto& it: zombies)
    {
        if (num_zombies++ > 0)
        {
            zombie_str << ", ";
        }

        zombie_str << it;
    }

    add_template_attribute("TOTAL_ZOMBIES", num_zombies);
    add_template_attribute("ZOMBIES", zombie_str.str());
}

/* ------------------------------------------------------------------------ */

void Host::update_wilds()
{
    remove_template_attribute("WILDS");
    remove_template_attribute("TOTAL_WILDS");

    int num_wilds = 0;
    ostringstream wild;

    vector<Attribute*> vm_att;

    obj_template->remove("VM", vm_att);

    for (auto att : vm_att)
    {
        auto vatt = dynamic_cast<VectorAttribute*>(att);

        if (vatt == 0)
        {
            delete att;
            continue;
        }

        int vmid = -1;
        int rc = vatt->vector_value("ID", vmid);

        if (rc != 0)
        {
            delete att;
            continue;
        }

        if (vmid == -1)
        {
            if (num_wilds++ > 0)
            {
                wild << ", ";
            }

            string wname = vatt->vector_value("VM_NAME");

            if (wname.empty())
            {
                wname = vatt->vector_value("DEPLOY_ID");
            }

            wild << wname;

            obj_template->set(att);
        }
        else
        {
            delete att;
        }
    }

    if (num_wilds > 0)
    {
        add_template_attribute("TOTAL_WILDS", num_wilds);
        add_template_attribute("WILDS", wild.str());
    }
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

Cluster* Host::get_cluster() const
{
    if (cluster_obj != nullptr)
    {
        return cluster_obj.get();
    }

    if (cluster_id == -1)
    {
        return nullptr;
    }

    auto cpool = Nebula::instance().get_clpool();

    cluster_obj = cpool->get_ro(cluster_id);

    return cluster_obj.get();
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

void Host::enable()
{
    if (state == DISABLED && host_share.get_total_cpu() > 0)
    {
        state = MONITORED;
    }
    else
    {
        state = INIT;
    }
};

/* -------------------------------------------------------------------------- */

void Host::disable()
{
    state = DISABLED;
};

/* -------------------------------------------------------------------------- */

void Host::offline()
{
    state = OFFLINE;

    host_share.reset_capacity();

    remove_template_attribute("TOTALCPU");
    remove_template_attribute("TOTALMEMORY");

    remove_template_attribute("FREECPU");
    remove_template_attribute("FREEMEMORY");

    remove_template_attribute("USEDCPU");
    remove_template_attribute("USEDMEMORY");
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

void Host::error(const string& message)
{
    ostringstream oss;

    oss << "Error monitoring Host " << get_name() << " (" << get_oid() << ")"
        << ": " << message;

    NebulaLog::log("ONE", Log::ERROR, oss);

    if ( state != OFFLINE && state != DISABLED )
    {
        state = ERROR;
    }

    set_template_error_message(oss.str());
}

/* ************************************************************************ */
/* Host :: Misc                                                             */
/* ************************************************************************ */

string& Host::to_xml(string& xml) const
{
    string template_xml;
    string share_xml;

    ostringstream oss;
    string        vm_collection_xml;
    string        standard_xml, sev_xml, sev_es_xml;

    oss <<
        "<HOST>"
        "<ID>"            << oid              << "</ID>"              <<
        "<NAME>"          << name             << "</NAME>"            <<
        "<FENCE_INCARNATION>" << fence_incarnation << "</FENCE_INCARNATION>" <<
        "<FENCE_ERROR_EPOCH>" << fence_error_epoch << "</FENCE_ERROR_EPOCH>" <<
        "<STATE>"         << state            << "</STATE>"           <<
        "<PREV_STATE>"    << prev_state       << "</PREV_STATE>"      <<
        "<IM_MAD>"        << one_util::escape_xml(im_mad_name)  << "</IM_MAD>" <<
        "<VM_MAD>"        << one_util::escape_xml(vmm_mad_name) << "</VM_MAD>" <<
        "<CLUSTER_ID>"    << cluster_id       << "</CLUSTER_ID>"      <<
        "<CLUSTER>"       << cluster          << "</CLUSTER>"         <<
        host_share.to_xml(share_xml)  <<
        vm_collection.to_xml(vm_collection_xml) <<
        encryption_standard.to_xml(standard_xml) <<
        encryption_sev.to_xml(sev_xml) <<
        encryption_sev_es.to_xml(sev_es_xml) <<
        "<ENCRYPTION_LEDGER_STATUS>" <<
            (encryption_ledger_quarantined ? "RECONCILIATION_REQUIRED" : "CONSISTENT") <<
        "</ENCRYPTION_LEDGER_STATUS>" <<
        "<ENCRYPTION_SEV_FREE_CONTEXTS>" << available_encryption_contexts(memory_encryption::Profile::SEV) << "</ENCRYPTION_SEV_FREE_CONTEXTS>" <<
        "<ENCRYPTION_SEV_ES_FREE_CONTEXTS>" << available_encryption_contexts(memory_encryption::Profile::SEV_ES) << "</ENCRYPTION_SEV_ES_FREE_CONTEXTS>" <<
        "<ENCRYPTION_UNMANAGED_ACTIVE_DOMAINS>" << unmanaged_encryption_domains() << "</ENCRYPTION_UNMANAGED_ACTIVE_DOMAINS>" <<
        "<ENCRYPTION_UNCLASSIFIED_RESERVATIONS>" << memory_encryption::unclassified_reservations(
            vm_collection.get_collection(), encryption_standard.get_collection(),
            encryption_sev.get_collection(), encryption_sev_es.get_collection()) << "</ENCRYPTION_UNCLASSIFIED_RESERVATIONS>" <<
        obj_template->to_xml(template_xml) <<
        monitoring.to_xml();

    if (!cluster_template_xml.empty())
    {
        oss << "<CLUSTER_TEMPLATE>" << cluster_template_xml << "</CLUSTER_TEMPLATE>";
    }

    oss << "</HOST>";

    xml = oss.str();

    return xml;
}

/* ------------------------------------------------------------------------ */
/* ------------------------------------------------------------------------ */

// Parse exact canonical IDs; the generic ObjectCollection loader accepts
// partial integers and deduplicates silently, which is unsuitable for a
// durable confidentiality reservation ledger.
static bool read_encryption_collection(const ObjectXML& object, const char* name,
                                       ObjectCollection& collection, bool& present)
{
    vector<xmlNodePtr> roots;
    object.get_nodes(string("/HOST/") + name, roots);
    present = !roots.empty();
    bool valid = roots.size() <= 1;
    set<int> ids;
    for (auto root : roots)
    {
        valid = valid && root->ns == nullptr && root->properties == nullptr;
        for (auto child = root->children; child != nullptr; child = child->next)
        {
            if (child->type == XML_TEXT_NODE && xmlIsBlankNode(child))
                continue;
            if (child->type != XML_ELEMENT_NODE || child->ns != nullptr ||
                    child->properties != nullptr || !xmlStrEqual(child->name, BAD_CAST "ID") ||
                    child->children == nullptr || child->children->next != nullptr ||
                    child->children->type != XML_TEXT_NODE)
            {
                valid = false;
                continue;
            }
            const auto* value = child->children->content;
            long long id = 0;
            if (!value || !memory_encryption::bounded_decimal(
                    reinterpret_cast<const char*>(value), 2147483647LL, id) ||
                    !ids.insert(static_cast<int>(id)).second)
                valid = false;
        }
    }
    ObjectXML::free_nodes(roots);
    collection.clear();
    collection.add(ids);
    return valid;
}

static bool read_encryption_ledger_status(const ObjectXML& object)
{
    vector<xmlNodePtr> nodes;
    object.get_nodes("/HOST/ENCRYPTION_LEDGER_STATUS", nodes);
    bool valid = nodes.empty(); // historical records predate the fence field
    if (nodes.size() == 1)
    {
        auto node = nodes.front();
        valid = node->ns == nullptr && node->properties == nullptr &&
                node->children != nullptr && node->children->next == nullptr &&
                node->children->type == XML_TEXT_NODE &&
                xmlStrEqual(node->children->content, BAD_CAST "CONSISTENT");
    }
    ObjectXML::free_nodes(nodes);
    return valid;
}

int Host::from_xml(const string& xml)
{
    vector<xmlNodePtr> content;

    int int_state;
    int int_prev_state;
    int rc = 0;

    // Initialize the internal XML object
    update_from_str(xml);

    // Get class base attributes
    rc += xpath(oid, "/HOST/ID", -1);
    rc += xpath(name, "/HOST/NAME", "not_found");
    rc += xpath(int_state, "/HOST/STATE", 0);
    rc += xpath(int_prev_state, "/HOST/PREV_STATE", 0);

    rc += xpath(im_mad_name, "/HOST/IM_MAD", "not_found");
    rc += xpath(vmm_mad_name, "/HOST/VM_MAD", "not_found");

    rc += xpath(cluster_id, "/HOST/CLUSTER_ID", -1);
    rc += xpath(cluster,    "/HOST/CLUSTER",    "not_found");

    state = static_cast<HostState>( int_state );
    prev_state = static_cast<HostState>( int_prev_state );
    xpath(fence_incarnation, "/HOST/FENCE_INCARNATION", "");
    xpath(fence_error_epoch, "/HOST/FENCE_ERROR_EPOCH", "");
    if (count_nodes("/HOST/FENCE_INCARNATION") > 1 || count_nodes("/HOST/FENCE_ERROR_EPOCH") > 1 ||
        (!fence_incarnation.empty() && !one_drs_fence_proof::hex64(fence_incarnation)) ||
        (!fence_error_epoch.empty() && (!one_drs_fence_proof::hex64(fence_error_epoch) || state != ERROR)))
        return -1;

    // Set the owner and group to oneadmin
    set_user(0, "");
    set_group(GroupPool::ONEADMIN_ID, GroupPool::ONEADMIN_NAME);

    // ------------ Host Share ---------------

    ObjectXML::get_nodes("/HOST/HOST_SHARE", content);

    if (content.empty())
    {
        return -1;
    }

    rc += host_share.from_xml_node(content[0]);

    ObjectXML::free_nodes(content);

    // ------------ Host Template ---------------

    ObjectXML::get_nodes("/HOST/TEMPLATE", content);

    if (content.empty())
    {
        return -1;
    }

    rc += obj_template->from_xml_node(content[0]);

    ObjectXML::free_nodes(content);

    // ------------ VMS collection ---------------
    rc += vm_collection.from_xml(this, "/HOST/");

    // An old host without any ledger is conservatively unclassified.
    // A partially present, malformed or orphaned ledger is different:
    // quarantine confidential admission and preserve recoverable IDs.
    bool standard_present = false, sev_present = false, es_present = false;
    bool assignments_present = false;
    ObjectCollection exact_assignments("VMS");
    const bool assignments_valid = read_encryption_collection(*this, "VMS",
                                                               exact_assignments, assignments_present);
    const bool standard_valid = read_encryption_collection(*this, "ENCRYPTION_STANDARD_VMS",
                                                           encryption_standard, standard_present);
    const bool sev_valid = read_encryption_collection(*this, "ENCRYPTION_SEV_VMS",
                                                      encryption_sev, sev_present);
    const bool es_valid = read_encryption_collection(*this, "ENCRYPTION_SEV_ES_VMS",
                                                     encryption_sev_es, es_present);
    const bool complete = standard_present && sev_present && es_present;
    const bool legacy = !standard_present && !sev_present && !es_present;
    encryption_ledger_quarantined = !read_encryption_ledger_status(*this) ||
        !assignments_present || !assignments_valid ||
        exact_assignments.get_collection() != vm_collection.get_collection() ||
        !standard_valid || !sev_valid || !es_valid || (!legacy && !complete) ||
        memory_encryption::reservation_has_orphans(vm_collection.get_collection(),
            encryption_standard.get_collection(), encryption_sev.get_collection(),
            encryption_sev_es.get_collection());
    // Do not infer or erase an orphan on restart. A subsequent serialization
    // persists the reconciliation fence even if malformed text was normalized.

    if (rc != 0)
    {
        return -1;
    }

    return 0;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

void Host::get_hostcluster_attr(const std::string& name, std::string& value) const
{
    get_template_attribute(name, value);

    if (!value.empty() || cluster_id == -1)
    {
        return;
    }

    if (auto cluster = get_cluster())
    {
        cluster->get_template_attribute(name, value);
    }
}

/* -------------------------------------------------------------------------- */

void Host::reserved_capacity(string& rcpu, string& rmem) const
{
    get_template_attribute("RESERVED_CPU", rcpu);
    get_template_attribute("RESERVED_MEM", rmem);

    if (!rcpu.empty() && !rmem.empty())
    {
        return;
    }

    string cluster_rcpu = "";
    string cluster_rmem = "";

    if (auto cluster = get_cluster())
    {
        cluster->get_reserved_capacity(cluster_rcpu, cluster_rmem);
    }

    if (rcpu.empty())
    {
        rcpu = cluster_rcpu;
    }

    if (rmem.empty())
    {
        rmem = cluster_rmem;
    }
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

bool Host::update_reserved_capacity(const string& ccpu, const string& cmem)
{
    string rcpu;
    string rmem;

    get_template_attribute("RESERVED_CPU", rcpu);
    get_template_attribute("RESERVED_MEM", rmem);

    if (!rcpu.empty() && !rmem.empty())
    {
        // Do not update reserved capacity from cluster, it's defined in host
        return false;
    }

    if (rcpu.empty())
    {
        rcpu = ccpu;
    }

    if (rmem.empty())
    {
        rmem = cmem;
    }

    host_share.update_capacity(*obj_template, rcpu, rmem);

    return true;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

int Host::post_update_template(string& error, Template *_old_tmpl)
{
    // Preserve monitor-owned observations across host template updates and
    // reject API-injected positive capabilities or receipt timestamps.
    for (const char* field : memory_encryption::HOST_OBSERVATION_FIELDS)
    {
        string observed;
        std::vector<const SingleAttribute*> scalars;
        std::vector<const VectorAttribute*> vectors;
        const Template* previous_template = _old_tmpl;
        if (previous_template)
        {
            previous_template->get(field, scalars);
            previous_template->get(field, vectors);
        }
        const bool previous = scalars.size() == 1 && vectors.empty();
        if (previous)
            observed = scalars.front()->value();
        remove_template_attribute(field);
        if (previous)
        {
            replace_template_attribute(field, observed);
        }
    }

    string new_im_mad;
    string new_vm_mad;

    string rcpu;
    string rmem;

    get_template_attribute("IM_MAD", new_im_mad);
    get_template_attribute("VM_MAD", new_vm_mad);

    if (!new_im_mad.empty())
    {
        im_mad_name = new_im_mad;
    }

    if (!new_vm_mad.empty())
    {
        vmm_mad_name = new_vm_mad;
    }

    replace_template_attribute("IM_MAD", im_mad_name);
    replace_template_attribute("VM_MAD", vmm_mad_name);

    reserved_capacity(rcpu, rmem);

    host_share.update_capacity(*obj_template, rcpu, rmem);

    return 0;
};

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

void Host::load_monitoring()
{
    auto hpool = Nebula::instance().get_hpool();
    monitoring = hpool->get_monitoring(oid);
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

bool Host::is_pinned() const
{
    string pin_policy;

    obj_template->get("PIN_POLICY", pin_policy);

    return one_util::tolower(pin_policy) == "pinned";
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

bool Host::add_pci(HostShareCapacity &sr)
{
    get_hostcluster_attr("PCI_GPU_PROFILE", sr.vgpu_profile);

    return host_share.add_pci(sr);
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

bool Host::test_encryption_capacity(memory_encryption::Profile profile, int vmid,
                                    std::string& error, bool require_existing) const
{
    using memory_encryption::Profile;
    if (profile == Profile::NONE)
        return true;

    if (vmid < 0 || profile == Profile::INVALID || state != MONITORED ||
            !memory_encryption::host_reports_profile(*this, profile, std::time(nullptr)))
    {
        error = "Invalid, unavailable or stale native encryption context capability";
        return false;
    }

    const bool assigned = vm_collection.contains(vmid);
    const auto& standard = encryption_standard.get_collection();
    const auto& sev = encryption_sev.get_collection();
    const auto& sev_es = encryption_sev_es.get_collection();
    if ((require_existing && !assigned) ||
        (assigned && memory_encryption::reservation_profile(vmid, standard, sev, sev_es) != profile))
    {
        error = "Native encryption context reservation is missing or inconsistent";
        return false;
    }

    const long long available = available_encryption_contexts(profile);
    if (available < 0 || (!assigned && available == 0))
    {
        error = "Native encryption context capacity unavailable or exhausted";
        return false;
    }
    return true;
}

bool Host::reconcile_ordinary_encryption_reservation(int vmid, bool ordinary)
{
    if (encryption_ledger_quarantined || state != MONITORED ||
            vmm_mad_name != "kvm" || !vm_collection.contains(vmid))
        return false;
    if (encryption_sev.contains(vmid) || encryption_sev_es.contains(vmid))
        return false;
    if (ordinary)
        return encryption_standard.add(vmid) == 0;
    // A contradictory current observation revokes the ordinary exemption.
    // The reservation remains present and charges both legacy pools.
    return encryption_standard.del(vmid) == 0;
}

long long Host::unmanaged_encryption_domains() const
{
    using namespace memory_encryption;
    std::string status, wild, ids;
    long long observed = 0, received = 0;
    if (state != MONITORED ||
            !exact_observation(*this, "MEMORY_ENCRYPTION_INVENTORY_STATUS", status) || status != "OK" ||
            !exact_observation(*this, "MEMORY_ENCRYPTION_ACTIVE_WILD_COUNT", wild) ||
            !exact_observation(*this, "MEMORY_ENCRYPTION_ACTIVE_MANAGED_IDS", ids) ||
            !exact_observation_integer(*this, "MEMORY_ENCRYPTION_PROBED_AT", 253402300799LL, observed) ||
            !exact_observation_integer(*this, "MEMORY_ENCRYPTION_RECEIVED_AT", 253402300799LL, received) ||
            !fresh_observation(observed, received, std::time(nullptr)))
        return -1;
    return unmanaged_active_domains(wild, ids, vm_collection.get_collection());
}

long long Host::available_encryption_contexts(memory_encryption::Profile profile) const
{
    using memory_encryption::Profile;
    if (encryption_ledger_quarantined || state != MONITORED ||
            !memory_encryption::host_reports_profile(*this, profile, std::time(nullptr)))
        return -1;

    const char* field = profile == Profile::SEV ?
                        "MEMORY_ENCRYPTION_SEV_MAX_GUESTS" :
                        "MEMORY_ENCRYPTION_SEV_ES_MAX_GUESTS";
    long long limit = 0;
    const long long unmanaged = unmanaged_encryption_domains();
    if (!memory_encryption::exact_observation_integer(*this, field, 4294967295LL, limit) || unmanaged < 0)
        return -1;
    const long long used = memory_encryption::contexts_in_use(profile,
        vm_collection.get_collection(), encryption_standard.get_collection(),
        encryption_sev.get_collection(), encryption_sev_es.get_collection());
    if (!memory_encryption::context_limit_allows(used, unmanaged, limit, true))
        return -1;
    return limit - used - unmanaged;
}

/* -------------------------------------------------------------------------- */

int Host::add_capacity(HostShareCapacity &sr)
{
    std::string error;
    if (!confidential_host_capacity::allows(oid,sr,vm_collection.get_collection(),
            host_share.get_max_cpu(),host_share.get_max_mem(),error) ||
        !test_encryption_capacity(sr.encryption_profile, sr.vmid, error))
    {
        NebulaLog::log("ONE", Log::ERROR, error);
        return -1;
    }

    const bool protected_vm = memory_encryption::requires_protection(sr.encryption_profile);
    const long long extra = protected_vm ? memory_encryption::LEGACY_OVERHEAD_KIB : 0;
    if (protected_vm && (sr.cpu <= 0 || sr.mem <= 0 || sr.vcpu == 0))
    {
        NebulaLog::log("ONE", Log::ERROR, "Invalid confidential capacity request");
        return -1;
    }
    if (protected_vm && !vm_collection.contains(sr.vmid) &&
            !host_share.test(sr, error, true, extra))
    {
        NebulaLog::log("ONE", Log::ERROR, error);
        return -1;
    }

    get_hostcluster_attr("PCI_GPU_PROFILE", sr.vgpu_profile);

    if ( vm_collection.add(sr.vmid) == 0 )
    {
        // An orphan is a durable accounting conflict. Preserve the evidence;
        // do not silently convert it into a newly authorized reservation.
        const bool orphan = encryption_standard.contains(sr.vmid) ||
            encryption_sev.contains(sr.vmid) || encryption_sev_es.contains(sr.vmid);
        if (orphan)
            encryption_ledger_quarantined = true;
        else if (sr.encryption_profile == memory_encryption::Profile::SEV)
            encryption_sev.add(sr.vmid);
        else if (sr.encryption_profile == memory_encryption::Profile::SEV_ES)
            encryption_sev_es.add(sr.vmid);
        else if (sr.encryption_classified_standard)
            encryption_standard.add(sr.vmid);
        host_share.add(sr, extra);
    }
    else
    {
        std::ostringstream oss;
        oss << "VM " << sr.vmid << " is already in host " << oid << ".";

        NebulaLog::log("ONE", Log::ERROR, oss);
    }
    return 0;
};
