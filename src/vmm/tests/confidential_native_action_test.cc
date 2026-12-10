/* SPDX-License-Identifier: Apache-2.0 */
#include "ConfidentialNativeAction.h"
#include <cassert>
#include <initializer_list>

int main()
{
    ConfidentialNativeAction action;
    assert(!action.pending());
    assert(action.generation(1, 2, 100).empty());
    assert(action.begin("DEPLOY", 1, 2, 100));
    assert(action.matches("DEPLOY"));
    assert(!action.begin("CANCEL", 1, 2, 100));
    const auto first = action.generation(1, 2, 100);
    assert(first == "CCV2:1:2:100:1:DEPLOY");
    ConfidentialNativeAction restored;
    assert(restored.load(action.encode()));
    assert(restored.pending());
    assert(restored.generation(1, 2, 100).empty());
    assert(!restored.acknowledge("SUCCESS"));
    assert(restored.load_placement(action.encode_placement()));
    assert(restored.generation(1, 2, 100) == first);
    assert(restored.generation(2, 2, 100).empty());
    assert(restored.generation(1, 3, 100).empty());
    assert(restored.generation(1, 2, 101).empty());
    assert(restored.generation(-1, 2, 100).empty());
    restored.settle();
    assert(restored.pending()); // Original dispatch without ACK is held.
    assert(restored.acknowledge("SUCCESS"));
    assert(restored.has_result("SUCCESS"));
    assert(!restored.acknowledge("NO_EFFECT"));
    ConfidentialNativeAction acknowledged;
    assert(acknowledged.load(restored.encode()));
    assert(!acknowledged.has_result("SUCCESS"));
    assert(acknowledged.load_placement(restored.encode_placement()));
    assert(acknowledged.has_result("SUCCESS"));
    assert(acknowledged.generation(1, 2, 100) == first);
    restored.settle();
    assert(!restored.pending());
    assert(restored.encode_placement().empty());
    assert(!restored.load_placement(first));
    assert(restored.begin("SHUTDOWN", 1, 2, 100));
    assert(restored.generation(1, 2, 100) == "CCV2:1:2:100:2:SHUTDOWN");
    assert(restored.generation(1, 2, 100) != first);
    ConfidentialNativeAction foreign;
    assert(foreign.load(restored.encode()));
    assert(!foreign.load_placement(first));
    assert(!foreign.load_placement("CCV2:01:2:100:2:SHUTDOWN"));
    assert(!foreign.load_placement("CCV2:1:2:100:2:DEPLOY"));
    assert(!foreign.load_placement("CCV2:2147483648:2:100:2:SHUTDOWN"));
    assert(!foreign.acknowledge("SUCCESS"));
    assert(foreign.load_placement(restored.encode_placement()));
    assert(!foreign.load_placement("CCV2:1:3:100:2:SHUTDOWN"));
    assert(foreign.generation(1, 2, 100) == restored.encode_placement());
    assert(restored.acknowledge("UNKNOWN"));
    restored.settle();
    assert(restored.pending());
    assert(!restored.begin("CANCEL", 1, 2, 100));
    ConfidentialNativeAction backup;
    assert(backup.load("2:IDLE:NONE"));
    assert(backup.begin("BACKUP", 1, 2, 100));
    assert(backup.generation(1, 2, 100) == "CCV2:1:2:100:3:BACKUP");
    assert(backup.sequence_value() == 3);
    assert(!backup.begin("BACKUP", 1, 2, 100));
    assert(!backup.matches("DEPLOY"));
    assert(backup.acknowledge("SUCCESS"));
    backup.settle();
    assert(backup.encode() == "3:IDLE:NONE");
    assert(backup.begin("BACKUP", 1, 2, 100));
    assert(backup.acknowledge("UNKNOWN"));
    backup.settle();
    assert(backup.pending());
    assert(!backup.begin("DEPLOY", 1, 2, 100));
    for (const char* bad : {"", "01:IDLE:NONE", "0:DEPLOY:PENDING", "1:UNKNOWN:NONE",
                            "1:DEPLOY:EXTRA", "1:IDLE:SUCCESS", "9007199254740992:IDLE:NONE"})
    {
        assert(!restored.load(bad));
        assert(restored.pending());
        assert(!restored.begin("DEPLOY", 1, 2, 100));
    }
}
