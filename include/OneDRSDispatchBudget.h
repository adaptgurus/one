#ifndef ONE_DRS_DISPATCH_BUDGET_H
#define ONE_DRS_DISPATCH_BUDGET_H

#include <map>
#include <set>

// One cycle of the existing native PlanManager, not a second placement
// scheduler. Counts native scheduled actions on both participating hosts
// and in each participating cluster. Same-host/cluster counts are unique.
namespace one_drs_dispatch
{
struct Footprint
{
    int vm = -1;
    int source = -1;
    int source_cluster = -1;
    int target = -1;
    int target_cluster = -1;

    bool valid() const
    {
        return vm >= 0 && target >= 0 && target_cluster >= 0 &&
            ((source == -1 && source_cluster == -1) ||
             (source >= 0 && source_cluster >= 0 &&
              (source != target || source_cluster == target_cluster)));
    }

    bool operator==(const Footprint& other) const
    {
        return vm == other.vm && source == other.source &&
            source_cluster == other.source_cluster &&
            target == other.target && target_cluster == other.target_cluster;
    }

    std::set<int> hosts() const
    {
        std::set<int> ids{target};
        if (source >= 0) ids.insert(source);
        return ids;
    }

    std::set<int> clusters() const
    {
        std::set<int> ids{target_cluster};
        if (source_cluster >= 0) ids.insert(source_cluster);
        return ids;
    }
};

class Budget
{
public:
    bool include(const Footprint& f)
    {
        if (!f.valid() || !vms.insert(f.vm).second) return false;
        for (int h : f.hosts()) ++hosts[h];
        for (int c : f.clusters()) ++clusters[c];
        return true;
    }

    bool allows(const Footprint& f, int host_limit, int cluster_limit) const
    {
        if (!f.valid() || host_limit <= 0 || cluster_limit <= 0 || vms.count(f.vm))
            return false;
        for (int h : f.hosts())
            if (count(hosts,h) >= host_limit) return false;
        for (int c : f.clusters())
            if (count(clusters,c) >= cluster_limit) return false;
        return true;
    }
private:
    static int count(const std::map<int,int>& values, int key)
    {
        const auto it = values.find(key);
        return it == values.end() ? 0 : it->second;
    }
    std::set<int> vms;
    std::map<int,int> hosts, clusters;
};
}
#endif
