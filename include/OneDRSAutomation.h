#ifndef ONE_DRS_AUTOMATION_H_
#define ONE_DRS_AUTOMATION_H_

#include <set>
#include <string>

namespace one_drs_automation
{
struct Qualification
{
    std::string state = "DISABLED";
    std::string binary_sha256, qualification_sha256, evidence_sha256;
    std::string reason = "No native automation qualification is configured";
    std::set<std::string> modes;
    std::set<int> cluster_ids;

    bool allows(int cluster_id, const std::string& mode) const;
};

// Pure strict parser used by the native loader and component regression tests.
// A record grants software automation evaluation/qualification only. It is
// never evidence of physical host independence or successful disaster recovery.
bool parse_record(const std::string& xml, const std::string& actual_binary_sha256,
                  Qualification& result, std::string& error);

// The root-owned record is loaded once per native process. A changed record
// requires a native restart; the reserve owner invalidates old process leases.
bool allowed(int cluster_id, const std::string& mode, std::string& error);
bool authorize_change(int cluster_id, const std::string& mode,
                      const std::string& expected_qualification_sha256,
                      std::string& error);
std::string status_xml(int cluster_id);
}

#endif
