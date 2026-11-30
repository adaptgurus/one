#ifndef ONE_DRS_MOVE_COMPLETION_H_
#define ONE_DRS_MOVE_COMPLETION_H_

#include "OneDRSMaterial.h"
#include <set>
#include <sstream>
#include <string>
#include <vector>

// Pure evidence validation only. The caller supplies authoritative native
// row reads under the existing admission guard; no mutation is authorized.
namespace one_drs_move_completion
{
template<typename T>
bool exact_number(ObjectXML& xml, const char* path, T& value)
{
    if (xml.count_nodes(path) != 1 ||
        xml.count_nodes(std::string(path) + "/*") != 0) return false;
    std::string text;
    if (xml.xpath(text, path, "") != 0) return false;
    std::istringstream input(text);
    if (!(input >> value)) return false;
    return text == std::to_string(value);
}

inline bool history_row(const std::string& body, const std::string& native,
                        int vm, int seq, int hid, int cid, int ds, bool previous,
                        std::string& canonical)
{
    canonical.clear();
    std::string actual, observed, error;
    if (body.empty() || native.empty() ||
        !one_drs_material::project("history", body, actual, error) ||
        !one_drs_material::project("history", native, observed, error) ||
        actual != observed) return false;
    ObjectXML history;
    int vid = -1, sequence = -1, host = -1, cluster = -1, datastore = -1;
    long long stime = -1, etime = -1;
    if (history.update_from_str(body) != 0 ||
        !exact_number(history, "/HISTORY/OID", vid) ||
        !exact_number(history, "/HISTORY/SEQ", sequence) ||
        !exact_number(history, "/HISTORY/HID", host) ||
        !exact_number(history, "/HISTORY/CID", cluster) ||
        !exact_number(history, "/HISTORY/DS_ID", datastore) ||
        !exact_number(history, "/HISTORY/STIME", stime) ||
        !exact_number(history, "/HISTORY/ETIME", etime) ||
        vid != vm || sequence != seq || host != hid || cluster != cid ||
        datastore != ds || stime <= 0 || (previous ? etime < stime : etime != 0))
        return false;
    canonical = actual;
    return true;
}

inline bool host_row(const std::string& body, int hid, int cid, int vm,
                     bool target, long long cpu, long long memory,
                     std::string& canonical)
{
    canonical.clear();
    std::string actual, error;
    if (body.empty() || cpu <= 0 || memory <= 0 ||
        !one_drs_material::project("host_pool", body, actual, error)) return false;
    ObjectXML host;
    int oid = -1, cluster = -1;
    if (host.update_from_str(body) != 0 ||
        !exact_number(host, "/HOST/ID", oid) || oid != hid ||
        !exact_number(host, "/HOST/CLUSTER_ID", cluster) || cluster != cid ||
        host.count_nodes("/HOST/VMS") != 1 ||
        host.count_nodes("/HOST/VMS/*") != host.count_nodes("/HOST/VMS/ID") ||
        host.count_nodes("/HOST/VMS/ID/*") != 0)
        return false;
    std::vector<std::string> ids;
    host.xpaths(ids, "/HOST/VMS/ID");
    if (host.count_nodes("/HOST/VMS/ID") != static_cast<int>(ids.size()))
        return false;
    std::set<int> unique;
    for (const auto& text : ids)
    {
        int id = -1;
        std::istringstream input(text);
        if (!(input >> id) || id < 0 || text != std::to_string(id) ||
            !unique.insert(id).second) return false;
    }
    if ((unique.count(vm) != 0) != target) return false;
    if (target)
    {
        long long allocated_cpu = -1, allocated_memory = -1;
        if (!exact_number(host, "/HOST/HOST_SHARE/CPU_USAGE", allocated_cpu) ||
            !exact_number(host, "/HOST/HOST_SHARE/MEM_USAGE", allocated_memory) ||
            allocated_cpu < cpu || allocated_memory < memory) return false;
    }
    canonical = actual;
    return true;
}

inline bool exact_text(ObjectXML& xml, const char* path, const std::string& expected)
{
    std::string text;
    return xml.count_nodes(path) == 1 &&
        xml.count_nodes(std::string(path) + "/*") == 0 &&
        xml.xpath(text, path, "") == 0 && text == expected;
}

// Compare the independently persisted original History with the caller's
// locked native record. Unlike a settled move, the target may have STIME=0
// before dispatch; this does not grant authority to skip driver correlation.
inline bool source_restore_history(const std::string& body, const std::string& native,
                                   int vm, int seq, int hid, int cid, int ds, bool source)
{
    std::string actual, observed, error;
    if (body.empty() || native.empty() ||
        !one_drs_material::project("history", body, actual, error) ||
        !one_drs_material::project("history", native, observed, error) || actual != observed)
        return false;
    ObjectXML history;
    int id = -1, sequence = -1, host = -1, cluster = -1, datastore = -1;
    long long start = -1, end = -1;
    return history.update_from_str(actual) == 0 &&
        exact_number(history, "/HISTORY/OID", id) && id == vm &&
        exact_number(history, "/HISTORY/SEQ", sequence) && sequence == seq &&
        exact_number(history, "/HISTORY/HID", host) && host == hid &&
        exact_number(history, "/HISTORY/CID", cluster) && cluster == cid &&
        exact_number(history, "/HISTORY/DS_ID", datastore) && datastore == ds &&
        exact_number(history, "/HISTORY/STIME", start) && start >= (source ? 1 : 0) &&
        exact_number(history, "/HISTORY/ETIME", end) && end >= 0 &&
        (end == 0 || end >= start);
}

// The independently stored current History is the authority for the
// original cancellation markers and ETIME just written by the LCM. The
// embedded VM copy may lag these fields, but no other material may differ.
// Markers are monotonic; an already closed embedded time cannot be replaced.
inline bool source_restore_vm(const std::string& body, const std::string& native,
                              int vm, long long stamp, int seq, int hid, int cid, int ds)
{
    std::string actual, observed, error;
    if (body.empty() || native.empty() ||
        !one_drs_material::project("vm_pool", body, actual, error) ||
        !one_drs_material::project("vm_pool", native, observed, error)) return false;
    ObjectXML a, b;
    if (a.update_from_str(actual) != 0 || b.update_from_str(observed) != 0) return false;
    int prior_cancel = -1, prior_shared = -1;
    long long prior_end = -1;
    for (auto* xml : {&a, &b})
    {
        int id = -1, sequence = -1, history_id = -1, host = -1, cluster = -1, datastore = -1;
        int canceling = -1, shared = -1;
        long long start = -1, end = -1;
        if (xml->count_nodes("/VM/HISTORY_RECORDS") != 1 ||
            xml->count_nodes("/VM/HISTORY_RECORDS/HISTORY") != 1 ||
            !exact_number(*xml, "/VM/ID", id) || id != vm ||
            !exact_number(*xml, "/VM/STIME", start) || start != stamp || start <= 0 ||
            !exact_number(*xml, "/VM/HISTORY_RECORDS/HISTORY/OID", history_id) || history_id != vm ||
            !exact_number(*xml, "/VM/HISTORY_RECORDS/HISTORY/SEQ", sequence) || sequence != seq ||
            !exact_number(*xml, "/VM/HISTORY_RECORDS/HISTORY/HID", host) || host != hid ||
            !exact_number(*xml, "/VM/HISTORY_RECORDS/HISTORY/CID", cluster) || cluster != cid ||
            !exact_number(*xml, "/VM/HISTORY_RECORDS/HISTORY/DS_ID", datastore) || datastore != ds ||
            !exact_number(*xml, "/VM/HISTORY_RECORDS/HISTORY/ENFORCED_ADMISSION_CANCELING", canceling) ||
            (canceling != 0 && canceling != 1) ||
            !exact_number(*xml, "/VM/HISTORY_RECORDS/HISTORY/ONE_DRS_SHARED_NOP_CANCELLATION", shared) ||
            (shared != 0 && shared != 1) || shared > canceling ||
            !exact_number(*xml, "/VM/HISTORY_RECORDS/HISTORY/ETIME", end) || end < 0)
            return false;
        if (xml == &a)
        {
            prior_cancel = canceling; prior_shared = shared; prior_end = end;
        }
        else if (canceling < prior_cancel || shared < prior_shared ||
                 (prior_end != 0 && prior_end != end)) return false;
        xml->remove_nodes("/VM/HISTORY_RECORDS/HISTORY/ENFORCED_ADMISSION_CANCELING");
        xml->remove_nodes("/VM/HISTORY_RECORDS/HISTORY/ONE_DRS_SHARED_NOP_CANCELLATION");
        xml->remove_nodes("/VM/HISTORY_RECORDS/HISTORY/ETIME");
    }
    // Preserve the root deployment identifier even though it is excluded
    // from the ordinary material projection.
    ObjectXML raw_a, raw_b;
    std::string deploy_a, deploy_b;
    if (raw_a.update_from_str(body) != 0 || raw_b.update_from_str(native) != 0 ||
        raw_a.count_nodes("/VM/DEPLOY_ID") != 1 || raw_b.count_nodes("/VM/DEPLOY_ID") != 1 ||
        raw_a.count_nodes("/VM/DEPLOY_ID/*") != 0 || raw_b.count_nodes("/VM/DEPLOY_ID/*") != 0 ||
        raw_a.xpath(deploy_a, "/VM/DEPLOY_ID", "") != 0 ||
        raw_b.xpath(deploy_b, "/VM/DEPLOY_ID", "") != 0 || deploy_a != deploy_b) return false;
    std::ostringstream ax, bx;
    ax << a; bx << b;
    return one_drs_material::project("vm_pool", ax.str(), actual, error) &&
        one_drs_material::project("vm_pool", bx.str(), observed, error) && actual == observed;
}

// A terminal source restoration can crash between clearing the independent
// History flag and clearing the VM's embedded flag. The two copies must
// otherwise describe exactly the same material History. No other differences
// or missing flags are repairable under this original cleanup identity.
inline bool cleanup_marker_pair(const std::string& vm_body,
                                const std::string& history_body,
                                int vid, int seq, const std::string& nonce,
                                const std::string& owner, bool retired,
                                std::string& vm_material, std::string& history_material)
{
    vm_material.clear();
    history_material.clear();
    if (vid < 0 || seq < 0 || nonce.empty() || owner.empty() ||
        vm_body.empty() || history_body.empty()) return false;
    std::string canonical_vm, canonical_history, error;
    if (!one_drs_material::project("vm_pool", vm_body, canonical_vm, error) ||
        !one_drs_material::project("history", history_body, canonical_history, error))
        return false;
    ObjectXML vm, history;
    if (vm.update_from_str(canonical_vm) != 0 ||
        history.update_from_str(canonical_history) != 0) return false;
    int vm_id = -1;
    if (!exact_number(vm, "/VM/ID", vm_id) || vm_id != vid ||
        vm.count_nodes("/VM/HISTORY_RECORDS/HISTORY") != 1) return false;
    std::vector<xmlNodePtr> nodes;
    vm.get_nodes("/VM/HISTORY_RECORDS/HISTORY", nodes);
    if (nodes.size() != 1)
    {
        ObjectXML::free_nodes(nodes);
        return false;
    }
    ObjectXML embedded(nodes.front());
    ObjectXML::free_nodes(nodes);
    for (auto* record : {&history, &embedded})
    {
        int id = -1, sequence = -1, pending = -1;
        if (!exact_number(*record, "/HISTORY/OID", id) || id != vid ||
            !exact_number(*record, "/HISTORY/SEQ", sequence) || sequence != seq ||
            !exact_text(*record, "/HISTORY/ONE_DRS_CLEANUP_NONCE", nonce) ||
            !exact_text(*record, "/HISTORY/ONE_DRS_CLEANUP_OWNER", owner) ||
            !exact_number(*record, "/HISTORY/ONE_DRS_CLEANUP_PENDING", pending) ||
            (retired ? pending != 0 : (pending != 0 && pending != 1)))
            return false;
        record->remove_nodes("/HISTORY/ONE_DRS_CLEANUP_PENDING");
    }
    vm.remove_nodes("/VM/HISTORY_RECORDS/HISTORY/ONE_DRS_CLEANUP_PENDING");
    std::ostringstream vm_xml, history_xml, embedded_xml;
    vm_xml << vm;
    history_xml << history;
    embedded_xml << embedded;
    std::string stripped_vm, stripped_history, stripped_embedded;
    if (!one_drs_material::project("vm_pool", vm_xml.str(), stripped_vm, error) ||
        !one_drs_material::project("history", history_xml.str(), stripped_history, error) ||
        !one_drs_material::project("history", embedded_xml.str(), stripped_embedded, error) ||
        stripped_history != stripped_embedded) return false;
    vm_material = stripped_vm;
    history_material = stripped_history;
    return true;
}
}
#endif
