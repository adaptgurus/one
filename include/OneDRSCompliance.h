#ifndef ONE_DRS_COMPLIANCE_H_
#define ONE_DRS_COMPLIANCE_H_
#include <string>
namespace one_drs_compliance
{
// Caller has authorized the exact native cluster. Returns false only if the
// cluster disappears; observation uncertainty is explicit in the XML response.
bool observe(int cluster_id, std::string& xml);
}
#endif
