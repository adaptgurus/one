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
    assert(memory_encryption::allocation_allowed(Profile::NONE, false));
    assert(memory_encryption::allocation_allowed(Profile::NONE, true));
    assert(!memory_encryption::allocation_allowed(Profile::SEV, false));
    assert(!memory_encryption::allocation_allowed(Profile::SEV_ES, false));
    assert(memory_encryption::allocation_allowed(Profile::SEV, true));
    assert(memory_encryption::allocation_allowed(Profile::SEV_ES, true));
    assert(!memory_encryption::allocation_allowed(Profile::INVALID, true));
    assert(std::string(memory_encryption::configured_name(Profile::NONE)) == "STANDARD");
    assert(std::string(memory_encryption::configured_name(Profile::SEV_ES)) == "SEV-ES");
    assert(std::string(memory_encryption::configured_name(Profile::INVALID)) == "UNKNOWN");
    std::string error;
    assert(!memory_encryption::lifecycle_unqualified(Profile::NONE, "save", error));
    assert(memory_encryption::lifecycle_unqualified(Profile::SEV, "save", error));
    assert(memory_encryption::lifecycle_unqualified(Profile::SEV_ES, "migrate", error));
    assert(memory_encryption::lifecycle_unqualified(Profile::INVALID, "restore", error));

    using memory_encryption::reservation_profile;
    using memory_encryption::contexts_in_use;
    using memory_encryption::context_limit_allows;
    const std::set<int> assigned{1, 2, 3, 4, 5};
    const std::set<int> standard{1, 5};
    const std::set<int> sev{2, 5};
    const std::set<int> sev_es{3};
    assert(reservation_profile(1, standard, sev, sev_es) == Profile::NONE);
    assert(reservation_profile(2, standard, sev, sev_es) == Profile::SEV);
    assert(reservation_profile(3, standard, sev, sev_es) == Profile::SEV_ES);
    assert(reservation_profile(4, standard, sev, sev_es) == Profile::INVALID);
    assert(reservation_profile(5, standard, sev, sev_es) == Profile::INVALID);
    assert(contexts_in_use(Profile::SEV, assigned, standard, sev, sev_es) == 3);
    assert(contexts_in_use(Profile::SEV_ES, assigned, standard, sev, sev_es) == 3);
    assert(context_limit_allows(2, 0, 3, false));
    assert(!context_limit_allows(3, 0, 3, false));
    assert(context_limit_allows(3, 0, 3, true));
    assert(!context_limit_allows(3, 1, 3, true));
    assert(!context_limit_allows(0, 0, 0, false));
    assert(!context_limit_allows(0, -1, 3, false));

    using memory_encryption::unmanaged_active_domains;
    assert(unmanaged_active_domains("0", "NONE", assigned) == 0);
    assert(unmanaged_active_domains("2", "1,2,9", assigned) == 3);
    assert(unmanaged_active_domains("0", "1,1", assigned) == -1);
    assert(unmanaged_active_domains("0", "1,", assigned) == -1);
    assert(unmanaged_active_domains("0", "01", assigned) == -1);
    assert(unmanaged_active_domains("0", "2147483648", assigned) == -1);
    assert(unmanaged_active_domains("-1", "NONE", assigned) == -1);
    assert(unmanaged_active_domains("0", "UNKNOWN", assigned) == -1);
    assert(memory_encryption::unclassified_reservations(assigned, standard, sev, sev_es) == 2);

    assert(!memory_encryption::reservation_has_orphans(assigned, standard, sev, sev_es));
    assert(memory_encryption::reservation_has_orphans(assigned, standard, std::set<int>{2,99}, sev_es));
    long long parsed = 0;
    assert(memory_encryption::bounded_decimal("2147483647", 2147483647LL, parsed));
    assert(!memory_encryption::bounded_decimal("2147483648", 2147483647LL, parsed));
    assert(!memory_encryption::bounded_decimal("7x", 2147483647LL, parsed));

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
