#ifndef ONE_DRS_QUALITY_H_
#define ONE_DRS_QUALITY_H_

#include <string>
#include <utility>

namespace one_drs_admission { struct InputBinding; }

// Private observation at the existing native scheduler boundary. This store
// never grants placement, renews a nonce, replays a request or deletes evidence.
namespace one_drs_quality
{
constexpr const char* ROOT = "/var/lib/one/onedrs-quality";
constexpr unsigned long long MAX_INPUT_BYTES = 16ULL * 1024 * 1024;
constexpr unsigned long long MAX_META = 1024ULL * 1024;
constexpr unsigned long long MAX_STORE = 512ULL * 1024 * 1024;
constexpr unsigned long long MIN_FREE = 64ULL * 1024 * 1024;
constexpr unsigned int MAX_RECORDS = 4096;

class Store
{
public:
    // A non-default root is for direct source qualification only. Production
    // constructs the default Store; no RPC, template or environment selects it.
    explicit Store(std::string root = ROOT): root_(std::move(root)) {}
    bool prepare(const std::string& original,
                 const one_drs_admission::InputBinding& binding,
                 const std::string& request_nonce,
                 const std::string& template_sha256,
                 std::string& error) const;
private:
    std::string root_;
};
}
#endif
