#ifndef ONE_DRS_QUALIFIED_DRIVER_H_
#define ONE_DRS_QUALIFIED_DRIVER_H_

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>
#include <sys/types.h>

namespace one_drs_qualified_driver
{
using Configuration = std::map<std::string, std::string>;
enum class Selection { LEGACY, FIXED, INVALID };

// Called with the actual in-memory SCHED_MAD vectors before constructing the
// driver. A selection change invalidates all earlier launch generations.
Selection select(const std::vector<Configuration>& configurations, std::string& error);
bool fixed_request(const std::string& executable, const std::string& arguments);
const std::vector<std::string>& arguments();
const std::vector<std::string>& environment();

class Launch
{
public:
    explicit Launch(std::uint64_t selected) : selected_(selected) {}
    ~Launch();
    Launch(const Launch&) = delete;
    Launch& operator=(const Launch&) = delete;
    bool prepare(std::string& error);
    bool spawned(pid_t child, std::string& error);
    bool initialized(pid_t child, std::string& error);
    void invalidate();

private:
    std::uint64_t selected_;
    std::uint64_t generation_ = 0;
};

// The returned object is held by the base Driver's lifecycle callbacks, so it
// remains alive when that base destructor stops an already destroyed subclass.
std::shared_ptr<Launch> bind();

// No call into Automation is permitted here: prepare_qualified_driver uses
// the runtime/time witness without requiring an already initialized driver.
bool current(const std::string& record_sha256);
}
#endif
