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

    assert(memory_encryption_allows_memory_transfer(Mode::NONE));
    assert(!memory_encryption_allows_memory_transfer(Mode::SEV));
    assert(!memory_encryption_allows_memory_transfer(Mode::SEV_ES));
    assert(!memory_encryption_allows_memory_transfer(Mode::INVALID));
}
