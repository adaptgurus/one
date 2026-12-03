#include "NativeLaunchReceipt.h"
#include <cassert>

int main()
{
    const std::string a = "aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee";
    const std::string id = "11111111-2222-3333-4444-555555555555";
    const std::string valid = id + " LS_NATIVE_LAUNCH_VERIFIED " + a;
    std::string deployment;
    assert(native_launch_receipt(valid, a, deployment) && deployment == id);
    assert(!native_launch_receipt(id, a, deployment));
    assert(!native_launch_receipt(valid, id, deployment));
    assert(!native_launch_receipt(valid + " extra", a, deployment));
    assert(!native_launch_receipt("one-1 LS_NATIVE_LAUNCH_VERIFIED " + a, a, deployment));
    assert(!native_launch_receipt(valid, "", deployment));
    assert(!native_launch_uuid(a + "x"));
    assert(!native_launch_uuid("gggggggg-bbbb-cccc-dddd-eeeeeeeeeeee"));
}
