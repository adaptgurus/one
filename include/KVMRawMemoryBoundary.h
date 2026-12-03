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
#ifndef KVM_RAW_MEMORY_BOUNDARY_H_
#define KVM_RAW_MEMORY_BOUNDARY_H_

#include "MemoryEncryptionMode.h"

#include <libxml/parser.h>
#include <limits>
#include <memory>
#include <string>

namespace kvm_raw_memory_boundary
{
inline bool safe_nodes(const xmlNode* node, bool protected_vm)
{
    for (; node != nullptr; node = node->next)
    {
        if (node->type == XML_ELEMENT_NODE)
        {
            // RAW cannot supply an alternate launch policy or arbitrary QEMU
            // overrides. A different prefix for the same URI is no exception.
            if (protected_vm || xmlStrEqual(node->name, BAD_CAST "launchSecurity") ||
                    (node->ns && xmlStrEqual(node->ns->href,
                     BAD_CAST "http://libvirt.org/schemas/domain/qemu/1.0")))
            {
                return false;
            }
        }
        else if (node->type == XML_TEXT_NODE || node->type == XML_CDATA_SECTION_NODE)
        {
            if (node->parent && node->parent->parent &&
                    node->parent->parent->type == XML_DOCUMENT_NODE &&
                    !xmlIsBlankNode(const_cast<xmlNode*>(node)))
            {
                return false;
            }
        }
        else if (node->type != XML_COMMENT_NODE)
        {
            return false;
        }

        if (!safe_nodes(node->children, protected_vm))
        {
            return false;
        }
    }

    return true;
}
}

// The native typed mode is the only managed source of launch security.
// Confidential modes admit no unqualified RAW extension; ordinary VMs keep
// normal XML extensions but not arbitrary hypervisor command-line overrides.
inline bool kvm_raw_memory_safe(const std::string& raw, MemoryEncryptionMode mode)
{
    if (mode == MemoryEncryptionMode::INVALID)
    {
        return false;
    }

    if (raw.empty())
    {
        return true;
    }

    const std::string xml = "<domain xmlns:qemu='http://libvirt.org/schemas/domain/qemu/1.0'>" +
                            raw + "</domain>";

    if (xml.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()))
    {
        return false;
    }

    std::unique_ptr<xmlParserCtxt, decltype(&xmlFreeParserCtxt)>
        ctxt(xmlNewParserCtxt(), xmlFreeParserCtxt);

    if (!ctxt)
    {
        return false;
    }

    std::unique_ptr<xmlDoc, decltype(&xmlFreeDoc)> doc(
        xmlCtxtReadMemory(ctxt.get(), xml.data(), static_cast<int>(xml.size()),
                          nullptr, nullptr, XML_PARSE_NONET | XML_PARSE_NOERROR |
                          XML_PARSE_NOWARNING), xmlFreeDoc);

    if (!doc || !ctxt->wellFormed || !ctxt->nsWellFormed ||
            doc->intSubset || doc->extSubset)
    {
        return false;
    }

    const auto* root = xmlDocGetRootElement(doc.get());

    if (!root || !xmlStrEqual(root->name, BAD_CAST "domain") || root->ns)
    {
        return false;
    }

    return kvm_raw_memory_boundary::safe_nodes(root->children,
            mode != MemoryEncryptionMode::NONE);
}

#endif /* KVM_RAW_MEMORY_BOUNDARY_H_ */
