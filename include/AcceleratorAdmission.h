/* SPDX-License-Identifier: Apache-2.0 */
#ifndef ACCELERATOR_ADMISSION_H_
#define ACCELERATOR_ADMISSION_H_

#include "MemoryEncryptionProfile.h"
#include <algorithm>
#include <cctype>

// An optional allocation precondition, not a device authorization or
// another allocator. The original caller ACL, quota and native PCI
// reservation still apply. Only the native parser writes the accepted
// vector to the internal VM TEMPLATE; arbitrary user metadata is not proof.
namespace accelerator_admission
{
constexpr const char* FIELD = "LS_BFF_ACCELERATOR_EXPECTATION";

inline std::string lower(std::string value)
{
    std::transform(value.begin(), value.end(), value.begin(),
        [](unsigned char c){ return static_cast<char>(std::tolower(c)); });
    return value;
}

inline bool hex4(const std::string& value)
{
    return value.size() == 4 && std::all_of(value.begin(), value.end(),
        [](char c){ return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

template<typename T>
bool present(const T& tmpl, const char* field)
{
    std::vector<const SingleAttribute*> scalars;
    std::vector<const VectorAttribute*> vectors;
    tmpl.get(field, scalars);
    tmpl.get(field, vectors);
    return !scalars.empty() || !vectors.empty();
}

template<typename T>
bool scalar(const T& tmpl, const char* field, std::string& value)
{
    std::vector<const SingleAttribute*> scalars;
    std::vector<const VectorAttribute*> vectors;
    tmpl.get(field, scalars);
    tmpl.get(field, vectors);
    if (scalars.size() != 1 || !vectors.empty())
        return false;
    value = scalars.front()->value();
    return true;
}

template<typename T>
bool validate(const T& tmpl, int gid, bool held, std::string& error,
              bool accepted = false, bool assigned = false)
{
    std::vector<const SingleAttribute*> scalars;
    std::vector<const VectorAttribute*> expectations;
    tmpl.get(FIELD, scalars);
    tmpl.get(FIELD, expectations);
    if (scalars.empty() && expectations.empty())
        return true; // historical and other original native owner paths

    error = "Native accelerator allocation precondition does not match final template";
    if (!scalars.empty() || expectations.size() != 1 || (!accepted && !held) || gid < 0 ||
        memory_encryption::from_template(tmpl) != memory_encryption::Profile::NONE ||
        present(tmpl, "RAW") || present(tmpl, "DEPLOY_ID") ||
        present(tmpl, "IMPORTED"))
        return false;
    const auto* e = expectations.front();
    const auto mode = e->vector_value("MODE");
    const auto version = e->vector_value("VERSION");
    const bool scoped = version == "2";
    if (version != "1" && !scoped)
        return false;

    // The ordinary BFF path also supplies an explicit precondition. Do
    // not allow a final template edit to turn a reviewed ordinary request
    // into a GPU or ambiguous passthrough request.
    if (mode == "NONE")
    {
        long long template_id = -1, group_id = -1;
        std::string actual_template;
        if (scoped || e->value().size() != 4 ||
            !memory_encryption::bounded_decimal(e->vector_value("TEMPLATE_ID"), 2147483647LL, template_id) ||
            !memory_encryption::bounded_decimal(e->vector_value("GROUP_ID"), 2147483647LL, group_id) ||
            group_id != gid || !scalar(tmpl, "TEMPLATE_ID", actual_template) ||
            actual_template != std::to_string(template_id))
            return false;

        std::vector<const VectorAttribute*> pci;
        scalars.clear();
        tmpl.get("PCI", pci);
        tmpl.get("PCI", scalars);
        if (!scalars.empty())
            return false;
        for (const auto* entry : pci)
        {
            const auto cls = lower(entry->vector_value("CLASS"));
            const auto type = lower(entry->vector_value("TYPE"));
            if (!entry->vector_value("PROFILE").empty() ||
                !entry->vector_value("UUID").empty() ||
                !entry->vector_value("MDEV_MODE").empty() ||
                type == "gpu" || type == "vgpu")
                return false;
            // NICs created by the original native network parser are
            // non-accelerator requests. Address-only generic PCI requests
            // cannot establish an ordinary class.
            if (cls.empty() && type == "nic")
                continue;
            if (!hex4(cls) || cls.substr(0, 2) == "03")
                return false;
        }
        error.clear();
        return true;
    }
    if (mode != "GPU_PASSTHROUGH" ||
        e->value().size() != (scoped ? 9u : 8u) || gid <= 0)
        return false;
    if (scoped)
    {
        const auto request = e->vector_value("REQUEST_ID");
        if (request.size() != 35 || request.substr(0, 3) != "cc-" ||
            !std::all_of(request.begin() + 3, request.end(),
                [](char c){ return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }))
            return false;
        // At the original allocation boundary the immutable native receipt
        // must name the exact scoped resource from the submitted template.
        // Subsequent VM validation reads the internal receipt; the original
        // scoped journal and provider binding remain the approval authority.
        if (!accepted)
        {
            std::string resource;
            if (!scalar(tmpl, "LAYERSENTRY_RESOURCE_ID", resource) || resource != request)
                return false;
        }
    }
    const auto cls = e->vector_value("CLASS");
    const auto vendor = e->vector_value("VENDOR");
    const auto device = e->vector_value("DEVICE");
    long long count = 0, template_id = -1, group_id = -1;
    std::string actual_template;
    if (!hex4(cls) || cls.substr(0,2) != "03" || !hex4(vendor) || !hex4(device) ||
        !memory_encryption::bounded_decimal(e->vector_value("COUNT"), 8, count) || count < 1 ||
        !memory_encryption::bounded_decimal(e->vector_value("TEMPLATE_ID"), 2147483647LL, template_id) ||
        !memory_encryption::bounded_decimal(e->vector_value("GROUP_ID"), 2147483647LL, group_id) ||
        group_id != gid || !scalar(tmpl, "TEMPLATE_ID", actual_template) ||
        actual_template != std::to_string(template_id))
        return false;

    std::vector<const VectorAttribute*> pci;
    scalars.clear();
    tmpl.get("PCI", pci);
    tmpl.get("PCI", scalars);
    if (!scalars.empty() || pci.size() != static_cast<std::size_t>(count))
        return false;
    std::set<long long> ids;
    std::set<std::string> addresses;
    for (const auto* entry : pci)
    {
        if (lower(entry->vector_value("CLASS")) != cls ||
            lower(entry->vector_value("VENDOR")) != vendor ||
            lower(entry->vector_value("DEVICE")) != device)
            return false;
        if (!accepted)
        {
            for (const auto& item : entry->value())
                if (item.first != "CLASS" && item.first != "VENDOR" &&
                    item.first != "DEVICE" && item.first != "TYPE")
                    return false;
        }
        else
        {
            // Native allocation enriches the internal PCI vectors. The
            // enrolled selector and count must remain exact, and mediated
            // devices cannot satisfy the full-passthrough contract.
            long long id = -1;
            if (!entry->vector_value("PROFILE").empty() ||
                !entry->vector_value("UUID").empty() ||
                !entry->vector_value("MDEV_MODE").empty() ||
                !memory_encryption::bounded_decimal(entry->vector_value("PCI_ID"),
                    2147483647LL, id) || !ids.insert(id).second)
                return false;
            if (assigned)
            {
                const auto address = lower(entry->vector_value("ADDRESS"));
                if (address.empty() || entry->vector_value("SHORT_ADDRESS").empty() ||
                    !addresses.insert(address).second)
                    return false;
            }
        }
        const auto type = lower(entry->vector_value("TYPE"));
        if (!type.empty() && type != "gpu" && type != "pci" &&
            type != vendor + ":" + device + ":" + cls)
            return false;
    }
    error.clear();
    return true;
}

template<typename VM>
struct NativeTemplateView
{
    const VM& vm;
    template<typename A>
    void get(const std::string& field, std::vector<const A*>& values) const
    {
        vm.get_template_attribute(field, values);
    }
};

template<typename VM>
bool guarded(const VM& vm)
{
    return present(NativeTemplateView<VM>{vm}, FIELD);
}

template<typename VM>
bool enrolled(const VM& vm)
{
    const NativeTemplateView<VM> tmpl{vm};
    if (!present(tmpl, FIELD))
        return false;
    std::vector<const VectorAttribute*> receipts;
    std::vector<const SingleAttribute*> scalars;
    tmpl.get(FIELD, receipts);
    tmpl.get(FIELD, scalars);
    // An ambiguous receipt remains restricted, not silently ordinary.
    return !scalars.empty() || receipts.size() != 1 ||
           receipts.front()->vector_value("MODE") != "NONE";
}

template<typename VM>
bool validate_vm(const VM& vm, bool assigned, std::string& error)
{
    return validate(NativeTemplateView<VM>{vm}, vm.get_gid(), false,
                    error, true, assigned);
}

// Preserve the existing confidential lifecycle restrictions. The optional
// GPU admission receipt adds its own fixed-device lifecycle restrictions
// without changing the behavior of other original native workloads.
template<typename VM>
bool restricted_lifecycle(const VM& vm, const std::string& operation, std::string& error)
{
    if (memory_encryption::lifecycle_unqualified(vm, operation, error))
        return true;
    if (!enrolled(vm))
        return false;
    error = "Operation " + operation + " is not qualified for enrolled GPU passthrough";
    return true;
}
}
#endif
