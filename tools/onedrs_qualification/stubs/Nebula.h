#ifndef ONEDRS_AUTOMATION_PRIVATE_NEBULA_STUB_H_
#define ONEDRS_AUTOMATION_PRIVATE_NEBULA_STUB_H_
#include <string>
// Compile-only native configuration seam. The fixture calls the actual private
// load_record with an explicit disposable path; no live daemon is contacted.
class Nebula
{
public:
    static Nebula& instance() { static Nebula value; return value; }
    void get_configuration_attribute(const std::string&, std::string& out) { out.clear(); }
};
#endif
