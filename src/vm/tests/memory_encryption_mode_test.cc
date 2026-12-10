/* -------------------------------------------------------------------------- */
/* Copyright 2002-2026, OpenNebula Project, OpenNebula Systems                */
/*                                                                            */
/* Licensed under the Apache License, Version 2.0 (the "License"); you may    */
/* not use this file except in compliance with the License. You may obtain    */
/* a copy of the License at                                                   */
/*                                                                            */
/* http://www.apache.org/licenses/LICENSE-2.0                                 */
/*                                                                            */
/* Unless required by applicable law or agreed to in writing, software        */
/* distributed under the License is distributed on an "AS IS" BASIS,          */
/* WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.   */
/* See the License for the specific language governing permissions and        */
/* limitations under the License.                                             */
/* -------------------------------------------------------------------------- */
#include "MemoryEncryptionMode.h"

#include <cassert>

int main()
{
    using Mode = MemoryEncryptionMode;

    assert(memory_encryption_mode(0, 0, "") == Mode::NONE);
    assert(memory_encryption_mode(1, 0, "SEV") == Mode::SEV);
    assert(memory_encryption_mode(1, 0, "SEV-ES") == Mode::SEV_ES);

    for (const auto* value : {"", "SEV-SNP", "TDX", "SEV-UNKNOWN",
                              "NOT-SEV", "sev", "NONE", " SEV", "SEV "})
    {
        assert(memory_encryption_mode(1, 0, value) == Mode::INVALID);
    }

    assert(memory_encryption_mode(2, 0, "SEV") == Mode::INVALID);
    assert(memory_encryption_mode(2, 0, "SEV-ES") == Mode::INVALID);
    assert(memory_encryption_mode(0, 1, "") == Mode::INVALID);
    assert(memory_encryption_mode(1, 1, "SEV") == Mode::INVALID);
    assert(memory_encryption_mode(0, 0, "SEV") == Mode::INVALID);

    assert(memory_encryption_configuration_mode(Mode::NONE, false, true) == Mode::NONE);
    assert(memory_encryption_configuration_mode(Mode::SEV, false, false) == Mode::SEV);
    assert(memory_encryption_configuration_mode(Mode::SEV_ES, false, true) == Mode::INVALID);
    assert(memory_encryption_configuration_mode(Mode::SEV, false, true) == Mode::INVALID);
    assert(memory_encryption_configuration_mode(Mode::NONE, true, false) == Mode::INVALID);
    assert(memory_encryption_configuration_mode(Mode::SEV, true, false) == Mode::INVALID);

    assert(memory_encryption_allows_memory_transfer(Mode::NONE));
    assert(!memory_encryption_allows_memory_transfer(Mode::SEV));
    assert(!memory_encryption_allows_memory_transfer(Mode::SEV_ES));
    assert(!memory_encryption_allows_memory_transfer(Mode::INVALID));

    assert(memory_encryption_host_eligible(Mode::NONE, "", "", "", "", 0, 0));
    assert(memory_encryption_host_eligible(Mode::SEV, "OK", "YES", "NO", "1000", 1200, 600));
    assert(memory_encryption_host_eligible(Mode::SEV_ES, "OK", "NO", "YES", "1000", 1200, 600));
    assert(!memory_encryption_host_eligible(Mode::SEV, "OK", "NO", "YES", "1000", 1200, 600));
    assert(!memory_encryption_host_eligible(Mode::SEV_ES, "OK", "YES", "NO", "1000", 1200, 600));
    assert(!memory_encryption_host_eligible(Mode::SEV, "UNKNOWN", "YES", "YES", "1000", 1200, 600));
    assert(!memory_encryption_host_eligible(Mode::SEV, "OK", "YES", "NO", "1000", 1601, 600));
    assert(!memory_encryption_host_eligible(Mode::SEV, "OK", "YES", "NO", "1201", 1200, 600));
    assert(!memory_encryption_host_eligible(Mode::SEV, "OK", "YES", "NO", "1000x", 1200, 600));
    assert(!memory_encryption_host_eligible(Mode::SEV, "OK", "YES", "NO", "0", 1200, 600));
    assert(!memory_encryption_host_eligible(Mode::SEV, "OK", "YES", "NO", "", 1200, 600));
    assert(!memory_encryption_host_eligible(Mode::INVALID, "OK", "YES", "YES", "1000", 1200, 600));
}
