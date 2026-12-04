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
#ifndef NATIVE_GPU_RELEASE_SEAL_H_
#define NATIVE_GPU_RELEASE_SEAL_H_

#include <algorithm>
#include <map>
#include <string>
#include <vector>

// Byte-length prefixed fields avoid delimiter collisions. Sort by the
// native PCI_ID and then by the exact vector attribute name.
using NativeGPUSelector = std::map<std::string, std::string>;

inline bool native_gpu_hex(const std::string& value, std::size_t length)
{
    return value.size() == length && std::all_of(value.begin(), value.end(), [](char c)
    {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}

// Only an explicit, valid, non-accelerator PCI class can use the original
// generic PCI lifecycle. Vendor/device/address-only selectors might select
// a GPU, and mediated profiles need separate qualification. A managed GPU
// allocation remains guarded even if its current PCI list is later missing.
inline bool native_pci_requires_qualified_lifecycle(const NativeGPUSelector& selector)
{
    const auto get = [&selector](const char* key)
    {
        const auto it=selector.find(key);
        return it==selector.end() ? std::string{} : it->second;
    };
    auto lower=[](std::string v)
    {
        std::transform(v.begin(),v.end(),v.begin(),[](unsigned char c)
        {
            return c>='A' && c<='Z' ? c+('a'-'A') : c;
        });
        return v;
    };
    const auto type=lower(get("TYPE"));
    if (type=="gpu" || type=="vgpu" || type=="mdev" ||
        !get("PROFILE").empty() || !get("MDEV_MODE").empty() ||
        !get("UUID").empty())
    {
        return true;
    }

    auto cls=lower(get("CLASS"));
    if (cls.compare(0,2,"0x")==0)
    {
        cls.erase(0,2);
    }
    if (!native_gpu_hex(cls,4))
    {
        return true;
    }
    const auto base=cls.substr(0,2);
    // Display controllers and processing accelerators are not qualified
    // for memory transfer, device reset or PCI replacement in V1.
    // Unclassified and vendor-specific classes cannot prove non-GPU status.
    return base=="03" || base=="12" || base=="00" || base=="ff";
}

inline void native_gpu_field(std::string& out, const std::string& value)
{
    out += std::to_string(value.size()) + ":" + value;
}

// This is an integrity seal for the original native allocation, not GPU
// entitlement, hardware attestation, or a substitute for native ACLs.
inline std::string native_gpu_release_bytes(int vid, int uid, int gid,
        const std::string& name, const std::string& template_id,
        const std::string& create_id, const std::vector<NativeGPUSelector>& selectors)
{
    if (vid < 0 || uid < 0 || gid < 0 || name.empty() || name.size() > 128 ||
        template_id.empty() || !native_gpu_hex(create_id, 32) ||
        selectors.empty() || selectors.size() > 8)
    {
        return {};
    }

    std::vector<const NativeGPUSelector*> ordered(selectors.size(), nullptr);
    for (const auto& selector : selectors)
    {
        const auto id = selector.find("PCI_ID");
        if (id == selector.end() || id->second.size() != 1 ||
            id->second[0] < '0' || id->second[0] > '7')
        {
            return {};
        }
        const auto index = static_cast<std::size_t>(id->second[0] - '0');
        if (index >= ordered.size() || ordered[index] != nullptr)
        {
            return {};
        }
        ordered[index] = &selector;

        const auto get = [&selector](const std::string& key)
        {
            const auto it = selector.find(key);
            return it == selector.end() ? std::string{} : it->second;
        };
        const auto cls = get("CLASS");
        const auto vendor = get("VENDOR");
        const auto device = get("DEVICE");
        const auto profile = get("PROFILE");
        const auto kind = get("TYPE");
        auto bus = get("VM_BUS");
        auto hex4 = [](std::string v)
        {
            std::transform(v.begin(), v.end(), v.begin(), [](unsigned char c)
            {
                return c >= 'A' && c <= 'F' ? c + ('a' - 'A') : c;
            });
            return native_gpu_hex(v, 4);
        };
        if (!hex4(cls) || cls.substr(0, 2) != "03" || !hex4(vendor) ||
            (!device.empty() && !hex4(device)) || profile.size() > 128 ||
            profile.find_first_of("\r\n\\\"") != std::string::npos ||
            profile.find('\0') != std::string::npos)
        {
            return {};
        }
        if (!kind.empty() && kind != "GPU" && kind != "VGPU" &&
            kind != "PCI" && kind != vendor + ":" + device + ":" + cls)
        {
            return {};
        }
        if (bus.compare(0,2,"0x") == 0 || bus.compare(0,2,"0X") == 0)
        {
            bus.erase(0,2);
        }
        if (bus.empty() || bus.size() > 2 ||
            !std::all_of(bus.begin(),bus.end(),[](unsigned char c)
            {
                return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
                       (c >= 'A' && c <= 'F');
            }))
        {
            return {};
        }
        for (const auto& [key, value] : selector)
        {
            if (key == "TYPE" || key == "CLASS" || key == "VENDOR" ||
                key == "DEVICE" || key == "PROFILE" || key == "PCI_ID" ||
                key == "VM_BUS")
            {
                continue;
            }
            if ((key == "ADDRESS" || key == "SHORT_ADDRESS" || key == "UUID" ||
                 key == "MDEV_MODE") && value.empty())
            {
                continue;
            }
            return {};
        }
    }

    std::string out = "layersentry-native-gpu-release/v1";
    for (const auto& field : {std::to_string(vid), std::to_string(uid),
             std::to_string(gid), name, template_id, create_id,
             std::to_string(ordered.size())})
    {
        native_gpu_field(out, field);
    }
    for (const auto* selector : ordered)
    {
        native_gpu_field(out, std::to_string(selector->size()));
        for (const auto& [key, value] : *selector)
        {
            native_gpu_field(out, key);
            native_gpu_field(out, value);
        }
    }
    return out;
}
#endif
