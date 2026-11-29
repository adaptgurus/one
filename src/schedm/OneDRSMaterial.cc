#include "OneDRSMaterial.h"
#include <libxml/c14n.h>
#include <map>
#include <set>

namespace one_drs_material
{
namespace
{
const std::map<std::string, std::string> roots = {
    {"host_pool", "HOST"}, {"vm_pool", "VM"}, {"cluster_pool", "CLUSTER"},
    {"vmgroup_pool", "VM_GROUP"}, {"datastore_pool", "DATASTORE"},
    {"network_pool", "VNET"}, {"user_pool", "USER"}, {"group_pool", "GROUP"},
    {"history", "HISTORY"}, {"acl", "ACL"}, {"image_pool", "IMAGE"},
    {"secgroup_pool", "SECURITY_GROUP"}
};

// These same exclusions govern hard-expression provenance. A requirement that
// resolves to an excluded path cannot acquire reserve proof through this scope.
const std::set<std::string> excluded = {
    "/HOST/PREV_STATE", "/HOST/LAST_MON_TIME", "/HOST/MONITORING",
    "/HOST/TEMPLATE/ERROR", "/HOST/TEMPLATE/TIMESTAMP",
    "/HOST/TEMPLATE/USEDCPU", "/HOST/TEMPLATE/FREECPU",
    "/HOST/TEMPLATE/USEDMEMORY", "/HOST/TEMPLATE/FREEMEMORY",
    "/VM/MONITORING", "/VM/LAST_POLL", "/VM/PREV_STATE", "/VM/PREV_LCM_STATE",
    "/VM/STIME", "/VM/ETIME", "/VM/DEPLOY_ID", "/VM/LOG",
    "/VM/TEMPLATE/ERROR", "/VM/TEMPLATE/SCHED_MESSAGE",
    "/VM/USER_TEMPLATE/ERROR", "/VM/USER_TEMPLATE/SCHED_MESSAGE",
    "/CLUSTER/TEMPLATE/ERROR", "/CLUSTER/TEMPLATE/SCHED_MESSAGE",
    "/DATASTORE/TEMPLATE/ERROR", "/DATASTORE/TEMPLATE/TIMESTAMP",
    "/VNET/TEMPLATE/ERROR", "/VNET/TEMPLATE/TIMESTAMP",
    "/IMAGE/TEMPLATE/ERROR", "/IMAGE/TEMPLATE/TIMESTAMP",
    "/USER/PASSWORD", "/USER/LOGIN_TOKEN", "/USER/LOGIN_TOKENS",
    "/USER/TEMPLATE/TOKEN_PASSWORD", "/USER/TEMPLATE/TWO_FACTOR_AUTH_SECRET",
    "/USER/TEMPLATE/SUNSTONE_PASSWORD", "/USER/TEMPLATE/SUNSTONE_TOKEN",
    "/USER/TEMPLATE/ERROR", "/GROUP/TEMPLATE/ERROR"
};

bool under(const std::string& path, const std::string& prefix)
{
    return path == prefix || (path.size() > prefix.size() &&
        path.compare(0, prefix.size(), prefix) == 0 &&
        (path[prefix.size()] == '/' || path[prefix.size()] == '['));
}

std::string unindexed(const std::string& path)
{
    std::string result;
    bool index = false;
    for (char c : path)
    {
        if (c == '[') index = true;
        else if (c == ']') index = false;
        else if (!index) result += c;
    }
    return result;
}

bool excluded_path(const std::string& raw)
{
    const auto path = unindexed(raw);
    for (const auto& item : excluded) if (under(path, item)) return true;
    return false;
}

void strip(xmlNodePtr parent, const std::string& prefix)
{
    for (auto node = parent->children; node;)
    {
        auto next = node->next;
        if (node->type == XML_ELEMENT_NODE)
        {
            const std::string name(reinterpret_cast<const char*>(node->name));
            const auto path = prefix + '/' + name;
            bool discard = excluded_path(path);
            // History durations and driver log snapshots do not change
            // placement. Keep SEQ/HID/CID/DS_ID/ACTION and open/closed ETIME.
            if (prefix == "/HISTORY" || prefix == "/VM/HISTORY_RECORDS/HISTORY")
            {
                static const std::set<std::string> history_metadata = {
                    "PSTIME", "PETIME", "RSTIME", "RETIME", "ESTIME", "EETIME",
                    "VM", "VM_INFO", "CONTEXT", "MONITORING"
                };
                discard = discard || history_metadata.count(name);
            }
            if (discard)
            {
                xmlUnlinkNode(node);
                xmlFreeNode(node);
            }
            else strip(node, path);
        }
        node = next;
    }
}
}

bool supported_table(const std::string& table) { return roots.count(table) != 0; }

bool project(const std::string& table, const std::string& body,
             std::string& canonical, std::string& error)
{
    canonical.clear();
    const auto root = roots.find(table);
    if (root == roots.end()) { error = "Unsupported native material table"; return false; }
    if (body.empty()) { canonical = "ABSENT"; error.clear(); return true; }
    if (body.size() > 32 * 1024 * 1024)
    { error = "Native material record exceeds the bounded XML size"; return false; }
    auto doc = xmlReadMemory(body.data(), static_cast<int>(body.size()), nullptr, nullptr,
                             XML_PARSE_NONET | XML_PARSE_NOBLANKS);
    if (!doc) { error = "Invalid native material XML"; return false; }
    auto node = xmlDocGetRootElement(doc);
    if (doc->intSubset || doc->extSubset || !node ||
        root->second != reinterpret_cast<const char*>(node->name))
    {
        xmlFreeDoc(doc);
        error = "Unexpected native material XML identity";
        return false;
    }
    strip(node, '/' + root->second);
    xmlChar* value = nullptr;
    const int size = xmlC14NDocDumpMemory(doc, nullptr, XML_C14N_1_0, nullptr, 0, &value);
    if (size >= 0 && value) canonical.assign(reinterpret_cast<const char*>(value), size);
    if (value) xmlFree(value);
    xmlFreeDoc(doc);
    if (canonical.empty()) { error = "Unable to canonicalize native material record"; return false; }
    error.clear();
    return true;
}

bool requirement_inputs_supported(const std::vector<std::string>& paths,
                                  std::string& error)
{
    for (const auto& raw : paths)
    {
        const auto path = unindexed(raw);
        // The native monitor is a separate writer/process. Its current sample
        // is useful for a soft objective but is not fenced by this mutex.
        const bool known_root = under(path, "/HOST") || under(path, "/DATASTORE") ||
                                under(path, "/VNET");
        if (!known_root || excluded_path(path) || path.find("/MONITORING") != std::string::npos)
        {
            error = "Protected native admission does not support an unfenced or unresolved hard scheduling input: " +
                    path.substr(0, 256);
            return false;
        }
    }
    error.clear();
    return true;
}
}

namespace one_drs_material
{
bool history_default_upgrade(ObjectXML& before, ObjectXML& after,
                             std::vector<const char*>& remove)
{
    const std::pair<const char*, const char*> defaults[] = {
        {"/HISTORY/ENFORCED_ADMISSION_STATE", "-1"},
        {"/HISTORY/ENFORCED_ADMISSION_LCM_STATE", "-1"},
        {"/HISTORY/ENFORCED_ADMISSION_CANCELING", "0"},
        {"/HISTORY/ONE_DRS_SHARED_NOP_CANCELLATION", "0"},
        {"/HISTORY/ONE_DRS_CLEANUP_NONCE", ""},
        {"/HISTORY/ONE_DRS_CLEANUP_OWNER", ""},
        {"/HISTORY/ONE_DRS_CLEANUP_PENDING", "0"},
        {"/HISTORY/ENFORCED_SOURCE_SEQUENCE", "-1"},
        {"/HISTORY/ENFORCED_SOURCE_HISTORY_STIME", "0"},
        {"/HISTORY/ENFORCED_SOURCE_VM_STIME", "0"},
        {"/HISTORY/ENFORCED_SOURCE_HID", "-1"},
        {"/HISTORY/ENFORCED_SOURCE_CID", "-1"},
        {"/HISTORY/ENFORCED_SOURCE_DS_ID", "-1"},
        {"/HISTORY/ENFORCED_SOURCE_DEPLOY_ID", ""}
    };
    for (const auto& entry : defaults)
    {
        const int old_count = before.count_nodes(entry.first), new_count = after.count_nodes(entry.first);
        if (old_count == 0 && new_count == 1)
        {
            std::string value;
            if (after.xpath(value, entry.first, "") != 0 || value != entry.second) return false;
            remove.push_back(entry.first);
        }
        else if (old_count != new_count || old_count > 1) return false;
    }
    return true;
}
}
