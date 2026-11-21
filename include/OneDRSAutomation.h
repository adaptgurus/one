#ifndef ONE_DRS_AUTOMATION_H_
#define ONE_DRS_AUTOMATION_H_

#include <set>
#include <string>
#include <cstdint>
#include <map>
#include <memory>
#include <chrono>
#include "OneDRSAutomationRuntime.h"

namespace one_drs_automation
{
struct Qualification
{
    int version = 1;
    bool record_configured = false;
    bool production_attempted = false;
    std::string state = "DISABLED";
    std::string binary_sha256, qualification_sha256, evidence_sha256;
    std::string reason = "No native automation qualification is configured";
    std::set<std::string> modes;
    std::set<int> cluster_ids;
    std::string runtime_manifest_sha256, config_sha256, policy_set_sha256;
    int64_t issued_unix_seconds = 0, expires_unix_seconds = 0;
    std::map<int, std::string> policies;
    std::shared_ptr<const one_drs_automation_runtime::Witness> runtime_witness;
    int64_t loaded_unix_seconds = 0;
    std::chrono::steady_clock::time_point loaded_steady;

    bool production_binding(int cluster_id, const std::string& policy_sha256,
                            bool benefit_enabled, std::string& error) const;
    bool runtime_binding(std::string& error) const;
    bool prepare_qualified_driver(std::string& record_sha256, std::string& error) const;
    bool allows(int cluster_id, const std::string& mode,
                const std::string& policy_sha256 = "", bool benefit_enabled = false) const;
    bool optimizer_context(int cluster_id, const std::string& mode,
                           const std::string& policy_sha256, bool benefit_enabled,
                           std::string& xml, std::string& qualification_sha256,
                           std::string& error) const;
};

// Pure strict parser used by the native loader and component regression tests.
// A record grants software automation evaluation/qualification only. It is
// never evidence of physical host independence or successful disaster recovery.
// The existing v1 record supports explicit LAB_QUALIFICATION only: it lacks
// optimizer runtime/configuration/quality proof for production automation.
bool parse_record(const std::string& xml, const std::string& actual_binary_sha256,
                  Qualification& result, std::string& error);

// The root-owned record is loaded once per native process. A changed record
// requires a native restart; the reserve owner invalidates old process leases.
bool allowed(int cluster_id, const std::string& mode, std::string& error,
             const std::string& policy_sha256 = "", bool benefit_enabled = false);
bool authorize_change(int cluster_id, const std::string& mode,
                      const std::string& expected_qualification_sha256,
                      std::string& error, const std::string& policy_sha256 = "",
                      bool benefit_enabled = false);
std::string status_xml(int cluster_id, const std::string& policy_sha256 = "",
                       bool benefit_enabled = false);
// Insert the returned block before native admission hashes the input. The
// returned record digest is separately kept in that once-only pending context.
// Manual and bounded v1 LAB return an empty block/digest; production v2 requires
// its current exact policy, runtime and configuration binding.
bool optimizer_context(int cluster_id, const std::string& mode,
                       const std::string& policy_sha256, bool benefit_enabled,
                       std::string& xml, std::string& qualification_sha256,
                       std::string& error);
// Used only by the fixed native launch lifecycle, before fork and again on the
// exact child's successful INIT. It deliberately does not require driver-ready
// state, avoiding a circular dependency with production_binding().
bool prepare_qualified_driver(std::string& record_sha256, std::string& error);
}

#endif
