#ifndef ONE_DRS_MATERIAL_H_
#define ONE_DRS_MATERIAL_H_

#include "ObjectXML.h"
#include <string>
#include <vector>

// The projection is deliberately native-owned. Unknown canonical fields remain
// material. Only the fixed, documented non-feasibility paths are removed.
namespace one_drs_material
{
// Pure comparison support, not an admission grant. Call only inside an already
// authenticated owner delta. Preserve every present value; allow only absent
// optional History fields to serialize as their exact native constructor default.
bool history_default_upgrade(ObjectXML& before, ObjectXML& after,
                             std::vector<const char*>& remove);
bool supported_table(const std::string& table);
bool project(const std::string& table, const std::string& xml,
             std::string& canonical, std::string& error);

// Evaluate exactly the native expression and observe the actual XPath nodes
// selected by ObjectXML. An unfenced or unresolved hard input is unsupported;
// the caller must not substitute its own expression parser or a guessed value.
bool requirement_inputs_supported(const std::vector<std::string>& paths,
                                  std::string& error);
class RequirementTrace
{
public:
    explicit RequirementTrace(ObjectXML& object): object(object)
    { object.trace_xpath_results(&paths); }
    ~RequirementTrace() { object.trace_xpath_results(nullptr); }
    RequirementTrace(const RequirementTrace&) = delete;
    RequirementTrace& operator=(const RequirementTrace&) = delete;
    bool supported(std::string& error) const
    { return requirement_inputs_supported(paths, error); }
private:
    ObjectXML& object;
    std::vector<std::string> paths;
};
}
#endif
