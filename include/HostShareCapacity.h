/* ------------------------------------------------------------------------ */
/* Copyright 2002-2026, OpenNebula Project, OpenNebula Systems              */
/*                                                                          */
/* Licensed under the Apache License, Version 2.0 (the "License"); you may  */
/* not use this file except in compliance with the License. You may obtain  */
/* a copy of the License at                                                 */
/*                                                                          */
/* http://www.apache.org/licenses/LICENSE-2.0                               */
/*                                                                          */
/* Unless required by applicable law or agreed to in writing, software      */
/* distributed under the License is distributed on an "AS IS" BASIS,        */
/* WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied. */
/* See the License for the specific language governing permissions and      */
/* limitations under the License.                                           */
/* ------------------------------------------------------------------------ */

#ifndef HOST_SHARE_CAPACITY_H_
#define HOST_SHARE_CAPACITY_H_

#include "Template.h"
#include "Attribute.h"
#include "MemoryEncryptionProfile.h"

#include "VirtualMachine.h"

/* ------------------------------------------------------------------------ */
/* ------------------------------------------------------------------------ */

/**
 *   This class represents a HostShare capacity allocation from a VM. The following
 *   attributes are updated with the final allocation in the Host:
 *     - topology, number of sockets, cores and threads
 *     - pci, with device address
 *     - nodes with the numa nodes configured for the VM
 *
 *    NUMA node requests are described by an attribute:
 *
 *    NUMA_NODE = [ TOTAL_CPUS=, MEMORY="...", CPUS="...", NODE_ID="...",
 *      MEMORY_NODE_ID="..." ]
 *
 *    CPUS: list of CPU IDs to pin the vCPUs in this host
 *    NODE_ID: the ID of the numa node in the host to pin this virtual node
 *    MEMORY_NODE_ID: the ID of the node to allocate memory for this virtual node
 */
struct HostShareCapacity
{
    int vmid;

    unsigned int vcpu;

    long long cpu;
    long long mem;
    long long disk;

    bool is_q35;

    memory_encryption::Profile encryption_profile = memory_encryption::Profile::INVALID;
    bool encryption_classified_standard = false;
    bool confidential_recovery = false;
    std::string confidential_recovery_binding;

    std::string vgpu_profile;

    std::vector<VectorAttribute *> pci;

    VectorAttribute * topology;

    std::vector<VectorAttribute *> nodes;

    /**
     *  Get the VM capacity from the template
     *  @param vid the VM ID
     *  @param tmpl the VM template. Warning: the HostShareCapacity use pointers to
     *        the tmpl, so it must exist for the lifetime of the HostareCapacity
     */
    void set(int vid, Template& tmpl)
    {
        float fcpu;

        pci.clear();

        nodes.clear();

        vgpu_profile = "";

        is_q35 = false;
        topology = nullptr;

        vmid = vid;
        confidential_recovery=false;
        confidential_recovery_binding.clear();

        const Template& encryption_template = tmpl;
        std::vector<const VectorAttribute*> encryption_blocks;
        std::vector<const SingleAttribute*> encryption_scalars;
        encryption_template.get("MEMORY_ENCRYPTION", encryption_blocks);
        encryption_template.get("MEMORY_ENCRYPTION", encryption_scalars);
        encryption_profile = memory_encryption::from_attributes(encryption_blocks,
                                                                 encryption_scalars);
        std::vector<const SingleAttribute*> imported;
        std::vector<const VectorAttribute*> imported_vector;
        encryption_template.get("IMPORTED", imported);
        encryption_template.get("IMPORTED", imported_vector);
        std::vector<const VectorAttribute*> raw;
        std::vector<const SingleAttribute*> raw_scalar;
        encryption_template.get("RAW", raw);
        encryption_template.get("RAW", raw_scalar);
        encryption_classified_standard =
            encryption_profile == memory_encryption::Profile::NONE &&
            imported.empty() && imported_vector.empty() && raw.empty() && raw_scalar.empty();

        if ((tmpl.get("MEMORY", mem) == false) ||
            (tmpl.get("CPU", fcpu) == false))
        {
            cpu = 0;
            mem = 0;
            disk = 0;

            vcpu = 0;

            return;
        }

        cpu = (int) (fcpu * 100); //%
        mem = mem * 1024;  //Kb
        disk = 0;

        tmpl.get("VCPU", vcpu);

        tmpl.get("PCI", pci);

        tmpl.get("NUMA_NODE", nodes);

        topology = tmpl.get("TOPOLOGY");

        is_q35 = VirtualMachine::test_machine_type(tmpl.get("OS"), {"q35","virt"});

        return;
    }
};

#endif /*HOST_SHARE_CAPACITY_H_*/
