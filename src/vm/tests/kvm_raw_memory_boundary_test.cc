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

    const std::string ordinary = "<domain type='kvm'><name>one-1</name></domain>";
    const std::string sev = "<launchSecurity type='sev'><policy>0x00000003</policy></launchSecurity>";
    const std::string es = "<launchSecurity type='sev'><policy>0x00000007</policy></launchSecurity>";
    const auto domain = [](const std::string& raw) {
        return "<domain xmlns:qemu='http://libvirt.org/schemas/domain/qemu/1.0'>" + raw + "</domain>";
    };

    assert(kvm_generated_memory_safe(ordinary, Mode::NONE));
    assert(kvm_generated_memory_safe(domain(sev), Mode::SEV));
    assert(kvm_generated_memory_safe(domain(es), Mode::SEV_ES));
    assert(!kvm_generated_memory_safe(ordinary, Mode::SEV));
    assert(!kvm_generated_memory_safe(domain(sev), Mode::NONE));
    assert(!kvm_generated_memory_safe(domain(sev), Mode::SEV_ES));
    assert(!kvm_generated_memory_safe(domain(es), Mode::SEV));
    assert(!kvm_generated_memory_safe(domain(sev + es), Mode::SEV));
    assert(!kvm_generated_memory_safe(domain(sev + "<qemu:override/>"), Mode::SEV));
    assert(!kvm_generated_memory_safe(domain("<metadata>" + sev + "</metadata>"), Mode::SEV));
    assert(!kvm_generated_memory_safe(domain("<launchSecurity type='sev-snp'><policy>0x00000003</policy></launchSecurity>"), Mode::SEV));
    assert(!kvm_generated_memory_safe(domain("<launchSecurity type='sev'><policy>0x00000000</policy></launchSecurity>"), Mode::SEV));
    assert(!kvm_generated_memory_safe(domain("<launchSecurity type='sev'><policy>0x00000003</policy><extra/></launchSecurity>"), Mode::SEV));
    assert(!kvm_generated_memory_safe(domain("<launchSecurity type='sev' extra='yes'><policy>0x00000003</policy></launchSecurity>"), Mode::SEV));
    assert(!kvm_generated_memory_safe("<domain>", Mode::NONE));
    assert(!kvm_generated_memory_safe(ordinary, Mode::INVALID));
    const std::string recovery_sev = "<launchSecurity type='sev'><policy>0x0000000b</policy></launchSecurity>";
    const std::string recovery_es = "<launchSecurity type='sev'><policy>0x0000000f</policy></launchSecurity>";
    assert(kvm_generated_memory_safe(domain(recovery_sev), Mode::SEV, true));
    assert(kvm_generated_memory_safe(domain(recovery_es), Mode::SEV_ES, true));
    assert(!kvm_generated_memory_safe(domain(recovery_sev), Mode::SEV));
    assert(!kvm_generated_memory_safe(domain(recovery_es), Mode::SEV_ES));
    assert(!kvm_generated_memory_safe(domain(sev), Mode::SEV, true));
    assert(!kvm_generated_memory_safe(domain(es), Mode::SEV_ES, true));
    assert(!kvm_generated_memory_safe(ordinary, Mode::NONE, true));
}
