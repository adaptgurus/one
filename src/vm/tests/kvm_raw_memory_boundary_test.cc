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
#include "KVMRawMemoryBoundary.h"

#include <cassert>

int main()
{
    using Mode = MemoryEncryptionMode;
    assert(kvm_raw_memory_safe("", Mode::NONE));
    assert(kvm_raw_memory_safe(" ", Mode::SEV));
    assert(kvm_raw_memory_safe("<!-- valid comment -->", Mode::SEV_ES));
    assert(kvm_raw_memory_safe("<devices><rng model='virtio'/></devices>", Mode::NONE));
    assert(kvm_raw_memory_safe("<metadata><info><![CDATA[normal]]></info></metadata>", Mode::NONE));

    for (const auto* raw : {
         "<launchSecurity type='sev-snp'/>",
         "<launchSecurity type='sev'><policy>0</policy></launchSecurity>",
         "<qemu:commandline><qemu:arg value='-machine'/></qemu:commandline>",
         "<alt:override xmlns:alt='http://libvirt.org/schemas/domain/qemu/1.0'/>",
         "<x:capabilities xmlns:x='http://libvirt.org/schemas/domain/qemu/1.0'/>",
         "<unknown:commandline/>",
         "<devices>",
         "</domain><domain>",
         "<!DOCTYPE x [<!ENTITY a 'bad'>]>",
         "unwrapped text",
         "<![CDATA[unwrapped text]]>",
         "<?custom processing?>"
    })
    {
        assert(!kvm_raw_memory_safe(raw, Mode::NONE));
        assert(!kvm_raw_memory_safe(raw, Mode::SEV));
        assert(!kvm_raw_memory_safe(raw, Mode::SEV_ES));
    }

    assert(!kvm_raw_memory_safe("<devices><rng model='virtio'/></devices>", Mode::SEV));
    assert(!kvm_raw_memory_safe("<devices><rng model='virtio'/></devices>", Mode::SEV_ES));
    assert(!kvm_raw_memory_safe("", Mode::INVALID));
}
