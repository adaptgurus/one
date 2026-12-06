/* SPDX-License-Identifier: Apache-2.0 */
#include "MemoryEncryptionProfile.h"

#include <cassert>

int main()
{
    using memory_encryption::classify;
    using memory_encryption::valid_for_driver;
    using memory_encryption::Profile;

    assert(classify(0, 0, 0, "") == Profile::NONE);
    assert(classify(1, 0, 1, "SEV") == Profile::SEV);
    assert(classify(1, 0, 1, "SEV-ES") == Profile::SEV_ES);
    for (const char* invalid : {"", "SEV-SNP", "TDX", "SEV-FAKE", "sev", "SEV "})
        assert(classify(1, 0, 1, invalid) == Profile::INVALID);
    assert(classify(2, 0, 1, "SEV") == Profile::INVALID);
    assert(classify(0, 1, 0, "") == Profile::INVALID);
    assert(classify(1, 1, 1, "SEV") == Profile::INVALID);
    assert(classify(1, 0, 2, "SEV") == Profile::INVALID);
    assert(valid_for_driver(Profile::NONE, "qemu"));
    assert(valid_for_driver(Profile::SEV, "kvm"));
    assert(valid_for_driver(Profile::SEV_ES, "kvm"));
    assert(!valid_for_driver(Profile::SEV, "qemu"));
    assert(!valid_for_driver(Profile::SEV_ES, "xen"));
    assert(!valid_for_driver(Profile::INVALID, "kvm"));
    std::string error;
    assert(!memory_encryption::lifecycle_unqualified(Profile::NONE, "save", error));
    assert(memory_encryption::lifecycle_unqualified(Profile::SEV, "save", error));
    assert(memory_encryption::lifecycle_unqualified(Profile::SEV_ES, "migrate", error));
    assert(memory_encryption::lifecycle_unqualified(Profile::INVALID, "restore", error));

    using memory_encryption::fresh_observation;
    assert(fresh_observation(1000, 1005, 1100));
    assert(!fresh_observation(1000, 1005, 2000));
    assert(!fresh_observation(1200, 1100, 1100));
    assert(!fresh_observation(1000, 1200, 1100));
    assert(!fresh_observation(0, 1000, 1100));
    assert(std::string(memory_encryption::capability_field(Profile::SEV)) ==
           "MEMORY_ENCRYPTION_SEV");
    assert(std::string(memory_encryption::capability_field(Profile::SEV_ES)) ==
           "MEMORY_ENCRYPTION_SEV_ES");
}
