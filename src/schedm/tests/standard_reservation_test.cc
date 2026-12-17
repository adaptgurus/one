#include "OneDRSStandardReservation.h"
#include <cassert>

namespace
{
std::string host(const std::string& members, const std::string& standard,
                 const std::string& sev = "", const std::string& es = "")
{
    return "<HOST><VMS>" + members + "</VMS><ENCRYPTION_STANDARD_VMS>" +
           standard + "</ENCRYPTION_STANDARD_VMS><ENCRYPTION_SEV_VMS>" +
           sev + "</ENCRYPTION_SEV_VMS><ENCRYPTION_SEV_ES_VMS>" + es +
           "</ENCRYPTION_SEV_ES_VMS></HOST>";
}
bool check(const std::string& before, const std::string& after,
           const std::string& extra = "", int id = 0)
{
    ObjectXML old_host(before), new_host(after);
    ObjectXML vm("<VM><ID>0</ID><TEMPLATE>" + extra + "</TEMPLATE></VM>");
    if (!one_drs_standard_reservation::match(old_host, new_host, vm, id))
        return false;
    assert(new_host.count_nodes("/HOST/ENCRYPTION_STANDARD_VMS/ID[.='0']") == 0);
    assert(new_host.count_nodes("/HOST/VMS/ID[.='0']") == 1);
    return true;
}
}

int main()
{
    const std::string a = "<ID>0</ID>", b = "<ID>1</ID>", c = "<ID>2</ID>";
    const auto empty = host("", ""), one = host(a, a);
    assert(check(empty, one));
    assert(check(host(b+c, b, c), host(a+b+c, a+b, c)));
    assert(!check(empty, one, "", 1));
    assert(!check(empty, host(a, b)));
    assert(!check(empty, host(a, "")));
    assert(!check(empty, host(a+a, a)));
    assert(!check(empty, host(a, a+a)));
    assert(!check(empty, host(a, a, a)));
    assert(!check(empty, host(a, a, "", a)));
    assert(!check(one, one));
    assert(!check(host(b, b), host(a+b, a)));
    assert(!check(empty, host(a, "<ID>00</ID>")));
    assert(!check(empty, host(a, "<ID flag='x'>0</ID>")));
    assert(!check(empty, host(a, a+"<EXTRA/>")));
    assert(!check(empty, one, "<MEMORY_ENCRYPTION><MODEL>SEV</MODEL></MEMORY_ENCRYPTION>"));
    assert(!check(empty, one, "<IMPORTED>YES</IMPORTED>"));
    assert(!check(empty, one, "<RAW/>"));
}
