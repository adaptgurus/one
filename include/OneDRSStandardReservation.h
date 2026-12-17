#ifndef ONE_DRS_STANDARD_RESERVATION_H_
#define ONE_DRS_STANDARD_RESERVATION_H_

#include "OneDRSMoveCompletion.h"

// Narrow comparison for an initial, ordinary VM reservation. Use only the
// caller's private XML copies. The complete host comparison still runs after
// this check, including both SEV collections and every unrelated field.
namespace one_drs_standard_reservation
{
inline bool collection(ObjectXML& host, const std::string& path, std::set<int>& ids)
{
    const std::string child = path + "/ID";
    if (host.count_nodes(path) != 1 ||
        host.count_nodes(path + "/*") != host.count_nodes(child) ||
        host.count_nodes(path + "/@* | " + child + "/@* | " + child + "/*") ||
        host.count_nodes(path + "/text()[normalize-space()]")) return false;
    std::vector<std::string> values;
    host.xpaths(values, child.c_str());
    if (host.count_nodes(child) != static_cast<int>(values.size())) return false;
    for (const auto& value : values)
    {
        std::istringstream input(value);
        int id = -1;
        if (!(input >> id) || id < 0 || value != std::to_string(id) ||
            !ids.insert(id).second) return false;
    }
    return true;
}

inline bool match(ObjectXML& before, ObjectXML& after, ObjectXML& vm, int id)
{
    int vid = -1;
    if (id < 0 || !one_drs_move_completion::exact_number(vm, "/VM/ID", vid) ||
        vid != id || vm.count_nodes("/VM/TEMPLATE") != 1 ||
        vm.count_nodes("/VM/TEMPLATE/MEMORY_ENCRYPTION | /VM/TEMPLATE/RAW | /VM/TEMPLATE/IMPORTED"))
        return false;

    const std::string path = "/HOST/ENCRYPTION_STANDARD_VMS";
    std::set<int> previous, updated;
    for (auto host : {&before, &after})
    {
        std::set<int> members, sev, es;
        auto& standard = host == &before ? previous : updated;
        if (!collection(*host, "/HOST/VMS", members) || !collection(*host, path, standard) ||
            !collection(*host, "/HOST/ENCRYPTION_SEV_VMS", sev) ||
            !collection(*host, "/HOST/ENCRYPTION_SEV_ES_VMS", es) ||
            members.count(id) != static_cast<size_t>(host == &after) ||
            standard.count(id) != static_cast<size_t>(host == &after) ||
            sev.count(id) || es.count(id)) return false;
        std::set<int> classified;
        for (auto entries : {&standard, &sev, &es})
            for (int item : *entries)
                if (!members.count(item) || !classified.insert(item).second) return false;
    }
    previous.insert(id);
    if (updated != previous) return false;
    // Compare the rest of the ledger byte-for-byte after canonicalization.
    const auto entry = path + "/ID[.='" + std::to_string(id) + "']";
    return after.remove_nodes(entry.c_str()) == 1;
}
}
#endif
