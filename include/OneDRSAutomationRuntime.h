#ifndef ONE_DRS_AUTOMATION_RUNTIME_H_
#define ONE_DRS_AUTOMATION_RUNTIME_H_
#include <map>
#include <string>
#include <vector>
#include <sys/stat.h>

namespace one_drs_automation_runtime
{
// Identity observations never replace the signed-bundle/independent-release
// gates required to install the root-owned production qualification record.
struct Snapshot
{
    std::string path;
    struct stat value{};
    bool root_only = false;
    bool custody_only = false;
};
struct Profile
{
    std::string name;
    std::string entrypoint, interpreter, python_library, config, solver;
    std::vector<std::string> trees;
    std::vector<std::string> required_files{};
    std::vector<std::string> absent_paths{};
    bool require_qualified_driver = false;
    static Profile production();
};
struct Witness
{
    std::string manifest_sha256, config_sha256;
    std::string profile;
    // The verified, fixed-profile executable entry. This is observation data
    // for the original native input, never a caller-selected execution path.
    std::vector<std::string> solver_entry;
    std::map<std::string, std::vector<std::string>> required_entries;
    std::vector<std::string> absent_paths;
    bool require_qualified_driver = false;
    std::vector<Snapshot> snapshots;
    std::vector<std::string> trees;
    std::map<std::string, bool> membership;
    bool current(std::string& error) const;
};
std::string sha256(const std::string& bytes);
bool read_file(const std::string& path, size_t limit, bool root_only,
               std::string& bytes, std::vector<Snapshot>& snapshots,
               std::string& error);
bool same_snapshot(const Snapshot& snapshot, std::string& error);
// Production always uses Profile::production(). Alternate direct profiles are
// confined to private component tests, never a protocol/config/environment API.
bool capture(const std::string& manifest_xml, const std::string& expected_config,
             const Profile& profile, Witness& witness, std::string& error);
bool parse_policies(const std::string& xml, std::map<int, std::string>& policies,
                    std::string& error);
}
#endif
