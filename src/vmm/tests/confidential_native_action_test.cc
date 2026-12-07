/* SPDX-License-Identifier: Apache-2.0 */
#include "ConfidentialNativeAction.h"
#include <cassert>
#include <initializer_list>

int main()
{
    ConfidentialNativeAction action;
    assert(!action.pending());
    assert(action.generation(1, 2, 100).empty());
    assert(action.begin("DEPLOY"));
    assert(action.matches("DEPLOY"));
    assert(!action.begin("CANCEL"));
    const auto first = action.generation(1, 2, 100);
    assert(first == "CCV2:1:2:100:1:DEPLOY");
    ConfidentialNativeAction restored;
    assert(restored.load(action.encode()));
    assert(restored.pending());
    assert(restored.generation(1, 2, 100) == first);
    assert(restored.generation(-1, 2, 100).empty());
    restored.settle();
    assert(restored.pending()); // Original dispatch without ACK is held.
    assert(restored.acknowledge("SUCCESS"));
    assert(restored.has_result("SUCCESS"));
    assert(!restored.acknowledge("NO_EFFECT"));
    ConfidentialNativeAction acknowledged;
    assert(acknowledged.load(restored.encode()));
    assert(acknowledged.has_result("SUCCESS"));
    assert(acknowledged.generation(1, 2, 100) == first);
    restored.settle();
    assert(!restored.pending());
    assert(restored.begin("SHUTDOWN"));
    assert(restored.generation(1, 2, 100) == "CCV2:1:2:100:2:SHUTDOWN");
    assert(restored.generation(1, 2, 100) != first);
    assert(restored.acknowledge("UNKNOWN"));
    restored.settle();
    assert(restored.pending());
    assert(!restored.begin("CANCEL"));
    for (const char* bad : {"", "01:IDLE:NONE", "0:DEPLOY:PENDING", "1:UNKNOWN:NONE",
                            "1:DEPLOY:EXTRA", "1:IDLE:SUCCESS", "9007199254740992:IDLE:NONE"})
    {
        assert(!restored.load(bad));
        assert(restored.pending());
        assert(!restored.begin("DEPLOY"));
    }
}
