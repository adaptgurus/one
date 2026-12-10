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
inline bool safe_nodes(const xmlNode* node, bool protected_vm,
                       const xmlNode* permitted_launch = nullptr)
{
    for (; node != nullptr; node = node->next)
    {
        if (node == permitted_launch)
        {
            continue;
        }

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

using DomainDocument = std::unique_ptr<xmlDoc, decltype(&xmlFreeDoc)>;

inline DomainDocument parse_domain(const std::string& xml)
{
    if (xml.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()))
    {
        return DomainDocument(nullptr, xmlFreeDoc);
    }

    std::unique_ptr<xmlParserCtxt, decltype(&xmlFreeParserCtxt)>
        ctxt(xmlNewParserCtxt(), xmlFreeParserCtxt);

    if (!ctxt)
    {
        return DomainDocument(nullptr, xmlFreeDoc);
    }

    DomainDocument doc(
        xmlCtxtReadMemory(ctxt.get(), xml.data(), static_cast<int>(xml.size()),
                          nullptr, nullptr, XML_PARSE_NONET | XML_PARSE_NOERROR |
                          XML_PARSE_NOWARNING), xmlFreeDoc);

    if (!doc || !ctxt->wellFormed || !ctxt->nsWellFormed ||
            doc->intSubset || doc->extSubset)
    {
        return DomainDocument(nullptr, xmlFreeDoc);
    }

    return doc;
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

    auto doc = kvm_raw_memory_boundary::parse_domain(xml);
    if (!doc)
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

// Verify actual generated XML before the native deploy callback is dispatched.
inline bool kvm_generated_memory_safe(const std::string& xml, MemoryEncryptionMode mode,
                                      bool original_confidential_recovery = false)
{
    if (mode == MemoryEncryptionMode::INVALID)
    {
        return false;
    }

    auto doc = kvm_raw_memory_boundary::parse_domain(xml);
    if (!doc)
    {
        return false;
    }

    const auto* root = xmlDocGetRootElement(doc.get());
    if (!root || root->ns || !xmlStrEqual(root->name, BAD_CAST "domain"))
    {
        return false;
    }

    const xmlNode* launch = nullptr;
    for (const auto* node = root->children; node; node = node->next)
    {
        if (node->type == XML_ELEMENT_NODE &&
                xmlStrEqual(node->name, BAD_CAST "launchSecurity"))
        {
            if (launch || node->ns)
            {
                return false;
            }
            launch = node;
        }
    }

    if (mode == MemoryEncryptionMode::NONE)
    {
        return !original_confidential_recovery && !launch &&
               kvm_raw_memory_boundary::safe_nodes(root->children, false);
    }

    if (!launch)
    {
        return false;
    }

    // Exactly the generated native SEV launch type, no extra controls or
    // alternate security payload. The native generator supplies only policy.
    const auto* attribute = launch->properties;
    if (!attribute || attribute->next || attribute->ns ||
            !xmlStrEqual(attribute->name, BAD_CAST "type"))
    {
        return false;
    }

    xmlChar* type = xmlGetProp(launch, BAD_CAST "type");
    const bool type_ok = xmlStrEqual(type, BAD_CAST "sev");
    xmlFree(type);
    if (!type_ok)
    {
        return false;
    }

    const xmlNode* policy = nullptr;
    for (const auto* child = launch->children; child; child = child->next)
    {
        if (child->type == XML_TEXT_NODE &&
                xmlIsBlankNode(const_cast<xmlNode*>(child)))
        {
            continue;
        }

        if (policy || child->type != XML_ELEMENT_NODE || child->ns ||
                child->properties || !xmlStrEqual(child->name, BAD_CAST "policy"))
        {
            return false;
        }

        policy = child;
    }

    if (!policy || !policy->children || policy->children->next ||
            policy->children->type != XML_TEXT_NODE)
    {
        return false;
    }

    xmlChar* value = xmlNodeGetContent(policy);
    // The original recovery owner requires NOSEND in addition to the
    // ordinary no-debug/no-key-sharing policy; it is never an alternative.
    const char* expected = original_confidential_recovery ?
        (mode == MemoryEncryptionMode::SEV_ES ? "0x0000000f" : "0x0000000b") :
        (mode == MemoryEncryptionMode::SEV_ES ? "0x00000007" : "0x00000003");
    const bool policy_ok = xmlStrEqual(value, BAD_CAST expected);
    xmlFree(value);

    return policy_ok && kvm_raw_memory_boundary::safe_nodes(root->children,
                        false, launch);
}

#endif /* KVM_RAW_MEMORY_BOUNDARY_H_ */
